#include "script/script_engine.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <chrono>

#include "script/sha1hex.h"
#include "types/errors.h"

namespace larderkv {
namespace {

std::string Lower(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

}  // namespace

// Forwards the sandbox's requests to the caller and owns the per-run kill/timeout policy.
class ScriptEngine::Host final : public SandboxHost {
 public:
  Host(ScriptEngine& engine, ScriptCaller& caller, std::string sha, int64_t threshold_ms)
      : engine_(engine),
        caller_(caller),
        sha_(std::move(sha)),
        threshold_ms_(threshold_ms),
        start_(std::chrono::steady_clock::now()) {}

  std::optional<std::string> Call(const std::vector<std::string>& argv, int resp,
                                  std::string* error) noexcept override {
    try {
      return caller_.Call(argv, resp, error);
    } catch (...) {
      *error = "-" + std::string(kErrInternal);
      return std::nullopt;
    }
  }

  bool CommandExists(std::string_view name) const noexcept override {
    try {
      return caller_.CommandExists(name);
    } catch (...) {
      return false;
    }
  }

  void Log(int level, std::string_view msg) noexcept override {
    static constexpr spdlog::level::level_enum kLevels[] = {spdlog::level::debug, spdlog::level::debug,
                                                            spdlog::level::info, spdlog::level::warn};
    try {
      spdlog::log(kLevels[std::clamp(level, 0, 3)], "{}", msg);
    } catch (...) {  // logging must not unwind through Lua
      return;
    }
  }

  bool ShouldKill() noexcept override {
    if (engine_.phase_.load() == kKilled || engine_.shutdown_.load()) return true;
    int expected = kRunning;
    if (ElapsedMs() >= threshold_ms_ &&  // script.c:80-109
        engine_.phase_.compare_exchange_strong(expected, kTimedOut)) {
      WarnSlow();
      try {
        if (engine_.on_timeout_) engine_.on_timeout_();  // even if the warning failed: waiters must wake
      } catch (...) {  // cannot unwind through Lua (nor log safely); waiters still wake when it ends
        return false;
      }
    }
    return false;
  }

 private:
  void WarnSlow() const noexcept {
    try {
      spdlog::warn(
          "Slow script detected: still in execution after {} milliseconds. You can try killing the "
          "script using the SCRIPT KILL command. Script name is: {}.",
          ElapsedMs(), sha_);
    } catch (...) {  // the warning is best-effort; the timeout flag is already set
      return;
    }
  }

  int64_t ElapsedMs() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_)
        .count();
  }

  ScriptEngine& engine_;
  ScriptCaller& caller_;
  std::string sha_;
  int64_t threshold_ms_;
  std::chrono::steady_clock::time_point start_;
};

ScriptEngine::ScriptEngine() : sandbox_(LuaSandbox::Create()) { lua_memory_ = sandbox_->memory_bytes(); }

Result<std::string> ScriptEngine::LookupOrCompile(std::string_view script, bool by_sha) {
  if (by_sha) {
    std::string sha = Lower(script);
    if (scripts_.find(sha) == scripts_.end()) return Status::UserError(std::string(kErrNoScript));
    return sha;
  }
  std::string sha = Sha1Hex(script);
  if (scripts_.find(sha) != scripts_.end()) return sha;
  Result<ParsedScript> parsed = ParseShebang(script);
  if (!parsed.ok()) return parsed.status();
  Status st = sandbox_->Compile(sha, parsed->code);
  if (!st.ok()) return st;
  scripts_.emplace(sha, Script{parsed->flags});
  cached_ = scripts_.size();
  return sha;
}

