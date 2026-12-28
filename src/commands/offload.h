#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

#include "commands/registry.h"
#include "common/status.h"
#include "resp/reply_builder.h"
#include "server/scan_executor.h"
#include "storage/storage.h"

// Whole-keyspace commands off the network worker (issue #2, spec §7.1, §7.4).
namespace larderkv {

// Writes the command's whole reply into `reply` and returns Ok, or returns the failure (whatever it wrote is
// then discarded for the error reply). Runs on a scan pool thread: it must touch nothing of the calling
// ExecContext (capture what it needs, such as the db, by value) and nothing that takes the engine gate. It
// polls `cancel` (MatchingKeys / DatasetDigest do) and, once set, returns ScanCancelledStatus().
using OffloadWork = std::function<Status(ReadView&, int64_t now_ms, const std::atomic<bool>& cancel,
                                         resp::ReplyBuilder& reply)>;

// Runs `work` on the scan pool over a view from Engine::OpenScanView (the gate is held only to open it), and
// delivers its encoded reply to the parked caller. Inline (Engine::Snapshot, as before) when ParkCall returns
// nullptr: MULTI, Lua, no link; its cancel is InlineScanScope::Current() (never set outside a scope), and a
// cancelled inline scan answers the same errors as a cancelled job. The reply uses the session's protocol,
// copied at call time. Errors: a failed status as ReplyError encodes it; a cancelled scan (a full-sync load)
// -LOADING; a full pool queue kErrScanQueueFull, a stopped pool kErrShuttingDown; an exception kErrInternal.
// Once parked, every reply goes through ParkedCall::Deliver (ruling R8); a disconnected client's reply is
// dropped. allow_while_loading: as Engine::LoadingReadScope (DEBUG, CF6).
void RunOffloaded(ExecContext& ctx, OffloadWork work, bool allow_while_loading = false);

// True on this thread while RunOffloaded runs its work inline (under Engine::Snapshot: the gate is held
// shared); false on the scan pool. For work that must take a lock a gate waiter may hold (DEBUG
// SPECIAL-KEYS: SpecialKeyFilter's check lock).
bool OffloadWorkRunsInline();

// Replies the error of an inline scan that IsScanCancelled: kErrShuttingDown when the pool stopped or refuses
// inline scans, else kErrLoading (a full-sync load).
void ReplyInlineScanCancelled(ExecContext& ctx);

// Held for the life of a batch that may run a scan inline (EXEC, a script): gives the inline scans of this
// thread one cancel flag, registered with the scan pool, which a full-sync load (before it waits for the
// gate the batch holds) and shutdown set. Thread-local: the outermost scope on a thread creates and
// registers the flag, nested ones (a script inside EXEC) reuse it. Once set it stays set for the rest of the
// outermost scope.
class InlineScanScope {
 public:
  explicit InlineScanScope(ServerServices& server);
  ~InlineScanScope();
  InlineScanScope(const InlineScanScope&) = delete;
  InlineScanScope& operator=(const InlineScanScope&) = delete;
  // The flag of the outermost scope on this thread; nullptr outside any scope.
  static const std::atomic<bool>* Current();

 private:
  std::shared_ptr<std::atomic<bool>> flag_;  // outermost scope only
  ScanExecutor::InlineRegistration registration_;
};

}  // namespace larderkv
