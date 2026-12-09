#include <gtest/gtest.h>

#include <chrono>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "support/it_helpers.h"
#include "support/temp_dir.h"
#include "support/test_server.h"
#include "support/vlog_cut.h"

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

// A key whose value cannot be read: its entry is in a table but the value log lost the bytes it names (the
// tail of the newest segment is cut while the server is down, as a power loss can leave it). Commands that
// replace or remove such a key, or need only that it exists or its type, work; commands that need the value
// answer an error naming the key; none answers a value that is not the key's.
namespace larderkv::test {
namespace {

constexpr int kPlain = 6;    // lp0..lp5: lost strings without a deadline
constexpr int kTtl = 3;      // lt0..lt2: lost strings with a deadline far away
constexpr int kHealthy = 4;  // ok0..ok3: strings the cut does not reach

std::string Big(const std::string& tag) {
  std::string v;
  while (v.size() < 3000) v += tag + "|";
  return v;
}

class LostValueIT : public ::testing::Test {
 protected:
  void SetUp() override {
    const std::vector<std::string> args = {"--sync-mode", "none", "--memtable-size", "1048576"};
    {
      TestServer s(LARDERKV_SERVER_BIN, {.extra_args = args, .dir = dir_.str()});
      auto c = s.Connect();
      ASSERT_NE(c, nullptr);
      for (int i = 0; i < kHealthy; ++i)
        ASSERT_EQ(c->Command({"SET", Key("ok", i), Big(Key("ok", i))}).str, "OK");
      ASSERT_EQ(c->Command({"HSET", "okh", "f", Big("okh")}).integer, 1);
      size_t lost_blocks = 0;
      for (int i = 0; i < kPlain; ++i, ++lost_blocks) {
        ASSERT_EQ(c->Command({"SET", Key("lp", i), Big(Key("lp", i))}).str, "OK");
      }
      for (int i = 0; i < kTtl; ++i, ++lost_blocks) {
        ASSERT_EQ(c->Command({"SET", Key("lt", i), Big(Key("lt", i)), "EX", "100000"}).str, "OK");
      }
      ASSERT_EQ(c->Command({"HSET", "lh", "f", Big("lh"), "g", "small"}).integer, 2);
      ++lost_blocks;
      ASSERT_EQ(c->Command({"RPUSH", "ll", Big("ll"), "x"}).integer, 2);
      ++lost_blocks;
      for (int i = 0; i < 8000; ++i)
        ASSERT_EQ(c->Command({"SET", "f" + std::to_string(i), std::string(200, 'x')}).str, "OK");
      // The keys that fall due while the restarted server runs are written last, with a deadline counted
      // from now, so how long the writes above took does not matter. They must still be there, readable,
      // when the server stops: a first server that reaped them would leave nothing to be lost or reaped.
      for (int i = 0; i < 2; ++i, ++lost_blocks) {  // lost, and due after the restart
        ASSERT_EQ(c->Command({"SET", Key("le", i), Big(Key("le", i)), "PX", "10000"}).str, "OK");
      }
      ASSERT_EQ(c->Command({"SET", "xe", "small", "PX", "10000"}).str, "OK");
      ASSERT_EQ(c->Command({"GET", "xe"}).str, "small") << "xe fell due before the server stopped";
      ASSERT_EQ(c->Command({"EXISTS", "le0", "le1"}).integer, 2) << "le fell due before the server stopped";
      ASSERT_EQ(s.Terminate(), 0);
      ASSERT_EQ(CutValueLogTail(dir_.path(), lost_blocks), lost_blocks);
    }
    // The restart runs under full. The keys written after the fillers (le0, le1) are still only in the log,
    // and a start under none or interval takes a log record whose value is gone for the torn end of its log,
    // which would leave them absent; under full a missing value is damage and its key is served as lost, the
    // same as a key whose table names a lost value.
    const std::vector<std::string> restart_args = {"--sync-mode", "full", "--memtable-size", "1048576"};
    server_ = std::make_unique<TestServer>(
        LARDERKV_SERVER_BIN, TestServer::Options{.extra_args = restart_args, .dir = dir_.str()});
    c_ = server_->Connect();
    ASSERT_NE(c_, nullptr);
    // the precondition of the reaper tests: le0 and le1 are lost (an expired readable key would answer nil)
    for (const char* k : {"le0", "le1"}) {
      const RespValue r = c_->Command({"GET", k});
      ASSERT_EQ(r.type, RespValue::Type::kError) << k << ": " << ToDebugString(r);
    }
  }

