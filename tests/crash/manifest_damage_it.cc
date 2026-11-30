// A byte damaged in the middle of the storage engine's MANIFEST must not hide or delete what the rest of the
// log named: the engine keeps what it could still read and adopts the other tables from disk.
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "storage/column_family.h"
#include "support/it_helpers.h"
#include "support/test_server.h"

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

namespace larderkv::test {
namespace {

// TidesDB's log framing: a file header, then blocks of u32 size, u32 checksum, payload, 8-byte footer.
constexpr size_t kFileHeader = 8;
constexpr size_t kBlockHeader = 8;
constexpr size_t kBlockFooter = 8;

constexpr int kRounds = 8;
constexpr int kKeysPerRound = 100;
constexpr size_t kValueSize = 2048;  // rounds fill the 1 MiB memtable several times over

struct Block {
  size_t at;
  size_t size;
};

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::vector<Block> ParseBlocks(const std::string& log) {
  std::vector<Block> blocks;
  for (size_t at = kFileHeader; at + kBlockHeader + kBlockFooter <= log.size();) {
    uint32_t payload = 0;
    std::memcpy(&payload, log.data() + at, sizeof(payload));  // little-endian, as every supported host is
    const size_t size = kBlockHeader + payload + kBlockFooter;
    if (payload == 0 || at + size > log.size()) break;
    blocks.push_back({at, size});
    at += size;
  }
  return blocks;
}

std::filesystem::path ManifestPath(const std::string& dir) {
  for (const auto& e : std::filesystem::recursive_directory_iterator(dir)) {
    if (e.path().filename() == "MANIFEST") return e.path();
  }
  return {};
}

// The first block past every record that names a column family, so a damage from there on loses no name.
size_t FirstBlockPastNames(const std::string& log, const std::vector<Block>& blocks) {
  size_t first = 0;
  for (size_t b = 0; b < blocks.size(); ++b) {
    const std::string_view bytes(log.data() + blocks[b].at, blocks[b].size);
    for (const ColumnFamily cf : kAllColumnFamilies) {
      if (bytes.find(ColumnFamilyName(cf)) != std::string_view::npos) first = b + 1;
    }
  }
  return first;
}

void FlipByte(const std::filesystem::path& path, size_t at) {
  std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
  f.seekg(static_cast<std::streamoff>(at));
  const char flipped = static_cast<char>(f.get() ^ 0xff);
  f.seekp(static_cast<std::streamoff>(at));
  f.put(flipped);
}

// The column family ids that key logs on disk belong to (<family>.<table>.klog). Merges replace tables, so
// the files themselves differ from one start to the next, but none leaves a family without any.
std::set<std::string> FamiliesOnDisk(const std::filesystem::path& dir) {
  std::set<std::string> families;
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    const std::string name = e.path().filename().string();
    if (e.path().extension() == ".klog") families.insert(name.substr(0, name.find('.')));
  }
  return families;
}

// Recovery flushes the log, which may give another family its first table, so more families is no fault.
void ExpectKept(const std::filesystem::path& dir, const std::set<std::string>& families) {
  const std::set<std::string> now = FamiliesOnDisk(dir);
  for (const std::string& family : families) EXPECT_EQ(now.count(family), 1u) << "family " << family;
}

// Strings, a hash and a sorted set per key, so several families get tables.
void Load(RespClient& c) {
  const std::string value(kValueSize, 'x');
  for (int r = 0; r < kRounds; ++r) {
    for (int k = 0; k < kKeysPerRound; ++k) {
      const std::string id = std::to_string(r) + ":" + std::to_string(k);
      ASSERT_EQ(c.Command({"SET", "s:" + id, value + id}).str, "OK");
      ASSERT_EQ(c.Command({"HSET", "h:" + id, "f", value + id}).integer, 1);
      ASSERT_EQ(c.Command({"ZADD", "z:" + id, std::to_string(k), "m" + id}).integer, 1);
    }
    ASSERT_EQ(c.Command({"DEL", "s:" + std::to_string(r) + ":0"}).integer, 1);
  }
}

void ExpectEverythingServed(TestServer& srv, const std::string& when) {
  auto c = srv.Connect();
  ASSERT_NE(c, nullptr);
  const std::string value(kValueSize, 'x');
  int missing = 0;
  for (int r = 0; r < kRounds; ++r) {
    for (int k = 0; k < kKeysPerRound; ++k) {
      const std::string id = std::to_string(r) + ":" + std::to_string(k);
      const std::string expected = k == 0 ? "" : value + id;
      if (c->Command({"GET", "s:" + id}).str != expected) ++missing;
      if (c->Command({"HGET", "h:" + id, "f"}).str != value + id) ++missing;
      if (c->Command({"ZSCORE", "z:" + id, "m" + id}).str != std::to_string(k)) ++missing;
    }
  }
  EXPECT_EQ(missing, 0) << when << ": wrong of " << kRounds * kKeysPerRound * 3;
  EXPECT_EQ(c->Command({"DBSIZE"}).integer, kRounds * (kKeysPerRound * 3 - 1)) << when;
}

void RunDamagedManifest(bool clean_stop) {
  TempDir dir("larderkv-manifest");
  const std::vector<std::string> args = {"--sync-mode", "interval", "--memtable-size", "1mb"};
  TestServer srv(LARDERKV_SERVER_BIN, {.extra_args = args, .dir = dir.str()});
  {
    auto c = srv.Connect();
    ASSERT_NE(c, nullptr);
    Load(*c);
    if (::testing::Test::HasFatalFailure()) return;
  }
  if (clean_stop) {
    ASSERT_EQ(srv.Terminate(), 0);
  } else {
    srv.Kill9();
  }

  const std::filesystem::path manifest = ManifestPath(dir.str());
  ASSERT_FALSE(manifest.empty());
  const std::string log = ReadFile(manifest);
  const std::vector<Block> blocks = ParseBlocks(log);
  const size_t named = FirstBlockPastNames(log, blocks);
  ASSERT_GT(named, 0u);
  // valid blocks must follow the damaged one, or it is a torn tail
  ASSERT_LT(named + 1, blocks.size()) << blocks.size() << " blocks";
  FlipByte(manifest, blocks[named].at + kBlockHeader);
  const std::set<std::string> families = FamiliesOnDisk(manifest.parent_path());
  ASSERT_GT(families.size(), 1u);

  srv.Restart();
  EXPECT_NE(srv.StderrSinceStart().find("manifest was damaged"), std::string::npos)
      << "the damage was not met, so nothing was tested";
  ExpectEverythingServed(srv, "first restart");
  ExpectKept(manifest.parent_path(), families);
  ASSERT_EQ(srv.Terminate(), 0);
  srv.Restart();
  ExpectEverythingServed(srv, "second restart");
  ExpectKept(manifest.parent_path(), families);
}

TEST(ManifestDamage, EveryKeyIsServedAfterKill9) { RunDamagedManifest(false); }

TEST(ManifestDamage, EveryKeyIsServedAfterACleanStop) { RunDamagedManifest(true); }

}  // namespace
}  // namespace larderkv::test
