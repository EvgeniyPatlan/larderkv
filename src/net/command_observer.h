#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "server/session.h"

namespace larderkv::net {

// How long one command took, in microseconds (spec "The duration rule").
struct CommandTiming {
  // From the start of its execution until its reply was ready: for a command parked off its worker (scan
  // pool, migration worker) this includes the time in the pool; for a blocking command it is the call that
  // blocked, not the wait.
  int64_t total_us = 0;
  // The part that held the network thread (the synchronous part of Connection::Execute); equal to total_us
  // unless the command parked.
  int64_t worker_us = 0;
};

// Told about every command a client connection ran, once, on the connection's own thread, after its reply is
// ready (for a parked command: when the reply arrives). Only commands that reached their handler
// (Session::handler_ran) are reported: not one refused before it, answered +QUEUED, or postponed by CLIENT
// PAUSE (it is told when the command finally runs); nor a parked command whose connection closed before the
// reply came. Must be thread-safe (one call per network thread at a time) and cheap.
class CommandObserver {
 public:
  virtual ~CommandObserver() = default;
  virtual void OnCommandDone(const Session& session, const std::vector<std::string>& argv,
                             CommandTiming t) = 0;
};

}  // namespace larderkv::net
