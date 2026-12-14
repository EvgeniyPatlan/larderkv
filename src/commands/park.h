#pragma once
#include <atomic>
#include <memory>

#include "commands/registry.h"
#include "server/parked_call.h"

namespace larderkv {

// Parks the current command (issue #2): the handler writes no reply; the returned call's Deliver sends it
// later, from any thread, and the connection then runs the rest of its pipeline. The client is not blocked.
// nullptr when this context cannot park (ctx.block == nullptr: MULTI, Lua; or the session has no link): the
// caller then runs inline.
inline std::shared_ptr<ParkedCall> ParkCall(ExecContext& ctx) {
  if (ctx.block == nullptr || ctx.session.link.expired()) return nullptr;
  auto parked = std::make_shared<ParkedCall>(ctx.session.link, std::make_shared<std::atomic<bool>>(false));
  ctx.session.parked = parked;
  return parked;
}

}  // namespace larderkv