ScriptEngine::EvalResult ScriptEngine::Eval(const EvalRequest& req, ScriptCaller& caller,
                                            resp::ReplyBuilder& out) {
  std::lock_guard<std::mutex> lock(mu_);
  Result<std::string> sha = LookupOrCompile(req.script, req.by_sha);
  if (!sha.ok()) {
    out.Error(sha.status().message());
    return {};
  }
  const ScriptFlags flags = scripts_.at(*sha).flags;
  if (req.cluster && flags.shebang &&
      flags.no_cluster) {  // scriptPrepareForRun (script.c:141), checked first
    out.Error(kErrScriptNoCluster);
    return {};
  }
  if (req.replica && flags.shebang && !flags.no_writes) {  // scriptPrepareForRun, before the *_ro rule
    out.Error(kErrReadOnlyReplica);
    return {};
  }
  if (req.read_only_command && flags.shebang && !flags.no_writes) {
    out.Error(kErrRoScriptWithWriteFlag);
    return {};
  }
  caller.SetReadOnly(req.read_only_command || flags.no_writes);
  caller.SetCrossSlotAllowed(!flags.shebang || flags.allow_cross_slot);
  static const std::vector<std::string> kNone;
  struct RunGuard {  // also runs when Run throws, so BUSY cannot stick
    ScriptEngine& e;
    ~RunGuard() {
      e.phase_ = kIdle;
      e.lua_memory_ = e.sandbox_->memory_bytes();
    }
  } guard{*this};
  phase_ = kRunning;
  Host host(*this, caller, *sha, req.busy_threshold_ms);
  const size_t reply_start = out.buffer().size();
  const auto r =
      sandbox_->Run(*sha, req.keys != nullptr ? *req.keys : kNone, req.args != nullptr ? *req.args : kNone,
                    host, {req.busy_threshold_ms > 0}, out);
  // B1: the run ends here, atomically with Kill()'s CAS. A Kill() that won after the script's last kill
  // check answered +OK, so it must still kill this run: its reply becomes the kill error (with no location
  // suffix, as WriteScriptError formats a location-less error) and the caller undoes its writes. Any later
  // Kill() sees kIdle and answers NOTBUSY.
  if (phase_.exchange(kIdle) == kKilled && !r.killed) {
    out.Truncate(reply_start);
    out.Error("ERR " + std::string(kScriptErrKilled));
    return {true};
  }
  return {r.killed};
}

std::optional<ScriptFlags> ScriptEngine::PeekFlags(std::string_view script, bool by_sha) const {
  std::unique_lock<std::mutex> lock(mu_, std::try_to_lock);
  if (!lock.owns_lock()) return std::nullopt;  // a script is running: the BUSY check answers
  const auto it = scripts_.find(by_sha ? Lower(script) : Sha1Hex(script));
  if (it != scripts_.end()) return it->second.flags;
  if (by_sha) return std::nullopt;
  const Result<ParsedScript> parsed = ParseShebang(script);
  if (!parsed.ok()) return std::nullopt;
  return parsed->flags;
}

Result<std::string> ScriptEngine::Load(std::string_view body) {
  std::lock_guard<std::mutex> lock(mu_);
  Result<std::string> sha = LookupOrCompile(body, false);
  lua_memory_ = sandbox_->memory_bytes();  // INFO used_memory_lua, as after EVAL
  return sha;
}

std::vector<bool> ScriptEngine::Exists(const std::vector<std::string>& shas) const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<bool> out;
  out.reserve(shas.size());
  for (const std::string& s : shas) out.push_back(scripts_.find(Lower(s)) != scripts_.end());
  return out;
}

void ScriptEngine::Flush() {
  std::lock_guard<std::mutex> lock(mu_);
  scripts_.clear();
  sandbox_ = LuaSandbox::Create();  // the old state's destructor runs the full GC and close
  cached_ = 0;
  lua_memory_ = sandbox_->memory_bytes();
}

bool ScriptEngine::TimedOut() const noexcept {
  return phase_.load() >= kTimedOut || forced_timed_out_.load();
}

bool ScriptEngine::Kill() noexcept {
  int expected = kTimedOut;
  return phase_.compare_exchange_strong(expected, kKilled);
}

void ScriptEngine::KillForShutdown() noexcept { shutdown_ = true; }

void ScriptEngine::SetOnTimeout(std::function<void()> fn) {
  std::lock_guard<std::mutex> lock(mu_);
  on_timeout_ = std::move(fn);
}

}  // namespace larderkv
