#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace larderkv {

// What the storage says of its flushes (TidesStorage::ReadFlushHealth).
struct FlushReading {
  bool failing = false;  // the last flush did not install, so every newer memtable waits
  std::chrono::microseconds failing_for{0};
  uint64_t failures = 0;   // failed flushes since the store opened, each retry counted
  std::string last_error;  // the last failure, kept after flushes install again; empty for none
};

// stop-writes-on-flush-error, after Redis's stop-writes-on-bgsave-error. A flush that fails keeps its
// memtable and its log, and every newer one waits behind it so the read order holds, so while flushes keep
// failing memory and logs grow until one installs. Once they have failed for longer than the configured
// bound, writes are refused with MISCONF, except the commands that remove keys; reads and admin commands go
// on. It clears by itself at the first reading after a flush installs. The storage is read once a tick on
// this class's own thread; Refusing() is one atomic load, for the command path.
class FlushErrorGuard {
 public:
  struct Options {
    std::chrono::milliseconds tick{1000};
    std::function<std::optional<FlushReading>()> read;  // nullopt: unreadable, the last reading stands
  };
  struct State {
    FlushReading reading;
    bool refusing = false;
  };

  explicit FlushErrorGuard(Options options) : options_(std::move(options)) {}
  ~FlushErrorGuard() { Stop(); }
  FlushErrorGuard(const FlushErrorGuard&) = delete;
  FlushErrorGuard& operator=(const FlushErrorGuard&) = delete;

  // stop-writes-on-flush-error and stop-writes-on-flush-error-after; applied to the last reading at once.
  void Configure(bool enabled, std::chrono::seconds after);
  void Poll();  // one reading and the decision; the thread calls it every tick
  bool Refusing() const { return refusing_.load(std::memory_order_relaxed); }
  State state() const;

  // Start/Stop are not concurrent with each other.
  void Start();
  void Stop();

 private:
  void Decide();  // under mu_
  void Loop();

  Options options_;
  std::atomic<bool> refusing_{false};
  mutable std::mutex mu_;
  bool enabled_ = true;
  std::chrono::seconds after_{60};
  FlushReading reading_;
  std::condition_variable cv_;
  bool stop_ = false;
  std::thread thread_;
};

}  // namespace larderkv
