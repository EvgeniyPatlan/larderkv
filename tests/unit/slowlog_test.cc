#include "server/slowlog.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace larderkv {
namespace {

std::vector<uint64_t> Ids(const std::vector<SlowLogEntry>& entries) {
  std::vector<uint64_t> ids;
  for (const SlowLogEntry& e : entries) ids.push_back(e.id);
  return ids;
}

void AddCommand(SlowLog& log, const std::string& name) {
  log.Add(1700000000, 5, {name, "k"}, "127.0.0.1:5000", "client");
}

TEST(SlowLog, KeepsNewestFirstAndCapsAtMaxLen) {
  SlowLog log;
  log.Configure(0, 2);
  AddCommand(log, "GET");
  AddCommand(log, "SET");
  AddCommand(log, "DEL");
  EXPECT_EQ(log.Len(), 2u);
  const std::vector<SlowLogEntry> all = log.Get(-1);
  EXPECT_EQ(Ids(all), (std::vector<uint64_t>{2, 1}));
  EXPECT_EQ(all[0].args, (std::vector<std::string>{"DEL", "k"}));
  EXPECT_EQ(all[0].unix_s, 1700000000);
  EXPECT_EQ(all[0].duration_us, 5);
  EXPECT_EQ(all[0].peer, "127.0.0.1:5000");
  EXPECT_EQ(all[0].name, "client");
  EXPECT_EQ(Ids(log.Get(1)), (std::vector<uint64_t>{2}));
  EXPECT_EQ(Ids(log.Get(10)), (std::vector<uint64_t>{2, 1}));
  EXPECT_TRUE(log.Get(0).empty());
}

TEST(SlowLog, TruncatesArgsAndArgCount) {
  SlowLog log;
  log.Configure(0, 128);
  std::vector<std::string> many;
  for (int i = 0; i < 40; ++i) many.push_back("a" + std::to_string(i));
  log.Add(1, 1, many, "p", "");
  const std::vector<std::string> args = log.Get(1)[0].args;
  ASSERT_EQ(args.size(), 32u);
  EXPECT_EQ(args[30], "a30");
  EXPECT_EQ(args[31], "... (9 more arguments)");

  log.Add(1, 1, {"SET", "k", std::string(200, 'x')}, "p", "");
  const std::vector<std::string> big = log.Get(1)[0].args;
  ASSERT_EQ(big.size(), 3u);
  EXPECT_EQ(big[2], std::string(128, 'x') + "... (72 more bytes)");

  std::vector<std::string> exact(32, "y");  // exactly 32: nothing folded
  log.Add(1, 1, exact, "p", "");
  EXPECT_EQ(log.Get(1)[0].args, exact);
  log.Add(1, 1, {std::string(128, 'z')}, "p", "");  // exactly 128 bytes: kept whole
  EXPECT_EQ(log.Get(1)[0].args[0], std::string(128, 'z'));
}

TEST(SlowLog, ThresholdZeroLogsAllNegativeLogsNone) {
  SlowLog log;
  log.Configure(0, 128);
  EXPECT_TRUE(log.Wants(0));
  EXPECT_TRUE(log.Wants(1));
  log.Configure(10000, 128);
  EXPECT_FALSE(log.Wants(9999));
  EXPECT_TRUE(log.Wants(10000));
  log.Configure(-1, 128);
  EXPECT_FALSE(log.Wants(0));
  EXPECT_FALSE(log.Wants(int64_t{1} << 40));
}

TEST(SlowLog, ResetEmptiesButIdsKeepGrowing) {
  SlowLog log;
  log.Configure(0, 128);
  AddCommand(log, "GET");
  AddCommand(log, "GET");
  log.Reset();
  EXPECT_EQ(log.Len(), 0u);
  EXPECT_TRUE(log.Get(-1).empty());
  AddCommand(log, "GET");
  EXPECT_EQ(Ids(log.Get(-1)), (std::vector<uint64_t>{2}));
}

TEST(SlowLog, ShrinkingMaxLenDropsOldest) {
  SlowLog log;
  log.Configure(0, 5);
  for (int i = 0; i < 5; ++i) AddCommand(log, "GET");
  log.Configure(0, 2);
  EXPECT_EQ(log.Len(), 2u);
  EXPECT_EQ(Ids(log.Get(-1)), (std::vector<uint64_t>{4, 3}));
  log.Configure(0, 0);  // max-len 0 keeps nothing
  EXPECT_EQ(log.Len(), 0u);
  AddCommand(log, "GET");
  EXPECT_EQ(log.Len(), 0u);
}

}  // namespace
}  // namespace larderkv
