#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "commands/offload.h"
#include "commands/reply_util.h"
#include "encoding/key_layout.h"
#include "exec/engine.h"
#include "server/parked_call.h"
#include "server/scan_executor.h"
#include "support/command_harness.h"
#include "support/scan_reply.h"
#include "types/cursor_store.h"
#include "types/scan.h"
#include "types/string_type.h"

namespace larderkv {

uint64_t ScanEntriesExaminedForTest();  // test-only counter, defined in scan.cc
Result<std::optional<std::string>> RandomKeyBounded(ReadView& view, uint8_t db, int64_t now_ms,
                                                    uint64_t random, std::string_view cursor, int attempts,
                                                    size_t max_skip);

namespace {

using test::CommandHarness;
using test::Err;
using test::kNil;
using test::kOk;
using test::ParseScan;
using test::ScanReply;

struct ScanCmds : ::testing::Test {
  CommandHarness h;
  std::string Run(std::initializer_list<const char*> a) { return h.Run(ArgList(a.begin(), a.end())); }
  // Writes "k<i>" = "v" straight through the engine, 1000 keys per exclusive write: one MSET per key batch
  // costs too much under TSan (its per-key stripe locks, and a batch over 64 locks trips TSan's deadlock
  // detector).
  void FillKeys(int n) {
    for (int base = 0; base < n; base += 1000) {
      const Status st = h.services.engine().WriteExclusive([&](WriteTxn& txn, int64_t now_ms) {
        for (int i = base; i < std::min(n, base + 1000); ++i) {
          SetResult ignored;
          if (Status s = StringSet(txn, 0, "k" + std::to_string(i), "v", SetOptions{}, now_ms, &ignored);
              !s.ok())
            return s;
        }
        return Status::Ok();
      });
      ASSERT_TRUE(st.ok()) << st.ToString();
    }
  }
  std::multiset<std::string> FullScan(std::vector<std::string> extra = {}) {
    std::multiset<std::string> seen;
    std::string cursor = "0";
    int calls = 0;
    do {
      ArgList argv = {"SCAN", cursor};
      argv.insert(argv.end(), extra.begin(), extra.end());
      ScanReply r = ParseScan(h.Run(argv));
      seen.insert(r.keys.begin(), r.keys.end());
      cursor = r.cursor;
      EXPECT_LT(++calls, 10000) << "SCAN never finished";
    } while (cursor != "0" && calls < 10000);
    return seen;
  }
};

TEST_F(ScanCmds, FullIterationReturnsEveryKeyOnce) {
  for (int i = 0; i < 200; ++i) h.Run({"SET", "k" + std::to_string(i), "v"});
  const auto seen = FullScan({"COUNT", "7"});
  EXPECT_EQ(seen.size(), 200u);
  EXPECT_EQ(std::set<std::string>(seen.begin(), seen.end()).size(), 200u);
}

TEST_F(ScanCmds, ScanHugeCountIsCappedButComplete) {
  constexpr int kKeys = 40000;
  FillKeys(kKeys);
  const ScanReply first = ParseScan(h.Run({"SCAN", "0", "COUNT", "1000000000"}));
  EXPECT_NE(first.cursor, "0");
  EXPECT_LE(first.keys.size(), 32768u);
  const auto seen = FullScan({"COUNT", "1000000000"});
  EXPECT_EQ(seen.size(), static_cast<size_t>(kKeys));
  EXPECT_EQ(std::set<std::string>(seen.begin(), seen.end()).size(), static_cast<size_t>(kKeys));
}

TEST_F(ScanCmds, ScanHugeCountMatchNothingIsCapped) {
  FillKeys(40000);
  const ScanReply r = ParseScan(h.Run({"SCAN", "0", "MATCH", "nomatch*", "COUNT", "1000000000"}));
  EXPECT_NE(r.cursor, "0");
  EXPECT_TRUE(r.keys.empty());
}

TEST_F(ScanCmds, KeysPresentThroughoutAreReturnedDespiteConcurrentWrites) {
  for (int i = 0; i < 100; ++i) h.Run({"SET", "stable" + std::to_string(i), "v"});
  std::set<std::string> seen;
  std::string cursor = "0";
  int round = 0;
  do {
    ScanReply r = ParseScan(h.Run({"SCAN", cursor, "COUNT", "5"}));
    seen.insert(r.keys.begin(), r.keys.end());
    cursor = r.cursor;
    h.Run({"SET", "new" + std::to_string(round), "v"});  // inserts during the scan
    h.Run({"DEL", "new" + std::to_string(round - 1)});
    ++round;
  } while (cursor != "0");
  for (int i = 0; i < 100; ++i) EXPECT_EQ(seen.count("stable" + std::to_string(i)), 1u) << i;
}

TEST_F(ScanCmds, MatchAndType) {
  EXPECT_EQ(Run({"MSET", "user:1", "a", "user:2", "b", "other", "c"}), kOk);
  encoding::Metadata m;
  m.type = encoding::ValueType::kHash;
  m.oid = 1;
  h.SeedMeta(0, "user:h", m);
  EXPECT_EQ(FullScan({"MATCH", "user:*"}).size(), 3u);
  EXPECT_EQ(FullScan({"MATCH", "user:*", "TYPE", "string"}).size(), 2u);
  EXPECT_EQ(FullScan({"TYPE", "HASH"}), std::multiset<std::string>{"user:h"});
  EXPECT_TRUE(FullScan({"TYPE", "nosuchtype"}).empty());
  EXPECT_EQ(FullScan({"MATCH", "*"}).size(), 4u);
}

TEST_F(ScanCmds, TypeListAndZset) {
  h.Run({"RPUSH", "l1", "a"});
  h.Run({"LPUSH", "l2", "b"});
  h.Run({"ZADD", "z", "1", "m"});
  h.Run({"SADD", "s", "m"});
  h.Run({"SET", "str", "v"});
  EXPECT_EQ(FullScan({"TYPE", "list"}), (std::multiset<std::string>{"l1", "l2"}));
  EXPECT_EQ(FullScan({"TYPE", "zset"}), std::multiset<std::string>{"z"});
  EXPECT_EQ(FullScan({"TYPE", "ZSET", "MATCH", "l*"}), std::multiset<std::string>{});
}

TEST_F(ScanCmds, SkipsExpiredAndStaysInItsDb) {  // Review Focus #1
  EXPECT_EQ(Run({"SET", "live", "v"}), kOk);
  EXPECT_EQ(Run({"SET", "dead", "v", "PX", "1"}), kOk);
  h.clock().Advance(1);
  h.session.db = 2;
  EXPECT_EQ(Run({"SET", "other-db", "v"}), kOk);
  h.session.db = 0;
  EXPECT_EQ(FullScan(), std::multiset<std::string>{"live"});
}

TEST_F(ScanCmds, CursorErrorsAndRestarts) {
  for (int i = 0; i < 30; ++i) h.Run({"SET", "k" + std::to_string(i), "v"});
  EXPECT_EQ(Run({"SCAN", "abc"}), Err(kErrInvalidCursor));
  // Redis 7.2 parseScanCursorOrReply uses strtoul: leading space, trailing junk and ERANGE fail.
  EXPECT_EQ(Run({"SCAN", " 1"}), Err(kErrInvalidCursor));
  EXPECT_EQ(Run({"SCAN", "1x"}), Err(kErrInvalidCursor));
  EXPECT_EQ(Run({"SCAN", "-"}), Err(kErrInvalidCursor));
  EXPECT_EQ(Run({"SCAN", "18446744073709551616"}), Err(kErrInvalidCursor));
  // ...but '-1' wraps, and '+5', '007' and '' parse: all unknown cursors (or 0) that restart.
  for (const char* c : {"-1", "+5", "007", ""}) {
    const std::string raw = Run({"SCAN", c, "COUNT", "100"});
    ASSERT_EQ(raw.substr(0, 2), "*2") << '"' << c << "\" -> " << raw;
    ScanReply r = ParseScan(raw);
    EXPECT_EQ(r.keys.size(), 30u) << '"' << c << '"';
    EXPECT_EQ(r.cursor, "0") << '"' << c << '"';
  }
  EXPECT_EQ(Run({"SCAN", "0", "COUNT", "0"}), Err(kErrSyntax));
  EXPECT_EQ(Run({"SCAN", "0", "COUNT", "x"}), Err(kErrNotInteger));
  EXPECT_EQ(Run({"SCAN", "0", "MATCH"}), Err(kErrSyntax));
  EXPECT_EQ(Run({"SCAN", "0", "BOGUS", "1"}), Err(kErrSyntax));
  ScanReply unknown = ParseScan(Run({"SCAN", "987654321", "COUNT", "100"}));  // unknown cursor: restart
  EXPECT_EQ(unknown.keys.size(), 30u);
  EXPECT_EQ(unknown.cursor, "0");
  // A cursor saved in db 1 sorts after all of db 0; used in db 0 it must restart (D9), not
  // resume past every db-0 key.
  h.session.db = 1;
  for (int i = 0; i < 20; ++i) h.Run({"SET", "db1-" + std::to_string(i), "v"});
  ScanReply page = ParseScan(Run({"SCAN", "0", "COUNT", "5"}));
  ASSERT_NE(page.cursor, "0");
  h.session.db = 0;
  ScanReply restarted = ParseScan(h.Run({"SCAN", page.cursor, "COUNT", "100"}));
  EXPECT_EQ(restarted.keys.size(), 30u);
  EXPECT_EQ(restarted.cursor, "0");
}

// Keys whose meta key exceeds CursorStore::kMaxPositionBytes are saved as a truncated
// position. All of these share the hashtag {h}, so they sit in one slot ordered by bytes:
// "{h}a" < every huge key < "{h}z". Huge keys share their first 1 MiB + 3 bytes, so their meta
// keys share the whole saved prefix and differ only in `tail`.
std::string HugeKey(const std::string& tail) {
  return "{h}" + std::string(CursorStore::kMaxPositionBytes, 'x') + tail;
}

struct HugeKeyScan : ScanCmds {
  static constexpr int kMaxCalls = 100;  // the livelock bug fails here instead of hanging