  static std::string Key(const std::string& p, int i) { return p + std::to_string(i); }

  RespValue Cmd(const std::vector<std::string>& argv) { return c_->Command(argv); }
  int64_t Exists(const std::string& k) { return Cmd({"EXISTS", k}).integer; }

  // The reply is an error that names the key and is not the bare storage error.
  void ExpectLostError(const RespValue& r, const std::string& key, const std::string& what) {
    EXPECT_EQ(r.type, RespValue::Type::kError) << what << ": " << ToDebugString(r);
    EXPECT_NE(r.str.find("'" + key + "'"), std::string::npos) << what << ": " << ToDebugString(r);
    EXPECT_EQ(r.str.find("storage error"), std::string::npos) << what << ": " << ToDebugString(r);
  }

  TempDir dir_{"larderkv-lostvalue"};
  std::unique_ptr<TestServer> server_;
  std::unique_ptr<RespClient> c_;
};

TEST_F(LostValueIT, TheCutLostTheValuesAndNotTheHealthyKeys) {
  for (int i = 0; i < kHealthy; ++i) EXPECT_EQ(Cmd({"GET", Key("ok", i)}).str, Big(Key("ok", i)));
  for (int i = 0; i < kPlain; ++i) ExpectLostError(Cmd({"GET", Key("lp", i)}), Key("lp", i), "GET");
  for (int i = 0; i < kTtl; ++i) ExpectLostError(Cmd({"GET", Key("lt", i)}), Key("lt", i), "GET");
}

TEST_F(LostValueIT, SetReplacesTheValue) {
  EXPECT_EQ(Cmd({"SET", "lp0", "new"}).str, "OK");
  EXPECT_EQ(Cmd({"GET", "lp0"}).str, "new");
  EXPECT_EQ(Cmd({"TTL", "lp0"}).integer, -1);
  EXPECT_EQ(Cmd({"SET", "lt0", "new"}).str, "OK");  // the deadline it had is gone with the value
  EXPECT_EQ(Cmd({"GET", "lt0"}).str, "new");
  EXPECT_EQ(Cmd({"TTL", "lt0"}).integer, -1);
}

TEST_F(LostValueIT, SetOptionsThatNeedOnlyExistence) {
  EXPECT_EQ(Cmd({"SET", "lp0", "new", "NX"}).type, RespValue::Type::kNull);  // it exists
  ExpectLostError(Cmd({"GET", "lp0"}), "lp0", "GET after NX");
  EXPECT_EQ(Cmd({"SET", "lp1", "new", "XX"}).str, "OK");
  EXPECT_EQ(Cmd({"GET", "lp1"}).str, "new");
  EXPECT_EQ(Cmd({"SET", "lp2", "new", "EX", "100"}).str, "OK");
  EXPECT_GT(Cmd({"TTL", "lp2"}).integer, 90);
  EXPECT_EQ(Cmd({"SETEX", "lp3", "100", "new"}).str, "OK");
  EXPECT_EQ(Cmd({"GET", "lp3"}).str, "new");
  EXPECT_EQ(Cmd({"PSETEX", "lp4", "100000", "new"}).str, "OK");
  EXPECT_EQ(Cmd({"GET", "lp4"}).str, "new");
  EXPECT_EQ(Cmd({"SETNX", "lp5", "new"}).integer, 0);
  ExpectLostError(Cmd({"GET", "lp5"}), "lp5", "GET after SETNX");
  EXPECT_EQ(Cmd({"MSET", "lt1", "new", "zz", "1"}).str, "OK");
  EXPECT_EQ(Cmd({"GET", "lt1"}).str, "new");
  EXPECT_EQ(Cmd({"MSETNX", "lt2", "new", "zz2", "1"}).integer, 0);
  EXPECT_EQ(Cmd({"EXISTS", "zz2"}).integer, 0);
}

TEST_F(LostValueIT, SetOptionsThatNeedTheOldValueAnswerAnErrorAndChangeNothing) {
  ExpectLostError(Cmd({"SET", "lp0", "new", "GET"}), "lp0", "SET GET");
  ExpectLostError(Cmd({"SET", "lp0", "new", "KEEPTTL"}), "lp0", "SET KEEPTTL");
  ExpectLostError(Cmd({"GETSET", "lp0", "new"}), "lp0", "GETSET");
  ExpectLostError(Cmd({"GET", "lp0"}), "lp0", "GET after");
  EXPECT_EQ(Exists("lp0"), 1);
}

TEST_F(LostValueIT, DelAndUnlinkRemove) {
  EXPECT_EQ(Cmd({"DEL", "lp0"}).integer, 1);
  EXPECT_EQ(Exists("lp0"), 0);
  EXPECT_EQ(Cmd({"GET", "lp0"}).type, RespValue::Type::kNull);
  EXPECT_EQ(Cmd({"UNLINK", "lp1"}).integer, 1);
  EXPECT_EQ(Cmd({"DEL", "lp2", "ok0", "lt0", "nokey"}).integer, 3);
  EXPECT_EQ(Exists("lt0"), 0);
  EXPECT_EQ(Cmd({"DEL", "lp0"}).integer, 0);
}

TEST_F(LostValueIT, ExistsAndTypeAnswer) {
  EXPECT_EQ(Exists("lp0"), 1);
  EXPECT_EQ(Cmd({"EXISTS", "lp0", "lp0", "ok0", "nokey"}).integer, 3);
  EXPECT_EQ(Cmd({"TYPE", "lp0"}).str, "string");
  EXPECT_EQ(Cmd({"TYPE", "lt0"}).str, "string");
  EXPECT_EQ(Cmd({"TYPE", "nokey"}).str, "none");
}

TEST_F(LostValueIT, ExpireInThePastRemovesAndAFutureDeadlineNeedsTheValue) {
  EXPECT_EQ(Cmd({"EXPIRE", "lp0", "-1"}).integer, 1);
  EXPECT_EQ(Exists("lp0"), 0);
  EXPECT_EQ(Cmd({"PEXPIREAT", "lp1", "1"}).integer, 1);
  EXPECT_EQ(Exists("lp1"), 0);
  ExpectLostError(Cmd({"EXPIRE", "lp2", "100"}), "lp2", "EXPIRE");
  ExpectLostError(Cmd({"PEXPIRE", "lp2", "100000", "NX"}), "lp2", "PEXPIRE NX");
  EXPECT_EQ(Exists("lp2"), 1);
}

TEST_F(LostValueIT, CommandsThatNeedTheValueOrTheDeadlineNameTheKey) {
  const std::vector<std::vector<std::string>> cmds = {
      {"GET", "lp0"},
      {"GETEX", "lp0"},
      {"GETEX", "lp0", "EX", "100"},
      {"GETDEL", "lp0"},
      {"APPEND", "lp0", "x"},
      {"SETRANGE", "lp0", "0", "x"},
      {"GETRANGE", "lp0", "0", "3"},
      {"SUBSTR", "lp0", "0", "3"},
      {"STRLEN", "lp0"},
      {"INCR", "lp0"},
      {"INCRBYFLOAT", "lp0", "1"},
      {"TTL", "lp0"},
      {"PTTL", "lp0"},
      {"EXPIRETIME", "lp0"},
      {"PERSIST", "lp0"},
  };
  for (const auto& cmd : cmds) ExpectLostError(Cmd(cmd), "lp0", cmd[0]);
  ExpectLostError(Cmd({"MGET", "ok0", "lp0"}), "lp0", "MGET");
  ExpectLostError(Cmd({"LCS", "ok0", "lp0"}), "lp0", "LCS");
  EXPECT_EQ(Exists("lp0"), 1);  // none of them changed it
}

TEST_F(LostValueIT, RenameMovesNothingFromALostKeyAndReplacesALostOne) {
  ExpectLostError(Cmd({"RENAME", "lp0", "moved"}), "lp0", "RENAME");
  ExpectLostError(Cmd({"RENAMENX", "lp0", "moved"}), "lp0", "RENAMENX");
  EXPECT_EQ(Exists("lp0"), 1);
  EXPECT_EQ(Exists("moved"), 0);
  EXPECT_EQ(Cmd({"RENAME", "ok0", "lp1"}).str, "OK");  // the lost value is replaced
  EXPECT_EQ(Cmd({"GET", "lp1"}).str, Big("ok0"));
  EXPECT_EQ(Exists("ok0"), 0);
  EXPECT_EQ(Cmd({"RENAMENX", "ok1", "lp2"}).integer, 0);  // it exists
  EXPECT_EQ(Exists("ok1"), 1);
  EXPECT_EQ(Cmd({"RENAME", "lp3", "lp3"}).str, "OK");  // as for any key that exists
  EXPECT_EQ(Exists("lp3"), 1);
}

TEST_F(LostValueIT, AWrongTypeCommandNeedsOnlyTheType) {
  for (const auto& cmd : std::vector<std::vector<std::string>>{{"LPUSH", "lp0", "x"},
                                                               {"HSET", "lp0", "f", "v"},
                                                               {"SADD", "lp0", "x"},
                                                               {"ZADD", "lp0", "1", "x"},
                                                               {"LLEN", "lp0"},
                                                               {"LTRIM", "lp0", "0", "1"},
                                                               {"HGET", "lp0", "f"},
                                                               {"SCARD", "lp0"}}) {
    const RespValue r = Cmd(cmd);
    EXPECT_EQ(r.type, RespValue::Type::kError) << cmd[0];
    EXPECT_EQ(r.str.rfind("WRONGTYPE", 0), 0u) << cmd[0] << ": " << ToDebugString(r);
  }
}

TEST_F(LostValueIT, KeysDbsizeScanAndRandomkeyListIt) {
  const RespValue keys = Cmd({"KEYS", "lp*"});
  ASSERT_EQ(keys.type, RespValue::Type::kArray) << ToDebugString(keys);
  std::set<std::string> got;
  for (const RespValue& k : keys.elements) got.insert(k.str);
  EXPECT_EQ(got.size(), static_cast<size_t>(kPlain));
  const RespValue all = Cmd({"KEYS", "*"});
  ASSERT_EQ(all.type, RespValue::Type::kArray) << ToDebugString(all);
  const RespValue size = Cmd({"DBSIZE", "FRESH"});
  ASSERT_EQ(size.type, RespValue::Type::kInteger) << ToDebugString(size);
  // expired ones (le*, xe) may or may not be reaped yet; the rest is stable
  EXPECT_GE(size.integer, static_cast<int64_t>(all.elements.size()) - 3);
  EXPECT_GE(size.integer, 8000 + kHealthy + kPlain + kTtl + 3);
  for (const char* type : {"string", "hash"}) {
    std::set<std::string> seen;
    std::string cursor = "0";
    do {
      const RespValue r = Cmd({"SCAN", cursor, "COUNT", "100", "TYPE", type});
      ASSERT_EQ(r.type, RespValue::Type::kArray) << ToDebugString(r);
      cursor = r.elements[0].str;
      for (const RespValue& k : r.elements[1].elements) seen.insert(k.str);
    } while (cursor != "0");
    EXPECT_EQ(seen.count("lp0") == 1, std::string(type) == "string") << type;
  }
  for (int i = 0; i < 300; ++i) {
    const RespValue r = Cmd({"RANDOMKEY"});
    ASSERT_NE(r.type, RespValue::Type::kError) << ToDebugString(r);
  }
}

TEST_F(LostValueIT, TheBlindSetFilterIsReadyDespiteALostKey) {
  EXPECT_TRUE(WaitFor([&] { return InfoString(*c_, "stats", "blind_set_filter_state") == "ready"; },
                      std::chrono::seconds(20)))
      << InfoString(*c_, "stats", "blind_set_filter_state");
  EXPECT_EQ(Cmd({"SET", "lt0", "new"}).str, "OK");  // not written blind: its deadline entry is unknown
  EXPECT_EQ(Cmd({"GET", "lt0"}).str, "new");
}

TEST_F(LostValueIT, TheReaperKeepsReapingPastALostKeyThatExpired) {
  // le0, le1 (lost, deadline 10 s after the last write) and xe (readable, same deadline) sit in the same
  // batch of the expire index
  EXPECT_TRUE(WaitFor([&] { return InfoField(*c_, "stats", "expired_keys") >= 1; }, std::chrono::seconds(20)))
      << InfoField(*c_, "stats", "expired_keys") << "\n"
      << server_->StderrSinceStart();
  EXPECT_EQ(Cmd({"EXISTS", "xe"}).integer, 0);
  EXPECT_EQ(server_->StderrSinceStart().find("expire reaper"), std::string::npos)
      << server_->StderrSinceStart();
}

TEST_F(LostValueIT, AnOverwrittenKeyIsNotReapedByTheDeadlineItHadLost) {
  EXPECT_EQ(Cmd({"SET", "le0", "kept"}).str, "OK");  // no deadline now; the old one's index entry stays
  std::this_thread::sleep_for(std::chrono::seconds(5));
  EXPECT_TRUE(
      WaitFor([&] { return InfoField(*c_, "stats", "expired_keys") >= 1; }, std::chrono::seconds(20)));
  EXPECT_EQ(Cmd({"GET", "le0"}).str, "kept");
}

TEST_F(LostValueIT, TransactionsWatchAndScripts) {
  EXPECT_EQ(Cmd({"WATCH", "lp0"}).str, "OK");
  EXPECT_EQ(Cmd({"MULTI"}).str, "OK");
  EXPECT_EQ(Cmd({"SET", "lp0", "new"}).str, "QUEUED");
  const RespValue exec = Cmd({"EXEC"});
  ASSERT_EQ(exec.type, RespValue::Type::kArray) << ToDebugString(exec);
  EXPECT_EQ(Cmd({"GET", "lp0"}).str, "new");
  EXPECT_EQ(Cmd({"EVAL", "return redis.call('del', KEYS[1])", "1", "lp1"}).integer, 1);
  EXPECT_EQ(Cmd({"EVAL", "return redis.call('type', KEYS[1])", "1", "lp2"}).str, "string");
  EXPECT_EQ(Cmd({"EVAL", "return redis.call('set', KEYS[1], 'n')", "1", "lp2"}).str, "OK");
  EXPECT_EQ(Cmd({"GET", "lp2"}).str, "n");
}

TEST_F(LostValueIT, WhatIsWrittenOverALostKeySurvivesARestart) {
  EXPECT_EQ(Cmd({"SET", "lp0", "new"}).str, "OK");
  EXPECT_EQ(Cmd({"DEL", "lp1"}).integer, 1);
  EXPECT_EQ(Cmd({"RENAME", "ok0", "lp2"}).str, "OK");
  server_->Terminate();
  server_->Restart();
  c_ = server_->Connect();
  ASSERT_NE(c_, nullptr);
  EXPECT_EQ(Cmd({"GET", "lp0"}).str, "new");
  EXPECT_EQ(Exists("lp1"), 0);
  EXPECT_EQ(Cmd({"GET", "lp2"}).str, Big("ok0"));
  ExpectLostError(Cmd({"GET", "lp3"}), "lp3", "an untouched one");
}

TEST_F(LostValueIT, ElementsOfACollectionWhoseValueIsLost) {
  EXPECT_EQ(Cmd({"TYPE", "lh"}).str, "hash");
  EXPECT_EQ(Cmd({"HLEN", "lh"}).integer, 2);
  EXPECT_EQ(Cmd({"HGET", "lh", "g"}).str, "small");
  const RespValue lost = Cmd({"HGET", "lh", "f"});  // an error, never another value
  EXPECT_EQ(lost.type, RespValue::Type::kError) << ToDebugString(lost);
  EXPECT_EQ(Cmd({"LLEN", "ll"}).integer, 2);
  EXPECT_EQ(Cmd({"EXPIRE", "ll", "100"}).integer, 1);
  EXPECT_EQ(Cmd({"DEL", "lh"}).integer, 1);
  EXPECT_EQ(Cmd({"DEL", "ll"}).integer, 1);
  EXPECT_EQ(Exists("lh") + Exists("ll"), 0);
}

// The contract under a restart in sync-mode none (and interval): a log record whose value the value log lost
// is taken for the torn end of its log, as a power loss leaves it, so that write and every later one in the
// same log are not there, the writes before it are served, and TidesDB says which log generation ended early.
// No key is served as lost: a power loss under none or interval may lose the last writes anyway.
TEST(LostValueNoneRestartIT, ALogRecordWhoseValueIsLostEndsItsLogAndTheWritesBeforeItAreServed) {
  constexpr int kBefore = 5;  // log-named values the cut leaves
  constexpr int kCut = 5;     // log-named values it takes
  constexpr int kAfter = 3;   // small writes after them in the same log
  TempDir dir{"larderkv-lost-none"};
  const std::vector<std::string> args = {"--sync-mode", "none"};
  {
    TestServer s(LARDERKV_SERVER_BIN, {.extra_args = args, .dir = dir.str()});
    auto c = s.Connect();
    ASSERT_NE(c, nullptr);
    for (int i = 0; i < kBefore + kCut; ++i)
      ASSERT_EQ(c->Command({"SET", "lg" + std::to_string(i), Big("lg" + std::to_string(i))}).str, "OK");
    for (int i = 0; i < kAfter; ++i)
      ASSERT_EQ(c->Command({"SET", "sm" + std::to_string(i), "small"}).str, "OK");
    ASSERT_EQ(s.Terminate(), 0);
    ASSERT_EQ(CutValueLogTail(dir.path(), kCut), static_cast<size_t>(kCut));
  }
  TestServer s(LARDERKV_SERVER_BIN, {.extra_args = args, .dir = dir.str()});
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_NE(s.StderrSinceStart().find("ends at a record naming a value the value log does not hold"),
            std::string::npos)
      << s.StderrSinceStart();
  for (int i = 0; i < kBefore; ++i) {
    const std::string k = "lg" + std::to_string(i);
    EXPECT_EQ(c->Command({"GET", k}).str, Big(k)) << k;
  }
  for (int i = kBefore; i < kBefore + kCut; ++i) {
    const std::string k = "lg" + std::to_string(i);
    const RespValue r = c->Command({"GET", k});
    EXPECT_EQ(r.type, RespValue::Type::kNull) << k << ": " << ToDebugString(r);
  }
  for (int i = 0; i < kAfter; ++i) {
    const std::string k = "sm" + std::to_string(i);
    EXPECT_EQ(c->Command({"EXISTS", k}).integer, 0) << k;
  }
  // the server goes on serving and taking writes, and they stay
  EXPECT_EQ(c->Command({"SET", "lg9", "again"}).str, "OK");
  s.Restart();
  c = s.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"GET", "lg9"}).str, "again");
  EXPECT_EQ(c->Command({"GET", "lg0"}).str, Big("lg0"));
}

}  // namespace
}  // namespace larderkv::test
