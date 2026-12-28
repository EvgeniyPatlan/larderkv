#include <functional>
#include <memory>
#include <vector>

#include "commands/all_commands.h"
#include "commands/cluster_routing.h"
#include "commands/multi_state.h"
#include "commands/offload.h"
#include "commands/registry.h"
#include "commands/reply_util.h"
#include "commands/server_services.h"
#include "exec/engine.h"
#include "repl/replication.h"
#include "resp/reply_builder.h"
#include "server/config.h"
#include "server/watch.h"
#include "types/errors.h"
#include "types/object_store.h"

namespace larderkv {
namespace {

// WATCH key [key ...] (multi.c:470). Registers every key first (expired=false), then reads each
// key's state and flags those that exist but are logically expired now (wk->expired). A write
// landing between registration and the flag dirties the client (a spurious abort is safe); the
// flag is never set from a read older than the registration, so it cannot swallow a later change.
void Watch(ExecContext& ctx, const ArgList& argv) {
  Session& s = ctx.session;
  if (s.multi.active) return ctx.reply.Error(kErrWatchInMulti);
  if (!s.watch) s.watch = std::make_shared<WatchClient>();
  if (s.watch->dirty()) return ctx.reply.SimpleString("OK");  // Redis: a dirty client registers nothing
  std::vector<char> fresh(argv.size(), 0);
  for (size_t i = 1; i < argv.size(); ++i)
    fresh[i] = ctx.server.watches().Watch(s.watch, s.db, argv[i], false) ? 1 : 0;
  std::vector<char> expired(argv.size(), 0);
  const Engine::LoadingReadScope during_load;  // WATCH is loading-flagged; EndLoad dirties every watcher
  const Status st = ctx.server.engine().Read([&](ReadView& view, int64_t now_ms) {
    for (size_t i = 1; i < argv.size(); ++i) {
      if (!fresh[i]) continue;
      auto obj = LoadObject(view, s.db, argv[i], now_ms, LostPolicy::kTolerate);  // only its expiry matters
      if (!obj.ok()) return obj.status();
      expired[i] = obj->state == ObjectState::kExpired ? 1 : 0;
    }
    return Status::Ok();
  });
  if (!st.ok()) {  // e.g. BUSY: undo this call's registrations, so an error reply leaves no new watches
    for (size_t i = 1; i < argv.size(); ++i) {
      if (fresh[i]) ctx.server.watches().Unwatch(*s.watch, s.db, argv[i]);
    }
    return ReplyError(ctx, st);
  }
  for (size_t i = 1; i < argv.size(); ++i) {
    if (expired[i]) ctx.server.watches().MarkExpiredAtWatch(*s.watch, s.db, argv[i]);
  }
  ctx.reply.SimpleString("OK");
}

// UNWATCH (multi.c:487): clears DIRTY_CAS too, not DIRTY_EXEC.
void Unwatch(ExecContext& ctx, const ArgList&) {
  UnwatchClient(ctx);
  ctx.reply.SimpleString("OK");
}

void Multi(ExecContext& ctx, const ArgList&) {
  if (ctx.session.multi.active) return ctx.reply.Error(kErrMultiNested);
  ctx.session.multi.active = true;
  ctx.reply.SimpleString("OK");
}

void Discard(ExecContext& ctx, const ArgList&) {
  if (!ctx.session.multi.active) return ctx.reply.Error(kErrDiscardNoMulti);
  DiscardTransaction(ctx);
  ctx.reply.SimpleString("OK");
}

// EXEC's CAS check (G2), under the batch's exclusive gate and frozen clock: a watched key was
// modified, or a key that was live when watched has expired since (isWatchedKeyExpired, multi.c:360).
Result<bool> WatchFailed(ExecContext& ctx) {
  const auto& w = ctx.session.watch;
  if (w == nullptr) return false;
  if (w->dirty()) return true;
  for (const DbKey& k : ctx.server.watches().KeysWatchedLive(*w)) {
    bool expired = false;
    const Status st = ctx.server.engine().Read([&](ReadView& view, int64_t now_ms) {  // routed into the batch
      auto obj = LoadObject(view, k.db, k.key, now_ms, LostPolicy::kTolerate);
      if (!obj.ok()) return obj.status();
      expired = obj->state == ObjectState::kExpired;
      return Status::Ok();
    });
    if (!st.ok()) return st;
    if (expired) return true;
  }
  return false;
}

// Runs the queue in one batch (G1, G3). Replies go to a scratch builder that is sent only if the
// batch commits; a failed commit answers one error and applies nothing. Blocking commands see
// block == nullptr; keys they make ready are served by the caller after EXEC returns.
void RunQueued(ExecContext& ctx, const std::vector<ArgList>& queued, std::unique_ptr<Engine::Batch> batch) {
  resp::ReplyBuilder replies(ctx.reply.protocol());
  std::vector<std::function<void()>> after;
  ExecContext inner{ctx.session, replies, ctx.server, nullptr, ctx.ready, &after};
  const CommandRegistry& registry = ctx.server.registry();
  const ConnectionState before = ConnectionState::Capture(ctx.session);
  for (const ArgList& argv : queued) registry.Find(argv[0])->handler(inner, argv);  // validated when queued
  const Status st = batch->Commit();
  batch.reset();  // releases the gate before the deferred actions run
  if (!st.ok()) {
    before.Restore(ctx.session, ctx.reply);  // a failed EXEC applies nothing, session state included
    return ReplyError(ctx, st);
  }
  ctx.reply.ArrayHeader(queued.size());
  ctx.reply.Raw(replies.buffer());
  ctx.reply.SetProtocol(replies.protocol());  // HELLO inside the transaction switched it
  for (const auto& action : after) action();
}

void Exec(ExecContext& ctx, const ArgList&) {
  MultiState& m = ctx.session.multi;
  if (!m.active) return ctx.reply.Error(kErrExecNoMulti);
  if (m.has_write && ctx.server.replication().IsReplica()) {  // role flipped since queueing (multi.c:136)
    DiscardTransaction(ctx);
    return ctx.reply.Error(kErrExecAbortReadOnly);
  }
  if (m.dirty_exec) {
    DiscardTransaction(ctx);
    return ctx.reply.Error(kErrExecAbort);
  }
  // Before the gate, for the batch's life: a load cancels the queue's inline scans (KEYS, DEBUG DIGEST)
  // before it waits for the gate the batch holds; so does shutdown. So a DEBUG DIGEST (allowed while
  // loading, CF6) in an EXEC registered while a load is pending, or before one starts, answers -LOADING.
  const InlineScanScope inline_scans(ctx.server);
  auto batch = ctx.server.engine().BeginBatch();
  if (!batch.ok()) {
    DiscardTransaction(ctx);
    return ReplyError(ctx, batch.status());
  }
  // M7b D4: the slot became fenced between queueing and EXEC: one whole TRYAGAIN, nothing applied. A queued
  // EVAL/EVALSHA (has_may_replicate) may write, so it counts as a write here. Conservative: a queued shebang
  // no-writes EVAL is refused too, as Kvrocks refuses every EVAL on a fenced slot.
  const ArgList no_args;
  if (std::string e = FencedCallRefusal(ctx, CallKeys(ctx, *ctx.server.registry().Find("exec"), no_args),
                                        m.has_write || m.has_may_replicate);
      !e.empty()) {
    batch->reset();
    DiscardTransaction(ctx);
    return ctx.reply.Error(e);
  }
  const Result<bool> failed = WatchFailed(ctx);
  if (!failed.ok() || *failed) {
    batch->reset();  // roll back and release the gate first
    DiscardTransaction(ctx);
    return failed.ok() ? ctx.reply.NullArray() : ReplyError(ctx, failed.status());
  }
  const std::vector<ArgList> queued = std::move(m.queued);
  DiscardTransaction(ctx);  // leaves MULTI and unwatches before the queue runs (multi.c:187)
  RunQueued(ctx, queued, std::move(batch).value());
}

// RESET (networking.c:1501 clearClientConnectionState): runs at once even inside MULTI.
void Reset(ExecContext& ctx, const ArgList&) {
  DiscardTransaction(ctx);  // leaves MULTI and unwatches
  Session& s = ctx.session;
  s.db = 0;
  s.protocol = 2;
  ctx.reply.SetProtocol(2);
  s.authenticated = ctx.server.config().Snapshot().requirepass.empty();
  s.name.clear();            // lib_name / lib_ver stay: they describe the client library
  s.readonly_reads = false;  // networking.c:1562 (cluster flags)
  s.asking = false;
  ctx.reply.SimpleString("RESET");
}

}  // namespace

void RegisterMultiCommands(CommandRegistry& r) {
  r.Register(
      {"watch", -2, kCmdNoScript | kCmdFast | kCmdAllowBusy | kCmdLoading | kCmdStale, 1, -1, 1, &Watch});
  r.Register(
      {"multi", 1, kCmdNoScript | kCmdFast | kCmdAllowBusy | kCmdLoading | kCmdStale, 0, 0, 0, &Multi});
  r.Register({"exec", 1, kCmdNoScript | kCmdLoading | kCmdStale, 0, 0, 0, &Exec});
  r.Register(
      {"discard", 1, kCmdNoScript | kCmdFast | kCmdAllowBusy | kCmdLoading | kCmdStale, 0, 0, 0, &Discard});
  r.Register(
      {"unwatch", 1, kCmdNoScript | kCmdFast | kCmdAllowBusy | kCmdLoading | kCmdStale, 0, 0, 0, &Unwatch});
  r.Register({"reset", 1, kCmdNoAuth | kCmdNoScript | kCmdFast | kCmdAllowBusy | kCmdLoading | kCmdStale, 0,
              0, 0, &Reset});
}

}  // namespace larderkv
