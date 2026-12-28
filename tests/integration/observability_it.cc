// SLOWLOG end to end: reply shape, configs, and what the duration of a parked, blocked, queued or abandoned
// command is (spec "The duration rule").
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#include "support/it_helpers.h"
#include "support/resp_client.h"
#include "support/test_server.h"

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

namespace larderkv::test {
namespace {

using namespace std::chrono_literals;

struct Entry {
  int64_t id = 0;
  int64_t unix_s = 0;
  int64_t duration_us = 0;
  std::vector<std::string> args;
  std::string peer;
  std::string name;
};

class ObservabilityIT : public ::testing::Test {
 protected:
  static constexpr int kKeys = 2000;

  // KEYS sleeps 100 us per key (2000 keys: about 200 ms on the scan pool); no background recount.
  static void SetUpTestSuite() {
    server_ =
        new TestServer(LARDERKV_SERVER_BIN,
                       {.extra_args = {"--scan-key-delay-us", "100", "--dbsize-auto-recount-pct", "0"}});
    auto c = server_->Connect();
    ASSERT_NE(c, nullptr);
    std::vector<std::string> mset{"MSET"};
    for (int i = 0; i < kKeys; ++i) {
      mset.push_back("key:" + std::to_string(i));
      mset.push_back("v");
    }
    ASSERT_EQ(c->Command(mset).str, "OK");
  }
  static void TearDownTestSuite() {
    delete server_;
    server_ = nullptr;
  }

  void SetUp() override {
    c_ = Connect();
    ASSERT_NE(c_, nullptr);
    Threshold("-1");  // off while the log is emptied
    ASSERT_EQ(c_->Command({"SLOWLOG", "RESET"}).str, "OK");
  }

  static std::unique_ptr<RespClient> Connect() { return RespClient::Connect(server_->port(), 10s); }

  void Threshold(const std::string& us) {
    ASSERT_EQ(c_->Command({"CONFIG", "SET", "slowlog-log-slower-than", us}).str, "OK");
  }

  // SLOWLOG GET -1, newest first. Entries of the SLOWLOG / CONFIG calls the test itself makes are dropped.
  std::vector<Entry> Entries(bool keep_admin = false) {
    const RespValue r = c_->Command({"SLOWLOG", "GET", "-1"});
    EXPECT_EQ(r.type, RespValue::Type::kArray) << ToDebugString(r);
    std::vector<Entry> out;
    for (const RespValue& e : r.elements) {
      EXPECT_EQ(e.elements.size(), 6u) << ToDebugString(e);
      if (e.elements.size() != 6) continue;
      Entry x;
      x.id = e.elements[0].integer;
      x.unix_s = e.elements[1].integer;
      x.duration_us = e.elements[2].integer;
      for (const RespValue& a : e.elements[3].elements) x.args.push_back(a.str);
      x.peer = e.elements[4].str;
      x.name = e.elements[5].str;
      if (!keep_admin && !x.args.empty() && (x.args[0] == "SLOWLOG" || x.args[0] == "CONFIG")) continue;
      out.push_back(std::move(x));
    }
    return out;
  }

  static std::vector<std::string> FirstArgs(const std::vector<Entry>& entries) {
    std::vector<std::string> out;
    for (const Entry& e : entries) out.push_back(e.args.empty() ? "" : e.args[0]);
    return out;
  }

