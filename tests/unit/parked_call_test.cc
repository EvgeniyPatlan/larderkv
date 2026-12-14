#include "server/parked_call.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "commands/park.h"
#include "support/command_harness.h"
#include "support/fake_link.h"
#include "types/errors.h"

namespace larderkv::test {
namespace {

std::shared_ptr<std::atomic<bool>> NewFlag() { return std::make_shared<std::atomic<bool>>(false); }

TEST(ParkedCallTest, ParkedCallFirstWins) {
  auto link = std::make_shared<FakeLink>();
  ParkedCall delivered(link, NewFlag());
  EXPECT_FALSE(delivered.cancelled());
  EXPECT_TRUE(delivered.Deliver("+OK\r\n"));
  EXPECT_TRUE(delivered.cancelled());  // a delivered call counts as cancelled for a job still polling
  EXPECT_TRUE(delivered.cancel_flag().load());
  delivered.Cancel();  // too late: the reply already left
  EXPECT_FALSE(delivered.Deliver("+again\r\n"));
  EXPECT_EQ(link->Take(), std::vector<std::string>{"+OK\r\n"});
  EXPECT_EQ(link->parked_deliveries(), 1);

  ParkedCall cancelled(link, NewFlag());
  cancelled.Cancel();
  EXPECT_TRUE(cancelled.cancelled());
  EXPECT_TRUE(cancelled.cancel_flag().load());
  EXPECT_FALSE(cancelled.Deliver("+OK\r\n"));  // posts nothing
  EXPECT_TRUE(link->Take().empty());
  EXPECT_EQ(link->parked_deliveries(), 1);
}

TEST(ParkedCallTest, ParkedCallDeliverAfterCloseIsDropped) {
  auto link = std::make_shared<FakeLink>();
  ParkedCall call(link, NewFlag());
  link.reset();  // the connection is gone
  EXPECT_FALSE(call.Deliver("+OK\r\n"));
  EXPECT_TRUE(call.cancelled());
}

// R1: the flag comes from outside and is shared with the job; a load or shutdown that sets it does not stop
// the job from delivering its reply (e.g. -LOADING).
TEST(ParkedCallTest, SharesTheCancelFlag) {
  auto link = std::make_shared<FakeLink>();
  auto flag = NewFlag();
  ParkedCall call(link, flag);
  EXPECT_EQ(call.shared_cancel_flag(), flag);
  EXPECT_EQ(&call.cancel_flag(), flag.get());
  flag->store(true);  // a load cancels the job
  EXPECT_TRUE(call.cancelled());
  EXPECT_TRUE(call.Deliver("-LOADING\r\n"));
  EXPECT_EQ(link->Take(), std::vector<std::string>{"-LOADING\r\n"});

  auto flag2 = NewFlag();
  ParkedCall closed(link, flag2);
  closed.Cancel();  // the connection closed: the job's polling flag is set too
  EXPECT_TRUE(flag2->load());
}

TEST(ParkedCallTest, OnlyOneOfConcurrentDeliverAndCancelWins) {
  for (int round = 0; round < 200; ++round) {
    auto link = std::make_shared<FakeLink>();
    ParkedCall call(link, NewFlag());
    std::atomic<int> delivered{0};
    std::thread t1([&] { delivered += call.Deliver("+OK\r\n") ? 1 : 0; });
    std::thread t2([&] { delivered += call.Deliver("+OK\r\n") ? 1 : 0; });
    std::thread t3([&] { call.Cancel(); });
    t1.join();
    t2.join();
    t3.join();
    EXPECT_LE(delivered.load(), 1);
    EXPECT_EQ(link->parked_deliveries(), delivered.load());
  }
}

TEST(ParkedCallTest, ParkCallNullInsideMulti) {
  CommandHarness h;
  ExecContext ctx{h.session, h.reply, h.services, nullptr, &h.ready};  // EXEC's / Lua's context
  EXPECT_EQ(ParkCall(ctx), nullptr);
  EXPECT_EQ(h.session.parked, nullptr);
}

TEST(ParkedCallTest, ParkCallNullWithoutALink) {
  CommandHarness h;
  h.session.link.reset();
  ConnectionBlockHandler block(h.services.blocking_, h.session, {"debug"}, h.ready);
  ExecContext ctx{h.session, h.reply, h.services, &block, &h.ready};
  EXPECT_EQ(ParkCall(ctx), nullptr);
  EXPECT_EQ(h.session.parked, nullptr);
}

TEST(ParkedCallTest, ParkCallParksTheSession) {
  CommandHarness h;
  ConnectionBlockHandler block(h.services.blocking_, h.session, {"debug"}, h.ready);
  ExecContext ctx{h.session, h.reply, h.services, &block, &h.ready};
  std::shared_ptr<ParkedCall> parked = ParkCall(ctx);
  ASSERT_NE(parked, nullptr);
  EXPECT_EQ(h.session.parked, parked);
  EXPECT_FALSE(parked->cancelled());
  EXPECT_EQ(h.session.blocked, nullptr);                  // parked, not blocked
  EXPECT_EQ(h.services.blocking_.blocked_clients(), 0u);  // nothing in the BlockingRegistry
  EXPECT_TRUE(parked->Deliver("+OK\r\n"));
  EXPECT_EQ(h.TakeParked(std::chrono::seconds(1)), std::vector<std::string>{"+OK\r\n"});
  EXPECT_EQ(h.session.parked, nullptr);
}

// R3: DEBUG PARK exists only with the startup option debug-park-command.
TEST(ParkedCallTest, DebugParkIsUnknownByDefault) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"DEBUG", "PARK", "10"}),
            Err("ERR unknown subcommand or wrong number of arguments for 'PARK'. Try DEBUG HELP."));
  EXPECT_EQ(h.session.parked, nullptr);
}

