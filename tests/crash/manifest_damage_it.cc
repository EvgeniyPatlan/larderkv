// A byte damaged in the middle of the storage engine's MANIFEST must not hide or delete what the rest of the
// log named: the engine keeps what it could still read and adopts the other tables from disk. Damage that
// takes a column family's name with it stops the start instead, with every file as it was.
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "storage/column_family.h"
#include "support/it_helpers.h"
#include "support/test_server.h"

extern "C" {
#include <db.h>
}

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
  std::string bytes(std::filesystem::file_size(path), '\0');  // a log is preallocated, so this can be large
  std::ifstream(path, std::ios::binary).read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  return bytes;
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
  EXPECT_EQ(c->Command({"DBSIZE", "FRESH"}).integer, kRounds * (kKeysPerRound * 3 - 1)) << when;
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

// Everything that would show a file was written to, replaced, added or removed.
using DirImage = std::map<std::string, std::pair<std::filesystem::file_time_type, std::string>>;

DirImage ReadDir(const std::filesystem::path& dir) {
  DirImage image;
  for (const auto& e : std::filesystem::recursive_directory_iterator(dir)) {
    if (!e.is_regular_file()) continue;
    image[e.path().string()] = {e.last_write_time(), ReadFile(e.path())};
  }
  return image;
}

void ExpectUnchanged(const DirImage& before, const std::filesystem::path& dir, const std::string& when) {
  const DirImage after = ReadDir(dir);
  for (const auto& [name, file] : before) {
    const auto it = after.find(name);
    EXPECT_TRUE(it != after.end() && it->second == file) << when << ": " << name << " changed";
  }
  for (const auto& [name, file] : after)
    EXPECT_EQ(before.count(name), 1u) << when << ": " << name << " is new";
}

// The replication log is written from the first write on, so it has data like every other family.
const std::vector<std::string> kLostNameArgs = {"--sync-mode", "interval", "--repl-backlog-lazy", "no"};

// Starts the server `starts` times, as a supervisor would: each exits with the storage code, says what
// happened and leaves every file as it was.
void ExpectRefused(const std::string& dir, const std::string& when, int starts = 2) {
  const DirImage before = ReadDir(dir);
  for (int start = 0; start < starts; ++start) {
    TestServer srv(LARDERKV_SERVER_BIN, {.extra_args = kLostNameArgs, .dir = dir, .wait_ready = false});
    EXPECT_EQ(srv.Wait(), 2) << when;
    const std::string log = srv.Stderr();
    EXPECT_NE(log.find("cannot start: "), std::string::npos) << when << "\n" << log;
    EXPECT_NE(log.find("the MANIFEST is damaged, cut short, empty or missing"), std::string::npos)
        << when << "\n"
        << log;
    EXPECT_NE(log.find("Nothing was changed"), std::string::npos) << when;
    EXPECT_NE(log.find("kept in " + dir), std::string::npos) << when;
    ExpectUnchanged(before, dir, when);
  }
}

// Where the data is. A restart flushes what the log held, so a stop after it leaves a table of every family.
// Under kill -9 the first collection tells: it takes a lease of object ids, which a checkpoint makes durable,
// so before it nothing is in a table, and after it what came before is.
enum class Held { kTables, kLogOfSomeFamilies, kLogOnly };

// Something in every family: strings, hashes and sorted sets, a TTL, the replication log, the server's own
// records. Without collections there are none of the two families that hold their elements.
void LoadEveryFamily(const std::string& dir, Held held) {
  TestServer srv(LARDERKV_SERVER_BIN, {.extra_args = kLostNameArgs, .dir = dir});
  auto c = srv.Connect();
  ASSERT_NE(c, nullptr);
  ASSERT_EQ(c->Command({"SET", "ttl", "v", "EX", "100000"}).str, "OK");
  if (held != Held::kLogOnly) {
    ASSERT_EQ(c->Command({"HSET", "hash", "f", "v"}).integer, 1);
    ASSERT_EQ(c->Command({"ZADD", "zset", "1", "m"}).integer, 1);
  }
  if (held != Held::kTables) return srv.Kill9();
  srv.Restart();
  ASSERT_EQ(srv.Terminate(), 0);
}

void ExpectEveryFamilyServed(const std::string& dir, Held held, const std::string& when) {
  TestServer srv(LARDERKV_SERVER_BIN, {.extra_args = kLostNameArgs, .dir = dir});
  auto c = srv.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"GET", "ttl"}).str, "v") << when;
  EXPECT_GT(c->Command({"TTL", "ttl"}).integer, 0) << when;
  if (held != Held::kLogOnly) {
    EXPECT_EQ(c->Command({"HGET", "hash", "f"}).str, "v") << when;
    EXPECT_EQ(c->Command({"ZRANGEBYSCORE", "zset", "1", "1"}).elements.size(), 1u) << when;
  }
  EXPECT_EQ(srv.StderrSinceStart().find("rebuilt from a damaged MANIFEST"), std::string::npos) << when;
  srv.Kill9();
}

