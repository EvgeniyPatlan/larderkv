#pragma once

namespace larderkv {

// What a full-sync load calls, under the exclusive gate and before it wipes the keyspace or switches the
// key layout, to stop the whole-keyspace scans that read views opened outside the gate (issue #2, spec
// §7.6). Implemented by the scan executor.
class ScanBarrier {
 public:
  virtual ~ScanBarrier() = default;
  // Cancels every queued and running scan job and returns once none is running. Never touches the gate.
  virtual void CancelAllAndWait() = 0;
};

}  // namespace larderkv
