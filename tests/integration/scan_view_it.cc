// Issue #2, spec §7.2: a TidesDB snapshot opened by Engine::OpenScanView stays valid and consistent after
// the gate is released, across what may now commit while it is open: an exclusive FLUSHALL (range deletes),
// an EXEC batch, and flush, compaction and value-log GC. These decide whether KEYS keeps one view for the
// whole call or reads in chunks (the spec's fallback).
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/clock.h"
#include "encoding/key_codec.h"
#include "exec/engine.h"
#include "exec/lock_manager.h"
#include "storage/tides_storage.h"
#include "support/temp_dir.h"
#include "types/keyspace.h"

namespace larderkv::test {
namespace {

using namespace std::chrono_literals;

std::string Key(int i) { return encoding::MetaKeyFor(0, "key:" + std::to_string(i)); }

// gen 0 is what the view must see; later generations differ in every value.
std::string Value(int i, int gen, size_t size) {
  std::string v = "v" + std::to_string(gen) + ":" + std::to_string(i) + ":";
  v.resize(size, static_cast<char>('a' + gen));
  return v;
}

struct Store {
  TempDir dir{"larderkv-scanview"};
  std::unique_ptr<TidesStorage> storage;
  LockManager locks;
  SystemClock clock;
  std::unique_ptr<Engine> engine;

  explicit Store(size_t vlog_segment_size = 0) {
    StorageOptions o;
    o.path = (dir.path() / "db").string();
    o.sync_mode = SyncMode::kNone;
    o.vlog_segment_size = vlog_segment_size;
    o.compression = Compression::kNone;  // LZ4 shrinks the repetitive values below one value-log segment
    auto s = TidesStorage::Open(o);
    EXPECT_TRUE(s.ok()) << s.status().ToString();
    if (s.ok()) storage = std::move(s).value();
    if (storage) engine = std::make_unique<Engine>(*storage, locks, clock);
  }
  ~Store() {
    engine.reset();
    storage.reset();  // before dir removes the files
  }

