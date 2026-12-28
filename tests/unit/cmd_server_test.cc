#include <gtest/gtest.h>
#include <unistd.h>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>

#include "commands/command_meta.h"
#include "commands/info.h"
#include "support/command_harness.h"
#include "support/temp_dir.h"

namespace larderkv {
namespace {

using test::CommandHarness;
using test::TempDir;
namespace fs = std::filesystem;

ServerStats SampleStats() {
  ServerStats s;
  s.version = "0.1.0";
  s.pid = 1234;
  s.tcp_port = 6666;
  s.uptime_seconds = 90000;
  s.workers = 4;
  s.maxclients = 10000;
  s.connected_clients = 3;
  s.total_connections = 10;
  s.total_commands = 99;
  s.data_dir = "/data";
  s.sync_mode = "interval";
  s.storage_compression = "lz4";
  s.storage_keys = 77;
  s.storage_tombstones = 12;
  s.storage_flushes = 3;
  s.storage_compactions = 4;
  s.expired_keys = 9;
  return s;
}

TEST(FormatInfo, AllSectionsByDefault) {
  const std::string info = FormatInfo(SampleStats(), {});
  for (const char* needle : {"# Server\r\n",
                             "redis_version:7.2.0\r\n",
                             "larderkv_version:0.1.0\r\n",
                             "tcp_port:6666\r\n",
                             "uptime_in_days:1\r\n",
                             "# Clients\r\n",
                             "connected_clients:3\r\n",
                             "# Memory\r\n",
                             "used_memory_lua:",
                             "number_of_cached_scripts:",
                             "# Stats\r\n",
                             "total_commands_processed:99\r\n",
                             "# Persistence\r\n",
                             "storage_engine:tidesdb\r\n",
                             "compression:lz4\r\n",
                             "sstable_keys:77\r\n",
                             "tombstones:12\r\n",
                             "flushes:3\r\n",
                             "compactions:4\r\n",
                             "expired_keys:9\r\n",
                             "# Keyspace\r\n"}) {
    EXPECT_NE(info.find(needle), std::string::npos) << needle;
  }
  EXPECT_EQ(FormatInfo(SampleStats(), {"everything"}), info);
}

TEST(FormatInfo, InfoShowsBlindSetFields) {
  ServerStats s = SampleStats();
  s.blind_set_filter_state = "ready";
  s.blind_set_filter_keys = 5;
  s.blind_set_filter_bytes = 4096;
  s.blind_set_filter_rebuilds = 2;
  s.blind_set_skipped_reads = 17;
  const std::string info = FormatInfo(s, {"stats"});
  for (const char* needle :
       {"blind_set_filter_state:ready\r\n", "blind_set_filter_keys:5\r\n", "blind_set_filter_bytes:4096\r\n",
        "blind_set_filter_rebuilds:2\r\n", "blind_set_skipped_reads:17\r\n"}) {
    EXPECT_NE(info.find(needle), std::string::npos) << needle;
  }
}

TEST(FormatInfo, SelectedSectionsOnly) {
  const std::string info = FormatInfo(SampleStats(), {"CLIENTS"});
  EXPECT_NE(info.find("# Clients"), std::string::npos);
  EXPECT_EQ(info.find("# Server"), std::string::npos);
  EXPECT_EQ(FormatInfo(SampleStats(), {"nosuchsection"}), "");
}

TEST(FormatInfo, AllSectionsAnywhere) {
  // "all" anywhere in the list means all sections
  const std::string all_empty = FormatInfo(SampleStats(), {});
  const std::string all_mixed = FormatInfo(SampleStats(), {"server", "all"});
  EXPECT_EQ(all_empty, all_mixed);
  EXPECT_EQ(all_empty, FormatInfo(SampleStats(), {"default"}));
  EXPECT_EQ(all_empty, FormatInfo(SampleStats(), {"everything"}));
}

TEST(FormatInfo, Deduplication) {
  // Same section requested twice should appear only once
  const std::string once = FormatInfo(SampleStats(), {"server"});
  const std::string twice = FormatInfo(SampleStats(), {"server", "server"});
  EXPECT_EQ(once, twice);
  // Count "# Server" occurrences
  size_t count = 0;
  size_t pos = 0;
  while ((pos = twice.find("# Server", pos)) != std::string::npos) {
    ++count;
    pos += 8;
  }
  EXPECT_EQ(count, 1u);
}

TEST(Info, BulkInResp2VerbatimInResp3) {
  CommandHarness h;
  h.services.stats_ = SampleStats();
  EXPECT_EQ(h.Run({"INFO"}).front(), '$');
  h.Run({"HELLO", "3"});
  const std::string r = h.Run({"INFO", "server"});
  EXPECT_EQ(r.front(), '=');
  EXPECT_NE(r.find("txt:# Server"), std::string::npos);
}

TEST(ConfigCmd, GetAndSet) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"CONFIG", "GET", "maxclients"}), "*2\r\n$10\r\nmaxclients\r\n$5\r\n10000\r\n");
  EXPECT_EQ(h.Run({"CONFIG", "SET", "maxclients", "50"}), "+OK\r\n");
  EXPECT_EQ(h.Run({"CONFIG", "GET", "maxclients"}), "*2\r\n$10\r\nmaxclients\r\n$2\r\n50\r\n");
  h.Run({"HELLO", "3"});
  EXPECT_EQ(h.Run({"CONFIG", "GET", "maxclients"}).rfind("%1\r\n", 0), 0u);
}

