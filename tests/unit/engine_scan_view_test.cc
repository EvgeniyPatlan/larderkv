// Engine::OpenScanView (issue #2, spec §7.2) and the load barrier that cancels scans (§7.6).
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <optional>
#include <string>
#include <thread>

#include "encoding/key_codec.h"
#include "encoding/key_layout.h"
#include "exec/engine.h"
#include "exec/lock_manager.h"
#include "exec/scan_barrier.h"
#include "storage/memory_storage.h"
#include "support/fake_clock.h"
#include "support/replica_stack.h"
#include "types/errors.h"

namespace larderkv::test {
namespace {

using namespace std::chrono_literals;

const auto kNoRead = [](ReadView&, int64_t) { return Status::Ok(); };
const auto kNoWrite = [](WriteTxn&, int64_t) { return Status::Ok(); };

void PutMeta(Storage& s, const std::string& key, const std::string& value) {
  auto txn = s.BeginWrite();
  ASSERT_TRUE(txn.ok());
  ASSERT_TRUE((*txn)->Put(ColumnFamily::kMeta, key, value).ok());
  ASSERT_TRUE((*txn)->Commit().ok());
}

size_t CountMeta(ReadView& view) {
  auto it = view.NewIterator(ColumnFamily::kMeta);
  EXPECT_TRUE(it.ok()) << it.status().ToString();
  if (!it.ok()) return 0;
  size_t n = 0;
  for (Status st = (*it)->SeekToFirst(); st.ok() && (*it)->Valid(); st = (*it)->Next()) ++n;
  return n;
}

TEST(EngineScanView, OpenScanViewReleasesGate) {
  InMemoryStorage storage;
  LockManager locks;
  FakeClock clock;
  Engine engine(storage, locks, clock);
  PutMeta(storage, "k", "v");

  auto sv = engine.OpenScanView();
  ASSERT_TRUE(sv.ok()) << sv.status().ToString();
  EXPECT_EQ(sv->now_ms, clock.NowMs());

  // While the view lives, an exclusive writer gets the gate at once.
  auto done = std::async(std::launch::async, [&] { return engine.WriteExclusive(kNoWrite); });
  ASSERT_EQ(done.wait_for(1s), std::future_status::ready) << "WriteExclusive waited for the open view";
  EXPECT_TRUE(done.get().ok());
  EXPECT_EQ(CountMeta(*sv->view), 1u);  // the view still reads after the exclusive commit
}

TEST(EngineScanView, OpenScanViewRefusedWhileLoading) {
  InMemoryStorage storage;
  ReplicaStack replica(storage);
  ASSERT_TRUE(replica.engine.BeginLoad({}).ok());

  auto refused = replica.engine.OpenScanView();
  ASSERT_FALSE(refused.ok());
  EXPECT_EQ(refused.status().code(), StatusCode::kUserError);
  EXPECT_EQ(refused.status().message(), kErrLoading);

  {
    auto allowed = replica.engine.OpenScanView(/*allow_while_loading=*/true);  // DEBUG DIGEST's way
    EXPECT_TRUE(allowed.ok()) << allowed.status().ToString();
  }
  ASSERT_TRUE(replica.engine.AbortLoad().ok());
}

TEST(EngineScanView, OpenScanViewInsideABatchIsRefused) {
  InMemoryStorage storage;
  LockManager locks;
  FakeClock clock;
  Engine engine(storage, locks, clock);
  auto batch = engine.BeginBatch();
  ASSERT_TRUE(batch.ok());
  EXPECT_EQ(engine.OpenScanView().status().code(), StatusCode::kInternal);  // the gate is ours: no deadlock
}

// Ruling R6: an opener with a cancel flag gives up waiting for the gate once the flag is set and the waiters
// are woken, and keeps AcquireShared's busy answer.
TEST(EngineScanView, CancelledOpenerGivesUpWaitingForTheGate) {
  InMemoryStorage storage;
  LockManager locks;
  FakeClock clock;
  Engine engine(storage, locks, clock);
  std::atomic<bool> cancel{false};
  std::promise<void> holding;
  std::promise<void> release;
  auto exclusive = std::async(std::launch::async, [&] {
    return engine.WriteExclusive([&](WriteTxn&, int64_t) {
      holding.set_value();
      release.get_future().wait();
      return Status::Ok();
    });
  });
  holding.get_future().wait();
  auto opener = std::async(std::launch::async, [&] { return engine.OpenScanView(false, &cancel).status(); });
  EXPECT_EQ(opener.wait_for(50ms), std::future_status::timeout);  // waits for the gate
  cancel = true;
  engine.WakeWaiters();
  const auto gave_up = opener.wait_for(1s);
  release.set_value();  // before any assertion: a still-waiting opener would hang the test otherwise
  EXPECT_TRUE(exclusive.get().ok());
  EXPECT_EQ(gave_up, std::future_status::ready) << "the opener kept waiting for the gate";
  const Status st = opener.get();
  EXPECT_EQ(st.code(), StatusCode::kInternal);
  EXPECT_EQ(st.message(), "scan cancelled");
}

TEST(EngineScanView, AlreadyCancelledOpenerOpensNothing) {
  InMemoryStorage storage;
  LockManager locks;
  FakeClock clock;
  Engine engine(storage, locks, clock);
  std::atomic<bool> cancel{true};
  EXPECT_EQ(engine.OpenScanView(false, &cancel).status().message(), "scan cancelled");
  cancel = false;
  EXPECT_TRUE(engine.OpenScanView(false, &cancel).ok());
}

TEST(EngineScanView, OpenerWithCancelFlagStillAnswersBusy) {
  InMemoryStorage storage;
  LockManager locks;
  FakeClock clock;
  Engine engine(storage, locks, clock);
  std::atomic<bool> busy{false};
  engine.SetBusyGuard([&] { return busy.load(); }, "BUSY test");
  std::atomic<bool> cancel{false};
  std::promise<void> holding;
  std::promise<void> release;
  auto exclusive = std::async(std::launch::async, [&] {
    return engine.WriteExclusive([&](WriteTxn&, int64_t) {
      holding.set_value();
      release.get_future().wait();
      return Status::Ok();
    });
  });
  holding.get_future().wait();
  auto opener = std::async(std::launch::async, [&] { return engine.OpenScanView(false, &cancel).status(); });
  EXPECT_EQ(opener.wait_for(50ms), std::future_status::timeout);
  busy = true;
  engine.WakeWaiters();
  const auto gave_up = opener.wait_for(1s);
  busy = false;
  release.set_value();  // before any assertion, as above
  EXPECT_TRUE(exclusive.get().ok());
  EXPECT_EQ(gave_up, std::future_status::ready) << "the opener kept waiting for the gate";
  EXPECT_TRUE(engine.IsBusyAnswer(opener.get()));
}

// Records, at the moment the load calls it, whether another thread could take the gate shared, whether
// the keyspace was still there, and which key layout was in force.
class RecordingBarrier final : public ScanBarrier {
 public:
  RecordingBarrier(Engine& engine, Storage& storage, std::atomic<bool>& busy)
      : engine_(engine), storage_(storage), busy_(busy) {}

