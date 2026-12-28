#include "types/zset_query.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>

#include "storage/memory_storage.h"
#include "types/object_store.h"
#include "types/oid_allocator.h"
#include "types/zset_pop.h"
#include "types/zset_type.h"

namespace larderkv {

uint64_t ZScoreEntriesVisitedForTest();  // test-only counter, defined in zset_type.cc

namespace {

using Members = std::vector<std::string>;

struct ZsetQueryTest : ::testing::Test {
  void SetUp() override {
    ASSERT_TRUE(oids.Init().ok());
    Seed("z", {{1, "a"}, {2, "b"}, {2, "c"}, {3, "d"}, {4, "e"}});
  }
  template <typename Fn>
  Status Write(Fn fn) {
    auto txn = storage.BeginWrite();
    if (!txn.ok()) return txn.status();
    if (Status st = fn(**txn); !st.ok()) return st;
    return (*txn)->Commit();
  }
  void Seed(std::string_view key, std::vector<ScoreMember> pairs) {
    ASSERT_TRUE(Write([&](WriteTxn& t) { return ZsetAdd(t, oids, 0, key, {}, pairs, 0).status(); }).ok());
  }
  Members Range(const RangeSpec& spec, std::string_view key = "z") {
    auto view = storage.BeginRead();
    auto r = ZsetRange(**view, 0, key, spec, 0);
    EXPECT_TRUE(r.ok()) << r.status().ToString();
    Members out;
    if (r.ok()) {
      for (const auto& p : *r) out.push_back(p.member);
    }
    return out;
  }
  static RangeSpec Rank(int64_t start, int64_t stop, bool rev = false) {
    RangeSpec s;
    s.start = start;
    s.stop = stop;
    s.reverse = rev;
    return s;
  }
  static RangeSpec Score(std::string_view min, std::string_view max, bool rev = false, int64_t off = 0,
                         int64_t count = -1) {
    RangeSpec s;
    s.by = RangeBy::kScore;
    EXPECT_TRUE(ParseScoreRange(min, max, &s.score).ok());
    s.reverse = rev;
    s.offset = off;
    s.count = count;
    return s;
  }