TEST(ConfigCmd, ScanPoolOptionsAreStartupOnly) {  // issue #2
  CommandHarness h;
  EXPECT_EQ(h.Run({"CONFIG", "GET", "scan-threads"}), "*2\r\n$12\r\nscan-threads\r\n$1\r\n2\r\n");
  EXPECT_EQ(h.Run({"CONFIG", "GET", "scan-queue-max"}), "*2\r\n$14\r\nscan-queue-max\r\n$2\r\n64\r\n");
  EXPECT_EQ(h.Run({"CONFIG", "SET", "scan-threads", "4"}).rfind("-ERR", 0), 0u);
  EXPECT_EQ(h.Run({"CONFIG", "SET", "scan-queue-max", "8"}).rfind("-ERR", 0), 0u);
}

TEST(InfoScans, StatsSectionHasRunningScanJobs) {  // issue #2, ruling R2
  CommandHarness h;
  h.services.stats_.scan_jobs_running = 2;
  EXPECT_NE(h.Run({"INFO", "stats"}).find("scan_jobs_running:2\r\n"), std::string::npos);
}

TEST(ConfigCmd, SetErrorsAreAtomicAndNamed) {
  CommandHarness h;
  const std::string r = h.Run({"CONFIG", "SET", "maxclients", "5", "port", "1"});
  EXPECT_EQ(r.rfind("-ERR CONFIG SET failed (possibly related to argument 'port') - ", 0), 0u) << r;
  EXPECT_NE(r.find("immutable"), std::string::npos);
  EXPECT_EQ(h.services.config_.Snapshot().maxclients, 10000);
  EXPECT_EQ(h.Run({"CONFIG", "SET", "maxclients"}),
            "-ERR wrong number of arguments for 'config|set' command\r\n");
}

TEST(ConfigCmd, ResetStatRewriteAndUnknown) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"CONFIG", "RESETSTAT"}), "+OK\r\n");
  EXPECT_EQ(h.services.reset_calls_, 1);
  EXPECT_EQ(h.Run({"CONFIG", "REWRITE"}), "-ERR The server is running without a config file\r\n");
  EXPECT_EQ(h.Run({"CONFIG", "NOPE"}),
            "-ERR unknown subcommand or wrong number of arguments for 'NOPE'. Try CONFIG HELP.\r\n");
}