void RunLostNames(Held held) {
  TempDir dir("larderkv-lost-names");
  LoadEveryFamily(dir.str(), held);
  if (::testing::Test::HasFatalFailure()) return;
  const std::filesystem::path manifest = ManifestPath(dir.str());
  ASSERT_FALSE(manifest.empty());
  const std::set<std::string> tables = FamiliesOnDisk(manifest.parent_path());
  EXPECT_EQ(tables.empty(), held == Held::kLogOnly);
  EXPECT_EQ(tables.size() == kColumnFamilyCount, held == Held::kTables) << tables.size();
  const std::string log = ReadFile(manifest);
  const std::vector<Block> blocks = ParseBlocks(log);
  ASSERT_GE(blocks.size(), kColumnFamilyCount);
  ASSERT_EQ(FirstBlockPastNames(log, blocks), kColumnFamilyCount) << "a block for each name";
  for (size_t b = 0; b < kColumnFamilyCount; ++b) {
    FlipByte(manifest, blocks[b].at + kBlockHeader);
    ExpectRefused(dir.str(), "block " + std::to_string(b));
    FlipByte(manifest, blocks[b].at + kBlockHeader);
  }
  // a log that ends early, at a block, inside one, or in zeroes, holds no damage to find
  const auto write = [&manifest](const std::string& bytes) {
    std::ofstream(manifest, std::ios::binary) << bytes;
  };
  for (size_t b = 0; b < kColumnFamilyCount; ++b) {
    const std::string kept = log.substr(0, blocks[b].at);
    const std::string when = std::to_string(b) + " blocks kept, ";
    write(kept);
    ExpectRefused(dir.str(), when + "cut");
    write(log.substr(0, blocks[b].at + kBlockHeader + 2));
    ExpectRefused(dir.str(), when + "cut inside the next");
    write(kept + std::string(log.size() - kept.size(), '\0'));
    ExpectRefused(dir.str(), when + "the rest zeroed");
  }
  write(log);
  FlipByte(manifest, 1);
  ExpectRefused(dir.str(), "header");
  FlipByte(manifest, 1);
  ASSERT_EQ(ReadFile(manifest), log);

  const std::filesystem::path kept = dir.path() / "MANIFEST.kept";
  std::filesystem::rename(manifest, kept);
  ExpectRefused(dir.str(), "absent", 5);
  std::ofstream(manifest, std::ios::binary).close();
  ExpectRefused(dir.str(), "empty");
  std::filesystem::rename(kept, manifest);

  // what was refused is all there once the MANIFEST is back
  ExpectEveryFamilyServed(dir.str(), held, "restored");
}

TEST(ManifestDamage, ALostNameStopsTheStart) { RunLostNames(Held::kTables); }

TEST(ManifestDamage, ALostNameStopsTheStartWithSomeFamiliesOnlyInTheLog) {
  RunLostNames(Held::kLogOfSomeFamilies);
}

TEST(ManifestDamage, ALostNameStopsTheStartWithDataOnlyInTheLog) { RunLostNames(Held::kLogOnly); }

TEST(ManifestDamage, AnEmptyDirectoryStarts) {
  TempDir dir("larderkv-lost-names");
  std::filesystem::create_directories(dir.path() / "db");
  TestServer srv(LARDERKV_SERVER_BIN, {.extra_args = kLostNameArgs, .dir = dir.str()});
  auto c = srv.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"DBSIZE", "FRESH"}).integer, 0);
  EXPECT_EQ(srv.Terminate(), 0);
}

// What a build without the refusal does to such a directory, and what this one then says: the families are
// under made-up names in a MANIFEST that is whole, LarderKV's own are made anew, and the data stays.
TEST(ManifestDamage, AStoreRebuiltByAnOlderBuildStartsAndSaysSo) {
  TempDir dir("larderkv-lost-names");
  LoadEveryFamily(dir.str(), Held::kTables);
  if (::testing::Test::HasFatalFailure()) return;
  const std::filesystem::path manifest = ManifestPath(dir.str());
  FlipByte(manifest, 1);
  ExpectRefused(dir.str(), "before the older build");
  std::string path = manifest.parent_path().string();
  const auto unnamed_with_data = [&path] {
    tidesdb_config_t cfg = tidesdb_default_config();
    cfg.db_path = path.data();
    tidesdb_t* db = nullptr;
    EXPECT_EQ(tidesdb_open(&cfg, &db), TDB_SUCCESS);
    int found = 0;
    for (int id = 0; db != nullptr && id < static_cast<int>(kColumnFamilyCount); ++id) {
      tidesdb_column_family_t* cf =
          tidesdb_get_column_family(db, ("cf_000000000" + std::to_string(id)).c_str());
      tidesdb_cf_stats_t st{};
      if (cf != nullptr && tidesdb_get_cf_stats(cf, &st) == TDB_SUCCESS && st.total_keys > 0) ++found;
    }
    if (db != nullptr) {
      EXPECT_EQ(tidesdb_close(db), TDB_SUCCESS);
    }
    return found;
  };
  EXPECT_GT(unnamed_with_data(), 0);
  const int held = unnamed_with_data();
  for (int start = 0; start < 2; ++start) {
    TestServer srv(LARDERKV_SERVER_BIN, {.extra_args = kLostNameArgs, .dir = dir.str()});
    auto c = srv.Connect();
    ASSERT_NE(c, nullptr);
    EXPECT_NE(srv.StderrSinceStart().find("rebuilt from a damaged MANIFEST"), std::string::npos);
    EXPECT_NE(srv.StderrSinceStart().find("cf_0000000000"), std::string::npos);
    EXPECT_EQ(c->Command({"GET", "ttl"}).type, RespValue::Type::kNull);
    EXPECT_EQ(srv.Terminate(), 0);
  }
  EXPECT_EQ(unnamed_with_data(), held);
}

}  // namespace
}  // namespace larderkv::test
