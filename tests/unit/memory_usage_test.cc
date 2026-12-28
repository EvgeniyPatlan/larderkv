#include "types/memory_usage.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "support/command_harness.h"
#include "types/scan.h"

namespace larderkv {

size_t MemoryUsageElementsReadForTest();  // defined in memory_usage.cc

namespace {

using test::CommandHarness;

class MemoryUsageTest : public ::testing::Test {
 protected:
  void Hash(const std::string& key, int fields, const std::string& value = "vvvvvvvv") {
    ArgList argv{"HSET", key};
    for (int i = 0; i < fields; ++i) {
      char name[16];
      snprintf(name, sizeof(name), "f%07d", i);  // equal-size fields
      argv.push_back(name);
      argv.push_back(value);
    }
    ASSERT_EQ(h_.Run(argv), test::Int(fields));
  }

  Result<std::optional<int64_t>> Estimate(const std::string& key, size_t samples,
                                          const std::atomic<bool>* cancel = nullptr) {
    Result<std::optional<int64_t>> out{std::optional<int64_t>()};
    const Status st = h_.services.engine().Snapshot([&](ReadView& v, int64_t now_ms) -> Status {
      out = EstimateMemoryUsage(v, 0, key, now_ms, samples, cancel);
      return Status::Ok();
    });
    EXPECT_TRUE(st.ok()) << st.ToString();
    return out;
  }

  int64_t Value(const std::string& key, size_t samples) {
    auto r = Estimate(key, samples);
    EXPECT_TRUE(r.ok()) << r.status().ToString();
    EXPECT_TRUE(r.ok() && r->has_value());
    return r.ok() && r->has_value() ? **r : -1;
  }

  CommandHarness h_;
};

TEST_F(MemoryUsageTest, MissingKeyIsNullopt) {
  auto r = Estimate("nokey", kMemoryUsageDefaultSamples);
  ASSERT_TRUE(r.ok());
  EXPECT_FALSE(r->has_value());
}

TEST_F(MemoryUsageTest, ExpiredKeyIsNullopt) {
  ASSERT_EQ(h_.Run({"SET", "k", "v", "PX", "100"}), test::kOk);
  EXPECT_TRUE(Estimate("k", 5)->has_value());
  h_.clock().Advance(1000);
  auto r = Estimate("k", 5);
  ASSERT_TRUE(r.ok());
  EXPECT_FALSE(r->has_value());
}

TEST_F(MemoryUsageTest, StringGrowsWithValue) {
  ASSERT_EQ(h_.Run({"SET", "k10", std::string(10, 'x')}), test::kOk);
  ASSERT_EQ(h_.Run({"SET", "k99", std::string(1000, 'x')}), test::kOk);
  EXPECT_GE(Value("k99", 5) - Value("k10", 5), 990);
}

TEST_F(MemoryUsageTest, HashEstimateScalesWithCount) {
  Hash("h100", 100);
  Hash("h1000", 1000);
  const double ratio = static_cast<double>(Value("h1000", 5)) / static_cast<double>(Value("h100", 5));
  EXPECT_NEAR(ratio, 10.0, 0.5);
}

TEST_F(MemoryUsageTest, SamplesZeroReadsAll) {
  Hash("h", 200);
  const size_t before = MemoryUsageElementsReadForTest();
  Value("h", 0);
  EXPECT_EQ(MemoryUsageElementsReadForTest() - before, 200u);
}

TEST_F(MemoryUsageTest, DefaultSamplesReadsFive) {
  Hash("h", 200);
  const size_t before = MemoryUsageElementsReadForTest();
  Value("h", kMemoryUsageDefaultSamples);
  EXPECT_EQ(MemoryUsageElementsReadForTest() - before, 5u);
}

TEST_F(MemoryUsageTest, Deterministic) {
  Hash("h", 300, "abc");
  EXPECT_EQ(Value("h", 5), Value("h", 5));
  EXPECT_EQ(Value("h", 0), Value("h", 0));
}

TEST_F(MemoryUsageTest, CancelStopsSamplesZero) {
  Hash("h", 50);
  const std::atomic<bool> cancel{true};
  auto r = Estimate("h", 0, &cancel);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.status().code(), ScanCancelledStatus().code());
}

TEST_F(MemoryUsageTest, EveryCollectionTypeCountsItsElements) {
  ASSERT_EQ(h_.Run({"RPUSH", "l", "a", "b", "c"}), test::Int(3));
  ASSERT_EQ(h_.Run({"SADD", "s", "a", "b", "c"}), test::Int(3));
  ASSERT_EQ(h_.Run({"ZADD", "z", "1", "a", "2", "b", "3", "c"}), test::Int(3));
  ASSERT_EQ(h_.Run({"SET", "str", "abc"}), test::kOk);
  const int64_t z = Value("z", 0);
  const int64_t s = Value("s", 0);
  EXPECT_GT(Value("l", 0), Value("str", 0));
  EXPECT_GT(z, s);  // the score-index entry is counted
}

TEST_F(MemoryUsageTest, ElementsToRead) {
  Hash("h", 200);
  ASSERT_EQ(h_.Run({"SET", "k", "v"}), test::kOk);
  auto read = [&](const std::string& key, size_t samples) {
    size_t n = 999;
    EXPECT_TRUE(h_.services.engine()
                    .Snapshot([&](ReadView& v, int64_t now_ms) -> Status {
                      auto r = MemoryUsageElementsToRead(v, 0, key, now_ms, samples);
                      if (!r.ok()) return r.status();
                      n = *r;
                      return Status::Ok();
                    })
                    .ok());
    return n;
  };
  EXPECT_EQ(read("h", 0), 200u);
  EXPECT_EQ(read("h", 5), 5u);
  EXPECT_EQ(read("h", 1000), 200u);
  EXPECT_EQ(read("k", 0), 0u);
  EXPECT_EQ(read("none", 0), 0u);
}

}  // namespace
}  // namespace larderkv