TEST(ConfigCmd, RewritePermissionErrorDoesntExposePathes) {
  // Skip if running as root (permissions are ignored)
  if (::geteuid() == 0) GTEST_SKIP();

  TempDir temp("larderkv-rewrite-test");
  CommandHarness h;

  // Create a config file
  std::string config_path = (temp.path() / "larderkv.conf").string();
  std::ofstream cf(config_path);
  cf << "port 6666\n";
  cf.close();

  // Load the config
  EXPECT_TRUE(h.services.config_.LoadFile(config_path).ok());

  // Make the directory read-only to prevent writing
  fs::permissions(temp.path(), fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);

  // CONFIG REWRITE should fail without exposing the path
  const std::string r = h.Run({"CONFIG", "REWRITE"});
  EXPECT_EQ(r, "-ERR CONFIG REWRITE failed\r\n") << "Got: " << r;
  EXPECT_EQ(r.find("/"), std::string::npos) << "Error message should not contain paths";

  // Restore permissions before TempDir cleanup
  fs::permissions(temp.path(), fs::perms::owner_all, fs::perm_options::replace);
}

TEST(CommandCmd, CountListInfoDocs) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"COMMAND", "COUNT"}), ":" + std::to_string(h.services.registry().size()) + "\r\n");
  EXPECT_NE(h.Run({"COMMAND", "LIST"}).find("$4\r\nping\r\n"), std::string::npos);
  EXPECT_EQ(h.Run({"COMMAND", "INFO", "ping"}),
            "*1\r\n*10\r\n$4\r\nping\r\n:-1\r\n*1\r\n+fast\r\n:0\r\n:0\r\n:0\r\n"
            "*2\r\n+@fast\r\n+@connection\r\n*2\r\n$25\r\nrequest_policy:all_shards\r\n$29\r\nresponse_"
            "policy:all_succeeded\r\n"
            "*0\r\n*0\r\n");
  EXPECT_EQ(h.Run({"COMMAND", "INFO", "nope"}), "*1\r\n*-1\r\n");
  EXPECT_EQ(h.Run({"COMMAND", "INFO"}), h.Run({"COMMAND"}));  // no names: every command, as in Redis 7.0+
  EXPECT_EQ(h.Run({"COMMAND"}).rfind("*" + std::to_string(h.services.registry().size()) + "\r\n", 0), 0u);
}

// End offset of the RESP value starting at `pos` (arrays, sets, maps, bulks, scalars).
size_t SkipValue(const std::string& r, size_t pos) {
  const char kind = r[pos];
  const size_t eol = r.find("\r\n", pos);
  const long n = (kind == '+' || kind == '-') ? 0 : std::stol(r.substr(pos + 1, eol - pos - 1));
  size_t end = eol + 2;
  if (kind == '$') return n < 0 ? end : end + static_cast<size_t>(n) + 2;
  if (kind == '*' || kind == '~' || kind == '%') {
    for (long i = 0; i < (kind == '%' ? 2 * n : n); ++i) end = SkipValue(r, end);
  }
  return end;
}

// The elements (raw text) of the aggregate `resp` is.
std::vector<std::string> TopElements(const std::string& resp) {
  std::vector<std::string> out;
  size_t pos = resp.find("\r\n") + 2;
  while (pos < resp.size()) {
    const size_t end = SkipValue(resp, pos);
    out.push_back(resp.substr(pos, end - pos));
    pos = end;
  }
  return out;
}

TEST(CmdServer, CommandInfoHasTenFields) {
  CommandHarness h;
  const auto fields = TopElements(TopElements(h.Run({"COMMAND", "INFO", "get"})).at(0));  // past "*1\r\n"
  ASSERT_EQ(fields.size(), 10u);
  EXPECT_EQ(fields[6], "*3\r\n+@read\r\n+@string\r\n+@fast\r\n");
  EXPECT_EQ(fields[0], "$3\r\nget\r\n");
}