TEST(ParkedCallTest, DebugParkParksThenDeliversOk) {
  CommandHarness h;
  ASSERT_TRUE(h.services.config_.Set("debug-park-command", "yes", false).ok());
  EXPECT_FALSE(h.services.config_.Set("debug-park-command", "no", true).ok());  // startup only
  EXPECT_EQ(h.Dispatch({"DEBUG", "PARK", "20"}), "");  // no reply yet: it comes through the link
  ASSERT_NE(h.session.parked, nullptr);
  EXPECT_EQ(h.TakeParked(std::chrono::seconds(5)), std::vector<std::string>{kOk});
  EXPECT_EQ(h.Run({"DEBUG", "PARK", "-1"}), Err(kErrNotInteger));
  EXPECT_EQ(h.Run({"DEBUG", "PARK", "x"}), Err(kErrNotInteger));
}

// M8: <ms> is capped, so a parked call cannot hold its thread for long; the cap itself parks.
TEST(ParkedCallTest, DebugParkCapsTheDelay) {
  CommandHarness h;
  ASSERT_TRUE(h.services.config_.Set("debug-park-command", "yes", false).ok());
  EXPECT_EQ(h.Run({"DEBUG", "PARK", "60001"}), Err("ERR DEBUG PARK takes at most 60000 ms"));
  EXPECT_EQ(h.session.parked, nullptr);
  EXPECT_EQ(h.Run({"MULTI"}), kOk);  // inside MULTI it would sleep inline: refused there too
  EXPECT_EQ(h.Run({"DEBUG", "PARK", "999999999"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"EXEC"}), "*1\r\n" + Err("ERR DEBUG PARK takes at most 60000 ms"));
}

TEST(ParkedCallTest, DebugParkInsideMultiRunsInline) {
  CommandHarness h;
  ASSERT_TRUE(h.services.config_.Set("debug-park-command", "yes", false).ok());
  EXPECT_EQ(h.Run({"MULTI"}), kOk);
  EXPECT_EQ(h.Run({"DEBUG", "PARK", "10"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"EXEC"}), "*1\r\n" + kOk);
  EXPECT_EQ(h.session.parked, nullptr);
  EXPECT_TRUE(h.link->Take().empty());
}

}  // namespace
}  // namespace larderkv::test