  InMemoryStorage storage;
  OidAllocator oids{storage};
};

TEST_F(ZsetQueryTest, ByRank) {
  EXPECT_EQ(Range(Rank(0, -1)), (Members{"a", "b", "c", "d", "e"}));
  EXPECT_EQ(Range(Rank(1, 2)), (Members{"b", "c"}));
  EXPECT_EQ(Range(Rank(0, 1, true)), (Members{"e", "d"}));  // index 0 = highest
  EXPECT_EQ(Range(Rank(-2, -1, true)), (Members{"b", "a"}));
  EXPECT_EQ(Range(Rank(3, 1)), Members{});
  EXPECT_EQ(Range(Rank(0, -1), "nokey"), Members{});
}

TEST_F(ZsetQueryTest, ByScoreWithLimit) {
  EXPECT_EQ(Range(Score("2", "3")), (Members{"b", "c", "d"}));
  EXPECT_EQ(Range(Score("(2", "+inf")), (Members{"d", "e"}));
  EXPECT_EQ(Range(Score("1", "3", true)), (Members{"d", "c", "b", "a"}));
  EXPECT_EQ(Range(Score("-inf", "+inf", false, 1, 2)), (Members{"b", "c"}));
  EXPECT_EQ(Range(Score("-inf", "+inf", false, 1, 0)), Members{});
  EXPECT_EQ(Range(Score("-inf", "+inf", false, -1, 2)), Members{});  // negative offset: empty
  EXPECT_EQ(Range(Score("-inf", "+inf", false, 9, -1)), Members{});
}

TEST_F(ZsetQueryTest, ByLex) {
  Seed("l", {{0, "a"}, {0, "b"}, {0, "c"}, {0, "d"}});
  RangeSpec s;
  s.by = RangeBy::kLex;
  ASSERT_TRUE(ParseLexRange("[b", "(d", &s.lex).ok());
  EXPECT_EQ(Range(s, "l"), (Members{"b", "c"}));
  s.reverse = true;
  EXPECT_EQ(Range(s, "l"), (Members{"c", "b"}));
  s.reverse = false;
  s.offset = 1;
  s.count = 5;
  EXPECT_EQ(Range(s, "l"), (Members{"c"}));
}

TEST_F(ZsetQueryTest, ReverseScoreWithExclusiveMaxOverTies) {
  // b and c tie at 2: an exclusive max of 2 must skip both, an inclusive one keeps both (c before b).
  EXPECT_EQ(Range(Score("1", "(2", true)), (Members{"a"}));
  EXPECT_EQ(Range(Score("(1", "(3", true)), (Members{"c", "b"}));
  EXPECT_EQ(Range(Score("1", "2", true)), (Members{"c", "b", "a"}));
  EXPECT_EQ(Range(Score("(2", "(+inf", true)), (Members{"e", "d"}));
  EXPECT_EQ(Range(Score("(-inf", "(1", true)), Members{});
  EXPECT_EQ(Range(Score("(5", "+inf", true)), Members{});
  EXPECT_EQ(Range(Score("-inf", "2", true, 1, 2)), (Members{"b", "a"}));
}

TEST_F(ZsetQueryTest, ReverseLexEndingBeforePlus) {
  Seed("l", {{0, "a"}, {0, "b"}, {0, "c"}, {0, "d"}, {0, "e"}});
  RangeSpec s;
  s.by = RangeBy::kLex;
  s.reverse = true;
  ASSERT_TRUE(ParseLexRange("[b", "[d", &s.lex).ok());  // max is below the last member "e"
  EXPECT_EQ(Range(s, "l"), (Members{"d", "c", "b"}));
  ASSERT_TRUE(ParseLexRange("-", "(c", &s.lex).ok());
  EXPECT_EQ(Range(s, "l"), (Members{"b", "a"}));
  ASSERT_TRUE(ParseLexRange("(e", "+", &s.lex).ok());  // empty first hit
  EXPECT_EQ(Range(s, "l"), Members{});
  ASSERT_TRUE(ParseLexRange("(a", "(b", &s.lex).ok());
  EXPECT_EQ(Range(s, "l"), Members{});
  ASSERT_TRUE(ParseLexRange("[c", "[c", &s.lex).ok());
  EXPECT_EQ(Range(s, "l"), (Members{"c"}));
  s.reverse = false;
  ASSERT_TRUE(ParseLexRange("[b", "[d", &s.lex).ok());
  EXPECT_EQ(Range(s, "l"), (Members{"b", "c", "d"}));
}

// ---- lex ranges on equal-score sets seek instead of walking (issue #2 follow-up) ----

struct LexSeekTest : ZsetQueryTest {
  static std::string Name(int i) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "m%08d", i);
    return buf;
  }
  // Chunked: a very large single ZADD is slow on the in-memory storage's copy-on-write transaction.
  void SeedN(std::string_view key, int n, double score = 0) {
    constexpr int kChunk = 1000;
    for (int base = 0; base < n; base += kChunk) {
      std::vector<ScoreMember> pairs;
      for (int i = base; i < std::min(n, base + kChunk); ++i) pairs.push_back({score, Name(i)});
      Seed(key, pairs);
    }
  }
  static RangeSpec Lex(std::string_view min, std::string_view max, bool rev = false, int64_t off = 0,
                       int64_t count = -1) {
    RangeSpec s;
    s.by = RangeBy::kLex;
    EXPECT_TRUE(ParseLexRange(min, max, &s.lex).ok());
    s.reverse = rev;
    s.offset = off;
    s.count = count;
    return s;
  }
  int64_t LexCount(std::string_view key, std::string_view min, std::string_view max) {
    LexRange r;
    EXPECT_TRUE(ParseLexRange(min, max, &r).ok());
    auto view = storage.BeginRead();
    auto n = ZsetLexCount(**view, 0, key, r, 0);
    EXPECT_TRUE(n.ok());
    return n.ok() ? *n : -1;
  }
  // Reference: filter the sorted member list with the bound predicates.
  static Members Reference(const Members& sorted, const RangeSpec& s) {
    Members in;
    for (const auto& m : sorted) {
      if (LexAboveMin(m, s.lex) && LexBelowMax(m, s.lex)) in.push_back(m);
    }
    if (s.reverse) std::reverse(in.begin(), in.end());
    Members out;
    for (int64_t i = s.offset; i < static_cast<int64_t>(in.size()); ++i) {
      if (s.count >= 0 && static_cast<int64_t>(out.size()) >= s.count) break;
      out.push_back(in[i]);
    }
    return out;
  }
};

