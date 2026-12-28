#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "commands/all_commands.h"
#include "commands/command_meta.h"
#include "commands/info.h"
#include "commands/key_extraction.h"
#include "commands/reply_util.h"
#include "commands/server_services.h"
#include "common/string_util.h"
#include "script/script_engine.h"
#include "server/key_count_cache.h"
#include "server/latency_monitor.h"
#include "server/slowlog.h"
#include "spdlog/spdlog.h"
#include "types/errors.h"

namespace larderkv {
namespace {

using Fields = std::vector<std::pair<std::string, std::string>>;

std::string Section(const std::string& title, const Fields& fields) {
  std::string out = "# " + title + "\r\n";
  for (const auto& [k, v] : fields) {
    out += k;
    out += ':';
    out += v;
    out += "\r\n";
  }
  return out;
}

// hits / (hits + misses) to four decimals; 0.0000 before any lookup.
std::string BlockCacheHitRate(const ServerStats& s) {
  const double total =
      static_cast<double>(s.storage_block_cache_hits) + static_cast<double>(s.storage_block_cache_misses);
  const double rate = total > 0 ? static_cast<double>(s.storage_block_cache_hits) / total : 0.0;
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.4f", rate);
  return buf;
}

// loading, async_loading, rdb_last_save_time, the LarderKV fields, then (only while loading) the progress
// fields (server.c:5754, 5859-5870). total_bytes and rdb_used_mem are 0 on a stream: the percentage is 0.00.
Fields PersistenceFields(const ServerStats& s) {
  Fields f = {{"loading", s.loading ? "1" : "0"},
              {"async_loading", "0"},
              {"rdb_last_save_time", std::to_string(s.last_save_unix)},
              {"storage_engine", "tidesdb"},
              {"dir", s.data_dir},
              {"sync_mode", s.sync_mode},
              {"compression", s.storage_compression},
              {"sstable_keys", std::to_string(s.storage_keys)},
              {"tombstones", std::to_string(s.storage_tombstones)},
              {"flushes", std::to_string(s.storage_flushes)},
              {"flush_status", s.flush_failing ? "err" : "ok"},
              {"flush_failing_seconds", std::to_string(s.flush_failing_seconds)},
              {"flush_failures", std::to_string(s.flush_failures)},
              {"flush_last_error", s.flush_last_error.empty() ? "none" : s.flush_last_error},
              {"flush_writes_stopped", s.flush_writes_stopped ? "1" : "0"},
              {"compactions", std::to_string(s.storage_compactions)},
              {"storage_compaction_pending", std::to_string(s.storage_compaction_pending)},
              {"storage_memtable_queue_bytes", std::to_string(s.storage_memtable_queue_bytes)},
              {"storage_writes_throttled", std::to_string(s.storage_writes_throttled)},
              {"storage_writes_blocked", std::to_string(s.storage_writes_blocked)},
              {"storage_write_stall_us", std::to_string(s.storage_write_stall_us)},
              {"storage_block_cache_bytes", std::to_string(s.storage_block_cache_bytes)},
              {"storage_block_cache_entries", std::to_string(s.storage_block_cache_entries)},
              {"storage_block_cache_hits", std::to_string(s.storage_block_cache_hits)},
              {"storage_block_cache_misses", std::to_string(s.storage_block_cache_misses)},
              {"storage_block_cache_hit_rate", BlockCacheHitRate(s)},
              {"background_compactions", std::to_string(s.background_compactions)},
              {"background_compaction_failures", std::to_string(s.background_compaction_failures)}};
  for (const auto& [name, value] : s.storage_vlog)
    f.emplace_back("storage_vlog_" + name, std::to_string(value));
  for (const auto& io : s.storage_cf_io) {
    const std::string p = "cf_" + io.name + "_";
    f.insert(f.end(), {{p + "flush_bytes_written", std::to_string(io.flush_bytes_written)},
                       {p + "compaction_bytes_read", std::to_string(io.compaction_bytes_read)},
                       {p + "compaction_bytes_written", std::to_string(io.compaction_bytes_written)},
                       {p + "user_bytes_written", std::to_string(io.user_bytes_written)},
                       {p + "levels", io.levels}});
    const std::string sched = p + "sched_";
    for (const auto& [name, value] : io.sched) f.emplace_back(sched + name, std::to_string(value));
  }
  if (!s.loading) return f;
  f.insert(f.end(), {{"loading_start_time", std::to_string(s.loading_start_time)},
                     {"loading_total_bytes", "0"},
                     {"loading_rdb_used_mem", "0"},
                     {"loading_loaded_bytes", std::to_string(s.loading_loaded_bytes)},
                     {"loading_loaded_perc", "0.00"},
                     {"loading_eta_seconds", std::to_string(s.loading_eta_seconds)}});
  return f;
}

std::string RenderSection(const std::string& name, const ServerStats& s) {
  if (name == "server") {
    return Section("Server", {{"redis_version", std::string(kRedisCompatVersion)},
                              {"larderkv_version", s.version},
                              {"redis_mode", s.cluster_enabled ? "cluster" : "standalone"},
                              {"arch_bits", "64"},
                              {"process_id", std::to_string(s.pid)},
                              {"tcp_port", std::to_string(s.tcp_port)},
                              {"uptime_in_seconds", std::to_string(s.uptime_seconds)},
                              {"uptime_in_days", std::to_string(s.uptime_seconds / 86400)},
                              {"mem_allocator", LARDERKV_ALLOCATOR_NAME},
                              {"workers", std::to_string(s.workers)}});
  }
  if (name == "clients") {
    return Section("Clients", {{"connected_clients", std::to_string(s.connected_clients)},
                               {"maxclients", std::to_string(s.maxclients)},
                               {"blocked_clients", std::to_string(s.blocked_clients)},
                               {"total_blocking_keys", std::to_string(s.blocking_keys)}});
  }
  if (name == "memory") {
    return Section("Memory", {{"used_memory_lua", std::to_string(s.lua_memory)},
                              {"number_of_cached_scripts", std::to_string(s.cached_scripts)}});
  }
  if (name == "stats") {
    return Section("Stats", {{"total_connections_received", std::to_string(s.total_connections)},
                             {"total_commands_processed", std::to_string(s.total_commands)},
                             {"expired_keys", std::to_string(s.expired_keys)},
                             {"blind_set_filter_state", s.blind_set_filter_state},
                             {"blind_set_filter_keys", std::to_string(s.blind_set_filter_keys)},
                             {"blind_set_filter_bytes", std::to_string(s.blind_set_filter_bytes)},
                             {"blind_set_filter_rebuilds", std::to_string(s.blind_set_filter_rebuilds)},
                             {"blind_set_skipped_reads", std::to_string(s.blind_set_skipped_reads)},
                             {"scan_jobs_running", std::to_string(s.scan_jobs_running)},
                             {"sync_full", std::to_string(s.repl.sync_full)},
                             {"sync_partial_ok", std::to_string(s.repl.sync_partial_ok)},
                             {"sync_partial_err", std::to_string(s.repl.sync_partial_err)}});
  }
  if (name == "persistence") return Section("Persistence", PersistenceFields(s));
  if (name == "replication") return FormatReplicationSection(s.repl);
  if (name == "cluster") return Section("Cluster", {{"cluster_enabled", s.cluster_enabled ? "1" : "0"}});
  if (name == "keyspace") {
    Fields f{{"sequence", std::to_string(s.repl.applied_seq)}};
    for (size_t db = 0; db < s.db_keys.size(); ++db) {  // KeyCountCache's counts; no TTL stats (issue #2)
      if (s.db_keys[db] == 0) continue;
      f.emplace_back("db" + std::to_string(db),
                     "keys=" + std::to_string(s.db_keys[db]) + ",expires=0,avg_ttl=0");
    }
    return Section("Keyspace", f);
  }
  return "";
}

const std::vector<std::string>& AllSections() {  // Redis order: # Cluster right before # Keyspace
  static const std::vector<std::string> kAll = {"server",      "clients",     "memory",  "stats",
                                                "persistence", "replication", "cluster", "keyspace"};
  return kAll;
}

void ArityError(ExecContext& ctx, std::string_view name) {
  ctx.reply.Error("ERR wrong number of arguments for '" + std::string(name) + "' command");
}

void UnknownSub(ExecContext& ctx, const std::string& sub, std::string_view cmd) {
  ctx.reply.Error("ERR unknown subcommand or wrong number of arguments for '" + sub + "'. Try " +
                  std::string(cmd) + " HELP.");
}

// Whether FormatInfo prints the section `name` for these arguments.
bool InfoShows(const std::vector<std::string>& sections, std::string_view name) {
  if (sections.empty()) return true;
  return std::any_of(sections.begin(), sections.end(), [name](const std::string& s) {
    return EqualsIgnoreCase(s, name) || EqualsIgnoreCase(s, "default") || EqualsIgnoreCase(s, "all") ||
           EqualsIgnoreCase(s, "everything");
  });
}

void Info(ExecContext& ctx, const ArgList& argv) {
  const std::vector<std::string> sections(argv.begin() + 1, argv.end());
  // Keyspace shows the cached key counts: as with DBSIZE, an old count after writes starts a recount (issue
  // #2), so a monitor scraping INFO sees it move.
  if (InfoShows(sections, "keyspace")) ctx.server.key_counts().MaybeRefresh();
  ctx.reply.Verbatim(FormatInfo(ctx.server.Stats(), sections));
}

// Redis timeCommand: [unix seconds, microseconds], both bulk strings.
void Time(ExecContext& ctx, const ArgList&) {
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
  ctx.reply.ArrayHeader(2);
  ctx.reply.Bulk(std::to_string(us / 1'000'000));
  ctx.reply.Bulk(std::to_string(us % 1'000'000));
}

// Redis lastsaveCommand. LarderKV has no RDB: the nearest event is a memtable flush installing.
void LastSave(ExecContext& ctx, const ArgList&) { ctx.reply.Integer(ctx.server.LastSaveUnix()); }

void ConfigGet(ExecContext& ctx, const ArgList& argv) {
  std::map<std::string, std::string> found;  // dedupe across patterns, sorted
  for (size_t i = 2; i < argv.size(); ++i) {
    for (auto& [k, v] : ctx.server.config().Get(argv[i])) found.emplace(std::move(k), std::move(v));
  }
  ctx.reply.MapHeader(found.size());
  for (const auto& [k, v] : found) {
    ctx.reply.Bulk(k);
    ctx.reply.Bulk(v);
  }
}

void ConfigSet(ExecContext& ctx, const ArgList& argv) {
  if (argv.size() < 4 || argv.size() % 2 != 0) return ArityError(ctx, "config|set");
  Config::Pairs pairs;
  for (size_t i = 2; i + 1 < argv.size(); i += 2) pairs.emplace_back(argv[i], argv[i + 1]);
  std::string failed;
  const Status st = ctx.server.config().SetMany(pairs, /*at_runtime=*/true, &failed);
  if (!st.ok()) {
    return ctx.reply.Error("ERR CONFIG SET failed (possibly related to argument '" + failed + "') - " +
                           st.message());
  }
  ctx.reply.SimpleString("OK");
}

void ConfigCmd(ExecContext& ctx, const ArgList& argv) {
  const std::string sub = ToLower(argv[1]);
  if (sub == "get" && argv.size() >= 3) return ConfigGet(ctx, argv);
  if (sub == "set") return ConfigSet(ctx, argv);
  if (sub == "resetstat" && argv.size() == 2) {
    ctx.server.ResetStats();
    return ctx.reply.SimpleString("OK");
  }
  if (sub == "rewrite" && argv.size() == 2) {
    const Status st = ctx.server.config().Rewrite();
    if (st.ok()) return ctx.reply.SimpleString("OK");
    if (st.code() == StatusCode::kInvalidArgument) {
      return ctx.reply.Error("ERR " + st.message());
    }
    // Log the detail server-side; don't expose paths in reply (spec §5.4)
    spdlog::error("CONFIG REWRITE failed: {}", st.message());
    return ctx.reply.Error("ERR CONFIG REWRITE failed");
  }
  UnknownSub(ctx, argv[1], "CONFIG");
}

// slowlog.c slowlogCommand's help, as addReplyHelp frames it.
constexpr std::string_view kSlowlogHelp[] = {
    "SLOWLOG <subcommand> [<arg> [value] [opt] ...]. Subcommands are:",
    "GET [<count>]",
    "    Return top <count> entries from the slowlog (default: 10, -1 mean all).",
    "    Entries are made of:",
    "    id, timestamp, time in microseconds, arguments array, client IP and port,",
    "    client name",
    "LEN",
    "    Return the length of the slowlog.",
    "RESET",
    "    Reset the slowlog.",
    "HELP",
    "    Print this help."};

constexpr std::string_view kErrSlowlogCount = "ERR count should be greater than or equal to -1";

void SlowlogGet(ExecContext& ctx, const ArgList& argv) {
  int64_t count = 10;
  if (argv.size() == 3 && (!ParseInt64(argv[2], &count) || count < -1)) {
    return ctx.reply.Error(kErrSlowlogCount);
  }
  const std::vector<SlowLogEntry> entries = ctx.server.slowlog().Get(count);
  ctx.reply.ArrayHeader(entries.size());
  for (const SlowLogEntry& e : entries) {
    ctx.reply.ArrayHeader(6);
    ctx.reply.Integer(static_cast<int64_t>(e.id));
    ctx.reply.Integer(e.unix_s);
    ctx.reply.Integer(e.duration_us);
    ctx.reply.ArrayHeader(e.args.size());
    for (const std::string& a : e.args) ctx.reply.Bulk(a);
    ctx.reply.Bulk(e.peer);
    ctx.reply.Bulk(e.name);
  }
}

// Redis 7.2: an unknown subcommand and a wrong arity are refused by the command table (server.c), GET with
// more than one argument by slowlogCommand itself.
void SlowlogCmd(ExecContext& ctx, const ArgList& argv) {
  const std::string sub = ToLower(argv[1]);
  if (sub == "get") {
    if (argv.size() > 3) return ctx.reply.Error(SubcommandSyntaxError(argv[1], "SLOWLOG"));
    return SlowlogGet(ctx, argv);
  }
  if (sub != "len" && sub != "reset" && sub != "help") {
    return ctx.reply.Error(UnknownSubcommandError(argv[1], "SLOWLOG"));
  }
  if (argv.size() != 2) return ctx.reply.Error(larderkv::ArityError("slowlog|" + sub));
  if (sub == "len") return ctx.reply.Integer(static_cast<int64_t>(ctx.server.slowlog().Len()));
  if (sub == "reset") {
    ctx.server.slowlog().Reset();
    return ctx.reply.SimpleString("OK");
  }
  ctx.reply.ArrayHeader(std::size(kSlowlogHelp));
  for (std::string_view line : kSlowlogHelp) ctx.reply.SimpleString(line);
}

// latency.c latencyCommand's help, as addReplyHelp frames it, without DOCTOR, GRAPH and HISTOGRAM (those
// answer the unknown-subcommand error).
constexpr std::string_view kLatencyHelp[] = {
    "LATENCY <subcommand> [<arg> [value] [opt] ...]. Subcommands are:",
    "HISTORY <event>",
    "    Return time-latency samples for the <event> class.",
    "LATEST",
    "    Return the latest latency samples for all events.",
    "RESET [<event> ...]",
    "    Reset latency data of one or more <event> classes.",
    "    (default: reset all data for all event classes)",
    "HELP",
    "    Print this help."};

// Redis 7.2: the command table refuses an unknown subcommand and a wrong arity of LATENCY HISTORY / LATEST /
// HELP (RESET takes any number of events); the handler's own fallthrough is the syntax error.
void LatencyCmd(ExecContext& ctx, const ArgList& argv) {
  const std::string sub = ToLower(argv[1]);
  LatencyMonitor& monitor = ctx.server.latency();
  if (sub != "history" && sub != "latest" && sub != "reset" && sub != "help") {
    return ctx.reply.Error(UnknownSubcommandError(argv[1], "LATENCY"));
  }
  if (sub == "reset") {
    const std::vector<std::string> events(argv.begin() + 2, argv.end());
    return ctx.reply.Integer(static_cast<int64_t>(monitor.Reset(events)));
  }
  const size_t want = sub == "history" ? 3 : 2;
  if (argv.size() != want) return ctx.reply.Error(larderkv::ArityError("latency|" + sub));
  if (sub == "history") {
    const auto samples = monitor.History(argv[2]);
    ctx.reply.ArrayHeader(samples.size());
    for (const auto& [unix_s, ms] : samples) {
      ctx.reply.ArrayHeader(2);
      ctx.reply.Integer(unix_s);
      ctx.reply.Integer(ms);
    }
    return;
  }
  if (sub == "latest") {
    const std::vector<LatencyMonitor::Latest> all = monitor.LatestAll();
    ctx.reply.ArrayHeader(all.size());
    for (const LatencyMonitor::Latest& e : all) {
      ctx.reply.ArrayHeader(4);
      ctx.reply.Bulk(e.event);
      ctx.reply.Integer(e.unix_s);
      ctx.reply.Integer(e.latest_ms);
      ctx.reply.Integer(e.max_ms);
    }
    return;
  }
  ctx.reply.ArrayHeader(std::size(kLatencyHelp));
  for (std::string_view line : kLatencyHelp) ctx.reply.SimpleString(line);
}

// The metas of the subcommands of `command` that LarderKV answers (sorted by name).
std::vector<const meta::CommandMeta*> ImplementedSubMetas(std::string_view command) {
  std::vector<const meta::CommandMeta*> subs;
  for (std::string_view sub : meta::ImplementedSubcommands(command)) {
    if (const meta::CommandMeta* s = meta::FindMeta(std::string(command) + "|" + std::string(sub))) {
      subs.push_back(s);
    }
  }
  return subs;
}

// A name COMMAND INFO/DOCS accepts (server.c lookupCommandBySds): a command, or
// "container|sub" with exactly one '|', case-insensitive. Exactly one of spec / sub is set; both null =
// unknown. A subcommand resolves only if LarderKV implements it under a registered container.
struct ResolvedName {
  const CommandSpec* spec = nullptr;
  const meta::CommandMeta* sub = nullptr;
};

ResolvedName ResolveCommandName(const CommandRegistry& registry, std::string_view name) {
  const size_t bar = name.find('|');
  if (bar == std::string_view::npos) return {registry.Find(name), nullptr};
  if (name.find('|', bar + 1) != std::string_view::npos) return {};
  const CommandSpec* container = registry.Find(name.substr(0, bar));
  if (container == nullptr) return {};
  const std::string sub = ToLower(std::string(name.substr(bar + 1)));
  for (std::string_view impl : meta::ImplementedSubcommands(container->name)) {
    if (impl == sub) return {nullptr, meta::FindMeta(std::string(container->name) + "|" + sub)};
  }
  return {};
}

// Redis addReplyCommandInfo for a subcommand: the generated first six fields, the tail, no subcommands.
void WriteSubcommandInfo(resp::ReplyBuilder& r, const meta::CommandMeta& sub) {
  r.ArrayHeader(10);
  for (const meta::Node& n : sub.info_head) meta::WriteNode(r, n);
  for (const meta::Node& n : sub.info_tail) meta::WriteNode(r, n);
  r.ArrayHeader(0);
}

// COMMAND INFO's ten fields (server.c addReplyCommandInfo): the six from the registry, then categories,
// tips and key specs from the metadata table, then the entries of the subcommands LarderKV implements.
void WriteCommandInfo(resp::ReplyBuilder& r, const CommandSpec& spec) {
  const meta::CommandMeta* m = meta::FindMeta(spec.name);
  r.ArrayHeader(10);
  r.Bulk(spec.name);
  r.Integer(spec.arity);
  auto flags = FlagNames(spec.flags);
  if (HasMovableKeys(spec.name)) flags.push_back("movablekeys");  // Redis CMD_MOVABLE_KEYS (D17)
  r.SetHeader(flags.size());
  for (std::string_view f : flags) r.SimpleString(f);
  r.Integer(spec.first_key);
  r.Integer(spec.last_key);
  r.Integer(spec.key_step);
  if (m != nullptr && m->info_tail.size() == 3) {
    for (const meta::Node& n : m->info_tail) meta::WriteNode(r, n);
  } else {  // a command without a meta (the registry test forbids it): empty categories, tips, key specs
    for (int i = 0; i < 3; ++i) r.SetHeader(0);
  }
  const auto subs = ImplementedSubMetas(spec.name);
  r.ArrayHeader(subs.size());
  for (const meta::CommandMeta* s : subs) WriteSubcommandInfo(r, *s);
}

// Redis addReplyCommandDocs: the doc fields, then "subcommands" (a map of full name -> docs) last. Redis
// emits the key whenever the command has a subcommand dict; here it is omitted when none are implemented.
void WriteCommandDocs(resp::ReplyBuilder& r, const meta::CommandMeta& m, std::string_view name) {
  const auto subs = ImplementedSubMetas(name);
  r.MapHeader(m.doc_fields.size() / 2 + (subs.empty() ? 0 : 1));
  for (const meta::Node& n : m.doc_fields) meta::WriteNode(r, n);
  if (subs.empty()) return;
  r.Bulk("subcommands");
  r.MapHeader(subs.size());
  for (const meta::CommandMeta* s : subs) {
    r.Bulk(s->name);
    r.MapHeader(s->doc_fields.size() / 2);
    for (const meta::Node& n : s->doc_fields) meta::WriteNode(r, n);
  }
}

// COMMAND DOCS [name ...] (server.c commandDocsCommand): no names = every command; unknown names are skipped.
void CommandDocs(ExecContext& ctx, const ArgList& argv) {
  std::vector<ResolvedName> found;
  if (argv.size() == 2) {
    for (const auto& [name, spec] : ctx.server.registry().all()) found.push_back({&spec, nullptr});
  } else {
    for (size_t i = 2; i < argv.size(); ++i) {
      const ResolvedName r = ResolveCommandName(ctx.server.registry(), argv[i]);
      if (r.spec != nullptr || r.sub != nullptr) found.push_back(r);
    }
  }
  ctx.reply.MapHeader(found.size());
  for (const ResolvedName& r : found) {
    if (r.sub != nullptr) {  // a subcommand's docs have no "subcommands" key
      ctx.reply.Bulk(r.sub->name);
      ctx.reply.MapHeader(r.sub->doc_fields.size() / 2);
      for (const meta::Node& n : r.sub->doc_fields) meta::WriteNode(ctx.reply, n);
      continue;
    }
    const meta::CommandMeta* m = meta::FindMeta(r.spec->name);
    ctx.reply.Bulk(r.spec->name);
    if (m != nullptr) {
      WriteCommandDocs(ctx.reply, *m, r.spec->name);
    } else {
      ctx.reply.MapHeader(0);
    }
  }
}

// COMMAND GETKEYS command [args ...] (server.c:4988-5025).
void CommandGetKeys(ExecContext& ctx, const ArgList& argv) {
  const CommandSpec* spec = ctx.server.registry().Find(argv[2]);
  if (spec == nullptr) return ctx.reply.Error(kErrGetkeysInvalidCommand);
  if (spec->first_key == 0 && !HasMovableKeys(spec->name)) return ctx.reply.Error(kErrGetkeysNoKeys);
  const ArgList call(argv.begin() + 2, argv.end());
  if (!ArityOk(spec->arity, call.size())) return ctx.reply.Error(kErrGetkeysArity);
  const std::vector<size_t> keys = KeyIndexes(*spec, call);
  if (keys.empty()) {
    return NoMandatoryKeys(spec->name) ? ctx.reply.ArrayHeader(0) : ctx.reply.Error(kErrGetkeysInvalidArgs);
  }
  ctx.reply.ArrayHeader(keys.size());
  for (size_t i : keys) ctx.reply.Bulk(call[i]);
}

void CommandCmd(ExecContext& ctx, const ArgList& argv) {
  const auto& all = ctx.server.registry().all();
  const std::string sub = argv.size() > 1 ? ToLower(argv[1]) : "";
  if (argv.size() == 1 || (sub == "info" && argv.size() == 2)) {  // Redis 7.0+: INFO alone is the full table
    ctx.reply.ArrayHeader(all.size());
    for (const auto& [name, spec] : all) WriteCommandInfo(ctx.reply, spec);
  } else if (sub == "count" && argv.size() == 2) {
    ctx.reply.Integer(static_cast<int64_t>(all.size()));
  } else if (sub == "list" && argv.size() == 2) {
    ctx.reply.ArrayHeader(all.size());
    for (const auto& [name, spec] : all) ctx.reply.Bulk(name);
  } else if (sub == "info" && argv.size() >= 3) {
    ctx.reply.ArrayHeader(argv.size() - 2);
    for (size_t i = 2; i < argv.size(); ++i) {
      const ResolvedName r = ResolveCommandName(ctx.server.registry(), argv[i]);
      if (r.sub != nullptr) {
        WriteSubcommandInfo(ctx.reply, *r.sub);
      } else if (r.spec != nullptr) {
        WriteCommandInfo(ctx.reply, *r.spec);
      } else {
        ctx.reply.NullArray();
      }
    }
  } else if (sub == "getkeys" && argv.size() >= 3) {
    CommandGetKeys(ctx, argv);
  } else if (sub == "docs") {
    CommandDocs(ctx, argv);
  } else {
    UnknownSub(ctx, argv[1], "COMMAND");
  }
}

void Shutdown(ExecContext& ctx, const ArgList& argv) {
  bool nosave = false;
  for (size_t i = 1; i < argv.size(); ++i) {
    const std::string opt = ToLower(argv[i]);
    if (opt == "abort") return ctx.reply.Error("ERR No shutdown in progress.");
    if (opt != "nosave" && opt != "save" && opt != "now" && opt != "force")
      return ctx.reply.Error("ERR syntax error");
    nosave = nosave || opt == "nosave";
  }
  if (ctx.server.scripts().TimedOut()) {
    if (!nosave) return ctx.reply.Error(kErrBusyScript);  // only SHUTDOWN NOSAVE (db.c:1222)
    ctx.server.scripts().KillForShutdown();               // the script dies at its next hook
  }
  ctx.server.RequestShutdown();
  ctx.session.close_after_reply = true;  // like Redis: no reply, the connection just closes
}

}  // namespace

std::string FormatInfo(const ServerStats& stats, const std::vector<std::string>& sections) {
  std::vector<std::string> wanted;
  bool all = sections.empty();
  for (const std::string& s : sections) {
    std::string name = ToLower(s);
    if (name == "default" || name == "all" || name == "everything") all = true;
    wanted.push_back(std::move(name));
  }
  if (all) wanted = AllSections();
  std::set<std::string> seen;  // each section printed at most once, first-request order
  std::string out;
  for (const std::string& name : wanted) {
    if (!seen.insert(name).second) continue;
    const std::string section = RenderSection(name, stats);
    if (section.empty()) continue;
    if (!out.empty()) out += "\r\n";
    out += section;
  }
  return out;
}

void RegisterServerCommands(CommandRegistry& r) {
  r.Register({"info", -1, kCmdLoading | kCmdStale, 0, 0, 0, &Info});
  r.Register({"config", -2, kCmdAdmin | kCmdNoScript | kCmdLoading | kCmdStale, 0, 0, 0, &ConfigCmd});
  r.Register({"lastsave", 1, kCmdFast | kCmdLoading | kCmdStale, 0, 0, 0, &LastSave});
  r.Register({"time", 1, kCmdFast | kCmdLoading | kCmdStale, 0, 0, 0, &Time});
  r.Register({"command", -1, kCmdLoading | kCmdStale, 0, 0, 0, &CommandCmd});
  r.Register({"latency", -2, kCmdAdmin | kCmdNoScript | kCmdLoading | kCmdStale, 0, 0, 0, &LatencyCmd});
  r.Register({"slowlog", -2, kCmdAdmin | kCmdLoading | kCmdStale, 0, 0, 0, &SlowlogCmd});
  r.Register({"shutdown", -1,
              kCmdAdmin | kCmdNoScript | kCmdNoMulti | kCmdAllowBusy | kCmdLoading | kCmdStale, 0, 0, 0,
              &Shutdown});
}

}  // namespace larderkv
