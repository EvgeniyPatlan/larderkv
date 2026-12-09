#pragma once
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <future>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "commands/all_commands.h"
#include "commands/blocking_serve.h"
#include "common/coding.h"
#include "common/crc16.h"
#include "encoding/key_codec.h"
#include "encoding/meta_codec.h"
#include "encoding/object_codec.h"
#include "server/connection_block_handler.h"
#include "support/fake_link.h"
#include "support/fake_server_services.h"
#include "types/object_store.h"
#include "types/scan.h"
#include "types/string_type.h"

namespace larderkv::test {

// Expected RESP2 reply bytes.
inline const std::string kOk = "+OK\r\n";
inline const std::string kNil = "$-1\r\n";
inline std::string Bulk(std::string_view s) {
  return "$" + std::to_string(s.size()) + "\r\n" + std::string(s) + "\r\n";
}
inline std::string Int(int64_t n) { return ":" + std::to_string(n) + "\r\n"; }
inline std::string Err(std::string_view msg) { return "-" + std::string(msg) + "\r\n"; }
inline std::string Arr(std::initializer_list<std::string> items) {
  std::string out = "*" + std::to_string(items.size()) + "\r\n";
  for (const auto& i : items) out += i;
  return out;
}

// Runs commands through the real registry + Dispatch, returning raw reply bytes.
struct CommandHarness {
  CommandHarness() {
    RegisterAllCommands(services.registry_);
    session.id = 7;
    session.authenticated = true;
    session.link = link;
  }

  // Writes prefix<i> = "v" (i < n) in db straight through the engine, 1000 keys per exclusive write. One
  // commit per key copies the whole in-memory store each time, so a big fill through Run is quadratic
  // (minutes under TSan); a few batches are not. expire_in_ms > 0 gives every key that TTL.
  void FillKeys(int db, size_t n, const std::string& prefix, int64_t expire_in_ms = 0) {
    constexpr size_t kBatch = 1000;
    for (size_t base = 0; base < n; base += kBatch) {
      const Status st = services.engine().WriteExclusive([&](WriteTxn& txn, int64_t now_ms) {
        SetOptions opts;
        if (expire_in_ms > 0) opts.expire_ms = now_ms + expire_in_ms;
        for (size_t i = base; i < std::min(n, base + kBatch); ++i) {
          SetResult ignored;
          if (Status s = StringSet(txn, db, prefix + std::to_string(i), "v", opts, now_ms, &ignored); !s.ok())
            return s;
        }
        return Status::Ok();
      });
      ASSERT_TRUE(st.ok()) << st.ToString();
    }
  }

  // As a client sees it: a command that parks (KEYS, DEBUG DIGEST on the scan pool; issue #2) answers once
  // its reply is delivered through the link (waited for, up to kParkedWait).
  std::string Run(const ArgList& argv) {
    const bool was_parked = session.parked != nullptr;
    std::string out = Dispatch(argv);
    if (was_parked || session.parked == nullptr) return out;
    for (const std::string& r : TakeParked(kParkedWait)) out += r;
    return out;
  }
  // Binary-safe: each element keeps its length (std::string arguments may hold NULs).
  std::string Run(std::initializer_list<std::string_view> argv) {
    return Run(ArgList(argv.begin(), argv.end()));
  }
  // Runs the command and returns what it wrote at once: a parked command's reply comes later (TakeParked).
  std::string Dispatch(const ArgList& argv) {
    ConnectionBlockHandler block(services.blocking_, session, argv, ready);
    ExecContext ctx{session, reply, services, &block, &ready};
    DispatchAndServe(services.registry(), ctx, argv);
    return reply.Take();
  }
  std::string Dispatch(std::initializer_list<std::string_view> argv) {
    return Dispatch(ArgList(argv.begin(), argv.end()));
  }
  static constexpr std::chrono::seconds kParkedWait{10};