TEST(CmdServer, CommandInfoListsOnlyImplementedSubcommands) {
  CommandHarness h;
  const auto fields = TopElements(TopElements(h.Run({"COMMAND", "INFO", "config"})).at(0));
  ASSERT_EQ(fields.size(), 10u);
  const auto subs = TopElements(fields[9]);
  const auto want = meta::ImplementedSubcommands("config");
  ASSERT_FALSE(want.empty());
  ASSERT_EQ(subs.size(), want.size());
  for (size_t i = 0; i < subs.size(); ++i) {
    const std::string name = "config|" + std::string(want[i]);
    EXPECT_EQ(TopElements(subs[i]).at(0), "$" + std::to_string(name.size()) + "\r\n" + name + "\r\n");
    EXPECT_EQ(TopElements(subs[i]).size(), 10u);
  }
}

// Keys of the map `resp` (a RESP3 map or RESP2 flat array), raw text.
std::vector<std::string> MapKeys(const std::string& resp) {
  const auto e = TopElements(resp);
  std::vector<std::string> keys;
  for (size_t i = 0; i < e.size(); i += 2) keys.push_back(e[i]);
  return keys;
}

std::string Bulk(const std::string& s) { return "$" + std::to_string(s.size()) + "\r\n" + s + "\r\n"; }

TEST(CmdServer, CommandDocsAndInfoResolveSubcommandNames) {
  CommandHarness h;
  for (const char* name : {"config|get", "CONFIG|GET"}) {
    const auto docs = TopElements(h.Run({"COMMAND", "DOCS", name}));
    ASSERT_EQ(docs.size(), 2u) << name;
    EXPECT_EQ(docs[0], Bulk("config|get"));
    for (const std::string& k : MapKeys(docs[1])) EXPECT_NE(k, Bulk("subcommands"));
    const auto info = TopElements(TopElements(h.Run({"COMMAND", "INFO", name})).at(0));
    ASSERT_EQ(info.size(), 10u) << name;
    EXPECT_EQ(info[0], Bulk("config|get"));
    EXPECT_EQ(info[9], "*0\r\n");
  }
  // unimplemented sub, extra '|', unknown container: DOCS skips, INFO yields a null array
  for (const char* name : {"cluster|links", "config|get|x", "nope|get", "config|"}) {
    EXPECT_EQ(h.Run({"COMMAND", "DOCS", name}), "*0\r\n") << name;
    EXPECT_EQ(h.Run({"COMMAND", "INFO", name}), "*1\r\n*-1\r\n") << name;
  }
  EXPECT_EQ(TopElements(h.Run({"COMMAND", "DOCS", "get", "get"})).size(), 4u);  // duplicates answered twice
  EXPECT_EQ(TopElements(h.Run({"COMMAND", "INFO", "config|get", "config|get"})).size(), 2u);
}

TEST(CmdServer, CommandDocsOmitsSubcommandsWhenNoneImplemented) {
  CommandHarness h;
  size_t checked = 0;
  for (const auto& [name, spec] : h.services.registry().all()) {
    const meta::CommandMeta* m = meta::FindMeta(name);
    if (m == nullptr || m->subcommands.empty() || !meta::ImplementedSubcommands(name).empty()) continue;
    const auto top = TopElements(h.Run({"COMMAND", "DOCS", std::string(name)}));
    ASSERT_EQ(top.size(), 2u) << name;
    for (const std::string& k : MapKeys(top[1])) EXPECT_NE(k, Bulk("subcommands")) << name;
    ++checked;
  }
  // No registered container lacks implemented subcommands today, so this may check nothing.
  (void)checked;
}

TEST(CmdServer, CommandDocsForGet) {
  CommandHarness h;
  const auto top = TopElements(h.Run({"COMMAND", "DOCS", "get"}));
  ASSERT_EQ(top.size(), 2u);
  EXPECT_EQ(top[0], Bulk("get"));
  const auto keys = MapKeys(top[1]);
  EXPECT_EQ(keys, (std::vector<std::string>{Bulk("summary"), Bulk("since"), Bulk("group"), Bulk("complexity"),
                                            Bulk("arguments")}));
}

