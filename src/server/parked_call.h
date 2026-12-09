#pragma once
#include <atomic>
#include <memory>
#include <string>

#include "server/session.h"

namespace larderkv {

// A command parked off its worker (issue #2): the connection runs none of its pipeline until the reply comes,
// but the client is not blocked (no BlockingRegistry entry, no timeout, CLIENT UNBLOCK ignores it). Whoever
// finishes the work calls Deliver once, from any thread; the connection calls Cancel when it closes or hands
// its socket off. The first of the two wins.
//
// The cancel flag is shared with the job doing the work (ruling R1), which polls it: Cancel and Deliver set
// it, and so may others (a load, shutdown). A flag set by others does not stop Deliver: a cancelled job still
// delivers its error reply.
class ParkedCall {
 public:
  ParkedCall(std::weak_ptr<ClientLink> link, std::shared_ptr<std::atomic<bool>> cancel);
  ParkedCall(const ParkedCall&) = delete;
  ParkedCall& operator=(const ParkedCall&) = delete;

  // Thread-safe. Posts `reply` (encoded bytes) via ClientLink::DeliverParked. False, posting nothing, when
  // Deliver or Cancel already ran or the connection is gone.
  bool Deliver(std::string reply);
  // Thread-safe: the connection closed, was killed or handed off. A later Deliver posts nothing.
  void Cancel();
  // True once cancelled or delivered, or once someone else set the shared flag.
  bool cancelled() const;
  const std::atomic<bool>& cancel_flag() const { return *cancel_; }
  // The same flag, for a job that outlives this object's other users (ScanExecutor's Job.cancel).
  const std::shared_ptr<std::atomic<bool>>& shared_cancel_flag() const { return cancel_; }

 private:
  std::weak_ptr<ClientLink> link_;
  std::shared_ptr<std::atomic<bool>> cancel_;
  std::atomic<bool> done_{false};  // Deliver or Cancel ran
};

}  // namespace larderkv
