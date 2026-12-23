#pragma once

#include <string>
#include <string_view>

#include "common/status.h"

namespace larderkv {

// The status a cancelled scan (a view open, or a loop over one) answers; the executor tells it from a
// failure.
inline constexpr std::string_view kScanCancelled = "scan cancelled";
inline Status ScanCancelledStatus() { return Status::Internal(std::string(kScanCancelled)); }
inline bool IsScanCancelled(const Status& st) {
  return st.code() == StatusCode::kInternal && st.message() == kScanCancelled;
}

// What a full-sync load calls, under the exclusive gate and before it wipes the keyspace or switches the
// key layout, to stop the whole-keyspace scans that read views opened outside the gate (issue #2, spec
// §7.6). Implemented by the scan executor.
class ScanBarrier {
 public:
  virtual ~ScanBarrier() = default;
  // Cancels every queued and running scan job and returns once none is running. Never touches the gate.
  virtual void CancelAllAndWait() = 0;
  // Sets the cancel flag of every scan running inline in a batch (EXEC, Lua), which holds the gate for the
  // whole batch; never waits, never touches the gate. A load calls it before it waits for the gate.
  virtual void CancelInline() = 0;
};

}  // namespace larderkv