TEST(CmdServer, CommandDocsAllCommands) {
  CommandHarness h;
  h.Resp3();
  const std::string r = h.Run({"COMMAND", "DOCS"});
  EXPECT_EQ(r.rfind("%" + std::to_string(h.services.registry().size()) + "\r\n", 0), 0u);
  EXPECT_EQ(MapKeys(r).size(), h.services.registry().size());
}

TEST(CmdServer, CommandDocsSkipsUnknown) {
  CommandHarness h;
  const auto top = TopElements(h.Run({"COMMAND", "DOCS", "get", "nope"}));
  EXPECT_EQ(top.size(), 2u);
  EXPECT_EQ(h.Run({"COMMAND", "DOCS", "nope"}), "*0\r\n");
}

TEST(CmdServer, CommandDocsConfigSubcommands) {
  CommandHarness h;
  const auto top = TopElements(h.Run({"COMMAND", "DOCS", "config"}));
  ASSERT_EQ(top.size(), 2u);
  const auto doc = TopElements(top[1]);
  ASSERT_GE(doc.size(), 2u);
  EXPECT_EQ(doc[doc.size() - 2], Bulk("subcommands"));  // last key
  std::vector<std::string> want;
  for (std::string_view s : meta::ImplementedSubcommands("config"))
    want.push_back(Bulk("config|" + std::string(s)));
  ASSERT_FALSE(want.empty());
  EXPECT_EQ(MapKeys(doc.back()), want);
}

TEST(CmdServer, CommandDocsResp3IsMapOfMaps) {
  CommandHarness h;
  h.Resp3();
  const auto top = TopElements(h.Run({"COMMAND", "DOCS", "get"}));
  ASSERT_EQ(top.size(), 2u);
  EXPECT_EQ(top[1].substr(0, 1), "%");
  EXPECT_EQ(h.Run({"COMMAND", "DOCS", "get"}).substr(0, 4), "%1\r\n");
}

TEST(CmdServer, CommandInfoResp3Kinds) {
  CommandHarness h;
  h.Resp3();
  const auto fields = TopElements(TopElements(h.Run({"COMMAND", "INFO", "get"})).at(0));
  ASSERT_EQ(fields.size(), 10u);
  EXPECT_EQ(fields[2].substr(0, 4), "~2\r\n") << fields[2];  // flags: readonly, fast
  EXPECT_EQ(fields[6].substr(0, 1), "~");                    // categories
  EXPECT_EQ(fields[7].substr(0, 1), "~");                    // tips
  EXPECT_EQ(fields[9].substr(0, 2), "*0");                   // no subcommands
}

TEST(Shutdown, RequestsShutdownWithoutReply) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"SHUTDOWN", "NOSAVE"}), "");
  EXPECT_TRUE(h.services.shutdown_requested_);
  EXPECT_TRUE(h.session.close_after_reply);
}

TEST(Shutdown, AbortAndBadOption) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"SHUTDOWN", "ABORT"}), "-ERR No shutdown in progress.\r\n");
  EXPECT_EQ(h.Run({"SHUTDOWN", "BOGUS"}), "-ERR syntax error\r\n");
  EXPECT_FALSE(h.services.shutdown_requested_);
}

TEST(InfoBlocking, ClientsSectionHasBlockedFields) {
  test::CommandHarness h;
  h.services.stats_.blocked_clients = 2;
  h.services.stats_.blocking_keys = 3;
  const std::string info = h.Run({"INFO", "clients"});
  EXPECT_NE(info.find("blocked_clients:2\r\n"), std::string::npos);
  EXPECT_NE(info.find("total_blocking_keys:3\r\n"), std::string::npos);
}

// ---- INFO replication (M6a D16) ----

const std::string kId(40, 'a');
const std::string kZeros(40, '0');

ReplicationStats MasterRepl() {
  ReplicationStats r;
  r.replid = kId;
  r.master_offset = r.applied_seq = r.read_seq = 15;
  r.backlog_size_config = 1073741824;
  r.first_retained = 2;
  r.histlen = 14;
  return r;
}

std::string Repl(const ReplicationStats& r) {
  ServerStats s = SampleStats();
  s.repl = r;
  return FormatInfo(s, {"replication"});
}

