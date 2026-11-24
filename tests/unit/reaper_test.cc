#include "expire/reaper.h"

#include <gtest/gtest.h>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>

#include "common/crc16.h"
#include "encoding/key_codec.h"
#include "exec/engine.h"
#include "exec/lock_manager.h"
#include "support/command_harness.h"
#include "support/key_layout_skip.h"
#include "types/errors.h"
#include "types/object_store.h"

namespace larderkv {
namespace {

using test::CommandHarness;
using test::kOk;

ExpireReaper::Options Fast() {
  ExpireReaper::Options o;
  o.interval = std::chrono::milliseconds(5);
  o.cycle_budget = std::chrono::seconds(10);
  return o;
}

// Forwards to a real storage, but the first `throws` BeginRead calls throw, as a bad_alloc
// or a bug below Engine would.
class ThrowingStorage final : public Storage {
 public:
  ThrowingStorage(Storage& inner, int throws) : inner_(inner), throws_left_(throws) {}
  Result<std::unique_ptr<WriteTxn>> BeginWrite() override { return inner_.BeginWrite(); }
  Result<std::unique_ptr<ReadView>> BeginRead() override {
    if (throws_left_.fetch_sub(1) > 0) throw std::runtime_error("injected failure");
    return inner_.BeginRead();
  }
  Result<std::unique_ptr<ReadView>> BeginSnapshot() override { return inner_.BeginSnapshot(); }
  void SetMetaPutHook(MetaPutHook* hook) override { inner_.SetMetaPutHook(hook); }

 private:
  Storage& inner_;
  std::atomic<int> throws_left_;
};

// Forwards to a real storage, but every BeginRead fails with a user error that is not BUSY.
class UserErrorStorage final : public Storage {
 public:
  explicit UserErrorStorage(Storage& inner) : inner_(inner) {}
  Result<std::unique_ptr<WriteTxn>> BeginWrite() override { return inner_.BeginWrite(); }
  Result<std::unique_ptr<ReadView>> BeginRead() override { return Status::UserError("ERR injected"); }
  Result<std::unique_ptr<ReadView>> BeginSnapshot() override { return inner_.BeginSnapshot(); }
  void SetMetaPutHook(MetaPutHook* hook) override { inner_.SetMetaPutHook(hook); }

 private:
  Storage& inner_;
};

// Captures what is logged while alive (the default logger is swapped back on destruction).
class LogCapture {
 public:
  LogCapture()
      : sink_(std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(64)), saved_(spdlog::default_logger()) {
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("capture", sink_));
  }
  ~LogCapture() { spdlog::set_default_logger(saved_); }
  LogCapture(const LogCapture&) = delete;
  LogCapture& operator=(const LogCapture&) = delete;
  bool Contains(std::string_view text) const {
    for (const std::string& line : sink_->last_formatted()) {
      if (line.find(text) != std::string::npos) return true;
    }
    return false;
  }

