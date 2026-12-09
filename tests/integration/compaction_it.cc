#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <random>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#include "support/test_server.h"

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

namespace larderkv::test {
namespace {

int64_t Info(RespClient& c, const std::string& field) {
  const std::string info = c.Command({"INFO", "persistence"}).str;
  const size_t at = info.find(field + ":");
  return at == std::string::npos ? -1 : std::stoll(info.substr(at + field.size() + 1));
}

int64_t WaitAtLeast(RespClient& c, const std::string& field, int64_t want) {
  int64_t v = Info(c, field);
  for (int i = 0; i < 200 && v < want; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    v = Info(c, field);
  }
  return v;
}

TEST(CompactionIT, CollectionDeletesAndFlushDbCompactInTheBackground) {
  TestServer s(LARDERKV_SERVER_BIN, {.extra_args = {"--compaction-collection-deletes", "3"}});
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(Info(*c, "background_compactions"), 0);
  constexpr int kFields = 500;
  std::vector<std::string> hset = {"HSET", ""};
  for (int i = 0; i < kFields; ++i) {
    hset.push_back("f" + std::to_string(i));
    hset.push_back("v");
  }
  for (const char* k : {"h1", "h2", "h3"}) {
    hset[1] = k;
    EXPECT_EQ(c->Command(hset).integer, kFields);
    EXPECT_EQ(c->Command({"DEL", k}).integer, 1);
  }
  EXPECT_GE(WaitAtLeast(*c, "background_compactions", 2), 2);  // whole subkey + zscore CFs
  EXPECT_LE(Info(*c, "sstable_keys"), 20);                     // the 1500 deleted fields are physically gone
  const int64_t before = Info(*c, "background_compactions");
  EXPECT_EQ(c->Command({"SET", "k", "v"}).str, "OK");
  EXPECT_EQ(c->Command({"FLUSHDB"}).str, "OK");
  EXPECT_GE(WaitAtLeast(*c, "background_compactions", before + 4), before + 4);  // 4 keyspace CFs
  EXPECT_EQ(Info(*c, "background_compaction_failures"), 0);
  EXPECT_EQ(c->Command({"CONFIG", "SET", "compaction-collection-deletes", "0"}).str, "OK");
}

// Pipelined SETs of key0..key<n-1> in the selected db.
void FillDb(RespClient& c, int n) {
  constexpr int kBatch = 1000;
  for (int i = 0; i < n; i += kBatch) {
    std::string batch;
    for (int j = i; j < i + kBatch && j < n; ++j)
      batch += EncodeCommand({"SET", "key" + std::to_string(j), "x"});
    ASSERT_TRUE(c.SendRaw(batch));
    for (int j = i; j < i + kBatch && j < n; ++j) {
      auto reply = c.Read();
      if (!reply.has_value()) FAIL() << "no reply to SET";
      ASSERT_EQ(reply->str, "OK");
    }
  }
}

// Waits for the background compactions an empty FLUSHDB triggers, whose checkpoint flushes the memtable.
void FlushToSstables(RespClient& c, const std::string& db) {
  const int64_t before = Info(c, "background_compactions");
  EXPECT_EQ(c.Command({"SELECT", "9"}).str, "OK");
  EXPECT_EQ(c.Command({"FLUSHDB"}).str, "OK");
  EXPECT_GE(WaitAtLeast(c, "background_compactions", before + 4), before + 4);
  EXPECT_EQ(c.Command({"SELECT", db}).str, "OK");
}

int64_t WaitAtMost(RespClient& c, const std::string& field, int64_t want) {
  int64_t v = Info(c, field);
  for (int i = 0; i < 200 && v > want; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    v = Info(c, field);
  }
  return v;
}

TEST(CompactionIT, FlushDbPhysicallyReclaimsThatDbsKeys) {
  constexpr int kDead = 60000;  // several 1 MiB memtables' worth
  TestServer s(LARDERKV_SERVER_BIN, {.extra_args = {"--memtable-size", "1mb"}});
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"SET", "live0", "v"}).str, "OK");
  EXPECT_EQ(c->Command({"SELECT", "3"}).str, "OK");
  EXPECT_EQ(c->Command({"SET", "live3", "v"}).str, "OK");
  EXPECT_EQ(c->Command({"SELECT", "2"}).str, "OK");
  FillDb(*c, kDead);
  FlushToSstables(*c, "2");
  ASSERT_GE(Info(*c, "sstable_keys"), kDead);
  EXPECT_EQ(c->Command({"FLUSHDB"}).str, "OK");
  // Only the two live keys and a few system records stay on disk once compaction has run.
  EXPECT_LE(WaitAtMost(*c, "sstable_keys", 20), 20);
  EXPECT_EQ(c->Command({"DBSIZE", "FRESH"}).integer, 0);
  EXPECT_EQ(c->Command({"SELECT", "3"}).str, "OK");
  EXPECT_EQ(c->Command({"GET", "live3"}).str, "v");
  EXPECT_EQ(c->Command({"SELECT", "0"}).str, "OK");
  EXPECT_EQ(c->Command({"GET", "live0"}).str, "v");
  EXPECT_EQ(Info(*c, "background_compaction_failures"), 0);
}

