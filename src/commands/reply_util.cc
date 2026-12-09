#include "commands/reply_util.h"

#include <spdlog/spdlog.h>

namespace larderkv {

std::string InvalidExpireError(std::string_view command) {
  return "ERR invalid expire time in '" + std::string(command) + "' command";
}

std::string ArityError(std::string_view command) {
  return "ERR wrong number of arguments for '" + std::string(command) + "' command";
}

std::string AtLeastOneKeyError(std::string_view command) {
  return "ERR at least 1 input key is needed for '" + std::string(command) + "' command";
}

std::string UnknownSubcommandError(std::string_view sub, std::string_view command) {
  return "ERR unknown subcommand '" + std::string(sub.substr(0, 128)) + "'. Try " + std::string(command) +
         " HELP.";
}

std::string SubcommandSyntaxError(std::string_view sub, std::string_view command) {
  return "ERR unknown subcommand or wrong number of arguments for '" + std::string(sub.substr(0, 128)) +
         "'. Try " + std::string(command) + " HELP.";
}

std::string UnsupportedOptionError(std::string_view opt) {
  return "ERR Unsupported option " + std::string(opt);
}

void ReplyError(ExecContext& ctx, const Status& st) { ReplyError(ctx.reply, ctx.session.id, st); }

void ReplyError(resp::ReplyBuilder& reply, uint64_t client_id, const Status& st) {
  switch (st.code()) {
    case StatusCode::kUserError:
      return reply.Error(st.message());
    case StatusCode::kBusy:
      return reply.Error("ERR storage busy");
    case StatusCode::kConflict:
      return reply.Error("ERR conflict");
    case StatusCode::kNoSpace:
      spdlog::error("write failed, disk full: {}", st.message());
      return reply.Error("ERR disk full, writes disabled");
    case StatusCode::kValueLost:
      // A value the engine lists but cannot read, met where no command named the key (the element of a
      // collection, a value inside a script). The commands that load a key's record answer with the key.
      spdlog::error("a stored value cannot be read, client id={}: {}", client_id, st.ToString());
      return reply.Error(kErrValueLost);
    default:
      spdlog::error("command failed for client id={}: {}", client_id, st.ToString());
      return reply.Error(kErrStorage);
  }
}

}  // namespace larderkv