  std::unique_ptr<RespClient> c_;
  static TestServer* server_;
};
TestServer* ObservabilityIT::server_ = nullptr;

TEST_F(ObservabilityIT, SlowlogGetShapeAndOrder) {
  ASSERT_EQ(c_->Command({"CLIENT", "SETNAME", "probe"}).str, "OK");
  Threshold("0");
  ASSERT_EQ(c_->Command({"SET", "k", "v"}).str, "OK");
  ASSERT_EQ(c_->Command({"GET", "k"}).str, "v");
  const RespValue raw = c_->Command({"SLOWLOG", "GET"});
  ASSERT_EQ(raw.type, RespValue::Type::kArray);
  ASSERT_GE(raw.elements.size(), 3u);  // GET, SET, CONFIG SET
  const RespValue& first = raw.elements[0];
  ASSERT_EQ(first.elements.size(), 6u);
  EXPECT_EQ(first.elements[0].type, RespValue::Type::kInteger);
  EXPECT_EQ(first.elements[1].type, RespValue::Type::kInteger);
  EXPECT_EQ(first.elements[2].type, RespValue::Type::kInteger);
  EXPECT_EQ(first.elements[3].type, RespValue::Type::kArray);
  EXPECT_EQ(first.elements[4].type, RespValue::Type::kBulk);
  EXPECT_EQ(first.elements[5].type, RespValue::Type::kBulk);

  const std::vector<Entry> e = Entries();
  ASSERT_EQ(e.size(), 2u);
  EXPECT_EQ(e[0].args, (std::vector<std::string>{"GET", "k"}));
  EXPECT_EQ(e[1].args, (std::vector<std::string>{"SET", "k", "v"}));
  EXPECT_GT(e[0].id, e[1].id);
  const int64_t now =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
          .count();
  EXPECT_LE(e[0].unix_s, now);
  EXPECT_GE(e[0].unix_s, now - 60);
  EXPECT_GE(e[0].duration_us, 0);
  EXPECT_TRUE(std::regex_match(e[0].peer, std::regex(R"(127\.0\.0\.1:\d+)"))) << e[0].peer;
  EXPECT_EQ(e[0].name, "probe");
}

TEST_F(ObservabilityIT, SlowlogLenResetHelp) {
  EXPECT_EQ(c_->Command({"SLOWLOG", "LEN"}).integer, 0);
  Threshold("0");
  ASSERT_EQ(c_->Command({"PING"}).str, "PONG");
  EXPECT_EQ(c_->Command({"SLOWLOG", "LEN"}).integer, 2);  // CONFIG SET and PING
  EXPECT_EQ(c_->Command({"SLOWLOG", "RESET"}).str, "OK");
  EXPECT_EQ(c_->Command({"SLOWLOG", "LEN"}).integer, 1);  // the RESET itself, logged after it ran
  const RespValue help = c_->Command({"SLOWLOG", "HELP"});
  ASSERT_EQ(help.type, RespValue::Type::kArray);
  ASSERT_EQ(help.elements.size(), 12u);
  EXPECT_EQ(help.elements[0].str, "SLOWLOG <subcommand> [<arg> [value] [opt] ...]. Subcommands are:");
  EXPECT_EQ(help.elements[1].str, "GET [<count>]");
  EXPECT_EQ(help.elements[11].str, "    Print this help.");
  EXPECT_EQ(c_->Command({"SLOWLOG", "NOPE"}).str, "ERR unknown subcommand 'NOPE'. Try SLOWLOG HELP.");
  EXPECT_EQ(c_->Command({"SLOWLOG", "LEN", "x"}).str,
            "ERR wrong number of arguments for 'slowlog|len' command");
  EXPECT_EQ(c_->Command({"SLOWLOG", "GET", "1", "2"}).str,
            "ERR unknown subcommand or wrong number of arguments for 'GET'. Try SLOWLOG HELP.");
}

TEST_F(ObservabilityIT, SlowlogGetCountRules) {
  Threshold("0");
  for (int i = 0; i < 12; ++i) ASSERT_EQ(c_->Command({"PING"}).str, "PONG");
  EXPECT_EQ(c_->Command({"SLOWLOG", "GET"}).elements.size(), 10u);
  EXPECT_EQ(c_->Command({"SLOWLOG", "GET", "1"}).elements.size(), 1u);
  EXPECT_EQ(c_->Command({"SLOWLOG", "GET", "0"}).elements.size(), 0u);
  const int64_t len = c_->Command({"SLOWLOG", "LEN"}).integer;
  // -1: all of them, the LEN call (logged after its reply) included.
  EXPECT_EQ(static_cast<int64_t>(c_->Command({"SLOWLOG", "GET", "-1"}).elements.size()), len + 1);
  EXPECT_EQ(c_->Command({"SLOWLOG", "GET", "-2"}).str, "ERR count should be greater than or equal to -1");
  EXPECT_EQ(c_->Command({"SLOWLOG", "GET", "abc"}).str, "ERR count should be greater than or equal to -1");
}

TEST_F(ObservabilityIT, ParkedCommandDurationIncludesPoolTime) {
  Threshold("100000");
  const RespValue keys = c_->Command({"KEYS", "*"});
  ASSERT_EQ(keys.type, RespValue::Type::kArray);
  ASSERT_GE(keys.elements.size(), static_cast<size_t>(kKeys));
  ASSERT_EQ(c_->Command({"GET", "key:1"}).str, "v");
  const std::vector<Entry> e = Entries();
  ASSERT_EQ(e.size(), 1u) << "KEYS only: the fast GET is under the threshold";
  EXPECT_EQ(e[0].args, (std::vector<std::string>{"KEYS", "*"}));
  EXPECT_GE(e[0].duration_us, 100000);
}

TEST_F(ObservabilityIT, ParkedThenPipelinedReportsEachOnce) {
  Threshold("0");
  ASSERT_TRUE(
      c_->SendRaw(EncodeCommand({"KEYS", "*"}) + EncodeCommand({"GET", "a"}) + EncodeCommand({"GET", "b"})));
  for (int i = 0; i < 3; ++i) ASSERT_TRUE(c_->Read().has_value());
  const std::vector<Entry> e = Entries();
  ASSERT_EQ(FirstArgs(e), (std::vector<std::string>{"GET", "GET", "KEYS"}));
  EXPECT_EQ(e[0].args[1], "b");
  EXPECT_EQ(e[1].args[1], "a");
  EXPECT_GE(e[2].duration_us, e[0].duration_us);
  EXPECT_GE(e[2].duration_us, e[1].duration_us);
}

TEST_F(ObservabilityIT, BlockedCommandExcludesWait) {
  Threshold("0");
  auto waiter = Connect();
  auto pusher = Connect();
  ASSERT_NE(waiter, nullptr);
  ASSERT_NE(pusher, nullptr);
  ASSERT_EQ(pusher->Command({"DEL", "bq"}).type, RespValue::Type::kInteger);
  ASSERT_TRUE(waiter->Send({"BLPOP", "bq", "1"}));
  std::this_thread::sleep_for(300ms);
  ASSERT_EQ(pusher->Command({"LPUSH", "bq", "x"}).integer, 1);
  const std::optional<RespValue> popped = waiter->Read();
  ASSERT_TRUE(popped.has_value());
  ASSERT_EQ(popped->elements.size(), 2u) << ToDebugString(*popped);
  const std::vector<Entry> e = Entries();
  bool saw_blpop = false;
  for (const Entry& x : e) {
    if (x.args.empty() || x.args[0] != "BLPOP") continue;
    EXPECT_FALSE(saw_blpop) << "BLPOP is logged once";
    saw_blpop = true;
    EXPECT_LT(x.duration_us, 300000) << "the wait is not counted";
  }
  EXPECT_TRUE(saw_blpop);
  ASSERT_FALSE(e.empty());
  EXPECT_EQ(FirstArgs(e)[0], "LPUSH");
}

TEST_F(ObservabilityIT, QueuedCommandsNotLoggedExecIs) {
  Threshold("0");
  ASSERT_EQ(c_->Command({"MULTI"}).str, "OK");
  ASSERT_EQ(c_->Command({"SET", "tx", "1"}).str, "QUEUED");
  ASSERT_EQ(c_->Command({"EXEC"}).type, RespValue::Type::kArray);
  EXPECT_EQ(FirstArgs(Entries()), (std::vector<std::string>{"EXEC", "MULTI"}));
}

TEST_F(ObservabilityIT, DisconnectWhileParkedReportsNothing) {
  Threshold("100000");
  {
    auto quitter = Connect();
    ASSERT_NE(quitter, nullptr);
    ASSERT_TRUE(quitter->Send({"KEYS", "*"}));
    std::this_thread::sleep_for(20ms);  // the KEYS is on the scan pool
    quitter->Close();
  }
  std::this_thread::sleep_for(500ms);  // longer than the KEYS would have taken
  ASSERT_EQ(c_->Command({"PING"}).str, "PONG");
  EXPECT_TRUE(Entries().empty());
  EXPECT_EQ(c_->Command({"SLOWLOG", "GET"}).type, RespValue::Type::kArray);
}

TEST_F(ObservabilityIT, SecretsAreRedacted) {
  const std::string pw = "s3cr3t-pw-xyzzy";
  Threshold("0");
  // c_ authenticated before the password was set, so it can always clear it: a failure here must not leave
  // the shared server requiring AUTH for the tests after this one.
  struct ClearPassword {
    RespClient& c;
    ~ClearPassword() { c.Command({"CONFIG", "SET", "requirepass", ""}); }
  } clear{*c_};
  ASSERT_EQ(c_->Command({"CONFIG", "SET", "requirepass", pw}).str, "OK");
  auto other = Connect();
  ASSERT_NE(other, nullptr);
  EXPECT_EQ(other->Command({"AUTH", pw}).str, "OK");
  EXPECT_EQ(other->Command({"HELLO", "2", "AUTH", "default", pw}).type, RespValue::Type::kArray);
  // Refused by HELLO itself (no protover): logged, as Redis does, with the password hidden.
  EXPECT_EQ(other->Command({"HELLO", "AUTH", "default", pw}).type, RespValue::Type::kError);
  // Refused before any handler (unknown command): never logged.
  EXPECT_EQ(other->Command({"MIGRATE", "h", "1", "k", "0", "1000", "AUTH", pw}).type,
            RespValue::Type::kError);
  const std::string all = ToDebugString(c_->Command({"SLOWLOG", "GET", "-1"}));
  EXPECT_EQ(all.find(pw), std::string::npos) << all;
  EXPECT_NE(all.find("(redacted)"), std::string::npos) << all;
  bool saw_auth = false;
  bool saw_config = false;
  for (const Entry& e : Entries(/*keep_admin=*/true)) {
    if (e.args == std::vector<std::string>{"AUTH", "(redacted)"}) saw_auth = true;
    if (e.args == std::vector<std::string>{"CONFIG", "SET", "requirepass", "(redacted)"}) saw_config = true;
  }
  EXPECT_TRUE(saw_auth);
  EXPECT_TRUE(saw_config);
}

TEST_F(ObservabilityIT, CommandsRefusedBeforeTheirHandlerAreNotLogged) {
  Threshold("0");
  EXPECT_EQ(c_->Command({"NOSUCHCOMMAND", "x"}).type, RespValue::Type::kError);
  EXPECT_EQ(c_->Command({"GET"}).type, RespValue::Type::kError);  // arity
  ASSERT_EQ(c_->Command({"MULTI"}).str, "OK");
  EXPECT_EQ(c_->Command({"NOSUCHCOMMAND"}).type, RespValue::Type::kError);  // refused inside MULTI
  // EXECABORT comes from EXEC's handler (execCommand in Redis too), so EXEC is logged.
  EXPECT_EQ(c_->Command({"EXEC"}).type, RespValue::Type::kError);
  EXPECT_EQ(c_->Command({"PING"}).str, "PONG");
  EXPECT_EQ(FirstArgs(Entries()), (std::vector<std::string>{"PING", "EXEC", "MULTI"}));
}

// ---- LATENCY ----

struct LatestRow {
  std::string event;
  int64_t unix_s = 0;
  int64_t latest_ms = 0;
  int64_t max_ms = 0;
};

class LatencyIT : public ObservabilityIT {
 protected:
  void SetUp() override {
    ObservabilityIT::SetUp();
    ASSERT_EQ(c_->Command({"CONFIG", "SET", "latency-monitor-threshold", "0"}).str, "OK");
    ASSERT_EQ(c_->Command({"LATENCY", "RESET"}).type, RespValue::Type::kInteger);
  }
  void TearDown() override { c_->Command({"CONFIG", "SET", "latency-monitor-threshold", "0"}); }