std::string InfoStr(RespClient& c, const std::string& field) {
  const std::string info = c.Command({"INFO", "persistence"}).str;
  const size_t at = info.find(field + ":");
  if (at == std::string::npos) return "";
  const size_t end = info.find("\r\n", at);
  return info.substr(at + field.size() + 1, end - at - field.size() - 1);
}

// Levels of the meta CF that hold tables ("L1=0/0,L2=1/..."), as their highest number.
int DeepestMetaLevel(RespClient& c) {
  const std::string levels = InfoStr(c, "cf_meta_levels");
  int deepest = 0;
  const std::regex level("L(\\d+)=(\\d+)/");
  for (std::sregex_iterator it(levels.begin(), levels.end(), level), end; it != end; ++it) {
    if ((*it)[2] != "0") deepest = std::max(deepest, std::stoi((*it)[1]));
  }
  return deepest;
}

// Pipelined SETs of `prefix`<i> for i in [from, to), 400 bytes that do not compress.
void FillLarge(RespClient& c, const std::string& prefix, int from, int to) {
  constexpr int kBatch = 500;
  std::mt19937_64 rng(static_cast<uint64_t>(from) + 1);
  for (int i = from; i < to; i += kBatch) {
    std::string batch;
    const int end = std::min(i + kBatch, to);
    for (int j = i; j < end; ++j) {
      std::string value(400, '\0');
      for (char& ch : value) ch = static_cast<char>(rng());
      batch += EncodeCommand({"SET", prefix + std::to_string(j), value});
    }
    ASSERT_TRUE(c.SendRaw(batch));
    for (int j = i; j < end; ++j) {
      auto reply = c.Read();
      ASSERT_TRUE(reply.has_value()) << "no reply to SET";
      ASSERT_EQ(reply->str, "OK");
    }
  }
}

// How many of every 50th key of the flushed db answer, and its DBSIZE: both 0.
void ExpectFlushed(RespClient& c, int keys, const std::string& when) {
  EXPECT_EQ(c.Command({"SELECT", "1"}).str, "OK");
  std::vector<std::string> exists = {"EXISTS"};
  for (int i = 0; i < keys; i += 50) exists.push_back("k" + std::to_string(i));
  EXPECT_EQ(c.Command(exists).integer, 0) << when;
  EXPECT_EQ(c.Command({"DBSIZE", "FRESH"}).integer, 0) << when;
  EXPECT_EQ(c.Command({"SELECT", "0"}).str, "OK");
}

// A merge into a level above the deepest, divided over the default compaction threads, has to hand
// FLUSHDB's range delete on: the deepest level still holds the keys it deleted.
TEST(CompactionIT, FlushedDbStaysEmptyThroughSplitMerges) {
  constexpr int kMaxKeys = 80000;
  constexpr int kStep = 10000;
  constexpr int kRounds = 6;
  TestServer s(LARDERKV_SERVER_BIN, {.extra_args = {"--memtable-size", "1mb"}});
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  int keys = 0;
  while (keys < kMaxKeys && (keys < 2 * kStep || DeepestMetaLevel(*c) < 3)) {
    for (const char* db : {"1", "2"}) {
      ASSERT_EQ(c->Command({"SELECT", db}).str, "OK");
      FillLarge(*c, "k", keys, keys + kStep);
    }
    keys += kStep;
  }
  // The fill can end ahead of the merge into L3, which then follows on its own.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (DeepestMetaLevel(*c) < 3 && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  ASSERT_GE(DeepestMetaLevel(*c), 3) << InfoStr(*c, "cf_meta_levels");
  EXPECT_EQ(c->Command({"SELECT", "1"}).str, "OK");
  ASSERT_EQ(c->Command({"DBSIZE", "FRESH"}).integer, keys);

  ASSERT_EQ(c->Command({"FLUSHDB"}).str, "OK");
  for (int round = 0; round < kRounds; ++round) {
    EXPECT_EQ(c->Command({"SELECT", "0"}).str, "OK");
    FillLarge(*c, "other", round * 3000, (round + 1) * 3000);
    ExpectFlushed(*c, keys, "round " + std::to_string(round) + " " + InfoStr(*c, "cf_meta_levels"));
    if (HasFailure()) return;
  }
  EXPECT_EQ(c->Command({"SELECT", "2"}).str, "OK");
  EXPECT_EQ(c->Command({"DBSIZE", "FRESH"}).integer, keys);

  s.Restart();
  c = s.Connect();
  ASSERT_NE(c, nullptr);
  ExpectFlushed(*c, keys, "after a restart");
  EXPECT_EQ(c->Command({"DBSIZE", "FRESH"}).integer, kRounds * 3000);
}

