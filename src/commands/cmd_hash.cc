#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "commands/all_commands.h"
#include "commands/cmd_util.h"
#include "commands/command_rng.h"
#include "commands/count_args.h"
#include "commands/reply_util.h"
#include "commands/server_services.h"
#include "common/number_format.h"
#include "common/string_util.h"
#include "exec/engine.h"
#include "types/hash_type.h"

namespace larderkv {
namespace {

void HSetGeneric(ExecContext& ctx, const ArgList& argv, bool hmset) {
  if (argv.size() % 2 == 1) return ctx.reply.Error(ArityError(hmset ? "hmset" : "hset"));
  std::vector<FieldValue> pairs;
  for (size_t i = 2; i + 1 < argv.size(); i += 2) pairs.emplace_back(argv[i], argv[i + 1]);
  int64_t added = 0;
  const bool ok = WriteOneKey(ctx, argv[1], [&](WriteTxn& txn, int64_t now_ms) {
    return MoveInto(HashSet(txn, ctx.server.oids(), ctx.session.db, argv[1], pairs, now_ms), &added);
  });
  if (!ok) return;
  hmset ? ctx.reply.SimpleString("OK") : ctx.reply.Integer(added);
}

void HSet(ExecContext& ctx, const ArgList& argv) { HSetGeneric(ctx, argv, false); }
void HMSet(ExecContext& ctx, const ArgList& argv) { HSetGeneric(ctx, argv, true); }

void HSetNx(ExecContext& ctx, const ArgList& argv) {
  bool created = false;
  const bool ok = WriteOneKey(ctx, argv[1], [&](WriteTxn& txn, int64_t now_ms) {
    return MoveInto(HashSetNx(txn, ctx.server.oids(), ctx.session.db, argv[1], argv[2], argv[3], now_ms),
                    &created);
  });
  if (ok) ctx.reply.Integer(created ? 1 : 0);
}

void HGet(ExecContext& ctx, const ArgList& argv) {
  std::optional<std::string> v;
  const bool ok = RunRead(ctx, [&](ReadView& view, int64_t now_ms) {
    return MoveInto(HashGet(view, ctx.session.db, argv[1], argv[2], now_ms), &v);
  });
  if (ok) ReplyOptional(ctx, v);
}

void HMGet(ExecContext& ctx, const ArgList& argv) {
  const auto fields = ArgsFrom(argv, 2);
  std::vector<std::optional<std::string>> values;
  const bool ok = RunRead(ctx, [&](ReadView& view, int64_t now_ms) {
    return MoveInto(HashMultiGet(view, ctx.session.db, argv[1], fields, now_ms), &values);
  });
  if (!ok) return;
  ctx.reply.ArrayHeader(values.size());
  for (const auto& v : values) ReplyOptional(ctx, v);
}

void HDel(ExecContext& ctx, const ArgList& argv) {
  const auto fields = ArgsFrom(argv, 2);
  int64_t n = 0;
  const bool ok = WriteOneKey(ctx, argv[1], [&](WriteTxn& txn, int64_t now_ms) {
    return MoveInto(HashDelete(txn, ctx.session.db, argv[1], fields, now_ms), &n);
  });
  if (ok) ctx.reply.Integer(n);
}

void HLen(ExecContext& ctx, const ArgList& argv) {
  int64_t n = 0;
  const bool ok = RunRead(ctx, [&](ReadView& view, int64_t now_ms) {
    return MoveInto(HashLen(view, ctx.session.db, argv[1], now_ms), &n);
  });
  if (ok) ctx.reply.Integer(n);
}

void HStrlen(ExecContext& ctx, const ArgList& argv) {
  int64_t n = 0;
  const bool ok = RunRead(ctx, [&](ReadView& view, int64_t now_ms) {
    return MoveInto(HashStrlen(view, ctx.session.db, argv[1], argv[2], now_ms), &n);
  });
  if (ok) ctx.reply.Integer(n);
}

void HExists(ExecContext& ctx, const ArgList& argv) {
  bool exists = false;
  const bool ok = RunRead(ctx, [&](ReadView& view, int64_t now_ms) {
    return MoveInto(HashExists(view, ctx.session.db, argv[1], argv[2], now_ms), &exists);
  });
  if (ok) ctx.reply.Integer(exists ? 1 : 0);
}

void HGetAllGeneric(ExecContext& ctx, const ArgList& argv, HashPart part) {
  std::vector<std::string> items;
  const bool ok = RunRead(ctx, [&](ReadView& view, int64_t now_ms) {
    return MoveInto(HashGetAll(view, ctx.session.db, argv[1], part, now_ms), &items);
  });
  if (!ok) return;
  // Redis genericHgetallCommand: a map for HGETALL (flat array in RESP2), an array otherwise.
  part == HashPart::kBoth ? ctx.reply.MapHeader(items.size() / 2) : ctx.reply.ArrayHeader(items.size());
  for (const std::string& s : items) ctx.reply.Bulk(s);
}

void HKeys(ExecContext& ctx, const ArgList& argv) { HGetAllGeneric(ctx, argv, HashPart::kFields); }
void HVals(ExecContext& ctx, const ArgList& argv) { HGetAllGeneric(ctx, argv, HashPart::kValues); }
void HGetAll(ExecContext& ctx, const ArgList& argv) { HGetAllGeneric(ctx, argv, HashPart::kBoth); }

// Redis 7.2 hincrbyCommand: the increment is parsed before the key is looked up.
void HIncrBy(ExecContext& ctx, const ArgList& argv) {
  int64_t delta = 0;
  if (!ParseInt64(argv[3], &delta)) return ctx.reply.Error(kErrNotInteger);
  int64_t value = 0;
  const bool ok = WriteOneKey(ctx, argv[1], [&](WriteTxn& txn, int64_t now_ms) {
    return MoveInto(HashIncrBy(txn, ctx.server.oids(), ctx.session.db, argv[1], argv[2], delta, now_ms),
                    &value);
  });
  if (ok) ctx.reply.Integer(value);
}

// Redis 7.2 hincrbyfloatCommand: parse, then reject NaN/Infinity, then look the key up.
void HIncrByFloat(ExecContext& ctx, const ArgList& argv) {
  long double delta = 0;
  if (!ParseLongDouble(argv[3], &delta)) return ctx.reply.Error(kErrNotFloat);
  if (std::isnan(delta) || std::isinf(delta)) return ctx.reply.Error(kErrValueNanOrInfinity);
  std::string value;
  const bool ok = WriteOneKey(ctx, argv[1], [&](WriteTxn& txn, int64_t now_ms) {
    return MoveInto(HashIncrByFloat(txn, ctx.server.oids(), ctx.session.db, argv[1], argv[2], delta, now_ms),
                    &value);
  });
  if (ok) ctx.reply.Bulk(value);
}

void ReplyRandomFields(ExecContext& ctx, const std::vector<std::string>& items, bool with_values) {
  if (!with_values || ctx.reply.protocol() == 2) {
    ctx.reply.ArrayHeader(items.size());  // RESP2 WITHVALUES: one flat array
    for (const std::string& s : items) ctx.reply.Bulk(s);
    return;
  }
  ctx.reply.ArrayHeader(items.size() / 2);  // RESP3: [field, value] pairs
  for (size_t i = 0; i + 1 < items.size(); i += 2) {
    ctx.reply.ArrayHeader(2);
    ctx.reply.Bulk(items[i]);
    ctx.reply.Bulk(items[i + 1]);
  }
}

// Redis 7.2 hrandfieldCommand: count, then syntax, then the WITHVALUES range, then the lookup.
void HRandField(ExecContext& ctx, const ArgList& argv) {
  if (argv.size() == 2) {
    std::optional<std::string> field;
    const bool ok = RunRead(ctx, [&](ReadView& view, int64_t now_ms) {
      return MoveInto(HashRandomField(view, ctx.session.db, argv[1], CommandRng(), now_ms), &field);
    });
    if (ok) ReplyOptional(ctx, field);
    return;
  }
  int64_t count = 0;
  if (Status st = ParseRandomCount(argv[2], &count); !st.ok()) return ReplyError(ctx, st);
  const bool with_values = argv.size() == 4;
  if (argv.size() > 4 || (with_values && !EqualsIgnoreCase(argv[3], "WITHVALUES"))) {
    return ctx.reply.Error(kErrSyntax);
  }
  constexpr int64_t kHalf = std::numeric_limits<int64_t>::max() / 2;
  if (with_values && (count < -kHalf || count > kHalf)) return ctx.reply.Error(kErrValueOutOfRange);
  std::vector<std::string> items;
  const bool ok = RunRead(ctx, [&](ReadView& view, int64_t now_ms) {
    return MoveInto(HashRandomFields(view, ctx.session.db, argv[1], count, with_values, CommandRng(), now_ms),
                    &items);
  });
  if (ok) ReplyRandomFields(ctx, items, with_values);
}

}  // namespace

void RegisterHashCommands(CommandRegistry& r) {
  r.Register({"hset", -4, kCmdWrite | kCmdFast, 1, 1, 1, &HSet});
  r.Register({"hmset", -4, kCmdWrite | kCmdFast, 1, 1, 1, &HMSet});
  r.Register({"hsetnx", 4, kCmdWrite | kCmdFast, 1, 1, 1, &HSetNx});
  r.Register({"hget", 3, kCmdReadOnly | kCmdFast, 1, 1, 1, &HGet});
  r.Register({"hmget", -3, kCmdReadOnly | kCmdFast, 1, 1, 1, &HMGet});
  r.Register({"hdel", -3, kCmdWrite | kCmdFast, 1, 1, 1, &HDel});
  r.Register({"hlen", 2, kCmdReadOnly | kCmdFast, 1, 1, 1, &HLen});
  r.Register({"hstrlen", 3, kCmdReadOnly | kCmdFast, 1, 1, 1, &HStrlen});
  r.Register({"hexists", 3, kCmdReadOnly | kCmdFast, 1, 1, 1, &HExists});
  r.Register({"hkeys", 2, kCmdReadOnly, 1, 1, 1, &HKeys});
  r.Register({"hvals", 2, kCmdReadOnly, 1, 1, 1, &HVals});
  r.Register({"hgetall", 2, kCmdReadOnly, 1, 1, 1, &HGetAll});
  r.Register({"hincrby", 4, kCmdWrite | kCmdFast, 1, 1, 1, &HIncrBy});
  r.Register({"hincrbyfloat", 4, kCmdWrite | kCmdFast, 1, 1, 1, &HIncrByFloat});
  r.Register({"hrandfield", -2, kCmdReadOnly, 1, 1, 1, &HRandField});
}

}  // namespace larderkv