  void LatencyThreshold(const std::string& ms) {
    ASSERT_EQ(c_->Command({"CONFIG", "SET", "latency-monitor-threshold", ms}).str, "OK");
  }

  std::vector<LatestRow> Latest() {
    const RespValue r = c_->Command({"LATENCY", "LATEST"});
    EXPECT_EQ(r.type, RespValue::Type::kArray) << ToDebugString(r);
    std::vector<LatestRow> out;
    for (const RespValue& e : r.elements) {
      EXPECT_EQ(e.elements.size(), 4u) << ToDebugString(e);
      if (e.elements.size() != 4) continue;
      out.push_back({e.elements[0].str, e.elements[1].integer, e.elements[2].integer, e.elements[3].integer});
    }
    return out;
  }

  static const LatestRow* Find(const std::vector<LatestRow>& rows, const std::string& event) {
    for (const LatestRow& r : rows) {
      if (r.event == event) return &r;
    }
    return nullptr;
  }
};

TEST_F(LatencyIT, LatestAfterSlowCommand) {
  LatencyThreshold("1");
  // A script busy for about 50 ms holds its network thread the whole time.
  const RespValue r =
      c_->Command({"EVAL",
                   "local t = redis.call('TIME') local start = t[1] * 1000 + math.floor(t[2] / 1000) "
                   "while true do t = redis.call('TIME') if t[1] * 1000 + math.floor(t[2] / 1000) - start >= "
                   "50 then break end end "
                   "return 1",
                   "0"});
  ASSERT_EQ(r.integer, 1) << ToDebugString(r);
  const std::vector<LatestRow> rows = Latest();
  const LatestRow* command = Find(rows, "command");
  const LatestRow* worker = Find(rows, "network-worker");
  ASSERT_NE(command, nullptr);
  ASSERT_NE(worker, nullptr);
  EXPECT_GE(command->latest_ms, 1);
  EXPECT_GE(command->max_ms, command->latest_ms);
  EXPECT_GE(worker->latest_ms, 1);
  const RespValue h = c_->Command({"LATENCY", "HISTORY", "command"});
  ASSERT_EQ(h.type, RespValue::Type::kArray);
  ASSERT_GE(h.elements.size(), 1u);
  ASSERT_EQ(h.elements[0].elements.size(), 2u);
  EXPECT_GE(h.elements[0].elements[1].integer, 1);
}

TEST_F(LatencyIT, ParkedCommandIsCommandNotWorker) {
  LatencyThreshold("100");
  const RespValue keys = c_->Command({"KEYS", "*"});  // about 200 ms on the scan pool
  ASSERT_EQ(keys.type, RespValue::Type::kArray);
  const std::vector<LatestRow> rows = Latest();
  const LatestRow* command = Find(rows, "command");
  ASSERT_NE(command, nullptr) << "KEYS is not flagged fast";
  EXPECT_GE(command->latest_ms, 100);
  EXPECT_EQ(Find(rows, "network-worker"), nullptr) << "the network thread only handed the scan off";
}

// fast-command is covered by the unit test of RouteLatencyEvents: no fast command can be made slow here.

TEST_F(LatencyIT, ResetAndHelp) {
  LatencyThreshold("100");
  ASSERT_EQ(c_->Command({"KEYS", "*"}).type, RespValue::Type::kArray);
  ASSERT_NE(Find(Latest(), "command"), nullptr);
  EXPECT_EQ(c_->Command({"LATENCY", "RESET", "no-such-event"}).integer, 0);
  EXPECT_EQ(c_->Command({"LATENCY", "RESET", "command", "no-such-event"}).integer, 1);
  EXPECT_TRUE(Latest().empty());
  ASSERT_EQ(c_->Command({"KEYS", "*"}).type, RespValue::Type::kArray);
  EXPECT_EQ(c_->Command({"LATENCY", "RESET"}).integer, 1);
  EXPECT_EQ(c_->Command({"LATENCY", "RESET"}).integer, 0);
  const RespValue help = c_->Command({"LATENCY", "HELP"});
  ASSERT_EQ(help.type, RespValue::Type::kArray);
  ASSERT_GE(help.elements.size(), 2u);
  EXPECT_EQ(help.elements[0].str, "LATENCY <subcommand> [<arg> [value] [opt] ...]. Subcommands are:");
  for (const char* gone : {"DOCTOR", "GRAPH", "HISTOGRAM"}) {
    const RespValue r = c_->Command({"LATENCY", gone});
    EXPECT_EQ(r.type, RespValue::Type::kError) << gone;
    EXPECT_NE(r.str.find("unknown subcommand"), std::string::npos) << r.str;
  }
}

TEST_F(LatencyIT, UnknownEventHistoryIsEmptyAndOffRecordsNothing) {
  const RespValue h = c_->Command({"LATENCY", "HISTORY", "no-such-event"});
  ASSERT_EQ(h.type, RespValue::Type::kArray);
  EXPECT_TRUE(h.elements.empty());
  ASSERT_EQ(c_->Command({"KEYS", "*"}).type, RespValue::Type::kArray);  // threshold 0: off
  EXPECT_TRUE(Latest().empty());
}

// CLIENT LIST's lines, one per client.
std::vector<std::string> ClientLines(RespClient& c, std::vector<std::string> extra = {}) {
  std::vector<std::string> argv{"CLIENT", "LIST"};
  argv.insert(argv.end(), extra.begin(), extra.end());
  const RespValue r = c.Command(argv);
  EXPECT_EQ(r.type, RespValue::Type::kBulk) << ToDebugString(r);
  std::vector<std::string> out;
  size_t start = 0;
  for (size_t nl = r.str.find('\n'); nl != std::string::npos; nl = r.str.find('\n', start)) {
    out.push_back(r.str.substr(start, nl - start));
    start = nl + 1;
  }
  EXPECT_EQ(start, r.str.size()) << "every line ends with a newline";
  return out;
}

const std::string* LineOf(const std::vector<std::string>& lines, int64_t id) {
  const std::string prefix = "id=" + std::to_string(id) + " ";
  for (const std::string& l : lines) {
    if (l.rfind(prefix, 0) == 0) return &l;
  }
  return nullptr;
}

TEST_F(ObservabilityIT, ClientListShowsEachClientUntilItGoes) {
  auto other = Connect();
  ASSERT_NE(other, nullptr);
  ASSERT_EQ(other->Command({"CLIENT", "SETNAME", "alpha"}).str, "OK");
  ASSERT_EQ(other->Command({"SELECT", "3"}).str, "OK");
  const int64_t other_id = other->Command({"CLIENT", "ID"}).integer;
  const int64_t my_id = c_->Command({"CLIENT", "ID"}).integer;
  std::vector<std::string> lines = ClientLines(*c_);
  const std::string* theirs = LineOf(lines, other_id);
  const std::string* mine = LineOf(lines, my_id);
  ASSERT_NE(theirs, nullptr);
  ASSERT_NE(mine, nullptr);
  EXPECT_NE(theirs->find(" name=alpha "), std::string::npos) << *theirs;
  EXPECT_NE(theirs->find(" db=3 "), std::string::npos) << *theirs;
  EXPECT_NE(theirs->find(" cmd=client|id "), std::string::npos) << *theirs;
  EXPECT_NE(mine->find(" cmd=client|list "), std::string::npos) << *mine;
  EXPECT_NE(mine->find(" flags=N db=0 "), std::string::npos) << *mine;
  EXPECT_NE(mine->find(" laddr=127.0.0.1:" + std::to_string(server_->port()) + " "), std::string::npos)
      << *mine;
  const RespValue info = c_->Command({"CLIENT", "INFO"});
  EXPECT_EQ(info.str.rfind("id=" + std::to_string(my_id) + " ", 0), 0u) << info.str;
  EXPECT_NE(info.str.find(" cmd=client|info "), std::string::npos) << info.str;
  // MULTI shows as flag x with the queued count.
  ASSERT_EQ(other->Command({"MULTI"}).str, "OK");
  ASSERT_EQ(other->Command({"SET", "k", "v"}).str, "QUEUED");
  lines = ClientLines(*c_, {"ID", std::to_string(other_id)});
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_NE(lines[0].find(" flags=x db=3 "), std::string::npos) << lines[0];
  EXPECT_NE(lines[0].find(" multi=1 "), std::string::npos) << lines[0];
  EXPECT_NE(lines[0].find(" cmd=set "), std::string::npos) << lines[0];
  other.reset();
  EXPECT_TRUE(WaitFor([&] { return LineOf(ClientLines(*c_), other_id) == nullptr; }));
}

TEST_F(ObservabilityIT, ClientListShowsABlockedClient) {
  auto other = Connect();
  ASSERT_NE(other, nullptr);
  const int64_t other_id = other->Command({"CLIENT", "ID"}).integer;
  ASSERT_TRUE(other->Send({"BLPOP", "client-list-empty", "0"}));
  EXPECT_TRUE(WaitFor([&] {
    const auto lines = ClientLines(*c_, {"ID", std::to_string(other_id)});
    return lines.size() == 1 && lines[0].find(" flags=b ") != std::string::npos &&
           lines[0].find(" cmd=blpop ") != std::string::npos;
  }));
  ASSERT_EQ(c_->Command({"CLIENT", "UNBLOCK", std::to_string(other_id)}).integer, 1);
  EXPECT_TRUE(WaitFor([&] {
    const auto lines = ClientLines(*c_, {"ID", std::to_string(other_id)});
    return lines.size() == 1 && lines[0].find(" flags=N ") != std::string::npos;
  }));
}

// Replication links are not listed (spec: only client connections): the replica's connection leaves the
// master's CLIENT LIST once PSYNC hands its socket to replication.
TEST(ReplicaLinkObservabilityIT, ReplicaLinkIsNotListedOnTheMaster) {
  TestServer master(LARDERKV_SERVER_BIN);
  TestServer replica(LARDERKV_SERVER_BIN);
  auto m = master.Connect();
  auto r = replica.Connect();
  ASSERT_NE(m, nullptr);
  ASSERT_NE(r, nullptr);
  ASSERT_EQ(m->Command({"SET", "k", "v"}).str, "OK");
  ASSERT_EQ(r->Command({"REPLICAOF", "127.0.0.1", std::to_string(master.port())}).str, "OK");
  ASSERT_TRUE(WaitFor([&] { return r->Command({"GET", "k"}).str == "v"; }, 10s));
  EXPECT_TRUE(WaitFor([&] { return ClientLines(*m).size() == 1; })) << ClientLines(*m).size();
  const std::vector<std::string> lines = ClientLines(*m);
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_NE(lines[0].find(" cmd=client|list "), std::string::npos) << lines[0];
  EXPECT_TRUE(ClientLines(*m, {"TYPE", "replica"}).empty());
  EXPECT_TRUE(ClientLines(*r, {"TYPE", "master"}).empty());
  EXPECT_EQ(ClientLines(*r).size(), 1u);
}

// MEMORY USAGE: the reply shape, and that walking a big hash (SAMPLES 0) runs on the scan pool. One worker,
// so a probe client shares the connection's worker; the scan-key-delay knob makes the walk last seconds.
class MemoryObservabilityIT : public ::testing::Test {
 protected:
  static constexpr int kFields = 20000;
  static constexpr int64_t kStallMs = 1000;