  void CancelAllAndWait() override {
    ++calls;
    pending_at_cancel_all = pending;
    busy_ = true;  // a reader that would wait for the gate answers BUSY instead
    std::thread probe([&] { probe_status = engine_.Read(kNoRead); });
    probe.join();
    busy_ = false;
    auto view = storage_.BeginRead();
    keys_at_call = view.ok() ? CountMeta(**view) : 0;
    layout_at_call = encoding::CurrentKeyLayout();
  }

  // Issue #2 follow-up: before the gate, so an EXEC or script holding it (its scan inline) ends first.
  void RaiseLoadPending() override { ++pending; }
  void DropLoadPending() override { --pending; }
  void CancelInline() override {
    ++inline_calls;
    pending_at_inline = pending;
    inline_before_cancel_all = calls == 0;
    busy_ = true;  // as above: a reader that would wait for the gate answers BUSY instead
    std::thread probe([&] { inline_probe_status = engine_.Read(kNoRead); });
    probe.join();
    busy_ = false;
  }

  int calls = 0;
  int inline_calls = 0;
  int pending = 0;
  int pending_at_inline = 0;
  int pending_at_cancel_all = 0;
  bool inline_before_cancel_all = false;
  Status inline_probe_status = Status::Internal("never probed");
  Status probe_status = Status::Internal("never probed");
  size_t keys_at_call = 0;
  encoding::KeyLayout layout_at_call = encoding::KeyLayout::kSlotted;

 private:
  Engine& engine_;
  Storage& storage_;
  std::atomic<bool>& busy_;
};

void ExpectCalledUnderExclusiveGate(std::optional<encoding::KeyLayout> adopt) {
  const encoding::ScopedKeyLayout slotless(encoding::KeyLayout::kSlotless);
  InMemoryStorage storage;
  ReplicaStack replica(storage);
  std::atomic<bool> busy{false};
  replica.engine.SetBusyGuard([&] { return busy.load(); }, "BUSY test");
  PutMeta(storage, encoding::MetaKeyFor(0, "k"), "v");
  RecordingBarrier barrier(replica.engine, storage, busy);
  replica.engine.SetScanBarrier(&barrier);

  ASSERT_TRUE(replica.engine.BeginLoad({}, adopt).ok());
  EXPECT_EQ(barrier.calls, 1);
  EXPECT_TRUE(replica.engine.IsBusyAnswer(barrier.probe_status)) << barrier.probe_status.ToString();
  EXPECT_EQ(barrier.keys_at_call, 1u);                                // before the wipe
  EXPECT_EQ(barrier.layout_at_call, encoding::KeyLayout::kSlotless);  // before AdoptKeyLayout
  EXPECT_EQ(barrier.inline_calls, 1);
  EXPECT_TRUE(barrier.inline_before_cancel_all);
  EXPECT_TRUE(barrier.inline_probe_status.ok()) << barrier.inline_probe_status.ToString();  // gate free
  EXPECT_EQ(barrier.pending_at_inline, 1);      // raised before the cancel
  EXPECT_EQ(barrier.pending_at_cancel_all, 1);  // still raised until loading_ is
  EXPECT_EQ(barrier.pending, 0);                // dropped once the load began
  ASSERT_TRUE(replica.engine.AbortLoad().ok());
  EXPECT_EQ(barrier.calls, 1);  // only a load's start cancels scans
  EXPECT_EQ(barrier.inline_calls, 1);
}

TEST(EngineScanView, BeginLoadCallsScanBarrierUnderGate) {
  ExpectCalledUnderExclusiveGate(std::nullopt);
  ExpectCalledUnderExclusiveGate(encoding::KeyLayout::kSlotted);
}

TEST(EngineScanView, NullScanBarrierIsANoOp) {
  InMemoryStorage storage;
  ReplicaStack replica(storage);
  replica.engine.SetScanBarrier(nullptr);
  ASSERT_TRUE(replica.engine.BeginLoad({}).ok());
  ASSERT_TRUE(replica.engine.AbortLoad().ok());
}

}  // namespace
}  // namespace larderkv::test
