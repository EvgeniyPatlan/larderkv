#include "commands/offload.h"

#include <spdlog/spdlog.h>

#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "commands/park.h"
#include "commands/reply_util.h"
#include "commands/server_services.h"
#include "exec/engine.h"
#include "exec/scan_barrier.h"
#include "server/parked_call.h"
#include "server/scan_executor.h"

namespace larderkv {
namespace {

thread_local const std::atomic<bool>* t_inline_cancel = nullptr;  // the outermost InlineScanScope's flag
thread_local bool t_offload_inline = false;                       // RunInline's work is running

std::string EncodedError(int protocol, std::string_view message) {
  resp::ReplyBuilder reply(protocol);
  reply.Error(message);
  return reply.Take();
}

// A cancelled job's reply: the pool stopping is shutdown, any other cancel a load (spec §7.6); a client that
// left gets neither (Deliver drops it).
std::string CancelledReply(int protocol, const ScanExecutor& pool) {
  return EncodedError(protocol, pool.stopped() ? kErrShuttingDown : kErrLoading);
}

// A failure's reply: a cancelled scan as CancelledReply says, the rest as inline.
std::string FailureReply(int protocol, uint64_t client_id, const Status& st, const ScanExecutor& pool) {
  if (IsScanCancelled(st)) return CancelledReply(protocol, pool);
  resp::ReplyBuilder reply(protocol);
  ReplyError(reply, client_id, st);
  return reply.Take();
}

// One pool job: open the view (the gate is held only for that), run the work, encode its reply. The view
// is closed before the reply leaves.
std::string RunJob(Engine& engine, const ScanExecutor& pool, const OffloadWork& work,
                   const std::atomic<bool>& cancel, bool allow_while_loading, int protocol,
                   uint64_t client_id) {
  try {
    Result<ScanView> scan = engine.OpenScanView(allow_while_loading, &cancel);
    if (!scan.ok()) return FailureReply(protocol, client_id, scan.status(), pool);
    resp::ReplyBuilder reply(protocol);
    const Status st = work(*scan->view, scan->now_ms, cancel, reply);
    if (!st.ok()) return FailureReply(protocol, client_id, st, pool);
    return reply.Take();
  } catch (const std::exception& e) {
    spdlog::error("command failed for client id={}: {}", client_id, e.what());
  } catch (...) {
    spdlog::error("command failed for client id={}: unknown exception", client_id);
  }
  return EncodedError(protocol, kErrInternal);
}

// Where the call cannot park (MULTI, Lua): in the batch, cancelled through the InlineScanScope's flag (a
// never-set one outside any scope); a cancelled scan answers as on the pool.
void RunInline(ExecContext& ctx, const OffloadWork& work, bool allow_while_loading) {
  const std::atomic<bool> never_cancelled{false};
  const std::atomic<bool>* scoped = InlineScanScope::Current();
  const std::atomic<bool>& cancel = scoped != nullptr ? *scoped : never_cancelled;
  resp::ReplyBuilder reply(ctx.reply.protocol());
  std::optional<Engine::LoadingReadScope> during_load;
  if (allow_while_loading) during_load.emplace();
  const Status st = ctx.server.engine().Snapshot([&](ReadView& view, int64_t now_ms) {
    const bool outer = std::exchange(t_offload_inline, true);
    struct Restore {
      bool v;
      ~Restore() { t_offload_inline = v; }
    } restore{outer};
    return work(view, now_ms, cancel, reply);
  });
  if (IsScanCancelled(st)) return ReplyInlineScanCancelled(ctx);
  if (!st.ok()) return ReplyError(ctx, st);
  ctx.reply.Raw(reply.buffer());
}

}  // namespace

bool OffloadWorkRunsInline() { return t_offload_inline; }

void ReplyInlineScanCancelled(ExecContext& ctx) {
  const ScanExecutor& pool = ctx.server.scans();
  ctx.reply.Error(pool.stopped() || pool.inline_refused() ? kErrShuttingDown : kErrLoading);
}

InlineScanScope::InlineScanScope(ServerServices& server) {
  if (t_inline_cancel != nullptr) return;  // nested: the outer scope's flag serves
  flag_ = std::make_shared<std::atomic<bool>>(false);
  registration_ = server.scans().RegisterInline(flag_);
  t_inline_cancel = flag_.get();
}

InlineScanScope::~InlineScanScope() {
  if (flag_ == nullptr) return;
  t_inline_cancel = nullptr;
  registration_ = ScanExecutor::InlineRegistration();  // unregistered before the flag can go
}

const std::atomic<bool>* InlineScanScope::Current() { return t_inline_cancel; }

void RunOffloaded(ExecContext& ctx, OffloadWork work, bool allow_while_loading) {
  const std::shared_ptr<ParkedCall> parked = ParkCall(ctx);
  if (parked == nullptr) return RunInline(ctx, work, allow_while_loading);
  // From here on every reply goes through parked->Deliver (ruling R8).
  const int protocol = ctx.session.protocol;
  const uint64_t client_id = ctx.session.id;
  Engine& engine = ctx.server.engine();
  ScanExecutor& pool = ctx.server.scans();
  ScanExecutor::Job job;
  job.cancel = parked->shared_cancel_flag();  // one flag: disconnect, load and shutdown (ruling R1)
  job.run = [parked, work = std::move(work), &engine, &pool, cancel = job.cancel, allow_while_loading,
             protocol, client_id] {
    parked->Deliver(RunJob(engine, pool, work, *cancel, allow_while_loading, protocol, client_id));
  };
  // Cancelled while queued: by a load, by shutdown, or by the client leaving, whose reply Deliver drops.
  job.on_dropped = [parked, protocol, &pool] { parked->Deliver(CancelledReply(protocol, pool)); };
  if (pool.Submit(std::move(job))) return;
  parked->Deliver(EncodedError(protocol, pool.stopped() ? kErrShuttingDown : kErrScanQueueFull));
}

}  // namespace larderkv
