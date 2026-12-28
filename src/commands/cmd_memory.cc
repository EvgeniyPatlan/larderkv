#include <algorithm>
#include <limits>
#include <optional>
#include <string>

#include "commands/all_commands.h"
#include "commands/offload.h"
#include "commands/reply_util.h"
#include "commands/server_services.h"
#include "common/string_util.h"
#include "exec/engine.h"
#include "types/errors.h"
#include "types/memory_usage.h"

namespace larderkv {
namespace {

// object.c memoryCommand's help, as addReplyHelp frames it.
constexpr std::string_view kMemoryHelp[] = {
    "MEMORY <subcommand> [<arg> [value] [opt] ...]. Subcommands are:",
    "DOCTOR",
    "    Return memory problems reports.",
    "MALLOC-STATS",
    "    Return internal statistics report from the memory allocator.",
    "PURGE",
    "    Attempt to purge dirty pages for reclamation by the allocator.",
    "STATS",
    "    Return information about the memory usage of the server.",
    "USAGE <key> [SAMPLES <count>]",
    "    Return memory in bytes used by <key> and its value. Nested values are",
    "    sampled up to <count> times (default: 5, 0 means sample all).",
    "HELP",
    "    Print this help."};

void ReplyEstimate(resp::ReplyBuilder& reply, const std::optional<int64_t>& usage) {
  if (usage.has_value()) {
    reply.Integer(*usage);
  } else {
    reply.Null();
  }
}

// memoryCommand's option loop: only SAMPLES <count> (>= 0; 0 = all). Replies the error and returns false.
bool ParseSamples(ExecContext& ctx, const ArgList& argv, size_t* samples) {
  *samples = kMemoryUsageDefaultSamples;
  for (size_t j = 3; j < argv.size(); ++j) {
    if (ToLower(argv[j]) != "samples" || j + 1 >= argv.size()) {
      ctx.reply.Error(std::string(kErrSyntax));
      return false;
    }
    int64_t n = 0;
    if (!ParseInt64(argv[j + 1], &n)) {
      ctx.reply.Error(std::string(kErrNotInteger));
      return false;
    }
    if (n < 0) {
      ctx.reply.Error(std::string(kErrSyntax));
      return false;
    }
    *samples = static_cast<size_t>(n);
    ++j;
  }
  return true;
}

void Usage(ExecContext& ctx, const ArgList& argv) {
  size_t samples = 0;
  if (!ParseSamples(ctx, argv, &samples)) return;
  const uint8_t db = static_cast<uint8_t>(ctx.session.db);
  const std::string key = argv[2];
  // How many elements the walk reads: a short one stays on the worker, a long one goes to the scan pool.
  size_t to_read = 0;
  std::optional<int64_t> usage;
  const Status st = ctx.server.engine().Snapshot([&](ReadView& v, int64_t now_ms) -> Status {
    auto n = MemoryUsageElementsToRead(v, db, key, now_ms, samples);
    if (!n.ok()) return n.status();
    to_read = *n;
    if (to_read > kMemoryUsageInlineMax) return Status::Ok();
    auto est = EstimateMemoryUsage(v, db, key, now_ms, samples, InlineScanScope::Current());
    if (!est.ok()) return est.status();
    usage = *est;
    return Status::Ok();
  });
  if (!st.ok()) return ReplyError(ctx, st);
  if (to_read <= kMemoryUsageInlineMax) return ReplyEstimate(ctx.reply, usage);
  RunOffloaded(ctx, [db, key, samples](ReadView& v, int64_t now_ms, const std::atomic<bool>& cancel,
                                       resp::ReplyBuilder& reply) {
    auto est = EstimateMemoryUsage(v, db, key, now_ms, samples, &cancel);
    if (!est.ok()) return est.status();
    ReplyEstimate(reply, *est);
    return Status::Ok();
  });
}

// Redis 7.2: an unknown subcommand and a wrong arity are refused by the command table (server.c); STATS,
// DOCTOR, MALLOC-STATS and PURGE describe Redis' allocator and are not implemented.
void MemoryCmd(ExecContext& ctx, const ArgList& argv) {
  const std::string sub = ToLower(argv[1]);
  if (sub != "usage" && sub != "help") return ctx.reply.Error(UnknownSubcommandError(argv[1], "MEMORY"));
  if (sub == "usage") {
    if (argv.size() < 3) return ctx.reply.Error(larderkv::ArityError("memory|usage"));
    return Usage(ctx, argv);
  }
  if (argv.size() != 2) return ctx.reply.Error(larderkv::ArityError("memory|help"));
  ctx.reply.ArrayHeader(std::size(kMemoryHelp));
  for (std::string_view line : kMemoryHelp) ctx.reply.SimpleString(line);
}

}  // namespace

void RegisterMemoryCommands(CommandRegistry& registry) {
  registry.Register({"memory", -2, kCmdReadOnly, 2, 2, 1, &MemoryCmd});
}

}  // namespace larderkv
