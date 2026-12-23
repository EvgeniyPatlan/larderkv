#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "cluster/nodes_parser.h"
#include "commands/all_commands.h"
#include "commands/cmd_util.h"
#include "commands/offload.h"
#include "commands/park.h"
#include "commands/reply_util.h"
#include "commands/server_services.h"
#include "common/string_util.h"
#include "exec/engine.h"
#include "types/digest.h"
#include "types/index_digest.h"
#include "types/special_key_filter.h"

// DEBUG: only the DIGEST / DIGEST-VALUE subcommands (debug.c), with Redis's exact algorithm, plus the
// LarderKV-only DIGEST-INDEX (M7a D23), SPECIAL-KEYS (B1) and the test-only PARK (issue #2).
namespace larderkv {
namespace {

void DebugHelp(ExecContext& ctx) {
  static constexpr std::array<std::string_view, 12> kLines = {
      "DIGEST",
      "    Output a hex signature representing the current DB content.",
      "DIGEST-VALUE <key> [<key> ...]",
      "    Output a hex signature of the values of all the specified keys.",
      "DIGEST-INDEX",
      "    Output a hex signature of the TTLs and the expire index, then its entry, missing and orphan "
      "counts.",
      "DIGEST-SLOTS <slot|from-to> [TTL]",
      "    Output a hex signature of the keys in the slot range (TTL: with their exact deadlines).",
      "SPECIAL-KEYS",
      "    Output the blind-SET filter state, then its special and missing key counts.",
      "HELP",
      "    Print this help."};
  ctx.reply.ArrayHeader(kLines.size() + 1);
  ctx.reply.SimpleString("DEBUG <subcommand> [<arg> [value] [opt] ...]. Subcommands are:");
  for (std::string_view line : kLines) ctx.reply.SimpleString(line);
}

// On the scan pool (issue #2); allowed while a full sync loads (CF6).
void DebugDigest(ExecContext& ctx) {
  RunOffloaded(
      ctx,
      [](ReadView& v, int64_t, const std::atomic<bool>& cancel, resp::ReplyBuilder& reply) {
        Digest20 d{};
        if (Status st = MoveInto(DatasetDigest(v, &cancel), &d); !st.ok()) return st;
        reply.SimpleString(DigestHex(d));
        return Status::Ok();
      },
      /*allow_while_loading=*/true);
}

// Each key from a raw read of its meta record: logically expired keys are included, as Redis's dictFind.
void DebugDigestValue(ExecContext& ctx, const ArgList& argv) {
  std::vector<Digest20> digests(argv.size() - 2);
  const Engine::LoadingReadScope during_load;  // CF6
  const uint8_t db = ctx.session.db;
  const Status st = ctx.server.engine().Snapshot([&](ReadView& v, int64_t) {
    for (size_t i = 2; i < argv.size(); ++i) {
      if (Status s = MoveInto(ValueDigest(v, db, argv[i]), &digests[i - 2]); !s.ok()) return s;
    }
    return Status::Ok();
  });
  if (!st.ok()) return ReplyError(ctx, st);
  ctx.reply.ArrayHeader(digests.size());
  for (const auto& d : digests) ctx.reply.SimpleString(DigestHex(d));
}

// M7a D23: LarderKV only. DEBUG DIGEST stays byte-identical to Redis (R6).
void DebugDigestIndex(ExecContext& ctx) {
  RunOffloaded(
      ctx,
      [](ReadView& v, int64_t, const std::atomic<bool>& cancel, resp::ReplyBuilder& reply) {
        IndexDigest d;
        if (Status st = MoveInto(ComputeIndexDigest(v, &cancel), &d); !st.ok()) return st;
        reply.ArrayHeader(4);
        reply.SimpleString(DigestHex(d.digest));
        reply.Integer(static_cast<int64_t>(d.entries));
        reply.Integer(static_cast<int64_t>(d.missing));
        reply.Integer(static_cast<int64_t>(d.orphans));
        return Status::Ok();
      },
      /*allow_while_loading=*/true);  // CF6: DEBUG works while a full sync loads
}

// B1: LarderKV only. Every meta record that is a collection or has a TTL, and how many of them the
// special-key filter lacks (any is a bug: a blind SET could then overwrite a live collection or TTL).
void DebugSpecialKeys(ExecContext& ctx) {
  // The filter is owned by App, which stops the scan pool before tearing down: a pointer is safe to capture.
  const SpecialKeyFilter* filter = &ctx.server.special_keys();
  RunOffloaded(
      ctx,
      [filter](ReadView& v, int64_t, const std::atomic<bool>& cancel, resp::ReplyBuilder& reply) {
        // On the pool the gate is not held, so nothing else keeps a rebuild from swapping and freeing the
        // bits mid-walk: hold the filter's check lock for the walk and the state read. Inline (EXEC) the
        // Snapshot's gate does, and taking the lock there could deadlock with a rebuild that holds it and
        // waits for the gate.
        std::shared_lock<std::shared_mutex> check;
        if (!OffloadWorkRunsInline()) {
          if (Status st = MoveInto(LockForCheck(*filter, cancel), &check); !st.ok()) return st;
        }
        SpecialKeyCheck c;
        if (Status st = MoveInto(CheckSpecialKeys(v, *filter, &cancel), &c); !st.ok()) return st;
        reply.ArrayHeader(3);
        reply.SimpleString(filter->state_name());
        reply.Integer(static_cast<int64_t>(c.specials));
        reply.Integer(static_cast<int64_t>(c.missing));
        return Status::Ok();
      },
      /*allow_while_loading=*/true);  // CF6
}

// M7b D23: LarderKV only. One slot range of db 0; TTL mixes each key's exact deadline.
void DebugDigestSlots(ExecContext& ctx, const ArgList& argv) {
  if (argv.size() > 4 || (argv.size() == 4 && !EqualsIgnoreCase(argv[3], "ttl"))) {
    return ctx.reply.Error(kErrSyntax);
  }
  std::vector<cluster::SlotRange> ranges;
  if (Status st = MoveInto(cluster::ParseSlotRanges(argv[2]), &ranges); !st.ok()) return ReplyError(ctx, st);
  if (ranges.size() != 1) return ctx.reply.Error(kErrSyntax);
  const uint16_t first = ranges[0].start;
  const uint16_t last = ranges[0].end;
  const bool with_ttl = argv.size() == 4;
  RunOffloaded(
      ctx,
      [first, last, with_ttl](ReadView& v, int64_t, const std::atomic<bool>& cancel,
                              resp::ReplyBuilder& reply) {
        Digest20 d{};
        if (Status st = MoveInto(SlotRangeDigest(v, first, last, with_ttl, &cancel), &d); !st.ok()) return st;
        reply.SimpleString(DigestHex(d));
        return Status::Ok();
      },
      /*allow_while_loading=*/true);  // CF6
}

// Issue #2, test only (debug-park-command, startup only; ruling R3): parks the call, and a detached thread
// delivers +OK after <ms>. Where the call cannot park (MULTI) it sleeps inline. Not in DEBUG HELP. <ms> is at
// most kMaxDebugParkMs, so a parked call (and its thread) cannot outlive a test by much.
constexpr int64_t kMaxDebugParkMs = 60000;
void DebugPark(ExecContext& ctx, const std::string& arg) {
  int64_t ms = 0;
  if (!ParseInt64(arg, &ms) || ms < 0) return ctx.reply.Error(kErrNotInteger);
  if (ms > kMaxDebugParkMs) {
    return ctx.reply.Error("ERR DEBUG PARK takes at most " + std::to_string(kMaxDebugParkMs) + " ms");
  }
  std::shared_ptr<ParkedCall> parked = ParkCall(ctx);
  if (parked == nullptr) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    return ctx.reply.SimpleString("OK");
  }
  std::thread([parked, ms] {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    parked->Deliver("+OK\r\n");
  }).detach();
}

void Debug(ExecContext& ctx, const ArgList& argv) {
  const std::string sub = ToLower(argv[1]);
  if (sub == "help" && argv.size() == 2) return DebugHelp(ctx);
  if (sub == "digest" && argv.size() == 2) return DebugDigest(ctx);
  if (sub == "digest-value") return DebugDigestValue(ctx, argv);
  if (sub == "digest-index" && argv.size() == 2) return DebugDigestIndex(ctx);
  if (sub == "digest-slots" && argv.size() >= 3) return DebugDigestSlots(ctx, argv);
  if (sub == "special-keys" && argv.size() == 2) return DebugSpecialKeys(ctx);
  if (sub == "park" && argv.size() == 3 && ctx.server.config().Snapshot().debug_park_command) {
    return DebugPark(ctx, argv[2]);
  }
  ctx.reply.Error(SubcommandSyntaxError(argv[1], "DEBUG"));
}

}  // namespace

void RegisterDebugCommands(CommandRegistry& r) {
  r.Register({"debug", -2, kCmdAdmin | kCmdNoScript | kCmdLoading | kCmdStale, 0, 0, 0, &Debug});
}

}  // namespace larderkv
