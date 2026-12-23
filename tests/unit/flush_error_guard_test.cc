#include "server/flush_error_guard.h"

#include <gtest/gtest.h>

#include <chrono>
#include <optional>
#include <string>

#include "commands/info.h"
#include "script/sha1hex.h"
#include "support/command_harness.h"
#include "types/errors.h"

namespace larderkv::test {
namespace {

using std::chrono::seconds;

// A guard whose readings the test sets; nullopt reads as a storage that could not be asked.
struct GuardHarness {
  std::optional<FlushReading> next = FlushReading{};
  FlushErrorGuard guard{{std::chrono::milliseconds(1000), [this] { return next; }}};

  void Read(bool failing, seconds for_how_long, std::string error = "io error (-4)") {
    next = FlushReading{failing, for_how_long, failing ? 1u : 0u, std::move(error)};
    guard.Poll();
  }
};

// A guard with an injected wall clock, for LASTSAVE.
struct ClockedGuard {
  int64_t now = 1000;
  std::optional<FlushReading> next = FlushReading{};
  FlushErrorGuard guard{
      {std::chrono::milliseconds(1000), [this] { return next; }, 500, [this] { return now; }}};

  void Read(uint64_t installs, bool failing = false) {
    next = FlushReading{failing, failing ? seconds(5) : seconds(0), 0, "", installs};
    guard.Poll();
  }
};

TEST(FlushErrorGuard, LastInstallStartsAtStartTime) {
  ClockedGuard h;
  EXPECT_EQ(h.guard.LastInstallUnix(), 500);
}

TEST(FlushErrorGuard, LastInstallMovesWhenInstallsRise) {
  ClockedGuard h;
  h.Read(0);
  h.now = 1100;
  h.Read(0);
  EXPECT_EQ(h.guard.LastInstallUnix(), 500);
  h.now = 1200;
  h.Read(3);
  EXPECT_EQ(h.guard.LastInstallUnix(), 1200);
  h.now = 1300;
  h.Read(3);
  EXPECT_EQ(h.guard.LastInstallUnix(), 1200);
}

TEST(FlushErrorGuard, LastInstallKeptWhileFlushesFail) {
  ClockedGuard h;
  h.now = 1200;
  h.Read(3);
  h.now = 1500;
  h.Read(3, true);
  EXPECT_EQ(h.guard.LastInstallUnix(), 1200);
}

TEST(FlushErrorGuard, RefusesOnlyOnceFlushesHaveFailedForTheBound) {
  GuardHarness h;
  h.guard.Configure(true, seconds(60));
  h.Read(false, seconds(0), "");
  EXPECT_FALSE(h.guard.Refusing());
  h.Read(true, seconds(59));
  EXPECT_FALSE(h.guard.Refusing());
  h.Read(true, seconds(60));
  EXPECT_TRUE(h.guard.Refusing());
  const FlushErrorGuard::State st = h.guard.state();
  EXPECT_TRUE(st.refusing);
  EXPECT_TRUE(st.reading.failing);
  EXPECT_EQ(st.reading.failing_for, seconds(60));
  EXPECT_EQ(st.reading.last_error, "io error (-4)");
}

TEST(FlushErrorGuard, ClearsAtTheFirstReadingAfterAFlushInstalls) {
  GuardHarness h;
  h.guard.Configure(true, seconds(1));
  h.Read(true, seconds(5));
  ASSERT_TRUE(h.guard.Refusing());
  h.Read(false, seconds(0));
  EXPECT_FALSE(h.guard.Refusing());
  h.Read(true, seconds(0));  // failing again starts from nothing
  EXPECT_FALSE(h.guard.Refusing());
}

TEST(FlushErrorGuard, SwitchedOffNeverRefusesAndConfigTakesEffectAtOnce) {
  GuardHarness h;
  h.guard.Configure(false, seconds(0));
  h.Read(true, seconds(3600));
  EXPECT_FALSE(h.guard.Refusing());
  EXPECT_FALSE(h.guard.state().refusing);
  h.guard.Configure(true, seconds(3601));
  EXPECT_FALSE(h.guard.Refusing());
  h.guard.Configure(true, seconds(0));  // no new reading needed
  EXPECT_TRUE(h.guard.Refusing());
  h.guard.Configure(false, seconds(0));
  EXPECT_FALSE(h.guard.Refusing());
}

TEST(FlushErrorGuard, AnUnreadableStorageKeepsTheLastReading) {
  GuardHarness h;
  h.guard.Configure(true, seconds(1));
  h.Read(true, seconds(2));
  ASSERT_TRUE(h.guard.Refusing());
  h.next.reset();
  h.guard.Poll();
  EXPECT_TRUE(h.guard.Refusing());
  EXPECT_EQ(h.guard.state().reading.failing_for, seconds(2));
}

TEST(FlushErrorGuard, ItsThreadReads) {
  GuardHarness h;
  h.guard.Configure(true, seconds(1));
  h.next = FlushReading{true, seconds(2), 3, "io error (-4)"};
  h.guard.Start();  // the first reading is taken at once
  for (int i = 0; i < 2000 && !h.guard.Refusing(); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  EXPECT_TRUE(h.guard.Refusing());
  h.guard.Stop();
}

const std::string kMisconf(kErrFlushMisconf);

TEST(StopWritesOnFlushError, WritesAreRefusedReadsRemovalsAndAdminWork) {
  CommandHarness h;
  h.Run({"SET", "a", "b"});
  h.Run({"SET", "c", "d"});
  h.Run({"SADD", "s", "x"});
  h.services.writes_stopped = true;
  EXPECT_EQ(h.Run({"SET", "a", "c"}), Err(kMisconf));
  EXPECT_EQ(h.Run({"INCR", "n"}), Err(kMisconf));
  EXPECT_EQ(h.Run({"SADD", "s", "y"}), Err(kMisconf));
  EXPECT_EQ(h.Run({"EXPIRE", "a", "100"}), Err(kMisconf));
  EXPECT_EQ(h.Run({"GET", "a"}), Bulk("b"));
  EXPECT_EQ(h.Run({"PING"}), "+PONG\r\n");
  EXPECT_EQ(h.Run({"CONFIG", "SET", "stop-writes-on-flush-error", "yes"}), kOk);
  EXPECT_EQ(h.Run({"DEL", "a"}), Int(1));
  EXPECT_EQ(h.Run({"UNLINK", "s"}), Int(1));
  EXPECT_EQ(h.Run({"FLUSHDB"}), kOk);
  EXPECT_EQ(h.Run({"FLUSHALL"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  h.services.writes_stopped = false;
  EXPECT_EQ(h.Run({"SET", "a", "c"}), kOk);
}

TEST(StopWritesOnFlushError, MultiRefusesAtQueueTimeAndExecInheritsTheQueue) {
  CommandHarness h;
  h.Run({"SET", "a", "b"});
  h.services.writes_stopped = true;
  EXPECT_EQ(h.Run({"MULTI"}), kOk);
  EXPECT_EQ(h.Run({"SET", "a", "c"}), Err(kMisconf));
  EXPECT_EQ(h.Run({"EXEC"}), Err("EXECABORT Transaction discarded because of previous errors."));
  // only removals and reads queued: it runs
  EXPECT_EQ(h.Run({"MULTI"}), kOk);
  EXPECT_EQ(h.Run({"GET", "a"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"DEL", "a"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"EXEC"}), Arr({Bulk("b"), Int(1)}));
  // stopped between the queueing and EXEC
  h.services.writes_stopped = false;
  EXPECT_EQ(h.Run({"MULTI"}), kOk);
  EXPECT_EQ(h.Run({"DEL", "x"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"SET", "a", "b"}), "+QUEUED\r\n");
  h.services.writes_stopped = true;
  EXPECT_EQ(h.Run({"EXEC"}), Err("EXECABORT Transaction discarded because of: " + kMisconf));
  EXPECT_EQ(h.Run({"EXISTS", "a"}), Int(0));
}

TEST(StopWritesOnFlushError, ScriptsAreRefusedBeforeTheirFirstWriteOnly) {
  CommandHarness h;
  h.Run({"SET", "a", "b"});
  h.services.writes_stopped = true;
  EXPECT_EQ(h.Run({"EVAL", "return redis.call('get','a')", "0"}), Bulk("b"));
  const std::string w = "return redis.call('set','a','c')";
  EXPECT_EQ(h.Run({"EVAL", w, "0"}), Err(kMisconf + " script: " + Sha1Hex(w) + ", on @user_script:1."));
  EXPECT_EQ(h.Run({"EVAL", "#!lua\nreturn 1", "0"}), Err(kMisconf));  // a shebang write script: up front
  EXPECT_EQ(h.Run({"EVAL", "#!lua flags=no-writes\nreturn 1", "0"}), Int(1));
  EXPECT_EQ(h.Run({"EVAL", "return redis.call('del','a')", "0"}), Int(1));
  // after a removal the script counts as having written (as for NOREPLICAS), and is not stopped half done
  EXPECT_EQ(h.Run({"EVAL", "redis.call('del','z') return redis.call('set','a','d')", "0"}), kOk);
}

TEST(StopWritesOnFlushError, AReplicaSaysReadOnly) {  // writeCommandsDeniedByDiskError: never on a replica
  CommandHarness h;
  h.services.writes_stopped = true;
  h.services.replication_.set_role(ReplRole::kReplica);
  EXPECT_EQ(h.Run({"SET", "a", "b"}), Err(kErrReadOnlyReplica));
}

TEST(StopWritesOnFlushError, CheckedBeforeNoReplicas) {  // server.c MISCONF before NOREPLICAS
  CommandHarness h;
  h.services.writes_stopped = true;
  h.services.replication_.good_replicas_ok = false;
  EXPECT_EQ(h.Run({"SET", "a", "b"}), Err(kMisconf));
}

TEST(StopWritesOnFlushError, InfoShowsTheFlushState) {
  CommandHarness h;
  h.services.stats_.flush_failing = true;
  h.services.stats_.flush_failing_seconds = 75;
  h.services.stats_.flush_failures = 9;
  h.services.stats_.flush_last_error = "io error (-4)";
  h.services.stats_.flush_writes_stopped = true;
  const std::string info = h.Run({"INFO", "persistence"});
  EXPECT_NE(info.find("flush_status:err\r\nflush_failing_seconds:75\r\nflush_failures:9\r\n"
                      "flush_last_error:io error (-4)\r\nflush_writes_stopped:1\r\n"),
            std::string::npos)
      << info;
  h.services.stats_ = ServerStats{};
  const std::string ok = h.Run({"INFO", "persistence"});
  EXPECT_NE(ok.find("flush_status:ok\r\nflush_failing_seconds:0\r\nflush_failures:0\r\n"
                    "flush_last_error:none\r\nflush_writes_stopped:0\r\n"),
            std::string::npos)
      << ok;
}

}  // namespace
}  // namespace larderkv::test