 private:
  std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> sink_;
  std::shared_ptr<spdlog::logger> saved_;
};

struct ReaperTest : ::testing::Test {
  CommandHarness h;
  ExpireReaper reaper{h.services.engine_, Fast()};
  std::string Run(const ArgList& a) { return h.Run(a); }
};

TEST_F(ReaperTest, DeletesOnlyDueKeys) {
  EXPECT_EQ(Run({"SET", "soon", "v", "PX", "10"}), kOk);
  EXPECT_EQ(Run({"SET", "later", "v", "PX", "1000"}), kOk);
  EXPECT_EQ(Run({"SET", "never", "v"}), kOk);
  EXPECT_EQ(*reaper.RunOnce(), 0u);
  h.clock().Advance(10);
  EXPECT_EQ(*reaper.RunOnce(), 1u);
  EXPECT_EQ(h.Cf(ColumnFamily::kMeta).size(), 2u);
  EXPECT_EQ(h.Cf(ColumnFamily::kExpire).size(), 1u);
  EXPECT_EQ(reaper.expired_total(), 1u);
}

TEST_F(ReaperTest, CoversEveryDb) {
  for (uint8_t db : {0, 7, 15}) {
    h.session.db = db;
    EXPECT_EQ(Run({"SET", "k", "v", "PX", "1"}), kOk);
  }
  h.clock().Advance(1);
  EXPECT_EQ(*reaper.RunOnce(), 3u);
  EXPECT_TRUE(h.Cf(ColumnFamily::kMeta).empty());
}

TEST_F(ReaperTest, StaleEntryIsDroppedButKeyKept) {
  EXPECT_EQ(Run({"SET", "k", "v", "PX", "1000"}), kOk);
  {  // plant a stale entry for an older deadline, as a crash between steps could leave behind
    auto txn = h.services.storage_.BeginWrite();
    ASSERT_TRUE((*txn)
                    ->Put(ColumnFamily::kExpire, encoding::ExpireKeyFor(0, h.clock().NowMs() + 5, "k"),
                          ExpireValue(0))
                    .ok());
    ASSERT_TRUE((*txn)->Commit().ok());
  }
  h.clock().Advance(5);
  EXPECT_EQ(*reaper.RunOnce(), 0u);
  EXPECT_EQ(Run({"GET", "k"}), test::Bulk("v"));
  EXPECT_EQ(h.Cf(ColumnFamily::kExpire).size(), 1u);  // only the real entry is left
}

TEST_F(ReaperTest, DeletesCollectionsWithTheirData) {
  encoding::Metadata m;
  m.type = encoding::ValueType::kHash;
  m.oid = 9;
  m.expire_ms = h.clock().NowMs() + 1;
  h.SeedMeta(0, "h", m);
  auto txn = h.services.storage_.BeginWrite();
  ASSERT_TRUE((*txn)->Put(ColumnFamily::kSubkey, encoding::EncodeSubkey(0, KeySlot("h"), 9, "f"), "v").ok());
  ASSERT_TRUE((*txn)->Commit().ok());
  h.clock().Advance(1);
  EXPECT_EQ(*reaper.RunOnce(), 1u);
  EXPECT_TRUE(h.Cf(ColumnFamily::kSubkey).empty());
}

TEST_F(ReaperTest, LargeBacklogDrainsInOneCycleWithinBudget) {
  for (int i = 0; i < 2500; ++i) h.Run({"SET", "k" + std::to_string(i), "v", "PX", "1"});
  h.clock().Advance(1);
  EXPECT_EQ(*reaper.RunOnce(), 2500u);
}

TEST_F(ReaperTest, ZeroBudgetStillMakesProgress) {
  ExpireReaper::Options o = Fast();
  o.cycle_budget = std::chrono::milliseconds(0);
  ExpireReaper tight(h.services.engine_, o);
  for (int i = 0; i < 2500; ++i) h.Run({"SET", "k" + std::to_string(i), "v", "PX", "1"});
  h.clock().Advance(1);
  const size_t first = *tight.RunOnce();
  EXPECT_GE(first, 1000u);  // at least one full batch
  EXPECT_LT(first, 2500u);
}

// CLIENT PAUSE (M7a D21, review fix 1): every delete commit asks begin_write first; a refusal ends the cycle
// at once, between two commits, and each admitted commit is ended exactly once.
TEST_F(ReaperTest, APauseStopsTheCycleBetweenTwoCommits) {
  ExpireReaper::Options o = Fast();
  int begun = 0;
  int ended = 0;
  o.begin_write = [&] { return ++begun == 1; };  // the pause starts during the first commit
  o.end_write = [&] { ++ended; };
  ExpireReaper paused(h.services.engine_, std::move(o));
  for (int i = 0; i < 100; ++i) h.Run({"SET", "k" + std::to_string(i), "v", "PX", "1"});
  h.clock().Advance(1);
  EXPECT_EQ(*paused.RunOnce(), 32u);  // one commit of kKeysPerWrite keys
  EXPECT_EQ(begun, 2);
  EXPECT_EQ(ended, 1);
  EXPECT_EQ(h.Cf(ColumnFamily::kMeta).size(), 68u);
}

TEST_F(ReaperTest, BackgroundThreadReapsAndStops) {
  for (int i = 0; i < 10; ++i) h.Run({"SET", "k" + std::to_string(i), "v", "PX", "1"});
  h.clock().Advance(1);
  reaper.Start();
  for (int i = 0; i < 200 && reaper.expired_total() < 10; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  reaper.Stop();
  reaper.Stop();  // idempotent
  EXPECT_EQ(reaper.expired_total(), 10u);
}

TEST_F(ReaperTest, BogusEntryNeverDeletesPersistentKey) {
  EXPECT_EQ(Run({"SET", "k", "v"}), kOk);
  {  // an index entry that does not match meta (expire_ms 0, oid 0), e.g. from a bug
    auto txn = h.services.storage_.BeginWrite();
    ASSERT_TRUE((*txn)->Put(ColumnFamily::kExpire, encoding::ExpireKeyFor(0, 0, "k"), ExpireValue(0)).ok());
    ASSERT_TRUE((*txn)->Commit().ok());
  }
  EXPECT_EQ(*reaper.RunOnce(), 0u);
  EXPECT_EQ(Run({"GET", "k"}), test::Bulk("v"));
  EXPECT_TRUE(h.Cf(ColumnFamily::kExpire).empty());  // the bogus entry is dropped
}

TEST_F(ReaperTest, UndecodableEntryIsSkippedAndLaterDbsAreStillReaped) {
  {  // db 0: a due entry whose value is not an 8-byte oid; it must not end the cycle
    auto txn = h.services.storage_.BeginWrite();
    ASSERT_TRUE((*txn)->Put(ColumnFamily::kExpire, encoding::ExpireKeyFor(0, 1, "bad"), "xyz").ok());
    ASSERT_TRUE((*txn)->Commit().ok());
  }
  h.session.db = 1;
  EXPECT_EQ(Run({"SET", "k", "v", "PX", "1"}), kOk);
  h.clock().Advance(1);
  auto n = reaper.RunOnce();
  ASSERT_TRUE(n.ok()) << n.status().ToString();
  EXPECT_EQ(*n, 1u);
  EXPECT_EQ(Run({"EXISTS", "k"}), test::Int(0));
  EXPECT_EQ(h.Cf(ColumnFamily::kMeta).size(), 0u);
}

TEST_F(ReaperTest, ThreadSurvivesAnException) {
  ThrowingStorage storage(h.services.storage_, /*throws=*/1);
  LockManager locks;
  Engine engine(storage, locks, h.clock());
  ExpireReaper survivor(engine, Fast());
  EXPECT_EQ(Run({"SET", "k", "v", "PX", "1"}), kOk);
  h.clock().Advance(1);
  survivor.Start();  // the first pass throws; the next one must still reap
  for (int i = 0; i < 200 && survivor.expired_total() < 1; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  survivor.Stop();
  EXPECT_EQ(survivor.expired_total(), 1u);
}

TEST_F(ReaperTest, ReapsExpiredCollectionsWithTheirElements) {
  EXPECT_EQ(h.Run({"HSET", "h", "a", "1", "b", "2"}), test::Int(2));
  EXPECT_EQ(h.Run({"SADD", "s", "m"}), test::Int(1));
  EXPECT_EQ(h.Run({"PEXPIRE", "h", "10"}), test::Int(1));
  EXPECT_EQ(h.Run({"PEXPIRE", "s", "10"}), test::Int(1));
  h.clock().Advance(10);
  auto n = reaper.RunOnce();
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(*n, 2u);
  EXPECT_TRUE(h.Cf(ColumnFamily::kMeta).empty());
  EXPECT_TRUE(h.Cf(ColumnFamily::kExpire).empty());
  EXPECT_TRUE(h.Cf(ColumnFamily::kSubkey).empty());
}

TEST_F(ReaperTest, RecreatedCollectionWithANewDeadlineIsNotReaped) {
  EXPECT_EQ(h.Run({"SADD", "s", "old"}), test::Int(1));
  EXPECT_EQ(h.Run({"PEXPIRE", "s", "10"}), test::Int(1));
  h.clock().Advance(10);
  EXPECT_EQ(h.Run({"SADD", "s", "new"}), test::Int(1));  // drops the expired set, new oid
  EXPECT_EQ(h.Run({"PEXPIRE", "s", "100000"}), test::Int(1));
  ASSERT_TRUE(reaper.RunOnce().ok());
  EXPECT_EQ(h.Run({"SMEMBERS", "s"}), test::Arr({test::Bulk("new")}));
}

// A stale expire entry left by an earlier incarnation (old oid) with the same deadline as the
// recreated collection, which is itself expired: only the oid tells them apart.
TEST_F(ReaperTest, StaleEntryOfAnOlderOidDeletesNothing) {
  constexpr uint64_t kOldOid = 41;
  constexpr uint64_t kNewOid = 42;
  const int64_t deadline = h.clock().NowMs() + 10;
  encoding::Metadata meta;
  meta.type = encoding::ValueType::kSet;
  meta.oid = kNewOid;
  meta.size = 1;
  meta.expire_ms = deadline;
  h.SeedMeta(0, "s", meta);
  {
    auto txn = h.services.storage_.BeginWrite();
    ASSERT_TRUE(txn.ok());
    ASSERT_TRUE(
        (*txn)->Put(ColumnFamily::kSubkey, encoding::EncodeSubkey(0, KeySlot("s"), kNewOid, "m"), "").ok());
    ASSERT_TRUE((*txn)
                    ->Put(ColumnFamily::kExpire,
                          encoding::ExpireKeyFor(0, static_cast<uint64_t>(deadline), "s"),
                          ExpireValue(kOldOid))
                    .ok());
    ASSERT_TRUE((*txn)->Commit().ok());
  }
  h.clock().Advance(10);
  EXPECT_EQ(*reaper.RunOnce(), 0u);
  EXPECT_EQ(reaper.expired_total(), 0u);
  EXPECT_EQ(h.Cf(ColumnFamily::kMeta).size(), 1u);  // the collection was not deleted
  EXPECT_EQ(h.Cf(ColumnFamily::kSubkey).size(), 1u);
  EXPECT_EQ(h.Cf(ColumnFamily::kExpire).size(), 0u);  // the stale entry was dropped
}

// B3: only the Engine's BUSY answer (a timed-out script) is retried quietly; other user errors are logged.
TEST_F(ReaperTest, OnlyTheBusyAnswerIsQuiet) {
  {
    UserErrorStorage storage(h.services.storage_);
    LockManager locks;
    Engine engine(storage, locks, h.clock());
    ExpireReaper failing(engine, Fast());
    LogCapture log;
    failing.Start();
    for (int i = 0; i < 200 && !log.Contains("ERR injected"); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    failing.Stop();
    EXPECT_TRUE(log.Contains("expire reaper: UserError: ERR injected"));
  }
  Engine& engine = h.services.engine_;
  engine.SetBusyGuard([] { return true; }, std::string(kErrBusyScript));
  std::atomic<int> held{0};
  std::atomic<bool> release{false};
  std::thread script([&] {  // a timed-out script holds the gate
    auto batch = engine.BeginBatch();
    held = batch.ok() ? 1 : 2;
    while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  });
  while (held.load() == 0) std::this_thread::yield();
  const std::string busy = reaper.RunOnce().status().message();
  LogCapture log;
  reaper.Start();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));  // about 10 cycles
  reaper.Stop();
  release = true;
  script.join();
  EXPECT_EQ(held.load(), 1);
  EXPECT_EQ(busy, kErrBusyScript);
  EXPECT_FALSE(log.Contains("expire reaper"));
}

// M6a: a replica waits for the master's DEL (Redis runs activeExpireCycle on masters only). The fenced
// ReplLog would refuse the reaper's writes with READONLY; the reaper must neither delete nor log.
TEST_F(ReaperTest, AFencedReplicaReapsNothingAndStaysQuiet) {
  EXPECT_EQ(Run({"SET", "due", "v", "PX", "10"}), kOk);
  h.clock().Advance(100);
  h.services.repl_log_.FenceLocalWrites(true);
  auto n = reaper.RunOnce();
  ASSERT_TRUE(n.ok()) << n.status().ToString();
  EXPECT_EQ(*n, 0u);
  LogCapture log;
  reaper.Start();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));  // about 10 cycles
  reaper.Stop();
  EXPECT_FALSE(log.Contains("expire reaper"));
  EXPECT_EQ(h.Cf(ColumnFamily::kMeta).size(), 1u);
  h.services.repl_log_.FenceLocalWrites(false);  // promoted: reaping resumes
  EXPECT_EQ(*reaper.RunOnce(), 1u);
}