TEST_F(LexSeekTest, LexSeekMatchesWalk) {
  // Letter-led members so the "[a, (m]" style bounds bite.
  Members members;
  for (int i = 0; i < 1000; ++i) {
    std::string m;
    m += static_cast<char>('a' + i % 26);
    m += std::to_string(i);
    members.push_back(m);
  }
  members.push_back("");  // the empty member
  std::vector<ScoreMember> pairs;
  for (const auto& m : members) pairs.push_back({3.5, m});
  Seed("l", pairs);
  Members sorted = members;
  std::sort(sorted.begin(), sorted.end());

  const std::vector<std::pair<std::string, std::string>> bounds = {
      {"-", "+"},  {"[a", "(m"}, {"(c", "[x"}, {"[c", "[c"}, {"(c", "(c"},    {"[x", "[c"},
      {"-", "(a"}, {"(zz", "+"}, {"[", "[a"},  {"(", "+"},   {"[a5", "[a52"}, {"(a5", "(a52"},
      {"[m", "-"}, {"+", "+"},   {"-", "-"},   {"+", "-"},   {"[\xff", "+"}};
  for (const auto& [lo, hi] : bounds) {
    for (bool rev : {false, true}) {
      for (auto [off, count] :
           std::vector<std::pair<int64_t, int64_t>>{{0, -1}, {5, 10}, {0, 3}, {2000, 5}}) {
        const RangeSpec s = Lex(lo, hi, rev, off, count);
        EXPECT_EQ(Range(s, "l"), Reference(sorted, s)) << lo << " " << hi << " rev=" << rev << " off=" << off;
      }
    }
    const RangeSpec all = Lex(lo, hi);
    EXPECT_EQ(LexCount("l", lo, hi), static_cast<int64_t>(Reference(sorted, all).size())) << lo << " " << hi;
  }

  // ZREMRANGEBYLEX over a seek range removes exactly the reference set.
  const RangeSpec rm = Lex("(c", "[x");
  const Members expect_removed = Reference(sorted, rm);
  int64_t removed = 0;
  ASSERT_TRUE(Write([&](WriteTxn& t) {
                auto r = ZsetRemoveRange(t, 0, "l", rm, 0);
                if (r.ok()) removed = *r;
                return r.status();
              }).ok());
  EXPECT_EQ(removed, static_cast<int64_t>(expect_removed.size()));
  Members remaining;
  std::set_difference(sorted.begin(), sorted.end(), expect_removed.begin(), expect_removed.end(),
                      std::back_inserter(remaining));
  EXPECT_EQ(Range(Lex("-", "+"), "l"), remaining);
}

TEST_F(LexSeekTest, LexSeekExaminesOnlyTheRange) {
  SeedN("big", 20000);
  const uint64_t before = ZScoreEntriesVisitedForTest();
  EXPECT_EQ(LexCount("big", "[m00019000", "+"), 1000);
  EXPECT_LT(ZScoreEntriesVisitedForTest() - before, 2000u);

  const uint64_t b2 = ZScoreEntriesVisitedForTest();
  EXPECT_EQ(Range(Lex("[m00019000", "+", false, 0, 5), "big").size(), 5u);
  EXPECT_LT(ZScoreEntriesVisitedForTest() - b2, 100u);

  const uint64_t b3 = ZScoreEntriesVisitedForTest();  // reverse: seek to the upper bound
  EXPECT_EQ(Range(Lex("-", "[m00000010", true, 0, 5), "big").size(), 5u);
  EXPECT_LT(ZScoreEntriesVisitedForTest() - b3, 100u);
}

TEST_F(LexSeekTest, LexSeekBinaryAndPrefixMembers) {
  const Members members = {
      "",   "a",    std::string("a\0", 2), std::string("a\0\0", 3), "a\xff", "\xff", "\xff\xff", "b",
      "ab", "a\x01"};
  Members sorted = members;
  std::sort(sorted.begin(), sorted.end());
  std::vector<std::string> bounds = {"-", "+"};
  for (const auto& m : members) {
    bounds.push_back("[" + m);
    bounds.push_back("(" + m);
  }
  for (double score : {0.0, -0.0, -3.5}) {
    const std::string key = "bin" + std::to_string(score) + (std::signbit(score) ? "n" : "p");
    std::vector<ScoreMember> pairs;
    for (const auto& m : members) pairs.push_back({score, m});
    Seed(key, pairs);
    for (const auto& lo : bounds) {
      for (const auto& hi : bounds) {
        for (bool rev : {false, true}) {
          const RangeSpec s = Lex(lo, hi, rev);
          EXPECT_EQ(Range(s, key), Reference(sorted, s)) << "score=" << score << " rev=" << rev;
        }
        EXPECT_EQ(LexCount(key, lo, hi), static_cast<int64_t>(Reference(sorted, Lex(lo, hi)).size()));
      }
    }
  }
}

