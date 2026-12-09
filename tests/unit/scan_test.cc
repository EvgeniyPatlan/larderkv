#include "types/scan.h"

#include <gtest/gtest.h>

#include <atomic>
#include <string>
#include <vector>

#include "exec/engine.h"
#include "exec/scan_barrier.h"
#include "support/command_harness.h"

namespace larderkv {
namespace {

using test::CommandHarness;

void Fill(CommandHarness& h, size_t n) {
  for (size_t i = 0; i < n; ++i) ASSERT_EQ(h.Run({"SET", "k" + std::to_string(i), "v"}), test::kOk);
}

TEST(ScanCancelled, StatusIsRecognisedAndOtherInternalErrorsAreNot) {
  EXPECT_TRUE(IsScanCancelled(ScanCancelledStatus()));
  EXPECT_TRUE(IsScanCancelled(Status::Internal(std::string(kScanCancelled))));
  EXPECT_FALSE(IsScanCancelled(Status::Internal("scan view inside a batch")));
  EXPECT_FALSE(IsScanCancelled(Status::Ok()));
}

TEST(MatchingKeys, StopsWhenCancelled) {
  CommandHarness h;
  Fill(h, 5000);
  const std::atomic<bool> cancel{true};
  std::vector<std::string> keys;
  const Status st = h.services.engine().Read(
      [&](ReadView& v, int64_t now) { return MatchingKeys(v, 0, "*", now, &keys, &cancel); });
  EXPECT_TRUE(IsScanCancelled(st)) << st.ToString();
}

TEST(MatchingKeys, UnsetFlagListsEverything) {
  CommandHarness h;
  Fill(h, 2500);
  const std::atomic<bool> cancel{false};
  std::vector<std::string> keys;
  const Status st = h.services.engine().Read(
      [&](ReadView& v, int64_t now) { return MatchingKeys(v, 0, "*", now, &keys, &cancel); });
  EXPECT_TRUE(st.ok()) << st.ToString();
  EXPECT_EQ(keys.size(), 2500u);
}

}  // namespace
}  // namespace larderkv
