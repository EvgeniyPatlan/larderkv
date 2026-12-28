#include "types/digest.h"

#include <gtest/gtest.h>
#include <rapidcheck.h>
#include <rapidcheck/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/score_format.h"
#include "common/sha1.h"
#include "encoding/key_layout.h"
#include "exec/engine.h"
#include "exec/scan_barrier.h"
#include "support/command_harness.h"
#include "types/scan.h"

namespace larderkv {
namespace {

using test::CommandHarness;

TEST(Sha1Raw, MatchesTheHexForm) {
  const Digest20 d = Sha1("abc");
  EXPECT_EQ(DigestHex(d), "a9993e364706816aba3e25717850c26c9cd0d89d");
  EXPECT_EQ(DigestHex(Sha1("")), "da39a3ee5e6b4b0d3255bfef95601890afd80709");
  EXPECT_EQ(DigestHex(Digest20{}), std::string(40, '0'));
}

// ---- A test-local model of Redis's computeDatasetDigest (debug.c), from the same primitives. ----

void Mix(Digest20& d, std::string_view bytes) {  // d = SHA1(d ^ SHA1(bytes))
  const Digest20 h = Sha1(bytes);
  for (size_t i = 0; i < d.size(); ++i) d[i] ^= h[i];
  d = Sha1(std::string_view(reinterpret_cast<const char*>(d.data()), d.size()));
}
void Xor(Digest20& d, std::string_view bytes) {
  const Digest20 h = Sha1(bytes);
  for (size_t i = 0; i < d.size(); ++i) d[i] ^= h[i];
}
std::string_view Bytes(const Digest20& d) { return {reinterpret_cast<const char*>(d.data()), d.size()}; }
std::string BigEndian32(uint32_t v) {
  return {static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8),
          static_cast<char>(v)};
}

const std::vector<std::string> kScores = {
    "1.5", "2", "-3", "0.1", "1e16", "1e20", "3e-7", "123456789012345678", "inf", "-inf", "0"};

struct ModelKey {
  int type = 0;                    // Redis type code: 0 string, 1 list, 2 set, 3 zset, 4 hash
  std::vector<std::string> items;  // string: [value]; list: elements; set: members; zset/hash: pairs
  bool ttl = false;
};

// xorObjectDigest: continues mixing into d.
Digest20 ModelObject(Digest20 d, const ModelKey& k) {
  Mix(d, BigEndian32(static_cast<uint32_t>(k.type)));
  if (k.type == 0 || k.type == 1) {
    for (const auto& e : k.items) Mix(d, e);
  } else if (k.type == 2) {
    for (const auto& m : std::set<std::string>(k.items.begin(), k.items.end())) Xor(d, m);
  } else {
    std::map<std::string, std::string> pairs;  // items are (score|value, member|field); last write wins
    for (size_t i = 0; i + 1 < k.items.size(); i += 2) pairs[k.items[i + 1]] = k.items[i];
    for (const auto& [name, val] : pairs) {
      Digest20 e{};
      Mix(e, name);
      Mix(e, k.type == 3 ? FormatDtoa(std::strtod(val.c_str(), nullptr)) : val);
      Xor(d, Bytes(e));
    }
  }
  if (k.ttl) Xor(d, "!!expire!!");
  return d;
}

using Model = std::map<uint8_t, std::map<std::string, ModelKey>>;

Digest20 ModelDataset(const Model& model) {
  Digest20 final_digest{};
  for (const auto& [db, keys] : model) {
    if (keys.empty()) continue;
    Mix(final_digest, BigEndian32(db));
    for (const auto& [name, k] : keys) {
      Digest20 d{};
      Mix(d, name);
      Xor(final_digest, Bytes(ModelObject(d, k)));
    }
  }
  return final_digest;
}

std::vector<std::string> WriteCommand(const std::string& key, const ModelKey& k) {
  static const char* kCmd[] = {"SET", "RPUSH", "SADD", "ZADD", "HSET"};
  std::vector<std::string> argv = {kCmd[k.type], key};
  argv.insert(argv.end(), k.items.begin(), k.items.end());
  return argv;
}

rc::Gen<std::string> GenText() { return rc::gen::container<std::string>(rc::gen::inRange<char>(0, 127)); }

// The argument list after the key: string [value]; list/set elements; zset/hash (score|value, name) pairs.
rc::Gen<std::vector<std::string>> GenItems(int type) {
  if (type == 0)
    return rc::gen::map(GenText(), [](std::string s) { return std::vector<std::string>{std::move(s)}; });
  if (type == 1 || type == 2) {
    return rc::gen::nonEmpty(rc::gen::container<std::vector<std::string>>(rc::gen::resize(5, GenText())));
  }
  auto first = type == 3 ? rc::gen::elementOf(kScores) : GenText();
  auto pairs = rc::gen::nonEmpty(rc::gen::container<std::vector<std::pair<std::string, std::string>>>(
      rc::gen::resize(4, rc::gen::pair(first, GenText()))));
  return rc::gen::map(pairs, [](const std::vector<std::pair<std::string, std::string>>& ps) {
    std::vector<std::string> out;
    for (const auto& [a, b] : ps) {
      out.push_back(a);
      out.push_back(b);
    }
    return out;
  });
}

rc::Gen<ModelKey> GenKey() {
  return rc::gen::mapcat(rc::gen::inRange(0, 5), [](int type) {
    return rc::gen::build<ModelKey>(rc::gen::set(&ModelKey::type, rc::gen::just(type)),
                                    rc::gen::set(&ModelKey::items, GenItems(type)),
                                    rc::gen::set(&ModelKey::ttl, rc::gen::arbitrary<bool>()));
  });
}

RC_GTEST_PROP(DigestProp, DatasetDigestMatchesTheRedisModel, ()) {
  const auto entries = *rc::gen::container<std::vector<std::pair<int, ModelKey>>>(
      rc::gen::resize(6, rc::gen::pair(rc::gen::inRange(0, 9), GenKey())));
  CommandHarness h;
  Model model;
  for (const auto& [slot, k] : entries) {
    const uint8_t db = static_cast<uint8_t>(slot % 3 == 0 ? 0 : (slot % 3 == 1 ? 1 : 15));
    const std::string name = "k" + std::to_string(slot);
    if (model[db].count(name) != 0) continue;  // one write per key keeps the model simple
    model[db][name] = k;
    h.Run({"SELECT", std::to_string(db)});
    RC_ASSERT(h.Run(WriteCommand(name, k)).substr(0, 1) != "-");
    if (k.ttl) RC_ASSERT(h.Run({"PEXPIREAT", name, "4102444800000"}) == test::Int(1));
  }
  Digest20 got{};
  Digest20 got_value{};
  Status st = h.services.engine().Snapshot([&](ReadView& v, int64_t) {
    auto r = DatasetDigest(v);
    if (!r.ok()) return r.status();
    got = *r;
    if (!model.empty() && !model.begin()->second.empty()) {
      const auto& [db, keys] = *model.begin();
      auto rv = ValueDigest(v, db, keys.begin()->first);
      if (!rv.ok()) return rv.status();
      got_value = *rv;
    }
    return Status::Ok();
  });
  RC_ASSERT(st.ok());
  RC_ASSERT(got == ModelDataset(model));
  if (!model.empty() && !model.begin()->second.empty()) {
    RC_ASSERT(got_value == ModelObject(Digest20{}, model.begin()->second.begin()->second));
  }
}

TEST(Digest, DatasetDigestStopsWhenCancelled) {
  CommandHarness h;
  h.FillKeys(0, 3000, "k");
  const std::atomic<bool> cancel{true};
  const Status st = h.services.engine().Snapshot([&](ReadView& v, int64_t) {
    auto r = DatasetDigest(v, &cancel);
    return r.ok() ? Status::Ok() : r.status();
  });
  EXPECT_TRUE(IsScanCancelled(st)) << st.ToString();
  const std::atomic<bool> unset{false};
  EXPECT_TRUE(h.services.engine()
                  .Snapshot([&](ReadView& v, int64_t) {
                    auto r = DatasetDigest(v, &unset);
                    return r.ok() ? Status::Ok() : r.status();
                  })
                  .ok());
}

// Issue #2 follow-up: a cancel arriving while DatasetDigest is inside one huge collection stops it there,
// not after the collection. 20 000 elements at 500 us each would take 10 s uncancelled.
class DigestCancelInsideCollection : public ::testing::TestWithParam<const char*> {
 protected:
  void TearDown() override { SetScanKeyDelayUs(0); }
};

TEST_P(DigestCancelInsideCollection, StopsInsideTheCollection) {
  const std::string kind = GetParam();
  constexpr int kElements = 20000;
  CommandHarness h;
  for (int base = 0; base < kElements; base += 1000) {
    std::vector<std::string> argv{kind == "hash"   ? "HSET"
                                  : kind == "set"  ? "SADD"
                                  : kind == "zset" ? "ZADD"
                                                   : "RPUSH",
                                  "big"};
    for (int i = base; i < base + 1000; ++i) {
      if (kind == "hash") {
        argv.push_back("f" + std::to_string(i));
        argv.push_back("v");
      } else if (kind == "zset") {
        argv.push_back(std::to_string(i));
        argv.push_back("m" + std::to_string(i));
      } else {
        argv.push_back("m" + std::to_string(i));
      }
    }
    ASSERT_NE(h.Run(argv).substr(0, 1), "-");
  }
  SetScanKeyDelayUs(500);
  std::atomic<bool> cancel{false};
  std::thread canceller([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    cancel.store(true, std::memory_order_release);
  });
  const auto t0 = std::chrono::steady_clock::now();
  const Status st = h.services.engine().Snapshot([&](ReadView& v, int64_t) {
    auto r = DatasetDigest(v, &cancel);
    return r.ok() ? Status::Ok() : r.status();
  });
  const auto took = std::chrono::steady_clock::now() - t0;
  canceller.join();
  EXPECT_TRUE(IsScanCancelled(st)) << st.ToString();
  EXPECT_LT(took, std::chrono::seconds(3));
}

INSTANTIATE_TEST_SUITE_P(Kinds, DigestCancelInsideCollection,
                         ::testing::Values("hash", "set", "zset", "list"));

TEST(Digest, ValueDigestOfMissingKeyIsZeros) {
  CommandHarness h;
  Digest20 got{1};
  ASSERT_TRUE(h.services.engine()
                  .Snapshot([&](ReadView& v, int64_t) {
                    auto r = ValueDigest(v, 0, "nokey");
                    if (r.ok()) got = *r;
                    return r.status();
                  })
                  .ok());
  EXPECT_EQ(got, Digest20{});
}

TEST(Digest, SlotRangeDigestCoversOnlyTheRangeAndIgnoresOids) {  // M7b D23
  test::CommandHarness a;
  test::CommandHarness b;
  ASSERT_EQ(b.Run({"HSET", "{foo}pad", "f", "v"}), test::Int(1));  // b's oids are shifted by one collection
  for (test::CommandHarness* h : {&a, &b}) {
    ASSERT_EQ(h->Run({"HSET", "{b}h", "f", "v"}), test::Int(1));
    ASSERT_EQ(h->Run({"RPUSH", "{b}l", "x", "y"}), test::Int(2));
    ASSERT_EQ(h->Run({"SET", "b", "1"}), test::kOk);
  }
  ASSERT_EQ(a.Run({"SET", "foo", "only on a"}), test::kOk);  // another slot
  const auto digest = [](test::CommandHarness& h, bool ttl) {
    Digest20 d{};
    EXPECT_TRUE(
        h.services.engine_
            .Snapshot([&](ReadView& v, int64_t) { return MoveInto(SlotRangeDigest(v, 3300, 3300, ttl), &d); })
            .ok());
    return DigestHex(d);
  };
  EXPECT_EQ(digest(a, false), digest(b, false));
  EXPECT_NE(digest(a, false), std::string(40, '0'));
  ASSERT_EQ(a.Run({"PEXPIREAT", "b", "1800000000000"}), test::Int(1));
  ASSERT_EQ(b.Run({"PEXPIREAT", "b", "1800000000001"}), test::Int(1));
  EXPECT_EQ(digest(a, false), digest(b, false));  // Redis's digest: "has a TTL" only
  EXPECT_NE(digest(a, true), digest(b, true));    // TTL mode: the exact deadline
}

// The slotless walk keeps the same keys as the slotted prefix scan, so the digest is layout-independent.
TEST(Digest, SlotRangeDigestIsTheSameInBothLayouts) {
  const auto digest = [](encoding::KeyLayout layout, uint16_t first, uint16_t last) {
    const encoding::ScopedKeyLayout scoped(layout);
    test::CommandHarness h;
    EXPECT_EQ(h.Run({"HSET", "{b}h", "f", "v"}), test::Int(1));
    EXPECT_EQ(h.Run({"ZADD", "{b}z", "1", "m"}), test::Int(1));
    EXPECT_EQ(h.Run({"SET", "b", "1", "PX", "100000"}), test::kOk);  // slot 3300
    EXPECT_EQ(h.Run({"SET", "foo", "2"}), test::kOk);                // slot 12182
    EXPECT_EQ(h.Run({"SET", "a", "3"}), test::kOk);                  // slot 15495
    Digest20 d{};
    EXPECT_TRUE(h.services.engine_
                    .Snapshot([&](ReadView& v, int64_t) {
                      return MoveInto(SlotRangeDigest(v, first, last, /*with_ttl=*/true), &d);
                    })
                    .ok());
    return DigestHex(d);
  };
  for (const auto& [first, last] : {std::pair<uint16_t, uint16_t>{3300, 3300}, {0, 16383}, {3301, 15494}}) {
    EXPECT_EQ(digest(encoding::KeyLayout::kSlotted, first, last),
              digest(encoding::KeyLayout::kSlotless, first, last))
        << first << "-" << last;
  }
  EXPECT_NE(digest(encoding::KeyLayout::kSlotless, 3300, 3300),
            digest(encoding::KeyLayout::kSlotless, 0, 16383));
  EXPECT_EQ(digest(encoding::KeyLayout::kSlotless, 1, 100), std::string(40, '0'));
}

}  // namespace
}  // namespace larderkv
