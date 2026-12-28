#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <vector>

#include "cluster/cluster_errors.h"
#include "commands/all_commands.h"
#include "commands/cmd_util.h"
#include "commands/offload.h"
#include "commands/park.h"
#include "commands/reply_util.h"
#include "commands/server_services.h"
#include "common/string_util.h"
#include "encoding/key_codec.h"
#include "exec/engine.h"
#include "exec/scan_barrier.h"
#include "migrate/migration_service.h"
#include "repl/replication.h"
#include "server/key_count_cache.h"
#include "server/parked_call.h"
#include "types/keyspace.h"

namespace larderkv {
namespace {

std::vector<std::string_view> KeysFrom(const ArgList& argv, size_t first) {
  return std::vector<std::string_view>(argv.begin() + static_cast<std::ptrdiff_t>(first), argv.end());
}

void Del(ExecContext& ctx, const ArgList& argv) {
  Engine& e = ctx.server.engine();
  const auto keys = KeysFrom(argv, 1);
  int64_t n = 0;
  const Status st = e.Write(ctx.session.db, keys, [&](WriteTxn& txn, int64_t now_ms) {
    return MoveInto(DeleteKeys(txn, ctx.session.db, keys, now_ms), &n);
  });
  if (!st.ok()) return ReplyError(ctx, st);
  ctx.reply.Integer(n);
}

void Exists(ExecContext& ctx, const ArgList& argv) {
  Engine& e = ctx.server.engine();
  const auto keys = KeysFrom(argv, 1);
  int64_t n = 0;
  const Status st = e.Snapshot([&](ReadView& v, int64_t now_ms) {
    return MoveInto(CountExisting(v, ctx.session.db, keys, now_ms), &n);
  });
  if (!st.ok()) return ReplyError(ctx, st);
  ctx.reply.Integer(n);
}

void Type(ExecContext& ctx, const ArgList& argv) {
  Engine& e = ctx.server.engine();
  std::string type;
  const Status st = e.Read([&](ReadView& v, int64_t now_ms) {
    return MoveInto(TypeOf(v, ctx.session.db, argv[1], now_ms), &type);
  });
  if (!st.ok()) return ReplyError(ctx, st);
  ctx.reply.SimpleString(type);
}

void Select(ExecContext& ctx, const ArgList& argv) {
  int64_t db = 0;
  if (!ParseInt64(argv[1], &db) || db < std::numeric_limits<int32_t>::min() ||
      db > std::numeric_limits<int32_t>::max()) {
    return ctx.reply.Error(kErrNotInteger);  // Redis getIntFromObjectOrReply: must fit int32
  }
  if (db != 0 && ctx.server.cluster() != nullptr)
    return ctx.reply.Error(cluster::kErrSelectInCluster);  // db.c:762
  if (db < 0 || db >= encoding::kNumDatabases) return ctx.reply.Error(kErrDbIndexOutOfRange);
  ctx.session.db = static_cast<uint8_t>(db);
  ctx.reply.SimpleString("OK");
}

// DBSIZE inline: a scan of the whole db on this thread. A replica counts every stored key, expired ones
// included (M6a D13: it never deletes them itself; the master's DEL does, as in Redis). A master's reaper
// removes them within a cycle, and until then its DBSIZE hides them, as its reads do. Inside EXEC or Lua the
// scan is cancelled through the batch's InlineScanScope (a full sync, shutdown): the reply is then the
// error of a cancelled pool scan.
void DbSizeInline(ExecContext& ctx) {
  Engine& e = ctx.server.engine();
  const bool count_stored = ctx.server.replication().IsReplica();
  const std::atomic<bool>* cancel = InlineScanScope::Current();
  uint64_t n = 0;
  const Status st = e.Snapshot([&](ReadView& v, int64_t now_ms) {
    return MoveInto(CountKeys(v, ctx.session.db, count_stored ? kCountStoredKeys : now_ms, cancel), &n);
  });
  if (IsScanCancelled(st)) return ReplyInlineScanCancelled(ctx);
  if (!st.ok()) return ReplyError(ctx, st);
  ctx.reply.Integer(static_cast<int64_t>(n));
}

std::string DbSizeReply(int protocol, uint64_t client_id, uint8_t db, const Status& st,
                        const KeyCountCache::Counts& counts) {
  resp::ReplyBuilder reply(protocol);
  if (st.ok()) {
    reply.Integer(static_cast<int64_t>(counts[db]));
  } else if (IsScanCancelled(st)) {
    reply.Error(kErrLoading);  // a load cancelled the recount (spec §7.6)
  } else {
    ReplyError(reply, client_id, st);
  }
  return reply.Take();
}

// How a parked DBSIZE waits for KeyCountCache.
enum class DbSizeWaitFor {
  kFresh,         // DBSIZE FRESH: a recount started after the call
  kExact,         // counts that include the caller's writes, however long the recount takes
  kExactBounded,  // the same, but at most dbsize-exact-under-ms; then the stored count
};

// Parks until the cache answers. Inline where the call cannot park (MULTI, Lua). A plain DBSIZE (kExact*)
// gets the stored count instead of the queue-full error when the scan pool's queue is full.
void DbSizeWait(ExecContext& ctx, DbSizeWaitFor wait) {
  const std::shared_ptr<ParkedCall> parked = ParkCall(ctx);
  if (parked == nullptr) return DbSizeInline(ctx);
  // From here on every reply goes through parked->Deliver (ruling R8); the cache serves every waiter.
  const int protocol = ctx.session.protocol;
  const uint64_t client_id = ctx.session.id;
  const uint8_t db = ctx.session.db;
  const bool stored_if_busy = wait != DbSizeWaitFor::kFresh;
  KeyCountCache& cache = ctx.server.key_counts();
  KeyCountCache::FreshFn cb = [parked, protocol, client_id, db, stored_if_busy, &cache](
                                  const Status& st, const KeyCountCache::Counts& counts) {
    try {
      if (stored_if_busy && st.code() == StatusCode::kUserError && st.message() == kErrScanQueueFull) {
        if (const std::optional<uint64_t> n = cache.Get(db)) {
          resp::ReplyBuilder reply(protocol);
          reply.Integer(static_cast<int64_t>(*n));
          parked->Deliver(reply.Take());
          return;
        }
      }
      parked->Deliver(DbSizeReply(protocol, client_id, db, st, counts));
    } catch (...) {  // R12: a parked call always gets its reply
      parked->Deliver("-" + std::string(kErrInternal) + "\r\n");
    }
  };
  if (wait == DbSizeWaitFor::kFresh) return cache.WhenFresh(/*require_new=*/true, std::move(cb));
  cache.WhenExact(wait == DbSizeWaitFor::kExactBounded, std::move(cb));
}

// DBSIZE [SCAN | FRESH] (issue #2, spec §7.3): the session db's count from KeyCountCache (a committed flush
// zeroes it through FlushCountListener), at once; an old count after writes also starts a recount. After
// writes, when the last recount was cheap, it waits for an exact count, but at most dbsize-exact-under-ms
// (then the stored count); with dbsize-max-age-ms 0 it always waits for an exact one. Before the first
// recount it parks until one that saw its writes ends. SCAN (as in Kvrocks) starts a recount and replies OK;
// FRESH parks until a recount started after the call ends. Inside MULTI or Lua, where a call cannot park,
// DBSIZE FRESH counts inline, exactly. Plain DBSIZE there counts inline, exactly (on the batch's view, so it
// sees the batch's own writes) when the last recount was cheap or there are no counts yet; else it answers
// the stored count, which misses the batch's own uncommitted writes: the accepted large-keyspace trade-off.
// Seq cannot decide this inside a batch: the batch's writes have not moved it yet.
void DbSize(ExecContext& ctx, const ArgList& argv) {
  KeyCountCache& counts = ctx.server.key_counts();
  if (argv.size() == 2 && EqualsIgnoreCase(argv[1], "SCAN")) {
    counts.StartRecount();
    return ctx.reply.SimpleString("OK");
  }
  if (argv.size() == 2 && EqualsIgnoreCase(argv[1], "FRESH")) return DbSizeWait(ctx, DbSizeWaitFor::kFresh);
  if (argv.size() != 1) return ctx.reply.Error(ArityError("dbsize"));  // Redis 7.2 takes no argument
  const bool can_park = ctx.block != nullptr;
  // Where the call waits for an exact count, one that cannot park counts inline.
  const auto exact = [&](DbSizeWaitFor wait) { return can_park ? DbSizeWait(ctx, wait) : DbSizeInline(ctx); };
  if (!counts.HasCounts()) return exact(DbSizeWaitFor::kExact);  // first recount (startup, load)
  if (!can_park) {
    if (counts.LastRecountCheap()) return DbSizeInline(ctx);
  } else if (counts.ExactIsCheap()) {
    return DbSizeWait(ctx, counts.AlwaysExact() ? DbSizeWaitFor::kExact : DbSizeWaitFor::kExactBounded);
  }
  if (const std::optional<uint64_t> n = counts.Get(ctx.session.db)) {
    ctx.reply.Integer(static_cast<int64_t>(*n));
    return counts.MaybeRefresh();
  }
  exact(DbSizeWaitFor::kExact);  // the counts were dropped meanwhile (a load began)
}

// FLUSHDB/FLUSHALL [ASYNC|SYNC]: both modes are O(1) prefix deletes here.
bool FlushArgsOk(const ArgList& argv) {
  return argv.size() == 1 ||
         (argv.size() == 2 && (EqualsIgnoreCase(argv[1], "ASYNC") || EqualsIgnoreCase(argv[1], "SYNC")));
}

void FlushDbCmd(ExecContext& ctx, const ArgList& argv) {
  if (!FlushArgsOk(argv)) return ctx.reply.Error(kErrSyntax);
  // M7b D10: a running job fails and a running import fails (flags and a post only, Writer's note 1).
  if (migrate::MigrationService* m = ctx.server.migration()) m->OnFlush();
  const uint8_t db = ctx.session.db;
  const Status st =
      ctx.server.engine().WriteExclusive([db](WriteTxn& txn, int64_t) { return FlushDb(txn, db); }, {db});
  if (!st.ok()) return ReplyError(ctx, st);
  ctx.reply.SimpleString("OK");
}

void FlushAllCmd(ExecContext& ctx, const ArgList& argv) {
  if (!FlushArgsOk(argv)) return ctx.reply.Error(kErrSyntax);
  // M7b D10: a running job fails and a running import fails (flags and a post only, Writer's note 1).
  if (migrate::MigrationService* m = ctx.server.migration()) m->OnFlush();
  std::vector<uint8_t> all(encoding::kNumDatabases);
  std::iota(all.begin(), all.end(), uint8_t{0});
  const Status st =
      ctx.server.engine().WriteExclusive([](WriteTxn& txn, int64_t) { return FlushAll(txn); }, all);
  if (!st.ok()) return ReplyError(ctx, st);
  ctx.reply.SimpleString("OK");
}

void RenameGeneric(ExecContext& ctx, const ArgList& argv, bool nx) {
  Engine& e = ctx.server.engine();
  int64_t result = 0;
  const Status st = e.Write(ctx.session.db, {argv[1], argv[2]}, [&](WriteTxn& txn, int64_t now_ms) {
    return MoveInto(RenameKey(txn, ctx.session.db, argv[1], argv[2], nx, now_ms), &result);
  });
  if (!st.ok()) return ReplyError(ctx, st);
  if (result == 1) SignalReady(ctx, argv[2]);
  nx ? ctx.reply.Integer(result) : ctx.reply.SimpleString("OK");
}

void Rename(ExecContext& ctx, const ArgList& argv) { RenameGeneric(ctx, argv, false); }
void RenameNx(ExecContext& ctx, const ArgList& argv) { RenameGeneric(ctx, argv, true); }

}  // namespace

void RegisterKeyspaceCommands(CommandRegistry& r) {
  r.Register({"del", -2, kCmdWrite, 1, -1, 1, &Del});
  r.Register({"unlink", -2, kCmdWrite | kCmdFast, 1, -1, 1, &Del});
  r.Register({"exists", -2, kCmdReadOnly | kCmdFast, 1, -1, 1, &Exists});
  r.Register({"touch", -2, kCmdReadOnly | kCmdFast, 1, -1, 1, &Exists});  // no LRU/LFU clock to update
  r.Register({"type", 2, kCmdReadOnly | kCmdFast, 1, 1, 1, &Type});
  r.Register({"select", 2, kCmdFast | kCmdLoading | kCmdStale, 0, 0, 0, &Select});
  r.Register({"dbsize", -1, kCmdReadOnly | kCmdFast, 0, 0, 0, &DbSize});
  r.Register({"flushdb", -1, kCmdWrite, 0, 0, 0, &FlushDbCmd});
  r.Register({"flushall", -1, kCmdWrite, 0, 0, 0, &FlushAllCmd});
  r.Register({"rename", 3, kCmdWrite, 1, 2, 1, &Rename});
  r.Register({"renamenx", 3, kCmdWrite | kCmdFast, 1, 2, 1, &RenameNx});
}

}  // namespace larderkv