TEST(CompactionIT, InfoReportsCompactionBytes) {
  TestServer s(LARDERKV_SERVER_BIN,
               {.extra_args = {"--memtable-size", "1mb", "--compaction-collection-deletes", "3"}});
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  constexpr int kFields = 3000;
  std::vector<std::string> hset = {"HSET", "keep"};
  for (int i = 0; i < kFields; ++i) {
    hset.push_back("f" + std::to_string(i));
    hset.push_back(std::string(100, 'v'));
  }
  EXPECT_EQ(c->Command(hset).integer, kFields);
  for (const char* k : {"h1", "h2", "h3"}) {
    hset[1] = k;
    EXPECT_EQ(c->Command(hset).integer, kFields);
    EXPECT_EQ(c->Command({"DEL", k}).integer, 1);
  }
  EXPECT_GE(WaitAtLeast(*c, "background_compactions", 2), 2);
  EXPECT_EQ(c->Command({"SELECT", "9"}).str, "OK");
  EXPECT_EQ(c->Command({"FLUSHDB"}).str, "OK");  // checkpoint flush of every memtable
  EXPECT_GT(WaitAtLeast(*c, "cf_subkey_flush_bytes_written", 1), 0);
  EXPECT_GT(Info(*c, "cf_subkey_compaction_bytes_written"), 0);
  EXPECT_GT(Info(*c, "cf_subkey_compaction_bytes_read"), 0);
  EXPECT_GT(Info(*c, "cf_subkey_user_bytes_written"), 0);
  for (const char* name : {"meta", "zscore", "expire", "replog", "sys"})
    EXPECT_GE(Info(*c, std::string("cf_") + name + "_flush_bytes_written"), 0) << name;
  EXPECT_TRUE(std::regex_match(InfoStr(*c, "cf_subkey_levels"), std::regex(R"(L1=\d+/\d+(,L\d+=\d+/\d+)*)")))
      << InfoStr(*c, "cf_subkey_levels");
  // The engine's background scheduler ticks claim every idle family, and what they did is reported per
  // family.
  EXPECT_GE(WaitAtLeast(*c, "cf_subkey_sched_claims", 1), 1);
  EXPECT_GE(Info(*c, "cf_subkey_sched_jobs_queued"), Info(*c, "cf_subkey_sched_jobs_started"));
  EXPECT_GE(Info(*c, "cf_subkey_sched_jobs_started"), Info(*c, "cf_subkey_sched_jobs_finished"));
  EXPECT_LE(Info(*c, "cf_meta_sched_compacting"), 1);
  EXPECT_LE(Info(*c, "storage_vlog_gc_active"), 1);
  // Rewrites out of draining value-log segments are reported, and every one is an append.
  EXPECT_GE(Info(*c, "storage_vlog_bytes_written"), Info(*c, "storage_vlog_respill_bytes"));
  EXPECT_GE(Info(*c, "storage_vlog_respill_values"), 0);
  EXPECT_GE(Info(*c, "storage_vlog_respill_us"), 0);
  EXPECT_GE(Info(*c, "storage_vlog_respill_read_us"), 0);
  EXPECT_GE(Info(*c, "storage_vlog_respill_append_us"), 0);
  EXPECT_GE(Info(*c, "storage_vlog_respill_lock_us"), 0);
  EXPECT_GE(Info(*c, "storage_vlog_segments_drainable"), 0);
  EXPECT_GE(Info(*c, "storage_vlog_drainable_live_bytes"), 0);
  EXPECT_GE(Info(*c, "storage_compaction_pending"), 0);
}

}  // namespace
}  // namespace larderkv::test