  // What the connection does on ClientLink::Resume: re-dispatch the parked command.
  std::string RunPostponed() {
    if (!session.postponed) return "<nothing postponed>";
    ArgList argv = std::move(*session.postponed);
    session.postponed.reset();
    return Run(argv);
  }

  void RequirePassword(const std::string& pass) {
    EXPECT_TRUE(services.config_.Set("requirepass", pass, true).ok());
    session.authenticated = false;
  }

  FakeClock& clock() { return services.clock_; }

  // Writes a raw metadata record (and its expire entry), e.g. a hash, so WRONGTYPE paths
  // are testable before M3 has hash commands.
  void SeedMeta(uint8_t db, const std::string& key, const encoding::Metadata& meta,
                std::string_view payload = {}) {
    auto txn = services.storage_.BeginWrite();
    ASSERT_TRUE(txn.ok());
    ASSERT_TRUE(
        (*txn)
            ->Put(ColumnFamily::kMeta, encoding::MetaKeyFor(db, key), encoding::EncodeMetadata(meta, payload))
            .ok());
    if (meta.expire_ms != 0) {
      ASSERT_TRUE((*txn)
                      ->Put(ColumnFamily::kExpire,
                            encoding::ExpireKeyFor(db, static_cast<uint64_t>(meta.expire_ms), key),
                            ExpireValue(meta.oid))
                      .ok());
    }
    ASSERT_TRUE((*txn)->Commit().ok());
  }

  // Switches the harness connection to RESP3 (as HELLO 3 would).
  void Resp3() {
    reply.SetProtocol(3);
    session.protocol = 3;  // a blocked command's reply is built later from the session copy
  }

  // Replies delivered to this harness's session while it was blocked; clears session.blocked as the
  // connection does when it receives them.
  std::vector<std::string> TakeUnblocked() {
    auto replies = link->Take();
    if (!replies.empty()) session.blocked.reset();
    return replies;
  }

  // Waits up to `timeout` for the parked command's reply (delivered from another thread); clears
  // session.parked as the connection does when it receives it.
  std::vector<std::string> TakeParked(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::vector<std::string> replies = link->Take();
    while (replies.empty() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      replies = link->Take();
    }
    if (!replies.empty()) session.parked.reset();
    return replies;
  }

  // A hash metadata record with object id `oid`; with_field also stores one subkey field, so
  // tests can assert that overwriting/deleting the key drops its collection data.
  void SeedHash(uint8_t db, const std::string& key, uint64_t oid, bool with_field) {
    encoding::Metadata meta;
    meta.type = encoding::ValueType::kHash;
    meta.oid = oid;
    meta.size = with_field ? 1 : 0;
    SeedMeta(db, key, meta);
    if (!with_field) return;
    auto txn = services.storage_.BeginWrite();
    ASSERT_TRUE(txn.ok());
    ASSERT_TRUE(
        (*txn)
            ->Put(ColumnFamily::kSubkey, encoding::EncodeSubkey(db, KeySlot(key), oid, "field"), "value")
            .ok());
    ASSERT_TRUE((*txn)->Commit().ok());
  }

  // The stored absolute deadline of (db, key): -1 when it has none, -2 when the key has no
  // meta record. Reads raw storage, so an expired-but-unreaped key still reports its deadline.
  int64_t ExpireOf(uint8_t db, std::string_view key) {
    const auto& meta = Cf(ColumnFamily::kMeta);
    auto it = meta.find(encoding::MetaKeyFor(db, key));
    if (it == meta.end()) return -2;
    auto decoded = encoding::DecodeMetadata(it->second);
    EXPECT_TRUE(decoded.ok());
    if (!decoded.ok()) return -2;
    return decoded->meta.expire_ms == 0 ? -1 : decoded->meta.expire_ms;
  }

  // Raw CF contents, for asserting on index entries.
  const InMemoryStorage::Table& Cf(ColumnFamily cf) {
    snapshot_ = services.storage_.Current();
    return (*snapshot_)[CfIndex(cf)];
  }