TEST(InfoReplication, MasterWithoutReplicasIsExact) {
  EXPECT_EQ(Repl(MasterRepl()),
            "# Replication\r\nrole:master\r\nconnected_slaves:0\r\n"
            "master_failover_state:no-failover\r\nmaster_replid:" +
                kId + "\r\nmaster_replid2:" + kZeros +
                "\r\nmaster_repl_offset:15\r\nsecond_repl_offset:-1\r\nrepl_backlog_active:1\r\n"
                "repl_backlog_size:1073741824\r\nrepl_backlog_first_byte_offset:2\r\n"
                "repl_backlog_histlen:14\r\n");
}

TEST(InfoReplication, ADormantBacklogIsInactive) {  // repl-backlog-lazy before the first replica
  ReplicationStats r = MasterRepl();
  r.backlog_active = false;
  r.first_retained = 16;
  r.histlen = 0;
  const std::string info = Repl(r);
  EXPECT_NE(info.find("repl_backlog_active:0\r\n"), std::string::npos) << info;
  EXPECT_NE(info.find("repl_backlog_first_byte_offset:16\r\n"), std::string::npos);
  EXPECT_NE(info.find("repl_backlog_histlen:0\r\n"), std::string::npos);
}

TEST(InfoReplication, EmptyLogHasZeroHistlen) {
  ReplicationStats r = MasterRepl();
  r.master_offset = 0;
  r.first_retained = 1;
  r.histlen = 0;
  const std::string info = Repl(r);
  EXPECT_NE(info.find("master_repl_offset:0\r\n"), std::string::npos);
  EXPECT_NE(info.find("repl_backlog_histlen:0\r\n"), std::string::npos);
}

TEST(InfoReplication, MasterListsReplicas) {
  ReplicationStats r = MasterRepl();
  r.replicas = {{"10.0.0.2", 7001, 15, 0}, {"10.0.0.3", 7002, 12, 2}};
  const std::string info = Repl(r);
  EXPECT_NE(info.find("role:master\r\nconnected_slaves:2\r\n"
                      "slave0:ip=10.0.0.2,port=7001,state=online,offset=15,lag=0\r\n"
                      "slave1:ip=10.0.0.3,port=7002,state=online,offset=12,lag=2\r\n"
                      "master_failover_state:no-failover\r\n"),
            std::string::npos)
      << info;
}

TEST(InfoReplication, ConnectedReplica) {
  ReplicationStats r = MasterRepl();
  r.replica = true;
  r.master_host = "m1";
  r.master_port = 6379;
  r.link_up = true;
  r.last_io_seconds_ago = 8;
  r.replica_priority = 100;
  EXPECT_EQ(Repl(r).substr(0, Repl(r).find("connected_slaves")),
            "# Replication\r\nrole:slave\r\nmaster_host:m1\r\nmaster_port:6379\r\n"
            "master_link_status:up\r\nmaster_last_io_seconds_ago:8\r\nmaster_sync_in_progress:0\r\n"
            "slave_read_repl_offset:15\r\nslave_repl_offset:15\r\nslave_priority:100\r\n"
            "slave_read_only:1\r\nreplica_announced:1\r\n");
  EXPECT_EQ(Repl(r).find("master_link_down_since_seconds"), std::string::npos);
}

TEST(InfoReplication, DownReplicaShowsDownSince) {
  ReplicationStats r = MasterRepl();
  r.replica = true;
  r.master_host = "m1";
  r.master_port = 6379;
  r.link_down_since_seconds = -1;  // never connected
  std::string info = Repl(r);
  EXPECT_NE(info.find("master_link_status:down\r\nmaster_last_io_seconds_ago:-1\r\n"
                      "master_sync_in_progress:0\r\nslave_read_repl_offset:15\r\n"
                      "slave_repl_offset:15\r\nmaster_link_down_since_seconds:-1\r\nslave_priority:100\r\n"),
            std::string::npos)
      << info;
  r.link_down_since_seconds = 42;
  r.read_only = false;
  info = Repl(r);
  EXPECT_NE(info.find("master_link_down_since_seconds:42\r\n"), std::string::npos);
  EXPECT_NE(info.find("slave_read_only:0\r\n"), std::string::npos);
}

