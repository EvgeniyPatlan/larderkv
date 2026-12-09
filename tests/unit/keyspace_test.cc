#include "types/keyspace.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <string>

#include "exec/engine.h"
#include "exec/scan_barrier.h"
#include "support/command_harness.h"

namespace larderkv {
namespace {

using test::CommandHarness;
using Counts = std::array<uint64_t, encoding::kNumDatabases>;

void Fill(CommandHarness& h, const char* db, size_t n, const char* prefix, bool expiring = false) {
  ASSERT_EQ(h.Run({"SELECT", db}), test::kOk);
  for (size_t i = 0; i < n; ++i) {
    const std::string k = prefix + std::to_string(i);
    if (expiring) {
      ASSERT_EQ(h.Run({"SET", k, "v", "PX", "1000"}), test::kOk);
    } else {
      ASSERT_EQ(h.Run({"SET", k, "v"}), test::kOk);
    }
  }
}

// Loops CountKeysChunk(700) to done, summing the per-db counts.
Counts CountAll(CommandHarness& h, int64_t at_ms, size_t* chunks) {
  Counts sum{};
  std::string after;
  *chunks = 0;
  for (bool done = false; !done;) {
    CountChunk c;
    const Status st = h.services.engine().Read(
        [&](ReadView& v, int64_t) { return CountKeysChunk(v, after, 700, at_ms, nullptr, &c); });
    EXPECT_TRUE(st.ok()) << st.ToString();
    if (!st.ok() || ++*chunks > 100) break;
    for (size_t i = 0; i < sum.size(); ++i) sum[i] += c.counts[i];
    after = c.last_key;
    done = c.done;
  }
  return sum;
}

TEST(CountKeysChunk, ResumesAndSumsPerDb) {
  CommandHarness h;
  Fill(h, "0", 2900, "a");
  Fill(h, "0", 100, "x", /*expiring=*/true);
  Fill(h, "3", 500, "b");
  h.clock().Advance(5000);  // the 100 "x" keys are now logically expired
  size_t chunks = 0;
  Counts live = CountAll(h, h.clock().NowMs(), &chunks);
  EXPECT_GE(chunks, 5u);  // 3500 stored entries / 700
  Counts expect_live{};
  expect_live[0] = 2900;
  expect_live[3] = 500;
  EXPECT_EQ(live, expect_live);
  Counts stored = CountAll(h, kCountStoredKeys, &chunks);
  Counts expect_stored{};
  expect_stored[0] = 3000;  // expired keys are still stored
  expect_stored[3] = 500;
  EXPECT_EQ(stored, expect_stored);
}

TEST(CountKeysChunk, EmptyStoreIsDoneAtOnce) {
  CommandHarness h;
  CountChunk c;
  ASSERT_TRUE(
      h.services.engine()
          .Read([&](ReadView& v, int64_t now) { return CountKeysChunk(v, {}, 700, now, nullptr, &c); })
          .ok());
  EXPECT_TRUE(c.done);
  EXPECT_EQ(c.counts, Counts{});
}

TEST(CountKeysChunk, StopsWhenCancelled) {
  CommandHarness h;
  Fill(h, "0", 3000, "a");
  const std::atomic<bool> cancel{true};
  CountChunk c;
  const Status st = h.services.engine().Read(
      [&](ReadView& v, int64_t now) { return CountKeysChunk(v, {}, 5000, now, &cancel, &c); });
  EXPECT_TRUE(IsScanCancelled(st)) << st.ToString();
}

}  // namespace
}  // namespace larderkv