TEST(Reaper, LeavesTheSlotsItIsToldToSkip) {  // M7b D20
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  ASSERT_EQ(h.Run({"SET", "b", "v", "PX", "10"}), kOk);    // slot 3300
  ASSERT_EQ(h.Run({"SET", "foo", "v", "PX", "10"}), kOk);  // slot 12182
  h.clock().Advance(100);
  ExpireReaper::Options o = Fast();
  o.skip_slot = [](uint16_t slot) { return slot == 3300; };
  ExpireReaper reaper(h.services.engine_, o);
  auto n = reaper.RunOnce();
  ASSERT_TRUE(n.ok()) << n.status().ToString();
  EXPECT_EQ(*n, 1u);
  EXPECT_EQ(h.Cf(ColumnFamily::kMeta).count(encoding::MetaKeyFor(0, "b")), 1u);
  EXPECT_EQ(h.Cf(ColumnFamily::kMeta).count(encoding::MetaKeyFor(0, "foo")), 0u);
}

TEST(Reaper, AFenceThatWinsTheRaceIsRetriedNextCycle) {  // M7b D20: the Engine check is the backstop
  CommandHarness h;
  ASSERT_EQ(h.Run({"SET", "b", "v", "PX", "10"}), kOk);
  h.clock().Advance(100);
  h.services.engine_.FenceSlots(3300, 3300);  // as if raised after the collection
  ExpireReaper reaper(h.services.engine_, Fast());
  auto n = reaper.RunOnce();
  EXPECT_EQ(n.status().message(), kErrTryAgain);
  h.services.engine_.UnfenceSlots(3300, 3300);
  n = reaper.RunOnce();
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(*n, 1u);
}

}  // namespace
}  // namespace larderkv
