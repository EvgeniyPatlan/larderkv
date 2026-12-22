#include "commands/cmd_object.h"

#include <array>
#include <optional>
#include <string>

#include "commands/all_commands.h"
#include "commands/reply_util.h"
#include "commands/server_services.h"
#include "common/string_util.h"
#include "exec/engine.h"
#include "types/keyspace.h"
#include "types/string_type.h"

namespace larderkv {

namespace {

// Redis OBJ_ENCODING_EMBSTR_SIZE_LIMIT (server.h): a string up to this long is embedded in its object.
constexpr size_t kEmbstrSizeLimit = 44;

constexpr std::string_view kErrFreqWithoutLfu =
    "ERR An LFU maxmemory policy is not selected, access frequency not tracked. Please note that when "
    "switching between policies at runtime LRU and LFU data will take some time to adjust.";

// object.c objectCommand's help, IDLETIME left out (no access clock is kept).
constexpr std::array<std::string_view, 12> kHelp = {
    "OBJECT <subcommand> [<arg> [value] [opt] ...]. Subcommands are:",
    "ENCODING <key>",
    "    Return the kind of internal representation used in order to store the value",
    "    associated with a <key>.",
    "FREQ <key>",
    "    Return the access frequency index of the <key>. The returned integer is",
    "    proportional to the logarithm of the recent access frequency of the key.",
    "REFCOUNT <key>",
    "    Return the number of references of the value associated with the specified",
    "    <key>.",
    "HELP",
    "    Print this help."};

enum class Sub { kEncoding, kFreq, kRefcount, kHelp };

struct SubSpec {
  std::string_view name;
  Sub sub;
  size_t argc;  // exact argument count, command and subcommand included
};

constexpr std::array<SubSpec, 4> kSubs = {{{"encoding", Sub::kEncoding, 3},
                                           {"freq", Sub::kFreq, 3},
                                           {"refcount", Sub::kRefcount, 3},
                                           {"help", Sub::kHelp, 2}}};

// The encoding Redis would use for a live key of this type; empty for a type with none.
std::string_view CollectionEncoding(std::string_view type) {
  if (type == "list") return "quicklist";
  if (type == "hash" || type == "set") return "hashtable";
  if (type == "zset") return "skiplist";
  return {};
}

// Looks `key` up: nullopt when it is absent (or expired), else its encoding.
Result<std::optional<std::string>> KeyEncoding(ExecContext& ctx, std::string_view key) {
  std::optional<std::string> out;
  const Status st = ctx.server.engine().Read([&](ReadView& v, int64_t now_ms) -> Status {
    out.reset();
    auto type = TypeOf(v, ctx.session.db, key, now_ms);
    if (!type.ok()) return type.status();
    if (*type == "none") return Status::Ok();
    if (*type != "string") {
      out = std::string(CollectionEncoding(*type));
      return Status::Ok();
    }
    auto value = StringGet(v, ctx.session.db, key, now_ms);
    if (!value.ok()) return value.status();
    if (value->has_value()) out = std::string(StringEncoding(**value));
    return Status::Ok();
  });
  if (!st.ok()) return st;
  return out;
}

void Object(ExecContext& ctx, const ArgList& argv) {
  const std::string name = ToLower(argv[1]);
  const SubSpec* spec = nullptr;
  for (const SubSpec& s : kSubs) {
    if (s.name == name) spec = &s;
  }
  if (spec == nullptr) return ctx.reply.Error(UnknownSubcommandError(argv[1], "OBJECT"));
  if (argv.size() != spec->argc) return ctx.reply.Error(ArityError("object|" + name));
  if (spec->sub == Sub::kHelp) {
    ctx.reply.ArrayHeader(kHelp.size());
    for (std::string_view line : kHelp) ctx.reply.SimpleString(line);
    return;
  }
  auto encoding = KeyEncoding(ctx, argv[2]);
  if (!encoding.ok()) return ReplyError(ctx, encoding.status());
  if (!encoding->has_value()) return ctx.reply.Null();
  switch (spec->sub) {
    case Sub::kEncoding:
      return ctx.reply.Bulk(**encoding);
    case Sub::kFreq:
      return ctx.reply.Error(std::string(kErrFreqWithoutLfu));
    default:  // values are never shared
      return ctx.reply.Integer(1);
  }
}

}  // namespace

std::string_view StringEncoding(std::string_view value) {
  int64_t n = 0;
  // Redis string2ll takes only the canonical decimal form: no sign but '-', no leading zero, no "-0".
  if (ParseInt64(value, &n) && std::to_string(n) == value) return "int";
  return value.size() <= kEmbstrSizeLimit ? "embstr" : "raw";
}

void RegisterObjectCommands(CommandRegistry& registry) {
  registry.Register({"object", -2, kCmdReadOnly, 2, 2, 1, &Object});
}

}  // namespace larderkv