  // Generation `gen` of keys [0, n), committed in chunks outside the gate (only storage is under test).
  void Fill(int n, int gen, size_t size) {
    constexpr int kChunk = 2000;
    for (int lo = 0; lo < n; lo += kChunk) {
      auto txn = storage->BeginWrite();
      ASSERT_TRUE(txn.ok()) << txn.status().ToString();
      for (int i = lo; i < n && i < lo + kChunk; ++i)
        ASSERT_TRUE((*txn)->Put(ColumnFamily::kMeta, Key(i), Value(i, gen, size)).ok());
      ASSERT_TRUE((*txn)->Commit().ok());
    }
  }
};

// Iterates the whole meta CF of `view`; every value must be generation 0 of its key.
struct ViewCheck {
  size_t count = 0;
  size_t wrong = 0;
  Status status;
};
ViewCheck CheckView(ReadView& view, size_t size) {
  ViewCheck out;
  auto it = view.NewIterator(ColumnFamily::kMeta);
  if (!it.ok()) {
    out.status = it.status();
    return out;
  }
  for (out.status = (*it)->SeekToFirst(); out.status.ok() && (*it)->Valid(); out.status = (*it)->Next()) {
    const std::string_view key = (*it)->key();
    const std::string_view value = (*it)->value();
    ++out.count;
    // "v0:<i>:" names the key it was written for
    const size_t colon = value.find(':', 3);
    const bool ok = value.size() == size && value.starts_with("v0:") && colon != std::string_view::npos &&
                    Key(std::stoi(std::string(value.substr(3, colon - 3)))) == key;
    if (!ok) ++out.wrong;
  }
  return out;
}

TEST(ScanViewIT, ViewSurvivesFlushAllRangeDelete) {
  Store s;
  ASSERT_NE(s.engine, nullptr);
  constexpr int kKeys = 200'000;
  constexpr size_t kSize = 16;
  s.Fill(kKeys, 0, kSize);
  auto sv = s.engine->OpenScanView();
  ASSERT_TRUE(sv.ok()) << sv.status().ToString();

  ASSERT_TRUE(s.engine->WriteExclusive([](WriteTxn& txn, int64_t) { return FlushAll(txn); }).ok());
  ASSERT_TRUE(s.storage->Checkpoint().ok());  // the range deletes reach an sstable too

  const ViewCheck c = CheckView(*sv->view, kSize);
  EXPECT_TRUE(c.status.ok()) << c.status.ToString();
  EXPECT_EQ(c.count, static_cast<size_t>(kKeys));
  EXPECT_EQ(c.wrong, 0u);
  auto now = s.storage->BeginSnapshot();  // and the flush did happen
  ASSERT_TRUE(now.ok());
  EXPECT_EQ(CheckView(**now, kSize).count, 0u);
}

TEST(ScanViewIT, ViewSurvivesExecBatch) {
  Store s;
  ASSERT_NE(s.engine, nullptr);
  constexpr int kKeys = 200'000;
  constexpr int kOverwritten = 1000;
  constexpr size_t kSize = 16;
  s.Fill(kKeys, 0, kSize);
  auto sv = s.engine->OpenScanView();
  ASSERT_TRUE(sv.ok()) << sv.status().ToString();

  {
    auto batch = s.engine->BeginBatch();  // EXEC: the gate exclusively, one transaction
    ASSERT_TRUE(batch.ok()) << batch.status().ToString();
    for (int i = 0; i < kKeys; i += kKeys / kOverwritten) {
      const std::string user_key = "key:" + std::to_string(i);
      ASSERT_TRUE(s.engine
                      ->Write(0, {user_key},
                              [&](WriteTxn& txn, int64_t) {
                                return txn.Put(ColumnFamily::kMeta, Key(i), Value(i, 1, kSize));
                              })
                      .ok());
    }
    ASSERT_TRUE((*batch)->Commit().ok());
  }

  const ViewCheck c = CheckView(*sv->view, kSize);
  EXPECT_TRUE(c.status.ok()) << c.status.ToString();
  EXPECT_EQ(c.count, static_cast<size_t>(kKeys));
  EXPECT_EQ(c.wrong, 0u);  // the batch's 1000 new values are not seen
  auto now = s.storage->BeginSnapshot();
  ASSERT_TRUE(now.ok());
  EXPECT_EQ(CheckView(**now, kSize).wrong, static_cast<size_t>(kOverwritten));  // and they did commit
}

// Compacts the meta CF, then waits (up to `wait`) for a value-log reclaim after `gc_finished` to finish.
// Compact answers Busy while the background scheduler compacts the family; that is retried.
StorageStats CompactAndReclaim(TidesStorage& storage, uint64_t gc_finished, std::chrono::seconds wait) {
  const auto deadline = std::chrono::steady_clock::now() + wait;
  Status compacted = storage.Compact(ColumnFamily::kMeta);
  while (compacted.code() == StatusCode::kBusy && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(50ms);
    compacted = storage.Compact(ColumnFamily::kMeta);
  }
  EXPECT_TRUE(compacted.ok()) << compacted.ToString();
  StorageStats out;
  for (;;) {
    auto st = storage.Stats();
    EXPECT_TRUE(st.ok());
    if (!st.ok()) return out;
    out = *st;
    if (out.vlog.gc_finished > gc_finished && out.vlog.gc_active == 0) return out;
    if (std::chrono::steady_clock::now() > deadline) return out;
    std::this_thread::sleep_for(100ms);
  }
}

// 1 KiB values reach TidesDB's separation threshold, so they live in the value log. Value-log GC is not
// exposed by the Storage API or DEBUG: TidesDB queues a reclaim itself, after a compaction job and on every
// scheduler tick, once the log has two segments and a segment's worth of unreferenced bytes. 4 MiB segments
// (TidesDB's floor for a reclaim is a 4 MiB log) let three generations of 20k values (~60 MiB) meet that,
// with generation 0 alone filling the first segments.
TEST(ScanViewIT, ViewSurvivesCompactionAndVlogGc) {
  Store s(4u << 20);
  ASSERT_NE(s.engine, nullptr);
  constexpr int kKeys = 20'000;
  constexpr size_t kSize = 1024;
  s.Fill(kKeys, 0, kSize);
  ASSERT_TRUE(s.storage->Checkpoint().ok());
  auto before = s.storage->Stats();
  ASSERT_TRUE(before.ok());
  auto sv = s.engine->OpenScanView();
  ASSERT_TRUE(sv.ok()) << sv.status().ToString();

  for (int gen = 1; gen <= 2; ++gen) {
    s.Fill(kKeys, gen, kSize);
    ASSERT_TRUE(s.storage->Checkpoint().ok());  // flush
  }
  {
    auto grown = s.storage->Stats();
    ASSERT_TRUE(grown.ok());
    ASSERT_GE(grown->vlog.segment_count, 2u)
        << "the fills left the value log at " << grown->vlog.segment_count
        << " segment(s): no reclaim can run";
  }
  const StorageStats open = CompactAndReclaim(*s.storage, before->vlog.gc_finished, 20s);
  RecordProperty("vlog_gc_while_open", std::to_string(open.vlog.gc_finished - before->vlog.gc_finished));
  RecordProperty("vlog_retired_while_open",
                 std::to_string(open.vlog.segments_retired - before->vlog.segments_retired));
  RecordProperty("vlog_file_mib", std::to_string(open.vlog.file_size >> 20));
  RecordProperty("vlog_segments", std::to_string(open.vlog.segment_count));
  RecordProperty("vlog_live_mib", std::to_string(open.vlog.live_bytes >> 20));
  EXPECT_GT(open.vlog.gc_finished, before->vlog.gc_finished) << "no value-log reclaim ran";

  const ViewCheck c = CheckView(*sv->view, kSize);
  EXPECT_TRUE(c.status.ok()) << c.status.ToString();  // no IOError from a reclaimed segment
  EXPECT_EQ(c.count, static_cast<size_t>(kKeys));
  EXPECT_EQ(c.wrong, 0u);

  // The control: generation 0 is dead to the latest data, so only the view kept its segment. Once the view
  // is gone, a reclaim drops a segment. TidesDB queues one only when the log has grown a segment past what
  // its last pass found live (the view's data counted), so each round writes a generation.
  sv->view.reset();
  StorageStats closed = open;
  for (int gen = 3; gen <= 4 && closed.vlog.segments_retired == before->vlog.segments_retired; ++gen) {
    s.Fill(kKeys, gen, kSize);
    ASSERT_TRUE(s.storage->Checkpoint().ok());
    closed = CompactAndReclaim(*s.storage, closed.vlog.gc_finished, 10s);
  }
  RecordProperty("vlog_retired_after_close",
                 std::to_string(closed.vlog.segments_retired - before->vlog.segments_retired));
  EXPECT_GT(closed.vlog.segments_retired, before->vlog.segments_retired) << "the setup never reclaims";
}

}  // namespace
}  // namespace larderkv::test