  static void SetUpTestSuite() {
    server_ =
        new TestServer(LARDERKV_SERVER_BIN, {.extra_args = {"--workers", "1", "--scan-key-delay-us", "250"}});
    auto c = server_->Connect();
    ASSERT_NE(c, nullptr);
    constexpr int kPerCall = 2000;
    for (int base = 0; base < kFields; base += kPerCall) {
      std::vector<std::string> hset{"HSET", "big"};
      for (int i = base; i < base + kPerCall; ++i) {
        hset.push_back("field:" + std::to_string(i));
        hset.push_back("value");
      }
      ASSERT_EQ(c->Command(hset).integer, kPerCall);
    }
    ASSERT_EQ(c->Command({"SET", "str", "hello"}).str, "OK");
    ASSERT_EQ(c->Command({"SET", "probe", "p"}).str, "OK");
  }
  static void TearDownTestSuite() {
    delete server_;
    server_ = nullptr;
  }

  void SetUp() override {
    c_ = RespClient::Connect(server_->port(), 60s);
    ASSERT_NE(c_, nullptr);
  }

  std::unique_ptr<RespClient> c_;
  static TestServer* server_;
};
TestServer* MemoryObservabilityIT::server_ = nullptr;

TEST_F(MemoryObservabilityIT, MemoryUsageShape) {
  const RespValue str = c_->Command({"MEMORY", "USAGE", "str"});
  EXPECT_EQ(str.type, RespValue::Type::kInteger) << ToDebugString(str);
  EXPECT_GT(str.integer, 5);
  const RespValue hash = c_->Command({"MEMORY", "USAGE", "big", "SAMPLES", "3"});
  EXPECT_EQ(hash.type, RespValue::Type::kInteger) << ToDebugString(hash);
  EXPECT_GT(hash.integer, kFields);
  EXPECT_EQ(c_->Command({"MEMORY", "USAGE", "no-such-key"}).type, RespValue::Type::kNull);
  EXPECT_EQ(c_->Command({"MEMORY", "USAGE", "no-such-key", "SAMPLES", "0"}).type, RespValue::Type::kNull);

  const RespValue bad = c_->Command({"MEMORY", "USAGE", "str", "SAMPLES", "x"});
  EXPECT_EQ(bad.str, "ERR value is not an integer or out of range");
  EXPECT_EQ(c_->Command({"MEMORY", "USAGE", "str", "SAMPLES", "-1"}).str, "ERR syntax error");
  EXPECT_EQ(c_->Command({"MEMORY", "USAGE", "str", "SAMPLES"}).str, "ERR syntax error");
  EXPECT_EQ(c_->Command({"MEMORY", "USAGE", "str", "BOGUS", "1"}).str, "ERR syntax error");
  EXPECT_EQ(c_->Command({"MEMORY", "USAGE"}).str, "ERR wrong number of arguments for 'memory|usage' command");
  EXPECT_EQ(c_->Command({"MEMORY"}).str, "ERR wrong number of arguments for 'memory' command");

  const RespValue help = c_->Command({"MEMORY", "HELP"});
  ASSERT_EQ(help.type, RespValue::Type::kArray) << ToDebugString(help);
  ASSERT_GE(help.elements.size(), 3u);
  EXPECT_EQ(help.elements[0].str, "MEMORY <subcommand> [<arg> [value] [opt] ...]. Subcommands are:");
  EXPECT_EQ(help.elements.back().str, "    Print this help.");
  EXPECT_EQ(help.elements.size(), 6u);  // header, USAGE (3 lines), HELP (2 lines); nothing unimplemented
  EXPECT_EQ(c_->Command({"MEMORY", "STATS"}).str, "ERR unknown subcommand 'STATS'. Try MEMORY HELP.");
}

TEST_F(MemoryObservabilityIT, MemoryUsageSamplesZeroDoesNotBlockWorker) {
  auto probe = RespClient::Connect(server_->port(), 60s);
  ASSERT_NE(probe, nullptr);
  std::atomic<bool> stop{false};
  std::atomic<int64_t> max_us{0};
  std::atomic<bool> failed{false};
  std::thread prober([&] {
    while (!stop.load()) {
      const auto t0 = std::chrono::steady_clock::now();
      const RespValue r = probe->Command({"PING"});
      const int64_t us =
          std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
              .count();
      max_us = std::max(max_us.load(), us);
      if (r.str != "PONG") failed = true;
    }
  });
  std::this_thread::sleep_for(50ms);
  const auto t0 = std::chrono::steady_clock::now();
  const RespValue r = c_->Command({"MEMORY", "USAGE", "big", "SAMPLES", "0"});
  const int64_t walk_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  stop = true;
  prober.join();
  EXPECT_EQ(r.type, RespValue::Type::kInteger) << ToDebugString(r);
  EXPECT_GT(r.integer, kFields);
  EXPECT_FALSE(failed.load());
  EXPECT_GT(walk_ms, 2 * kStallMs) << "the walk is too short to test this";
  EXPECT_LT(max_us.load() / 1000, kStallMs) << "MEMORY USAGE took " << walk_ms << " ms";
}

}  // namespace
}  // namespace larderkv::test
