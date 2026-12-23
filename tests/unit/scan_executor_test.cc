// ScanExecutor (issue #2, spec §7.1, §7.6): the pool that runs whole-keyspace scans off the network workers.
#include "server/scan_executor.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "exec/engine.h"
#include "exec/lock_manager.h"
#include "storage/memory_storage.h"
#include "support/fake_clock.h"

namespace larderkv::test {
namespace {

using namespace std::chrono_literals;

// A one-shot latch the tests open from one thread and wait on from another.
class Latch {
 public:
  void Open() {
    std::lock_guard l(mu_);
    open_ = true;
    cv_.notify_all();
  }
  bool WaitFor(std::chrono::milliseconds d) {
    std::unique_lock l(mu_);
    return cv_.wait_for(l, d, [this] { return open_; });
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool open_ = false;
};

std::shared_ptr<std::atomic<bool>> NewFlag() { return std::make_shared<std::atomic<bool>>(false); }

// A job that signals `started`, then spins until its cancel flag or `release` is set.
ScanExecutor::Job BlockingJob(Latch& started, const std::atomic<bool>& release,
                              std::atomic<int>* ran = nullptr, std::atomic<int>* dropped = nullptr) {
  auto cancel = NewFlag();
  ScanExecutor::Job job;
  job.cancel = cancel;
  job.run = [&started, &release, cancel, ran] {
    if (ran != nullptr) ++*ran;
    started.Open();
    while (!cancel->load() && !release.load()) std::this_thread::sleep_for(1ms);
  };
  job.on_dropped = [dropped] {
    if (dropped != nullptr) ++*dropped;
  };
  return job;
}

TEST(ScanExecutor, RunsJobsOffCallerThread) {
  ScanExecutor ex(2, 8);
  std::promise<std::thread::id> where;
  ScanExecutor::Job job;
  job.cancel = NewFlag();
  job.run = [&] { where.set_value(std::this_thread::get_id()); };
  ASSERT_TRUE(ex.Submit(std::move(job)));
  auto f = where.get_future();
  ASSERT_EQ(f.wait_for(5s), std::future_status::ready);
  EXPECT_NE(f.get(), std::this_thread::get_id());
}

TEST(ScanExecutor, QueueLimitRefuses) {
  ScanExecutor ex(1, 2);
  Latch first_started;
  Latch unused1;
  Latch unused2;
  Latch unused3;
  std::atomic<bool> release{false};
  ASSERT_TRUE(ex.Submit(BlockingJob(first_started, release)));
  ASSERT_TRUE(first_started.WaitFor(5s));  // the only thread runs it: nothing is queued yet
  EXPECT_TRUE(ex.Submit(BlockingJob(unused1, release)));
  EXPECT_TRUE(ex.Submit(BlockingJob(unused2, release)));
  EXPECT_FALSE(ex.Submit(BlockingJob(unused3, release)));  // two already wait
  EXPECT_EQ(ex.running(), 1u);
  release = true;
  ex.Stop();
}

TEST(ScanExecutor, CancelAllAndWaitDropsQueuedAndWaitsRunning) {
  ScanExecutor ex(1, 4);
  Latch started;
  Latch queued_started;
  std::atomic<bool> never{false};
  std::atomic<bool> running_returned{false};
  auto cancel = NewFlag();
  ScanExecutor::Job running;
  running.cancel = cancel;
  running.run = [&, cancel] {
    started.Open();
    while (!cancel->load()) std::this_thread::sleep_for(1ms);
    std::this_thread::sleep_for(50ms);  // CancelAllAndWait must wait through this
    running_returned = true;
  };
  ASSERT_TRUE(ex.Submit(std::move(running)));
  ASSERT_TRUE(started.WaitFor(5s));
  std::atomic<int> queued_ran{0};
  std::atomic<int> queued_dropped{0};
  ASSERT_TRUE(ex.Submit(BlockingJob(queued_started, never, &queued_ran, &queued_dropped)));

  ex.CancelAllAndWait();
  EXPECT_TRUE(cancel->load());
  EXPECT_TRUE(running_returned.load());
  EXPECT_EQ(ex.running(), 0u);
  EXPECT_EQ(queued_dropped.load(), 1);
  EXPECT_EQ(queued_ran.load(), 0);

  // The executor still serves after a barrier.
  std::promise<void> after;
  ScanExecutor::Job next;
  next.cancel = NewFlag();
  next.run = [&] { after.set_value(); };
  ASSERT_TRUE(ex.Submit(std::move(next)));
  EXPECT_EQ(after.get_future().wait_for(5s), std::future_status::ready);
}

TEST(ScanExecutor, CancelAllAndWaitIgnoresJobsStartedAfterIt) {
  // A job submitted while the barrier waits must not extend the wait: under a load it would block on the
  // gate.
  ScanExecutor ex(2, 4);
  Latch first_started;
  Latch late_started;
  std::atomic<bool> release_late{false};
  auto cancel = NewFlag();
  ScanExecutor::Job first;
  first.cancel = cancel;
  first.run = [&, cancel] {
    first_started.Open();
    while (!cancel->load()) std::this_thread::sleep_for(1ms);
    ASSERT_TRUE(late_started.WaitFor(5s));  // the barrier is still waiting for this job
  };
  ASSERT_TRUE(ex.Submit(std::move(first)));
  ASSERT_TRUE(first_started.WaitFor(5s));
  auto barrier = std::async(std::launch::async, [&] { ex.CancelAllAndWait(); });
  while (!cancel->load()) std::this_thread::sleep_for(1ms);
  ASSERT_TRUE(ex.Submit(BlockingJob(late_started, release_late)));  // not cancelled: it started later
  EXPECT_EQ(barrier.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(ex.running(), 1u);
  release_late = true;
  ex.Stop();
}

TEST(ScanExecutor, StopIsIdempotentAndJoins) {
  std::atomic<int> dropped{0};
  std::atomic<bool> running_returned{false};
  Latch started;
  Latch unused;
  std::atomic<bool> never{false};
  {
    ScanExecutor ex(1, 4);
    auto cancel = NewFlag();
    ScanExecutor::Job job;
    job.cancel = cancel;
    job.run = [&, cancel] {
      started.Open();
      while (!cancel->load()) std::this_thread::sleep_for(1ms);
      running_returned = true;
    };
    ASSERT_TRUE(ex.Submit(std::move(job)));
    ASSERT_TRUE(started.WaitFor(5s));
    ASSERT_TRUE(ex.Submit(BlockingJob(unused, never, nullptr, &dropped)));
    ex.Stop();
    EXPECT_TRUE(running_returned.load());
    EXPECT_EQ(dropped.load(), 1);
    EXPECT_EQ(ex.running(), 0u);
    ex.Stop();  // idempotent
    ScanExecutor::Job late;
    late.cancel = NewFlag();
    late.run = [] {};
    EXPECT_FALSE(ex.Submit(std::move(late)));  // a stopped executor takes nothing
  }  // the destructor stops again
  EXPECT_EQ(dropped.load(), 1);
}

// App::Stop stops the executor, then resets the engine its wake callback reaches; the destructor's Stop must
// not call it again.
TEST(ScanExecutor, OnlyTheFirstStopWakesWaiters) {
  std::atomic<int> wakes{0};
  {
    ScanExecutor ex(1, 4, [&wakes] { ++wakes; });
    ex.Stop();
    EXPECT_EQ(wakes.load(), 1);
    ex.Stop();
  }
  EXPECT_EQ(wakes.load(), 1);
}

TEST(ScanExecutor, CancelledBeforeItRanIsDropped) {
  ScanExecutor ex(1, 4);
  Latch started;
  std::atomic<bool> release{false};
  ASSERT_TRUE(ex.Submit(BlockingJob(started, release)));
  ASSERT_TRUE(started.WaitFor(5s));
  Latch unused;
  std::atomic<int> ran{0};
  std::promise<void> dropped;
  auto cancel = NewFlag();
  ScanExecutor::Job job;
  job.cancel = cancel;
  job.run = [&] { ++ran; };
  job.on_dropped = [&] { dropped.set_value(); };
  ASSERT_TRUE(ex.Submit(std::move(job)));
  cancel->store(true);  // e.g. the client disconnected while queued
  release = true;
  EXPECT_EQ(dropped.get_future().wait_for(5s), std::future_status::ready);
  EXPECT_EQ(ran.load(), 0);
}

// Ruling R6: a load calls CancelAllAndWait while it holds the gate exclusive. A job waiting for the gate in
// OpenScanView must give up when cancelled, or the barrier waits for it forever.
TEST(ScanExecutor, BarrierUnderExclusiveGateReleasesAJobWaitingToOpenItsView) {
  InMemoryStorage storage;
  LockManager locks;
  FakeClock clock;
  Engine engine(storage, locks, clock);
  ScanExecutor ex(1, 4, [&engine] { engine.WakeWaiters(); });
  engine.SetScanBarrier(&ex);

  Status opened = Status::Ok();  // what the job's OpenScanView answered
  Latch job_started;
  Latch job_done;
  auto cancel = NewFlag();
  ScanExecutor::Job job;
  job.cancel = cancel;
  job.run = [&, cancel] {
    job_started.Open();
    auto view = engine.OpenScanView(/*allow_while_loading=*/false, cancel.get());
    opened = view.status();
    job_done.Open();
  };

  auto exclusive = std::async(std::launch::async, [&] {
    return engine.WriteExclusive([&](WriteTxn&, int64_t) {
      EXPECT_TRUE(ex.Submit(std::move(job)));
      EXPECT_TRUE(job_started.WaitFor(5s));
      std::this_thread::sleep_for(50ms);  // let it block on the gate
      ex.CancelAllAndWait();              // as BeginLoad does, under the exclusive gate
      return Status::Ok();
    });
  });
  if (exclusive.wait_for(1s) != std::future_status::ready) {
    std::fputs("CancelAllAndWait deadlocked under the exclusive gate\n", stderr);
    std::abort();  // a hang would otherwise block the test's destructors forever
  }
  EXPECT_TRUE(exclusive.get().ok());
  ASSERT_TRUE(job_done.WaitFor(5s));
  EXPECT_EQ(opened.code(), StatusCode::kInternal);
  EXPECT_EQ(opened.message(), "scan cancelled");
  engine.SetScanBarrier(nullptr);
}

TEST(ScanExecutor, StopWakesAJobWaitingForTheGate) {
  InMemoryStorage storage;
  LockManager locks;
  FakeClock clock;
  Engine engine(storage, locks, clock);
  ScanExecutor ex(1, 4, [&engine] { engine.WakeWaiters(); });

  Latch job_started;
  std::atomic<bool> gave_up{false};
  auto cancel = NewFlag();
  ScanExecutor::Job job;
  job.cancel = cancel;
  job.run = [&, cancel] {
    job_started.Open();
    gave_up = !engine.OpenScanView(false, cancel.get()).ok();
  };
  auto exclusive = std::async(std::launch::async, [&] {
    return engine.WriteExclusive([&](WriteTxn&, int64_t) {
      EXPECT_TRUE(ex.Submit(std::move(job)));
      EXPECT_TRUE(job_started.WaitFor(5s));
      std::this_thread::sleep_for(50ms);
      ex.Stop();
      return Status::Ok();
    });
  });
  if (exclusive.wait_for(1s) != std::future_status::ready) {
    std::fputs("Stop deadlocked under the exclusive gate\n", stderr);
    std::abort();
  }
  EXPECT_TRUE(exclusive.get().ok());
  EXPECT_TRUE(gave_up.load());
}

// Issue #2 follow-up: a scan that runs inline (EXEC, Lua) registers its flag; CancelInline sets every
// registered flag and never waits.
TEST(ScanExecutor, CancelInlineSetsRegisteredFlags) {
  ScanExecutor ex(1, 4);
  auto a = NewFlag();
  auto b = NewFlag();
  auto gone = NewFlag();
  { const ScanExecutor::InlineRegistration ignored = ex.RegisterInline(gone); }  // unregistered
  const ScanExecutor::InlineRegistration ra = ex.RegisterInline(a);
  const ScanExecutor::InlineRegistration rb = ex.RegisterInline(b);
  ex.CancelInline();
  EXPECT_TRUE(a->load());
  EXPECT_TRUE(b->load());
  EXPECT_FALSE(gone->load());
}

TEST(ScanExecutor, CancelAllAndWaitAlsoCancelsInline) {
  ScanExecutor ex(1, 4);
  auto flag = NewFlag();
  const ScanExecutor::InlineRegistration r = ex.RegisterInline(flag);
  ex.CancelAllAndWait();
  EXPECT_TRUE(flag->load());
}

// An EXEC that starts after Stop began would otherwise scan the whole keyspace while the server stops.
TEST(ScanExecutor, RegisterInlineAfterStopIsCancelled) {
  ScanExecutor ex(1, 4);
  ex.Stop();
  auto flag = NewFlag();
  const ScanExecutor::InlineRegistration r = ex.RegisterInline(flag);
  EXPECT_TRUE(flag->load());
}

// TSan: registrations come and go on other threads while CancelInline runs.
TEST(ScanExecutor, CancelInlineRacesRegistrations) {
  ScanExecutor ex(1, 4);
  std::atomic<bool> done{false};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < 2000; ++i) {
        auto flag = NewFlag();
        const ScanExecutor::InlineRegistration r = ex.RegisterInline(flag);
      }
    });
  }
  std::thread canceller([&] {
    while (!done.load()) ex.CancelInline();
  });
  for (std::thread& t : threads) t.join();
  done = true;
  canceller.join();
}

