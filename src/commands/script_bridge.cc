#include "commands/script_bridge.h"

#include <spdlog/spdlog.h>

#include <exception>

#include "commands/cluster_routing.h"
#include "commands/registry.h"
#include "commands/server_services.h"
#include "common/crc16.h"
#include "repl/replication.h"
#include "types/errors.h"

namespace larderkv {

ScriptBridge::ScriptBridge(ExecContext& caller) : caller_(caller) {
  session_.id = caller.session.id;
  session_.peer = caller.session.peer;
  session_.name = caller.session.name;
  session_.db = caller.session.db;
  session_.woff = caller.session.woff;  // WAIT inside the script counts the caller's last write (D9)
  session_.authenticated = true;        // the script runs as its caller
  session_.readonly_reads = caller.session.readonly_reads;  // script.c:428-430
  session_.asking = caller.session.asking;
}

void ScriptBridge::SetDeclaredKeys(const std::vector<std::string>& keys) {
  first_slot_ = keys.empty() ? -1 : KeySlot(keys.front());
}

std::optional<std::string> ScriptBridge::Call(const std::vector<std::string>& argv, int resp,
                                              std::string* error) {
  const CommandSpec* spec = caller_.server.registry().Find(argv[0]);
  if (spec == nullptr) {
    *error = std::string(kScriptErrUnknownCommand);
    return std::nullopt;
  }
  if (!ArityOk(spec->arity, argv.size())) {
    *error = std::string(kScriptErrArity);
    return std::nullopt;
  }
  if ((spec->flags & kCmdNoScript) != 0) {
    *error = std::string(kScriptErrNoScript);
    return std::nullopt;
  }
  if ((spec->flags & kCmdStale) == 0 && caller_.server.replication().StaleRefusing()) {
    *error = std::string(kScriptErrStaleReplica);  // script.c:504, after the NOSCRIPT check
    return std::nullopt;
  }
  const bool is_write = (spec->flags & kCmdWrite) != 0;
  if (read_only_ && is_write) {  // the *_ro rule wins over the replica refusal
    *error = std::string(kScriptErrWriteInRo);
    return std::nullopt;
  }
  if (is_write && !wrote_ && !caller_.server.replication().GoodReplicasOk()) {  // script.c:388
    *error = "-" + std::string(kErrNoReplicas);
    return std::nullopt;
  }
  if (is_write && caller_.server.replication().IsReplica()) {
    *error = "-" + std::string(kErrReadOnlyReplica);
    return std::nullopt;
  }
  // scriptVerifyWriteCommandAllow: only before the script wrote anything, which a refusal would leave half
  // done
  if (is_write && !wrote_ && StopsWithFlushes(spec->name) && caller_.server.WritesStopped()) {
    *error = "-" + std::string(kErrFlushMisconf);
    return std::nullopt;
  }
  if (std::string e =
          ScriptClusterRefusal(caller_.server, session_, *spec, argv, allow_cross_slot_, &first_slot_);
      !e.empty()) {
    *error = std::move(e);  // scriptVerifyClusterState, last before the call (script.c:526-557)
    return std::nullopt;
  }
  session_.protocol = resp;
  resp::ReplyBuilder reply(resp);
  ExecContext ctx{session_, reply, caller_.server, nullptr, caller_.ready, caller_.after_batch};
  try {
    spec->handler(ctx, argv);
    if (is_write) wrote_ = true;
  } catch (const std::exception& e) {
    spdlog::error("command from script failed: {}", e.what());
    *error = "-" + std::string(kErrInternal);
    return std::nullopt;
  }
  return reply.Take();
}

bool ScriptBridge::CommandExists(std::string_view name) const {
  return caller_.server.registry().Find(name) != nullptr;
}

}  // namespace larderkv
