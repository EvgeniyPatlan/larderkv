#pragma once
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "exec/scan_barrier.h"

namespace larderkv {

// A small pool, apart from the network workers, that runs whole-keyspace scans (issue #2, spec §7.1). It is
// the engine's ScanBarrier: a full-sync load cancels every job and waits for the running ones (§7.6).
class ScanExecutor final : public ScanBarrier {
 public:
  struct Job {
    // Set by CancelAllAndWait/Stop (and by whoever else shares it: ParkedCall, ruling R1); jobs poll it
    // between chunks and pass it to Engine::OpenScanView. Null: Submit gives the job its own.
    std::shared_ptr<std::atomic<bool>> cancel;
    std::function<void()> run;         // runs on a pool thread
    std::function<void()> on_dropped;  // instead of run, for a job cancelled before it ran; may be empty
  };

  // An inline scan's flag in the registry CancelInline sets (RegisterInline); unregisters it on destruction.
  // Must not outlive the executor.
  class InlineRegistration {
   public:
    InlineRegistration() = default;
    InlineRegistration(InlineRegistration&& other) noexcept;
    InlineRegistration& operator=(InlineRegistration&& other) noexcept;
    InlineRegistration(const InlineRegistration&) = delete;
    InlineRegistration& operator=(const InlineRegistration&) = delete;
    ~InlineRegistration();

   private:
    friend class ScanExecutor;
    InlineRegistration(ScanExecutor* owner, uint64_t id) : owner_(owner), id_(id) {}
    void Reset();
    ScanExecutor* owner_ = nullptr;
    uint64_t id_ = 0;
  };

  // wake_waiters: called after the cancel flags are set, so a job waiting for the engine gate in
  // OpenScanView re-checks its flag (Engine::WakeWaiters; ruling R6). It must not take the gate.
  ScanExecutor(size_t threads, size_t max_queued, std::function<void()> wake_waiters = {});
  ~ScanExecutor() override;
  ScanExecutor(const ScanExecutor&) = delete;
  ScanExecutor& operator=(const ScanExecutor&) = delete;

  // False, dropping the job unrun, when max_queued jobs already wait or after Stop.
  bool Submit(Job job);
  // Queued jobs: cancel set, on_dropped run (on this thread). Running jobs: cancel set, then waited for.
  // Jobs submitted meanwhile are neither cancelled nor waited for. Safe under the exclusive gate; never from
  // a job (it would wait for itself). Also CancelInline.
  void CancelAllAndWait() override;
  // Sets every registered inline flag, without waiting; safe from any thread, the exclusive gate held or not.
  void CancelInline() override;
  // Registers the flag of a scan run inline in a batch (EXEC, Lua; InlineScanScope) until the returned
  // registration goes. Thread-safe.
  // After RefuseInline, or while a load is pending, the flag is set at once.
  InlineRegistration RegisterInline(std::shared_ptr<std::atomic<bool>> flag);
  void RaiseLoadPending() override;
  void DropLoadPending() override;
  // Shutdown's first step (App::Stop, before anything joins a thread that may wait for the gate an EXEC or
  // script holds): every inline flag set, and every later registration starts cancelled. Stop does it too.
  void RefuseInline();
  bool inline_refused() const;  // RefuseInline (or Stop) began: a cancelled inline scan is shutdown's
  // Refuses new jobs, CancelAllAndWait, then joins the threads. Idempotent; never from a job.
  void Stop();
  size_t running() const;  // jobs inside run (INFO scan_jobs_running)
  bool stopped() const;    // Stop began: Submit refuses every job (the server is shutting down)

 private:
  void WorkerLoop();
  void UnregisterInline(uint64_t id);

  const size_t max_queued_;
  const std::function<void()> wake_waiters_;
  mutable std::mutex mu_;
  std::condition_variable work_cv_;  // a job was queued, or stopping_
  std::condition_variable idle_cv_;  // a running job ended
  std::deque<Job> queue_;
  // Running jobs' flags by start order: CancelAllAndWait waits only for the ones started before it.
  std::map<uint64_t, std::shared_ptr<std::atomic<bool>>> running_;
  uint64_t next_ticket_ = 0;
  bool refusing_ = false;  // Stop began: Submit refuses
  bool stopping_ = false;  // the threads exit once the queue is empty
  std::mutex stop_mu_;     // serialises Stop
  std::vector<std::thread> threads_;
  // Inline scans' flags (RegisterInline), apart from mu_: CancelInline never waits behind the pool.
  mutable std::mutex inline_mu_;
  std::map<uint64_t, std::shared_ptr<std::atomic<bool>>> inline_;
  uint64_t next_inline_ = 0;
  bool inline_refusing_ = false;  // RefuseInline/Stop began: a new registration starts cancelled
  int load_pending_ = 0;          // loads between CancelInline and raising loading_: likewise
};

}  // namespace larderkv