  FakeServerServices services;
  Session session;
  resp::ReplyBuilder reply;
  std::shared_ptr<FakeLink> link = std::make_shared<FakeLink>();
  ReadyKeys ready;
  std::shared_ptr<const InMemoryStorage::Tables> snapshot_;
};

// Keeps a scan pool's thread busy until Release (or destruction), so a job submitted meanwhile stays queued.
// The harness pool has one thread.
// The hidden scan-key-delay-us knob for one test (it is process-wide).
struct ScopedScanKeyDelay {
  explicit ScopedScanKeyDelay(int us) { SetScanKeyDelayUs(us); }
  ~ScopedScanKeyDelay() { SetScanKeyDelayUs(0); }
  ScopedScanKeyDelay(const ScopedScanKeyDelay&) = delete;
  ScopedScanKeyDelay& operator=(const ScopedScanKeyDelay&) = delete;
};

class ScanPoolHold {
 public:
  explicit ScanPoolHold(ScanExecutor& pool) {
    auto started = std::make_shared<std::promise<void>>();
    std::shared_future<void> release = release_.get_future().share();
    std::future<void> running = started->get_future();
    EXPECT_TRUE(pool.Submit({nullptr,
                             [started, release] {
                               started->set_value();
                               release.wait();
                             },
                             {}}));
    running.wait();
  }
  ~ScanPoolHold() { Release(); }
  ScanPoolHold(const ScanPoolHold&) = delete;
  ScanPoolHold& operator=(const ScanPoolHold&) = delete;
  void Release() {
    if (!released_) release_.set_value();
    released_ = true;
  }

 private:
  std::promise<void> release_;
  bool released_ = false;
};

// Client ids for SecondClient: unique per test process and clear of the ids tests assign by hand (< 100)
// and of CommandHarness's 7, so two waiters never share an id in the BlockingRegistry.
inline uint64_t NextSecondClientId() {
  static uint64_t next = 100;
  return next++;
}

// Another connection on the same server as `main` (shares storage, registry and clock).
struct SecondClient {
  explicit SecondClient(CommandHarness& main) : h(main) {
    session.id = NextSecondClientId();
    session.authenticated = true;
    session.link = link;
  }
  // As CommandHarness::Run: waits for a parked command's reply.
  std::string Run(const ArgList& argv) {
    const bool was_parked = session.parked != nullptr;
    ConnectionBlockHandler block(h.services.blocking_, session, argv, ready);
    ExecContext ctx{session, reply, h.services, &block, &ready};
    DispatchAndServe(h.services.registry(), ctx, argv);
    std::string out = reply.Take();
    if (was_parked || session.parked == nullptr) return out;
    const auto deadline = std::chrono::steady_clock::now() + CommandHarness::kParkedWait;
    std::vector<std::string> replies = link->Take();
    while (replies.empty() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      replies = link->Take();
    }
    if (!replies.empty()) session.parked.reset();
    for (const std::string& r : replies) out += r;
    return out;
  }
  std::string Run(std::initializer_list<std::string_view> argv) {
    return Run(ArgList(argv.begin(), argv.end()));
  }
  std::vector<std::string> TakeUnblocked() {
    auto replies = link->Take();
    if (!replies.empty()) session.blocked.reset();
    return replies;
  }
  // What the connection does on ClientLink::Resume: re-dispatch the parked command.
  std::string RunPostponed() {
    if (!session.postponed) return "<nothing postponed>";
    ArgList argv = std::move(*session.postponed);
    session.postponed.reset();
    return Run(argv);
  }

  CommandHarness& h;
  Session session;
  resp::ReplyBuilder reply;
  std::shared_ptr<FakeLink> link = std::make_shared<FakeLink>();
  ReadyKeys ready;
};

}  // namespace larderkv::test
