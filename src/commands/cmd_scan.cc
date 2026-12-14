#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "commands/all_commands.h"
#include "commands/command_rng.h"
#include "commands/offload.h"
#include "commands/reply_util.h"
#include "commands/scan_args.h"
#include "commands/server_services.h"
#include "common/string_util.h"
#include "encoding/key_codec.h"
#include "encoding/key_layout.h"
#include "exec/engine.h"
#include "types/cursor_store.h"
#include "types/scan.h"

namespace larderkv {
namespace {

// Resolves the cursor to a position inside the current db (D9: unknown or foreign = restart). A saved
// position is a raw meta key: one saved before a full sync that adopted the master's key layout resumes at a
// key of the other layout, so that scan may skip or repeat keys (Redis gives no guarantee across a dataset
// replace either).
Status ResolveCursor(ExecContext& ctx, const std::string& arg, ScanPosition* position) {
  uint64_t cursor = 0;
  if (!ParseScanCursor(arg, &cursor)) return Status::UserError(std::string(kErrInvalidCursor));
  *position = ScanPosition{};
  if (cursor == 0) return Status::Ok();
  std::optional<ScanPosition> saved = ctx.server.cursors().Load(cursor);
  if (saved && saved->key.starts_with(encoding::DbPrefix(ctx.session.db))) *position = std::move(*saved);
  return Status::Ok();
}

void Scan(ExecContext& ctx, const ArgList& argv) {
  ScanPosition position;  // where to resume; empty key = start
  ScanOptions opts;
  if (Status st = ResolveCursor(ctx, argv[1], &position); !st.ok()) return ReplyError(ctx, st);
  if (Status st = ParseScanOptions(argv, 2, /*allow_type=*/true, &opts); !st.ok()) return ReplyError(ctx, st);
  Engine& e = ctx.server.engine();
  ScanPage page;
  const Status st = e.Snapshot([&](ReadView& v, int64_t now_ms) {
    return ScanKeys(v, ctx.session.db, position, opts.count, opts.filter, now_ms, &page);
  });
  if (!st.ok()) return ReplyError(ctx, st);
  const uint64_t next =
      page.next_position.empty() ? 0 : ctx.server.cursors().Save(std::move(page.next_position));
  ctx.reply.ArrayHeader(2);
  ctx.reply.Bulk(std::to_string(next));
  ctx.reply.ArrayHeader(page.keys.size());
  for (const std::string& k : page.keys) ctx.reply.Bulk(k);
}

// On the scan pool, over one view for the whole call (issue #2).
void Keys(ExecContext& ctx, const ArgList& argv) {
  RunOffloaded(ctx,
               [db = ctx.session.db, pattern = argv[1]](
                   ReadView& v, int64_t now_ms, const std::atomic<bool>& cancel, resp::ReplyBuilder& reply) {
                 std::vector<std::string> keys;
                 if (Status st = MatchingKeys(v, db, pattern, now_ms, &keys, &cancel); !st.ok()) return st;
                 reply.ArrayHeader(keys.size());
                 for (const std::string& k : keys) reply.Bulk(k);
                 return Status::Ok();
               });
}

void RandomKeyCmd(ExecContext& ctx, const ArgList&) {
  Engine& e = ctx.server.engine();
  CursorStore& cursors = ctx.server.cursors();
  const uint8_t db = ctx.session.db;
  const std::string cursor = encoding::Slotless() ? cursors.RandomKeyCursor(db) : std::string();
  std::optional<std::string> key;
  const Status st = e.Snapshot([&](ReadView& v, int64_t now_ms) {
    return MoveInto(RandomKey(v, db, now_ms, CommandRng()(), cursor), &key);
  });
  if (!st.ok()) return ReplyError(ctx, st);
  if (encoding::Slotless())
    cursors.SetRandomKeyCursor(db, key.value_or(std::string()));  // kvrocks: the result
  key ? ctx.reply.Bulk(*key) : ctx.reply.Null();
}

}  // namespace

void RegisterScanCommands(CommandRegistry& r) {
  r.Register({"scan", -2, kCmdReadOnly, 0, 0, 0, &Scan});
  r.Register({"keys", 2, kCmdReadOnly, 0, 0, 0, &Keys});
  r.Register({"randomkey", 1, kCmdReadOnly, 0, 0, 0, &RandomKeyCmd});
}

}  // namespace larderkv