// Fix round 1: a load between its CancelInline and raising loading_ makes new registrations start cancelled,
// so an EXEC that wins the gate before the load cannot scan uncancelled. Counted: two loads, two drops.
TEST(ScanExecutor, RegisterInlineWhileALoadIsPendingIsCancelled) {
  ScanExecutor ex(1, 4);
  ex.RaiseLoadPending();
  ex.RaiseLoadPending();
  auto first = NewFlag();
  { const ScanExecutor::InlineRegistration r = ex.RegisterInline(first); }
  EXPECT_TRUE(first->load());
  ex.DropLoadPending();
  auto second = NewFlag();
  { const ScanExecutor::InlineRegistration r = ex.RegisterInline(second); }
  EXPECT_TRUE(second->load());  // the other load is still pending
  ex.DropLoadPending();
  auto third = NewFlag();
  { const ScanExecutor::InlineRegistration r = ex.RegisterInline(third); }
  EXPECT_FALSE(third->load());
}

// Shutdown's first step: flags set, later registrations cancelled, the pool itself still running.
TEST(ScanExecutor, RefuseInlineCancelsAndRefuses) {
  ScanExecutor ex(1, 4);
  auto before = NewFlag();
  const ScanExecutor::InlineRegistration rb = ex.RegisterInline(before);
  EXPECT_FALSE(ex.inline_refused());
  ex.RefuseInline();
  EXPECT_TRUE(before->load());
  EXPECT_TRUE(ex.inline_refused());
  EXPECT_FALSE(ex.stopped());
  auto after = NewFlag();
  const ScanExecutor::InlineRegistration ra = ex.RegisterInline(after);
  EXPECT_TRUE(after->load());
}

}  // namespace
}  // namespace larderkv::test