TEST(InfoReplication, PromotedMasterShowsSecondReplid) {
  ReplicationStats r = MasterRepl();
  r.replid2 = std::string(40, 'b');
  r.second_offset = 11;
  const std::string info = Repl(r);
  EXPECT_NE(info.find("master_replid2:" + std::string(40, 'b') + "\r\n"), std::string::npos);
  EXPECT_NE(info.find("second_repl_offset:11\r\n"), std::string::npos);
}

TEST(InfoReplication, KeyspaceHasSequenceInPlainInfoAndSection) {
  ServerStats s = SampleStats();
  s.repl = MasterRepl();
  s.repl.applied_seq = 9;
  EXPECT_NE(FormatInfo(s, {}).find("# Keyspace\r\nsequence:9\r\n"), std::string::npos);
  EXPECT_EQ(FormatInfo(s, {"keyspace"}), "# Keyspace\r\nsequence:9\r\n");
  EXPECT_NE(FormatInfo(s, {}).find("# Replication\r\nrole:master"), std::string::npos);
}

// Issue #2: the per-db lines come from KeyCountCache, for dbs with keys (none before its first recount).
TEST(InfoReplication, InfoKeyspaceListsDbs) {
  ServerStats s = SampleStats();
  s.repl = MasterRepl();
  s.repl.applied_seq = 9;
  s.db_keys[0] = 3;
  s.db_keys[12] = 1;
  EXPECT_EQ(FormatInfo(s, {"keyspace"}),
            "# Keyspace\r\nsequence:9\r\ndb0:keys=3,expires=0,avg_ttl=0\r\n"
            "db12:keys=1,expires=0,avg_ttl=0\r\n");
}

TEST(InfoReplication, StatsHasSyncCounters) {
  ServerStats s = SampleStats();
  s.repl.sync_full = 3;
  s.repl.sync_partial_ok = 2;
  s.repl.sync_partial_err = 1;
  const std::string info = FormatInfo(s, {"stats"});
  EXPECT_NE(info.find("sync_full:3\r\nsync_partial_ok:2\r\nsync_partial_err:1\r\n"), std::string::npos);
}

TEST(InfoReplication, ReplicaDuringAFullSyncShowsTheTransferFields) {  // server.c:6026-6062
  ReplicationStats r;
  r.replica = true;
  r.master_host = "10.0.0.1";
  r.master_port = 7000;
  r.link_up = false;
  r.last_io_seconds_ago = -1;
  r.link_down_since_seconds = -1;
  r.sync_in_progress = true;
  r.sync_total_bytes = 0;
  r.sync_read_bytes = 1234;
  r.sync_last_io_seconds_ago = 0;
  r.replid = std::string(40, 'a');
  const std::string out = FormatReplicationSection(r);
  EXPECT_NE(
      out.find("master_link_status:down\r\nmaster_last_io_seconds_ago:-1\r\nmaster_sync_in_progress:1\r\n"
               "slave_read_repl_offset:0\r\nslave_repl_offset:0\r\nmaster_sync_total_bytes:0\r\n"
               "master_sync_read_bytes:1234\r\nmaster_sync_left_bytes:-1234\r\nmaster_sync_perc:0.00\r\n"
               "master_sync_last_io_seconds_ago:0\r\nmaster_link_down_since_seconds:-1\r\n"),
      std::string::npos)
      << out;
}

TEST(InfoReplication, AReplicaReceivingItsSnapshotIsSendBulk) {
  ReplicationStats r;
  r.replid = std::string(40, 'a');
  r.replicas.push_back({"10.0.0.2", 7001, 0, 0, "send_bulk"});
  r.replicas.push_back({"10.0.0.3", 7002, 9, 1, "online"});
  const std::string out = FormatReplicationSection(r);
  EXPECT_NE(out.find("connected_slaves:2\r\nslave0:ip=10.0.0.2,port=7001,state=send_bulk,offset=0,lag=0\r\n"
                     "slave1:ip=10.0.0.3,port=7002,state=online,offset=9,lag=1\r\n"),
            std::string::npos)
      << out;
}

