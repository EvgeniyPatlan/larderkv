#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "server/session.h"

namespace larderkv {

// What CLIENT LIST shows of one client connection (Redis 7.2 catClientInfoString). Times are milliseconds on
// ClientClockMs()'s clock; fields LarderKV does not track are absent here and printed as 0 or neutral.
struct ClientRecord {
  uint64_t id = 0;
  std::string addr;   // "ip:port" of the peer
  std::string laddr;  // "ip:port" this side
  int fd = -1;
  std::string name;  // CLIENT SETNAME
  std::string lib_name;
  std::string lib_ver;
  int64_t created_ms = 0;
  int64_t last_ms = 0;  // the last command
  std::string flags = "N";
  int db = 0;
  int multi = -1;  // -1 outside MULTI, else the queued count
  uint64_t qbuf = 0;
  uint64_t qbuf_free = 0;
  uint64_t obl = 0;
  uint64_t oll = 0;
  uint64_t omem = 0;
  uint64_t tot_mem = 0;
  // "get", "client|list"; empty = none yet (printed NULL). Static storage (Session::last_cmd): the command
  // registry's names or the command metadata, which outlive every connection and every snapshot.
  std::string_view last_cmd;
  int resp = 2;
};

// The clock ClientRecord's times are on (steady, milliseconds): CLIENT LIST's age and idle are differences.
int64_t ClientClockMs();

// Copies what the session tracks (name, lib name/version, db, flags, MULTI count, last command, RESP version)
// into `r`. A string is assigned only when it changed, so an unchanged session costs no allocation. Flags: x
// in MULTI, b blocked or postponed by CLIENT PAUSE (Redis blocks a postponed client), r after READONLY, else
// N.
void ApplySession(const Session& s, ClientRecord* r);

// One CLIENT LIST line, without its newline, in Redis 7.2's field order; age and idle in seconds at `now_ms`.
std::string FormatClientLine(const ClientRecord& r, int64_t now_ms);

// The server's client connections, for CLIENT LIST / CLIENT INFO (spec "Calls I made"). Each connection owns
// a Handle to its record and updates it on its own thread under that record's lock; Snapshot holds the
// registry mutex only to collect the records, then copies each under its own lock. Nothing is formatted under
// any lock, so CLIENT LIST never holds a lock a network thread waits for while it formats. Thread-safe; a
// Handle may outlive the registry.
class ClientRegistry {
  struct Entry {
    explicit Entry(uint64_t i) : id(i) {}
    const uint64_t id;  // the map key, readable without `mu`
    mutable std::mutex mu;
    ClientRecord rec;  // under `mu`
  };
  struct State {
    std::mutex mu;
    std::map<uint64_t, std::shared_ptr<Entry>> entries;  // by id: CLIENT LIST lists in connection order
  };

 public:
  class Handle {
   public:
    Handle() = default;
    ~Handle() { Reset(); }
    Handle(Handle&& o) noexcept = default;
    Handle& operator=(Handle&& o) noexcept;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    explicit operator bool() const { return entry_ != nullptr; }
    // Copies what changes after registration (name, library, times, flags, db, MULTI count, buffer sizes,
    // last command, RESP version) from `r` into the registered record under its lock; id, addresses, fd and
    // creation time stay as added. Copy-assignment reuses the strings' capacity, so a steady client allocates
    // nothing.
    void Update(const ClientRecord& r);
    void Reset();  // unregisters now; a no-op on an empty Handle

   private:
    friend class ClientRegistry;
    Handle(std::shared_ptr<State> state, std::shared_ptr<Entry> entry)
        : state_(std::move(state)), entry_(std::move(entry)) {}
    std::shared_ptr<State> state_;
    std::shared_ptr<Entry> entry_;
  };

  Handle Add(ClientRecord initial);
  // Copies of the records `keep` accepts, by id. `keep` runs on each copy, outside every lock.
  std::vector<ClientRecord> Snapshot(const std::function<bool(const ClientRecord&)>& keep) const;
  std::optional<ClientRecord> Get(uint64_t id) const;
  size_t size() const;

 private:
  std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace larderkv
