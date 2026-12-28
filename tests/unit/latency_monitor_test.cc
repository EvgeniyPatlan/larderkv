#include "server/latency_monitor.h"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

namespace larderkv {
namespace {

using History = std::vector<std::pair<int64_t, int64_t>>;

TEST(LatencyMonitor, OffWhenThresholdZero) {
  LatencyMonitor m;
  EXPECT_FALSE(m.Wants(1'000'000));
  m.Record("command", 100, 1'000'000);
  EXPECT_TRUE(m.LatestAll().empty());
}

TEST(LatencyMonitor, BelowThresholdIgnored) {
  LatencyMonitor m;
  m.SetThresholdMs(10);
  m.Record("command", 100, 9);
  EXPECT_TRUE(m.LatestAll().empty());
  m.Record("command", 100, 10);  // at the threshold counts, as in Redis
  EXPECT_EQ(m.History("command"), (History{{100, 10}}));
}

TEST(LatencyMonitor, SameSecondKeepsMax) {
  LatencyMonitor m;
  m.SetThresholdMs(1);
  m.Record("command", 100, 5);
  m.Record("command", 100, 9);
  m.Record("command", 100, 7);
  EXPECT_EQ(m.History("command"), (History{{100, 9}}));
  m.Record("command", 101, 2);
  EXPECT_EQ(m.History("command"), (History{{100, 9}, {101, 2}}));
}

TEST(LatencyMonitor, HistoryCapsAt160) {
  LatencyMonitor m;
  m.SetThresholdMs(1);
  for (int64_t s = 0; s < 200; ++s) m.Record("command", 1000 + s, s + 1);
  const History h = m.History("command");
  ASSERT_EQ(h.size(), 160u);
  EXPECT_EQ(h.front(), (std::pair<int64_t, int64_t>{1040, 41}));  // the oldest 40 are gone
  EXPECT_EQ(h.back(), (std::pair<int64_t, int64_t>{1199, 200}));
}

TEST(LatencyMonitor, LatestTracksMaxAllTime) {
  LatencyMonitor m;
  m.SetThresholdMs(1);
  m.Record("command", 100, 50);
  m.Record("command", 101, 3);
  const auto latest = m.LatestAll();
  ASSERT_EQ(latest.size(), 1u);
  EXPECT_EQ(latest[0].event, "command");
  EXPECT_EQ(latest[0].unix_s, 101);
  EXPECT_EQ(latest[0].latest_ms, 3);
  EXPECT_EQ(latest[0].max_ms, 50);
}

TEST(LatencyMonitor, ResetNamedAndAll) {
  LatencyMonitor m;
  m.SetThresholdMs(1);
  m.Record("command", 100, 5);
  m.Record("fast-command", 100, 5);
  m.Record("network-worker", 100, 5);
  EXPECT_EQ(m.Reset({"command", "nope"}), 1u);
  EXPECT_TRUE(m.History("command").empty());
  EXPECT_EQ(m.LatestAll().size(), 2u);
  EXPECT_EQ(m.Reset({}), 2u);
  EXPECT_TRUE(m.LatestAll().empty());
  EXPECT_EQ(m.Reset({}), 0u);
}

TEST(LatencyMonitor, ThreeEventNames) {
  LatencyMonitor m;
  m.SetThresholdMs(1);
  for (std::string_view e : {LatencyMonitor::kCommandEvent, LatencyMonitor::kFastCommandEvent,
                             LatencyMonitor::kNetworkWorkerEvent}) {
    m.Record(e, 100, 2);
  }
  const auto latest = m.LatestAll();
  ASSERT_EQ(latest.size(), 3u);
  EXPECT_EQ(latest[0].event, "command");
  EXPECT_EQ(latest[1].event, "fast-command");
  EXPECT_EQ(latest[2].event, "network-worker");
  EXPECT_TRUE(m.History("unknown-event").empty());
}

// Controller ruling 1: the fast-command choice is a pure function of the flag and the timing.
TEST(LatencyMonitor, RoutesFastCommandsToTheirOwnEvent) {
  const LatencyEvents fast =
      RouteLatencyEvents(/*fast_command=*/true, {.total_us = 250'900, .worker_us = 3'000});
  EXPECT_EQ(fast.command_event, "fast-command");
  EXPECT_EQ(fast.command_ms, 250);
  EXPECT_EQ(fast.worker_ms, 3);
  const LatencyEvents slow = RouteLatencyEvents(false, {.total_us = 999, .worker_us = 999});
  EXPECT_EQ(slow.command_event, "command");
  EXPECT_EQ(slow.command_ms, 0);
  EXPECT_EQ(slow.worker_ms, 0);
}

}  // namespace
}  // namespace larderkv