TEST(Hello, RoleFollowsReplication) {
  CommandHarness h;
  EXPECT_NE(h.Run({"HELLO", "3"}).find("role\r\n$6\r\nmaster\r\n"), std::string::npos);
  h.services.replication().BecomeReplica("m", 1);
  EXPECT_NE(h.Run({"HELLO", "3"}).find("role\r\n$7\r\nreplica\r\n"), std::string::npos);
}

TEST(FormatInfo, ClusterSectionPrecedesKeyspace) {  // server.c:6214-6220, 5479
  ServerStats s = SampleStats();
  const std::string info = FormatInfo(s, {});
  const size_t cluster = info.find("# Cluster\r\ncluster_enabled:0\r\n");
  ASSERT_NE(cluster, std::string::npos) << info;
  EXPECT_LT(cluster, info.find("# Keyspace\r\n"));
  EXPECT_NE(info.find("redis_mode:standalone\r\n"), std::string::npos);
  s.cluster_enabled = true;
  EXPECT_EQ(FormatInfo(s, {"cluster"}), "# Cluster\r\ncluster_enabled:1\r\n");
  EXPECT_NE(FormatInfo(s, {"server"}).find("redis_mode:cluster\r\n"), std::string::npos);
}

TEST(CmdServer, LastSaveRepliesServicesTime) {
  CommandHarness h;
  h.services.last_save_unix = 1700000000;
  EXPECT_EQ(h.Run({"LASTSAVE"}), ":1700000000\r\n");
}

TEST(CmdServer, InfoPersistenceReportsRdbLastSaveTimeAfterAsyncLoading) {
  ServerStats s;
  s.last_save_unix = 1700000000;
  EXPECT_EQ(FormatInfo(s, {"persistence"})
                .rfind("# Persistence\r\nloading:0\r\nasync_loading:0\r\n"
                       "rdb_last_save_time:1700000000\r\n",
                       0),
            0u);
}

TEST(CmdServer, InfoPersistenceShowsBlockCacheHitsAndMisses) {
  ServerStats s;
  s.storage_block_cache_entries = 5;
  s.storage_block_cache_hits = 3;
  s.storage_block_cache_misses = 1;
  const std::string info = FormatInfo(s, {"persistence"});
  EXPECT_NE(info.find("storage_block_cache_entries:5\r\nstorage_block_cache_hits:3\r\n"
                      "storage_block_cache_misses:1\r\nstorage_block_cache_hit_rate:0.7500\r\n"),
            std::string::npos)
      << info;
  ServerStats idle;
  EXPECT_NE(FormatInfo(idle, {"persistence"}).find("storage_block_cache_hit_rate:0.0000\r\n"),
            std::string::npos);
}

TEST(CmdServer, TimeIsTwoBulkNumbersNearNow) {
  CommandHarness h;
  const std::string r = h.Run({"TIME"});
  ASSERT_EQ(r.rfind("*2\r\n$", 0), 0u) << r;
  size_t pos = 4;
  auto next_bulk = [&]() {
    const size_t len_end = r.find("\r\n", pos);
    const size_t len = std::stoul(r.substr(pos + 1, len_end - pos - 1));
    const std::string v = r.substr(len_end + 2, len);
    pos = len_end + 2 + len + 2;
    return v;
  };
  const long secs = std::stol(next_bulk());
  const long usecs = std::stol(next_bulk());
  EXPECT_LE(std::labs(secs - static_cast<long>(std::time(nullptr))), 2);
  EXPECT_GE(usecs, 0);
  EXPECT_LT(usecs, 1'000'000);
  EXPECT_EQ(pos, r.size());
}

}  // namespace
}  // namespace larderkv
