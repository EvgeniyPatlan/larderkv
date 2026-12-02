#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <vector>

#include "support/it_helpers.h"
#include "support/temp_dir.h"
#include "support/test_server.h"

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

// What a power loss can leave of the files a running server writes, made by hand while the server is down.
namespace larderkv::test {
namespace {

namespace fs = std::filesystem;

constexpr int kKeys = 40;
constexpr uintmax_t kZeroSegmentBytes = 64ull * 1024 * 1024;  // what the first append preallocates

std::string Big(const std::string& tag) {
  std::string v;
  while (v.size() < 3000) v += tag + "|";
  return v;
}

std::string Key(int i) { return "big" + std::to_string(i); }

// TidesDB names a value log segment by its number, 12 digits, in the database directory.
fs::path NextSegment(const fs::path& db) {
  static const std::regex kSegment(R"(^(\d{12})\.vlog$)");
  uint64_t highest = 0;
  bool found = false;
  for (const auto& e : fs::directory_iterator(db)) {
    std::smatch m;
    const std::string name = e.path().filename().string();
    if (!std::regex_match(name, m, kSegment)) continue;
    highest = std::max<uint64_t>(highest, std::stoull(m[1].str()));
    found = true;
  }
  EXPECT_TRUE(found) << "no value log segment in " << db;
  char name[32];
  std::snprintf(name, sizeof(name), "%012llu.vlog", static_cast<unsigned long long>(highest + 1));
  return db / name;
}

// Under sync-mode interval a new value log segment's header was only in the page cache when its first append
// preallocated 64 MiB, so a power loss could keep the size and lose the header: a segment of zeros, which
// refused every later start. Such a segment held nothing that reached the disk, so the start empties it, says
// so, and serves every key.
TEST(StoragePowerLossIT, AValueLogSegmentOfZerosDoesNotStopTheStart) {
  TempDir dir{"larderkv-zero-segment"};
  const std::vector<std::string> args = {"--sync-mode", "interval"};
  {
    TestServer s(LARDERKV_SERVER_BIN, {.extra_args = args, .dir = dir.str()});
    auto c = s.Connect();
    ASSERT_NE(c, nullptr);
    for (int i = 0; i < kKeys; ++i) ASSERT_EQ(c->Command({"SET", Key(i), Big(Key(i))}).str, "OK");
    ASSERT_EQ(s.Terminate(), 0);
  }
  const fs::path zeros = NextSegment(dir.path() / "db");
  { std::ofstream create(zeros, std::ios::binary); }
  fs::resize_file(zeros, kZeroSegmentBytes);

  TestServer s(LARDERKV_SERVER_BIN, {.extra_args = args, .dir = dir.str()});
  auto c = s.Connect();
  ASSERT_NE(c, nullptr) << s.StderrSinceStart();
  EXPECT_NE(s.StderrSinceStart().find("read as zeros"), std::string::npos) << s.StderrSinceStart();
  for (int i = 0; i < kKeys; ++i) EXPECT_EQ(c->Command({"GET", Key(i)}).str, Big(Key(i))) << Key(i);
  ASSERT_EQ(c->Command({"SET", "after", Big("after")}).str, "OK");
  s.Restart();
  c = s.Connect();
  ASSERT_NE(c, nullptr);
  for (int i = 0; i < kKeys; ++i) EXPECT_EQ(c->Command({"GET", Key(i)}).str, Big(Key(i))) << Key(i);
  EXPECT_EQ(c->Command({"GET", "after"}).str, Big("after"));
}

}  // namespace
}  // namespace larderkv::test