TEST_F(LexSeekTest, LexSeekTakenOnZeroAndNegativeScores) {
  for (double score : {-0.0, -7.25}) {
    const std::string key = std::signbit(score) && score == 0 ? "negzero" : "neg";
    SeedN(key, 300, score);
    const uint64_t before = ZScoreEntriesVisitedForTest();
    EXPECT_EQ(LexCount(key, "[m00000200", "[m00000204"), 5);
    EXPECT_LT(ZScoreEntriesVisitedForTest() - before, 20u) << "the walk would visit ~200";
    const uint64_t b2 = ZScoreEntriesVisitedForTest();
    EXPECT_EQ(Range(Lex("[m00000200", "[m00000204", true), key).size(), 5u);
    EXPECT_LT(ZScoreEntriesVisitedForTest() - b2, 20u);
  }
}

TEST_F(LexSeekTest, LexOnMixedScoresKeepsTheWalk) {
  // Walk semantics (redis72-zset.md 0.6): score order b(1) d(2) a(3) c(4) e(5); the run starts at the first
  // member >= min in rank order and stops at the first member past max. Expected values pinned from the
  // pre-change implementation.
  Seed("mx", {{3, "a"}, {1, "b"}, {4, "c"}, {2, "d"}, {5, "e"}});
  EXPECT_EQ(Range(Lex("[a", "[c"), "mx"), (Members{"b"}));
  EXPECT_EQ(Range(Lex("(b", "+"), "mx"), (Members{"d", "a", "c", "e"}));
  EXPECT_EQ(Range(Lex("[c", "[d"), "mx"), (Members{"d", "a", "c"}));
  EXPECT_EQ(Range(Lex("-", "[a", true), "mx"), (Members{"a", "d", "b"}));
  EXPECT_EQ(Range(Lex("-", "+"), "mx"), (Members{"b", "d", "a", "c", "e"}));
  EXPECT_EQ(LexCount("mx", "[a", "[c"), 1);
}

TEST_F(ZsetQueryTest, Rank) {
  auto view = storage.BeginRead();
  auto r = ZsetRank(**view, 0, "z", "c", false, 0);
  ASSERT_TRUE(r.ok() && r->has_value());
  EXPECT_EQ((*r)->rank, 2);
  EXPECT_EQ((*r)->score, 2);
  EXPECT_EQ((*ZsetRank(**view, 0, "z", "c", true, 0))->rank, 2);
  EXPECT_EQ((*ZsetRank(**view, 0, "z", "e", true, 0))->rank, 0);
  EXPECT_FALSE(ZsetRank(**view, 0, "z", "zz", false, 0)->has_value());
  EXPECT_FALSE(ZsetRank(**view, 0, "nokey", "a", false, 0)->has_value());
}

TEST_F(ZsetQueryTest, RangeStoreReplacesDstAndDeletesItWhenEmpty) {
  // dst starts as a string with a deadline: the store replaces it and drops the TTL.
  ASSERT_TRUE(Write([&](WriteTxn& t) {
                return WriteString(t, 0, "dst", "v", 9'999'999'999'999, StoredObject{});
              }).ok());
  int64_t n = 0;
  ASSERT_TRUE(Write([&](WriteTxn& t) {
                return MoveInto(ZsetRangeStore(t, oids, 0, "dst", "z", Rank(0, 1), 0), &n);
              }).ok());
  EXPECT_EQ(n, 2);
  EXPECT_EQ(Range(Rank(0, -1), "dst"), (Members{"a", "b"}));
  {
    auto view = storage.BeginRead();
    auto obj = LoadObject(**view, 0, "dst", 0);
    ASSERT_TRUE(obj.ok() && obj->live());
    EXPECT_EQ(obj->meta.type, encoding::ValueType::kZSet);
    EXPECT_EQ(obj->meta.expire_ms, 0);
    EXPECT_TRUE((*storage.Current())[CfIndex(ColumnFamily::kExpire)].empty());
  }
  ASSERT_TRUE(Write([&](WriteTxn& t) {
                return MoveInto(ZsetRangeStore(t, oids, 0, "dst", "z", Rank(9, 10), 0), &n);
              }).ok());
  EXPECT_EQ(n, 0);
  auto view = storage.BeginRead();
  EXPECT_FALSE(LoadObject(**view, 0, "dst", 0)->live());
}

}  // namespace
}  // namespace larderkv