  void SetKeys(const std::vector<std::string>& keys) {
    for (const std::string& k : keys) ASSERT_EQ(h.Run({"SET", k, "v"}), kOk);
  }
  // Runs one SCAN page; returns false once the cursor is back to 0.
  bool Step(std::string* cursor, const std::string& count, std::multiset<std::string>* seen) {
    ScanReply r = ParseScan(h.Run({"SCAN", *cursor, "COUNT", count}));
    seen->insert(r.keys.begin(), r.keys.end());
    *cursor = r.cursor;
    return *cursor != "0";
  }
  // Full scan; *finished is false if the cursor did not return to 0 within kMaxCalls.
  std::multiset<std::string> ScanAll(const std::string& count, bool* finished) {
    std::multiset<std::string> seen;
    std::string cursor = "0";
    for (int calls = 0; calls < kMaxCalls; ++calls) {
      if (!Step(&cursor, count, &seen)) {
        *finished = true;
        return seen;
      }
    }
    *finished = false;
    return seen;
  }
  // EXPECT_TRUE rather than EXPECT_EQ: no multi-MiB failure dumps.
  static void ExpectAllSeen(const std::multiset<std::string>& seen, const std::vector<std::string>& keys) {
    for (size_t i = 0; i < keys.size(); ++i) EXPECT_TRUE(seen.count(keys[i]) >= 1) << "key #" << i;
  }
};

TEST_F(HugeKeyScan, OneHugeKeyTerminatesForSmallCounts) {
  const std::vector<std::string> keys = {"{h}a", HugeKey(""), "{h}z", "s1", "s2", "s3"};
  SetKeys(keys);
  for (const char* count : {"1", "2"}) {
    bool finished = false;
    const auto seen = ScanAll(count, &finished);
    EXPECT_TRUE(finished) << "COUNT " << count << ": SCAN never finished";
    ExpectAllSeen(seen, keys);
  }
}

TEST_F(HugeKeyScan, HugeKeysSharingTheSavedPrefixEachReturned) {
  const std::vector<std::string> keys = {"{h}a", HugeKey("1"), HugeKey("2"), HugeKey("3"), "{h}z", "s1"};
  SetKeys(keys);
  for (const char* count : {"1", "2", "3"}) {
    bool finished = false;
    const auto seen = ScanAll(count, &finished);
    EXPECT_TRUE(finished) << "COUNT " << count << ": SCAN never finished";
    ExpectAllSeen(seen, keys);
  }
}

TEST_F(HugeKeyScan, HugeKeyDeletedBetweenCallsStillTerminates) {
  for (const std::vector<std::string>& keys :
       {std::vector<std::string>{"{h}a", HugeKey("1"), "{h}z", "s1"},
        std::vector<std::string>{"{h}a", HugeKey("1"), HugeKey("2"), "{h}z", "s1"}}) {
    ASSERT_EQ(h.Run({"FLUSHALL"}), kOk);
    SetKeys(keys);
    std::multiset<std::string> seen;
    std::string cursor = "0";
    int calls = 0;
    bool more = true;
    // Advance until the cursor sits on HugeKey("1"), then delete it.
    while (more && seen.count(HugeKey("1")) == 0 && ++calls < kMaxCalls) more = Step(&cursor, "1", &seen);
    ASSERT_TRUE(more) << "scan finished before the huge key was the cursor";
    ASSERT_EQ(h.Run({"DEL", HugeKey("1")}), test::Int(1));
    while (more && ++calls < kMaxCalls) more = Step(&cursor, "1", &seen);
    EXPECT_FALSE(more) << "SCAN never finished after deleting the huge key";
    ExpectAllSeen(seen, keys);  // the deleted key was returned before its deletion
  }
}

TEST_F(HugeKeyScan, LaterHugeKeyDeletedAfterItsPageStillTerminates) {
  const std::vector<std::string> keys = {"{h}a", HugeKey("1"), HugeKey("2"), "{h}z", "s1"};
  SetKeys(keys);
  std::multiset<std::string> seen;
  std::string cursor = "0";
  int calls = 0;
  bool more = true;
  // COUNT 1: the page that returns HugeKey("2") ends on it, so the cursor sits on it.
  while (more && seen.count(HugeKey("2")) == 0 && ++calls < kMaxCalls) more = Step(&cursor, "1", &seen);
  ASSERT_TRUE(more) << "scan finished before the later huge key was the cursor";
  ASSERT_EQ(h.Run({"DEL", HugeKey("2")}), test::Int(1));
  while (more && ++calls < kMaxCalls) more = Step(&cursor, "1", &seen);
  EXPECT_FALSE(more) << "SCAN never finished after deleting the later huge key";
  ExpectAllSeen(seen, keys);
}

// Meta key = [db][slot u16][user key], so its size is user key size + 3.
std::string KeyWithMetaSize(size_t meta_size, char fill) { return "{h}" + std::string(meta_size - 6, fill); }

TEST_F(HugeKeyScan, MetaKeysAtAndJustPastTheSavedLimit) {
  const std::vector<std::string> keys = {"{h}a",
                                         KeyWithMetaSize(CursorStore::kMaxPositionBytes, 'x'),
                                         KeyWithMetaSize(CursorStore::kMaxPositionBytes + 1, 'x'),
                                         KeyWithMetaSize(CursorStore::kMaxPositionBytes + 1, 'y'),
                                         "{h}z",
                                         "s1"};
  SetKeys(keys);
  bool finished = false;
  const auto seen = ScanAll("1", &finished);
  EXPECT_TRUE(finished) << "SCAN never finished";
  ExpectAllSeen(seen, keys);
}

// Redis 7.2 only treats exactly "*" as "no filter": an empty pattern matches only the empty key.
TEST_F(ScanCmds, EmptyPatternMatchesOnlyTheEmptyKey) {
  EXPECT_EQ(Run({"MSET", "", "x", "a", "y"}), kOk);
  EXPECT_EQ(Run({"KEYS", ""}), test::Arr({test::Bulk("")}));
  EXPECT_EQ(FullScan({"MATCH", ""}), std::multiset<std::string>{""});
  EXPECT_EQ(Run({"DEL", ""}), test::Int(1));
  EXPECT_EQ(Run({"KEYS", ""}), "*0\r\n");
  EXPECT_TRUE(FullScan({"MATCH", ""}).empty());
}

TEST_F(ScanCmds, Keys) {
  const std::string bin("b\0in", 4);
  EXPECT_EQ(Run({"MSET", "foo", "1", "foobar", "2", "bar", "3"}), kOk);
  EXPECT_EQ(h.Run({"SET", bin, "4"}), kOk);
  const std::string r = Run({"KEYS", "foo*"});
  EXPECT_EQ(r.substr(0, 4), "*2\r\n");
  EXPECT_NE(r.find("$3\r\nfoo\r\n"), std::string::npos);
  EXPECT_NE(r.find("$6\r\nfoobar\r\n"), std::string::npos);
  EXPECT_EQ(Run({"KEYS", "*"}).substr(0, 4), "*4\r\n");
  EXPECT_EQ(Run({"KEYS", "nomatch*"}), "*0\r\n");
}

// Issue #2: KEYS runs on the scan pool. The reply comes through the parked call, byte for byte the reply the
// inline path (MULTI) gives.
TEST_F(ScanCmds, KeysRepliesThroughLink) {
  EXPECT_EQ(Run({"MSET", "foo", "1", "foobar", "2", "bar", "3"}), kOk);
  EXPECT_EQ(Run({"MULTI"}), kOk);
  EXPECT_EQ(Run({"KEYS", "foo*"}), "+QUEUED\r\n");
  const std::string inline_reply = Run({"EXEC"});
  ASSERT_EQ(inline_reply.substr(0, 4), "*1\r\n");
  EXPECT_EQ(h.Dispatch({"KEYS", "foo*"}), "");  // parked: nothing written on the worker
  ASSERT_NE(h.session.parked, nullptr);
  EXPECT_EQ(h.TakeParked(std::chrono::seconds(10)), std::vector<std::string>{inline_reply.substr(4)});
  EXPECT_EQ(h.link->parked_deliveries(), 1);
}

TEST_F(ScanCmds, KeysInsideMultiRunsInline) {
  EXPECT_EQ(Run({"SET", "a", "1"}), kOk);
  EXPECT_EQ(Run({"MULTI"}), kOk);
  EXPECT_EQ(Run({"KEYS", "*"}), "+QUEUED\r\n");
  EXPECT_EQ(Run({"EXEC"}), "*1\r\n" + test::Arr({test::Bulk("a")}));
  EXPECT_EQ(h.session.parked, nullptr);
  EXPECT_EQ(h.link->parked_deliveries(), 0);
}

TEST_F(ScanCmds, KeysUsesSessionDbAtCallTime) {
  EXPECT_EQ(Run({"SET", "in0", "1"}), kOk);
  EXPECT_EQ(Run({"SELECT", "3"}), kOk);
  EXPECT_EQ(Run({"SET", "in3", "1"}), kOk);
  test::ScanPoolHold hold(h.services.scans());
  EXPECT_EQ(h.Dispatch({"KEYS", "*"}), "");  // queued behind the hold
  EXPECT_EQ(h.Dispatch({"SELECT", "0"}), kOk);
  hold.Release();
  EXPECT_EQ(h.TakeParked(std::chrono::seconds(10)), std::vector<std::string>{test::Arr({test::Bulk("in3")})});
}

TEST_F(ScanCmds, KeysWhenThePoolQueueIsFullIsBusy) {
  test::ScanPoolHold hold(h.services.scans());
  int queued = 0;
  while (h.services.scans().Submit({nullptr, [] {}, {}})) ++queued;
  EXPECT_GT(queued, 0);
  EXPECT_EQ(h.Dispatch({"KEYS", "*"}), "");  // R8: the refusal comes through the parked call too
  EXPECT_EQ(h.TakeParked(std::chrono::seconds(10)), std::vector<std::string>{Err(kErrScanQueueFull)});
}

TEST_F(ScanCmds, KeysAfterThePoolStoppedIsShuttingDown) {
  h.services.scans().Stop();
  EXPECT_EQ(Run({"KEYS", "*"}), Err("ERR server is shutting down"));
}

TEST(ScanCancelPoll, EveryKCancelCheckEveryEntriesOrEveryEntryWithTheDelay) {
  std::atomic<bool> cancel{true};
  EXPECT_TRUE(ScanCancelPoll(0, &cancel));
  EXPECT_FALSE(ScanCancelPoll(1, &cancel));
  EXPECT_TRUE(ScanCancelPoll(kCancelCheckEvery, &cancel));
  EXPECT_FALSE(ScanCancelPoll(0, nullptr));
  const test::ScopedScanKeyDelay delay(2000);
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_TRUE(ScanCancelPoll(1, &cancel));
  EXPECT_GE(std::chrono::steady_clock::now() - t0, std::chrono::microseconds(2000));
  EXPECT_FALSE(ScanCancelPoll(1, nullptr));
}

// Whole-branch review M3: an ordinary collection read (no cancel flag) does not poll, so the scan-key-delay
// knob does not sleep per element in it (10 fields at 0.5 s each would take 5 s).
TEST_F(ScanCmds, CollectionReadsDoNotTakeTheScanKeyDelay) {
  std::vector<std::string> hset = {"HSET", "h"};
  for (int i = 0; i < 10; ++i) {
    hset.push_back("f" + std::to_string(i));
    hset.push_back("v");
  }
  ASSERT_EQ(h.Run(ArgList(hset.begin(), hset.end())), ":10\r\n");
  const test::ScopedScanKeyDelay delay(500'000);
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_EQ(Run({"HGETALL", "h"}).substr(0, 5), "*20\r\n");
  EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(2));
}

// Final review M3: a KEYS that shutdown cancels, queued or running, answers as shutdown, not as a load.
TEST_F(ScanCmds, KeysQueuedAtShutdownIsShuttingDown) {
  test::ScanPoolHold hold(h.services.scans());
  EXPECT_EQ(h.Dispatch({"KEYS", "*"}), "");
  std::thread stop([&] { h.services.scans().Stop(); });  // waits for the hold too
  EXPECT_EQ(h.TakeParked(std::chrono::seconds(10)), std::vector<std::string>{Err(kErrShuttingDown)});
  hold.Release();
  stop.join();
}

TEST_F(ScanCmds, KeysRunningAtShutdownIsShuttingDown) {
  FillKeys(100);
  const test::ScopedScanKeyDelay delay(100'000);  // 0.1 s per key: the scan runs for 10 s unless cancelled
  EXPECT_EQ(h.Dispatch({"KEYS", "*"}), "");
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (h.services.scans().running() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_EQ(h.services.scans().running(), 1u);
  h.services.scans().Stop();
  EXPECT_EQ(h.TakeParked(std::chrono::seconds(10)), std::vector<std::string>{Err(kErrShuttingDown)});
}

// A full-sync load cancels the queued job: its client gets -LOADING, as for any command during a load.
TEST_F(ScanCmds, KeysCancelledByALoadIsLoading) {
  EXPECT_EQ(Run({"SET", "a", "1"}), kOk);
  test::ScanPoolHold hold(h.services.scans());
  EXPECT_EQ(h.Dispatch({"KEYS", "*"}), "");
  std::thread barrier([&] { h.services.scans().CancelAllAndWait(); });  // waits for the hold too
  EXPECT_EQ(h.TakeParked(std::chrono::seconds(10)), std::vector<std::string>{Err(kErrLoading)});
  hold.Release();
  barrier.join();
}

TEST_F(ScanCmds, KeysOfADisconnectedClientDeliversNothing) {
  test::ScanPoolHold hold(h.services.scans());
  EXPECT_EQ(h.Dispatch({"KEYS", "*"}), "");
  ASSERT_NE(h.session.parked, nullptr);
  h.session.parked->Cancel();  // what the connection does when it closes
  hold.Release();
  EXPECT_TRUE(h.TakeParked(std::chrono::milliseconds(200)).empty());
  EXPECT_EQ(h.link->parked_deliveries(), 0);
}

// Issue #2 follow-up: a cancelled inline KEYS (EXEC, Lua) answers the pool path's error as its own reply; the
// rest of the transaction runs.
TEST_F(ScanCmds, CancelledKeysInExecRunsTheRest) {
  EXPECT_EQ(Run({"SET", "a", "1"}), kOk);
  const InlineScanScope outer(h.services);
  h.services.scans().CancelInline();  // as a full-sync load does before it takes the gate
  EXPECT_EQ(Run({"MULTI"}), kOk);
  EXPECT_EQ(Run({"KEYS", "*"}), "+QUEUED\r\n");
  EXPECT_EQ(Run({"SET", "k", "v"}), "+QUEUED\r\n");
  EXPECT_EQ(Run({"EXEC"}), "*2\r\n" + Err(kErrLoading) + kOk);
  EXPECT_EQ(Run({"GET", "k"}), test::Bulk("v"));
}

// What INLINEPROBE saw: InlineScanScope::Current() on each call.
std::vector<const std::atomic<bool>*> g_probe_seen;
void InlineProbe(ExecContext& ctx, const ArgList&) {
  g_probe_seen.push_back(InlineScanScope::Current());
  ctx.reply.SimpleString("OK");
}

TEST_F(ScanCmds, InlineScopeNestsInsideExec) {
  h.services.registry_.Register({"inlineprobe", 1, kCmdReadOnly, 0, 0, 0, &InlineProbe});
  g_probe_seen.clear();
  EXPECT_EQ(Run({"SET", "a", "1"}), kOk);
  EXPECT_EQ(InlineScanScope::Current(), nullptr);
  EXPECT_EQ(Run({"MULTI"}), kOk);
  EXPECT_EQ(Run({"INLINEPROBE"}), "+QUEUED\r\n");
  EXPECT_EQ(Run({"EVAL", "redis.call('INLINEPROBE'); return redis.call('KEYS', '*')", "0"}), "+QUEUED\r\n");
  EXPECT_EQ(Run({"EXEC"}), "*2\r\n" + kOk + test::Arr({test::Bulk("a")}));
  ASSERT_EQ(g_probe_seen.size(), 2u);
  EXPECT_NE(g_probe_seen[0], nullptr);
  EXPECT_EQ(g_probe_seen[1], g_probe_seen[0]);  // the script reuses EXEC's flag
  EXPECT_EQ(InlineScanScope::Current(), nullptr);
  // A script alone opens its own scope.
  EXPECT_EQ(Run({"EVAL", "return redis.call('INLINEPROBE')", "0"}), kOk);
  ASSERT_EQ(g_probe_seen.size(), 3u);
  EXPECT_NE(g_probe_seen[2], nullptr);
  EXPECT_EQ(InlineScanScope::Current(), nullptr);
}

// In Lua a cancelled KEYS is an ordinary redis.call error, and the flag stays set for the rest of the script.
TEST_F(ScanCmds, CancelledKeysInScriptIsACallError) {
  EXPECT_EQ(Run({"SET", "a", "1"}), kOk);
  const InlineScanScope outer(h.services);
  h.services.scans().CancelInline();
  const std::string r = Run({"EVAL",
                             "local ok1 = redis.pcall('KEYS', '*'); local ok2 = redis.pcall('KEYS', '*'); "
                             "return {ok1['err'], ok2['err']}",
                             "0"});
  EXPECT_EQ(r.substr(0, 4), "*2\r\n") << r;
  size_t loading = 0;
  for (size_t at = r.find("LOADING"); at != std::string::npos; at = r.find("LOADING", at + 1)) ++loading;
  EXPECT_EQ(loading, 2u) << r;  // both calls failed: the flag stayed set
}

// DEBUG DIGEST inside EXEC runs inline too, and a set flag ends it the same way.
TEST_F(ScanCmds, CancelledDebugDigestInExecIsLoading) {
  EXPECT_EQ(Run({"SET", "a", "1"}), kOk);
  const InlineScanScope outer(h.services);
  h.services.scans().CancelInline();
  EXPECT_EQ(Run({"MULTI"}), kOk);
  EXPECT_EQ(Run({"DEBUG", "DIGEST"}), "+QUEUED\r\n");
  EXPECT_EQ(Run({"EXEC"}), "*1\r\n" + Err(kErrLoading));
}

// After Stop the inline error is shutdown's, as on the pool path.
TEST_F(ScanCmds, CancelledKeysInExecAfterStopIsShuttingDown) {
  EXPECT_EQ(Run({"SET", "a", "1"}), kOk);
  EXPECT_EQ(Run({"MULTI"}), kOk);
  EXPECT_EQ(Run({"KEYS", "*"}), "+QUEUED\r\n");
  h.services.scans().Stop();
  EXPECT_EQ(Run({"EXEC"}), "*1\r\n" + Err(kErrShuttingDown));
}

// Fix round 1: while a load is pending a new scope's flag is already set; once it drops, a new one is clear.
TEST_F(ScanCmds, InlineScopeWhileALoadIsPendingStartsCancelled) {
  h.services.scans().RaiseLoadPending();
  {
    const InlineScanScope scope(h.services);
    ASSERT_NE(InlineScanScope::Current(), nullptr);
    EXPECT_TRUE(InlineScanScope::Current()->load());
  }
  h.services.scans().DropLoadPending();
  const InlineScanScope scope(h.services);
  ASSERT_NE(InlineScanScope::Current(), nullptr);
  EXPECT_FALSE(InlineScanScope::Current()->load());
}

// Shutdown's RefuseInline (before the pool stops) answers as shutdown too.
TEST_F(ScanCmds, CancelledKeysInExecAfterRefuseInlineIsShuttingDown) {
  EXPECT_EQ(Run({"SET", "a", "1"}), kOk);
  EXPECT_EQ(Run({"MULTI"}), kOk);
  EXPECT_EQ(Run({"KEYS", "*"}), "+QUEUED\r\n");
  h.services.scans().RefuseInline();
  EXPECT_EQ(Run({"EXEC"}), "*1\r\n" + Err(kErrShuttingDown));
}

TEST_F(ScanCmds, RandomKey) {
  EXPECT_EQ(Run({"RANDOMKEY"}), kNil);
  EXPECT_EQ(Run({"SET", "only", "v"}), kOk);
  for (int i = 0; i < 20; ++i) EXPECT_EQ(Run({"RANDOMKEY"}), test::Bulk("only"));
  EXPECT_EQ(Run({"SET", "gone", "v", "PX", "1"}), kOk);
  EXPECT_EQ(Run({"DEL", "only"}), test::Int(1));
  h.clock().Advance(1);
  EXPECT_EQ(Run({"RANDOMKEY"}), kNil);  // only an expired key remains
}

// Issue #2 follow-up: RANDOMKEY over expired, unreaped keys does bounded work and never answers an expired
// key. Bounds are entry counts (ScanEntriesExaminedForTest), never wall-clock.
std::optional<std::string> PickRandom(CommandHarness& h, uint64_t random, std::string_view cursor = {}) {
  std::optional<std::string> key;
  EXPECT_TRUE(h.services.engine_
                  .Snapshot([&](ReadView& v, int64_t now_ms) {
                    return MoveInto(RandomKey(v, 0, now_ms, random, cursor), &key);
                  })
                  .ok());
  return key;
}

// Writes `prefix<i>` for i in [0, n) straight through the engine, 1000 keys per exclusive write. With
// `expired` they carry a deadline the clock then passes, so they stay in the meta CF but are logically gone.
void SeedKeys(CommandHarness& h, const std::string& prefix, int n, bool expired) {
  for (int base = 0; base < n; base += 1000) {
    const Status st = h.services.engine().WriteExclusive([&](WriteTxn& txn, int64_t now_ms) {
      SetOptions opts;
      if (expired) opts.expire_ms = now_ms + 1;
      for (int i = base; i < std::min(n, base + 1000); ++i) {
        SetResult ignored;
        if (Status s = StringSet(txn, 0, prefix + std::to_string(i), "v", opts, now_ms, &ignored); !s.ok())
          return s;
      }
      return Status::Ok();
    });
    ASSERT_TRUE(st.ok()) << st.ToString();
  }
  if (expired) h.clock().Advance(1);
}

TEST_F(ScanCmds, RandomKeyAllExpiredIsBoundedNil) {
  const uint64_t empty0 = ScanEntriesExaminedForTest();
  EXPECT_EQ(PickRandom(h, 7), std::nullopt);
  EXPECT_EQ(ScanEntriesExaminedForTest() - empty0, 0u);  // an empty db costs nothing

  SeedKeys(h, "s", 5, true);
  const uint64_t small0 = ScanEntriesExaminedForTest();
  EXPECT_EQ(PickRandom(h, 7), std::nullopt);
  EXPECT_EQ(ScanEntriesExaminedForTest() - small0,
            5u);  // one walk of the whole db proves there is no live key
}

// More expired keys than one attempt may examine: the attempts together cover the db once, each expired run
// is walked once (later attempts jump over it), and the call ends with nil at about the db's size, not at
// kRandomKeyAttempts * kRandomKeyMaxSkip.
TEST_F(ScanCmds, RandomKeyExpiredRunIsWalkedOncePerCall) {
  const int n = static_cast<int>(kRandomKeyMaxSkip) + 76;  // 1 100
  SeedKeys(h, "e", n, true);
  for (uint64_t random : {uint64_t{12345}, uint64_t{0}, uint64_t{999999}}) {
    const uint64_t before = ScanEntriesExaminedForTest();
    EXPECT_EQ(PickRandom(h, random), std::nullopt);
    const uint64_t used = ScanEntriesExaminedForTest() - before;
    EXPECT_GE(used, static_cast<uint64_t>(n));
    EXPECT_LE(used, static_cast<uint64_t>(n) + kRandomKeyAttempts);
  }
  EXPECT_EQ(Run({"RANDOMKEY"}), kNil);
}

// A live key reachable only past an expired run an earlier attempt already walked is still found.
TEST_F(ScanCmds, RandomKeyFindsALiveKeyBehindCoveredRuns) {
  SeedKeys(h, "e", static_cast<int>(kRandomKeyMaxSkip) + 500, true);
  SeedKeys(h, "live", 1, false);
  for (uint64_t r = 0; r < 60; ++r) {
    const auto key = PickRandom(h, r * 0x9E3779B97F4A7C15ULL);
    ASSERT_TRUE(key.has_value()) << r;
    EXPECT_EQ(*key, "live0");
  }
}

// Caps smaller than the db: a call stops at attempts * max_skip entries (the real caps, scaled down so the
// test needs 1 100 keys, not 102 400). Slotless: batches stop the same way.
TEST_F(ScanCmds, RandomKeyStopsAtTheCapOnAHugeExpiredRun) {
  SeedKeys(h, "e", 1100, true);
  std::optional<std::string> key;
  const uint64_t before = ScanEntriesExaminedForTest();
  ASSERT_TRUE(h.services.engine_
                  .Snapshot([&](ReadView& v, int64_t now_ms) {
                    return MoveInto(RandomKeyBounded(v, 0, now_ms, 42, {}, 3, 100), &key);
                  })
                  .ok());
  const uint64_t used = ScanEntriesExaminedForTest() - before;
  EXPECT_EQ(key, std::nullopt);
  EXPECT_GT(used, 100u);  // it kept trying
  EXPECT_LE(used, 300u);
}

// 2 000 expired keys among 20 live ones: every answer is live and (the live keys being spread over the slots)
// never nil. The cap itself is covered by the tests above and below.
TEST_F(ScanCmds, RandomKeyNeverReturnsExpired) {
  SeedKeys(h, "e", 2000, true);
  SeedKeys(h, "live", 20, false);
  size_t found = 0;
  for (uint64_t r = 0; r < 300; ++r) {
    const auto key = PickRandom(h, r * 0x9E3779B97F4A7C15ULL);
    if (!key) continue;
    ++found;
    EXPECT_EQ(key->rfind("live", 0), 0u) << *key;
  }
  EXPECT_EQ(found, 300u);
}

// Slotless: Kvrocks' RandomKey (redis_db.cc): a random one of the next kRandomKeyBatch live keys after the
// cursor, from the first key when none follows.
struct SlotlessRandomKey : ::testing::Test {
  const encoding::ScopedKeyLayout slotless{encoding::KeyLayout::kSlotless};
  CommandHarness h;
  std::optional<std::string> Pick(std::string_view cursor, uint64_t random) {
    std::optional<std::string> key;
    EXPECT_TRUE(h.services.engine_
                    .Snapshot([&](ReadView& v, int64_t now_ms) {
                      return MoveInto(RandomKey(v, 0, now_ms, random, cursor), &key);
                    })
                    .ok());
    return key;
  }
  static std::string Key(int i) {
    std::string s = std::to_string(i);
    return "k" + std::string(3 - s.size(), '0') + s;  // k000 .. k199 sort numerically
  }
};

TEST_F(SlotlessRandomKey, PicksAmongTheBatchAfterTheCursorAndWraps) {
  EXPECT_EQ(Pick("", 0), std::nullopt);
  for (int i = 0; i < 200; ++i) h.Run({"SET", Key(i), "v"});
  EXPECT_EQ(Pick("", 0), Key(0));
  EXPECT_EQ(Pick("", kRandomKeyBatch - 1), Key(kRandomKeyBatch - 1));
  EXPECT_EQ(Pick("", kRandomKeyBatch), Key(0));  // random % batch size
  EXPECT_EQ(Pick(Key(50), 0), Key(51));          // strictly after the cursor
  EXPECT_EQ(Pick(Key(150), 48), Key(199));       // a short last batch: 49 keys
  EXPECT_EQ(Pick(Key(199), 3), Key(3));          // nothing after the cursor: from the first key
  EXPECT_EQ(Pick("zzz", 1), Key(1));             // a cursor past every key (deleted since)
}

TEST_F(SlotlessRandomKey, SkipsExpiredKeys) {
  h.Run({"SET", "a", "v", "PX", "1"});
  h.Run({"SET", "b", "v"});
  h.Run({"SET", "c", "v", "PX", "1"});
  h.clock().Advance(1);
  for (uint64_t r = 0; r < 4; ++r) EXPECT_EQ(Pick("", r), "b");
  EXPECT_EQ(Pick("b", 0), "b");  // wraps onto the only live key
  h.Run({"DEL", "b"});
  EXPECT_EQ(Pick("", 0), std::nullopt);
}

TEST_F(SlotlessRandomKey, TheCommandWalksTheWholeDb) {  // the saved cursor advances, then wraps
  for (int i = 0; i < 200; ++i) h.Run({"SET", Key(i), "v"});
  std::set<std::string> seen;
  for (int i = 0; i < 600; ++i) {
    const std::string r = h.Run({"RANDOMKEY"});
    ASSERT_EQ(r.substr(0, 4), "$4\r\n") << r;
    seen.insert(r.substr(4, 4));
  }
  EXPECT_GT(seen.size(), 100u);  // far beyond one batch of 60
  EXPECT_TRUE(seen.count(Key(199)) == 1 || seen.count(Key(198)) == 1 || seen.count(Key(197)) == 1);
  h.session.db = 1;  // another db has its own cursor
  EXPECT_EQ(h.Run({"RANDOMKEY"}), kNil);
}

struct SlotlessBounded : SlotlessRandomKey {};

// The slotless caps: batches skip at most max_skip expired entries each and there are at most `attempts`
// of them, so 1 100 expired keys with (3, 100) cost 300 entries and answer nil. Ignoring either cap fails it.
TEST_F(SlotlessBounded, StopsAtTheCaps) {
  SeedKeys(h, "e", 1100, true);
  auto bounded = [&](int attempts, size_t max_skip) {
    std::optional<std::string> key;
    const uint64_t before = ScanEntriesExaminedForTest();
    EXPECT_TRUE(h.services.engine_
                    .Snapshot([&](ReadView& v, int64_t now_ms) {
                      return MoveInto(RandomKeyBounded(v, 0, now_ms, 5, {}, attempts, max_skip), &key);
                    })
                    .ok());
    EXPECT_EQ(key, std::nullopt);
    return ScanEntriesExaminedForTest() - before;
  };
  EXPECT_EQ(bounded(3, 100), 300u);
  EXPECT_EQ(bounded(2, 500), 1000u);
  EXPECT_EQ(bounded(100, 100), 1100u);  // enough attempts: the whole db is walked once
}

// The cursor walk never revisits an entry: nil costs exactly the db's size, from the first key or mid-db (the
// wrap pass stops at the cursor).
TEST_F(SlotlessBounded, AllExpiredWalksEachEntryOnce) {
  const int n = static_cast<int>(kRandomKeyMaxSkip) + 76;
  SeedKeys(h, "e", n, true);
  const uint64_t b0 = ScanEntriesExaminedForTest();
  EXPECT_EQ(Pick("", 3), std::nullopt);
  EXPECT_EQ(ScanEntriesExaminedForTest() - b0, static_cast<uint64_t>(n));
  const uint64_t b1 = ScanEntriesExaminedForTest();
  EXPECT_EQ(Pick("e5", 3), std::nullopt);
  EXPECT_EQ(ScanEntriesExaminedForTest() - b1, static_cast<uint64_t>(n));
}

TEST_F(SlotlessBounded, FindsALiveKeyBehindAnExpiredRunAndNeverReturnsExpired) {
  SeedKeys(h, "e", static_cast<int>(kRandomKeyMaxSkip) + 76, true);
  SeedKeys(h, "zlive", 1, false);  // sorts after the run: reached by continuing past the capped batch
  for (uint64_t r = 0; r < 5; ++r) EXPECT_EQ(Pick("", r), "zlive0");
  EXPECT_EQ(Pick("zlive0", 0), "zlive0");  // wraps; the run before it is skipped
  EXPECT_EQ(Pick("e5", 1), "zlive0");
}

}  // namespace
}  // namespace larderkv
