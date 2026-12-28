// net::Server's CommandObserver hook: which commands are reported, when, and with which timing parts.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "net/command_observer.h"
#include "net/server.h"
#include "server/blocking.h"
#include "server/connection_block_handler.h"
#include "server/parked_call.h"
#include "support/resp_client.h"

namespace larderkv::net {
namespace {

using test::RespClient;
using namespace std::chrono_literals;

struct Report {
  std::vector<std::string> argv;
  std::string name;
  CommandTiming t;
};

class RecordingObserver final : public CommandObserver {
 public:
  void OnCommandDone(const Session& session, const std::vector<std::string>& argv, CommandTiming t) override {
    std::lock_guard lock(mu_);
    reports_.push_back({argv, session.name, t});
  }
  std::vector<Report> reports() {
    std::lock_guard lock(mu_);
    return reports_;
  }
  std::vector<std::string> names() {
    std::vector<std::string> out;
    for (const Report& r : reports()) out.push_back(r.argv[0]);
    return out;
  }

 private:
  std::mutex mu_;
  std::vector<Report> reports_;
};

// REFUSE is refused before its handler (Session::handler_ran stays false); PARK parks the command (a later
// DELIVER from any client answers it +done); BLOCK <ms> blocks; MULTI / EXEC emulate the queueing state (any
// other command inside MULTI answers +QUEUED); POSTPONE parks the command as CLIENT PAUSE does; SETNAME names
// the session; anything else echoes.
struct ObservedServer {
  RecordingObserver observer;
  BlockingRegistry registry;
  std::mutex mu;
  std::shared_ptr<ParkedCall> parked;  // the last PARK's call
  std::unique_ptr<Server> server;

  ObservedServer() {
    ServerOptions o;
    o.port = 0;
    o.workers = 2;
    o.observer = &observer;
    server = std::make_unique<Server>(std::move(o), [this](Session& s, const std::vector<std::string>& argv,
                                                           resp::ReplyBuilder& r) { Exec(s, argv, r); });
    EXPECT_TRUE(server->Start().ok());
  }

  void Exec(Session& s, const std::vector<std::string>& argv, resp::ReplyBuilder& r) {
    const std::string& cmd = argv[0];
    if (s.multi.active && cmd != "EXEC" && cmd != "exec") return r.SimpleString("QUEUED");
    if (cmd == "REFUSE") return r.Error("ERR refused before its handler");  // as Dispatch's refusals
    if (cmd != "POSTPONE") s.handler_ran = true;  // what Dispatch sets just before a handler runs
    if (cmd == "PARK") {
      auto call = std::make_shared<ParkedCall>(s.link, std::make_shared<std::atomic<bool>>(false));
      s.parked = call;
      std::lock_guard lock(mu);
      parked = call;
    } else if (cmd == "DELIVER") {
      std::shared_ptr<ParkedCall> call;
      {
        std::lock_guard lock(mu);
        call = parked;
      }
      r.Integer(call != nullptr && call->Deliver("+done\r\n") ? 1 : 0);
    } else if (cmd == "BLOCK") {
      ReadyKeys ready;
      ConnectionBlockHandler block(registry, s, argv, ready);
      block.Block({encoding::ValueType::kList, {"k"}, std::stoll(argv[1]), {}});
    } else if (cmd == "WAKE") {
      auto c = registry.Find(std::stoull(argv[1]));
      r.Integer(c != nullptr && c->Unblock("+served\r\n") ? 1 : 0);
    } else if (cmd == "ID") {
      r.Integer(static_cast<int64_t>(s.id));
    } else if (cmd == "MULTI") {
      s.multi.active = true;
      r.SimpleString("OK");
    } else if (cmd == "EXEC" || cmd == "exec") {
      s.multi.active = false;
      r.ArrayHeader(0);
    } else if (cmd == "POSTPONE") {
      s.postponed = argv;
    } else if (cmd == "SETNAME") {
      s.name = argv[1];
      r.SimpleString("OK");
    } else {
      r.Bulk(cmd);
    }
  }
};

bool WaitFor(const std::function<bool()>& cond, std::chrono::milliseconds timeout = 2s) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (cond()) return true;
    std::this_thread::sleep_for(5ms);
  }
  return cond();
}

TEST(NetObserver, ASynchronousCommandIsReportedOnceWithEqualParts) {
  ObservedServer s;
  auto c = RespClient::Connect(s.server->port());
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"SETNAME", "me"}).str, "OK");
  EXPECT_EQ(c->Command({"GET", "k"}).str, "GET");
  ASSERT_TRUE(WaitFor([&] { return s.observer.reports().size() == 2; }));
  const std::vector<Report> r = s.observer.reports();
  EXPECT_EQ(r[1].argv, (std::vector<std::string>{"GET", "k"}));
  EXPECT_EQ(r[1].name, "me");
  EXPECT_EQ(r[1].t.total_us, r[1].t.worker_us);
  EXPECT_GE(r[1].t.worker_us, 0);
}

TEST(NetObserver, AParkedCommandIsReportedAtItsReplyThenThePipeline) {
  ObservedServer s;
  auto a = RespClient::Connect(s.server->port());
  auto b = RespClient::Connect(s.server->port());
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  ASSERT_TRUE(a->SendRaw(test::EncodeCommand({"PARK", "x"}) + test::EncodeCommand({"AFTER"})));
  ASSERT_TRUE(WaitFor([&] {
    std::lock_guard lock(s.mu);
    return s.parked != nullptr;
  }));
  std::this_thread::sleep_for(20ms);
  EXPECT_TRUE(s.observer.names().empty());  // nothing until the parked command's reply
  EXPECT_EQ(b->Command({"DELIVER"}).integer, 1);
  auto r1 = a->Read();
  auto r2 = a->Read();
  ASSERT_TRUE(r1 && r2);
  EXPECT_EQ(r1->str, "done");
  EXPECT_EQ(r2->str, "AFTER");
  ASSERT_TRUE(WaitFor([&] { return s.observer.reports().size() == 3; }));
  const std::vector<Report> r = s.observer.reports();
  // DELIVER (b) is reported before the parked PARK, which is reported once, before the pipelined AFTER.
  std::vector<std::string> a_names;
  for (const Report& rep : r) {
    if (rep.argv[0] != "DELIVER") a_names.push_back(rep.argv[0]);
  }
  EXPECT_EQ(a_names, (std::vector<std::string>{"PARK", "AFTER"}));
  for (const Report& rep : r) {
    if (rep.argv[0] != "PARK") continue;
    EXPECT_EQ(rep.argv, (std::vector<std::string>{"PARK", "x"}));
    EXPECT_GE(rep.t.total_us, rep.t.worker_us);
  }
}

TEST(NetObserver, ADisconnectWhileParkedReportsNothing) {
  ObservedServer s;
  auto a = RespClient::Connect(s.server->port());
  auto b = RespClient::Connect(s.server->port());
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  ASSERT_TRUE(a->Send({"PARK"}));
  ASSERT_TRUE(WaitFor([&] {
    std::lock_guard lock(s.mu);
    return s.parked != nullptr;
  }));
  a->Close();
  ASSERT_TRUE(WaitFor([&] {
    std::lock_guard lock(s.mu);
    return s.parked->cancelled();
  }));
  EXPECT_EQ(b->Command({"DELIVER"}).integer, 0);
  EXPECT_EQ(b->Command({"PING"}).str, "PING");
  ASSERT_TRUE(WaitFor([&] { return s.observer.reports().size() == 2; }));
  EXPECT_EQ(s.observer.names(), (std::vector<std::string>{"DELIVER", "PING"}));
}

TEST(NetObserver, ABlockedCommandIsReportedWhenItBlocksAndNotWhenServed) {
  ObservedServer s;
  auto a = RespClient::Connect(s.server->port());
  auto b = RespClient::Connect(s.server->port());
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  const int64_t id = a->Command({"ID"}).integer;
  ASSERT_TRUE(a->Send({"BLOCK", "0"}));
  ASSERT_TRUE(WaitFor([&] { return s.registry.blocked_clients() == 1; }));
  ASSERT_TRUE(WaitFor([&] { return s.observer.names() == std::vector<std::string>{"ID", "BLOCK"}; }));
  EXPECT_EQ(b->Command({"WAKE", std::to_string(id)}).integer, 1);
  auto r = a->Read();
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->str, "served");
  EXPECT_EQ(a->Command({"NEXT"}).str, "NEXT");
  ASSERT_TRUE(WaitFor([&] { return s.observer.reports().size() == 4; }));
  EXPECT_EQ(s.observer.names(), (std::vector<std::string>{"ID", "BLOCK", "WAKE", "NEXT"}));
  const Report block = s.observer.reports()[1];
  EXPECT_EQ(block.t.total_us, block.t.worker_us);  // the wait is not counted
}

TEST(NetObserver, QueuedCommandsAreNotReportedMultiAndExecAre) {
  ObservedServer s;
  auto c = RespClient::Connect(s.server->port());
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"MULTI"}).str, "OK");
  EXPECT_EQ(c->Command({"SET", "a", "1"}).str, "QUEUED");
  EXPECT_EQ(c->Command({"UNWATCH"}).str, "QUEUED");  // queued in Redis too (server.c)
  EXPECT_EQ(c->Command({"exec"}).type, test::RespValue::Type::kArray);
  EXPECT_EQ(c->Command({"PING"}).str, "PING");
  ASSERT_TRUE(WaitFor([&] { return s.observer.reports().size() == 3; }));
  EXPECT_EQ(s.observer.names(), (std::vector<std::string>{"MULTI", "exec", "PING"}));
}

TEST(NetObserver, ACommandRefusedBeforeItsHandlerIsNotReported) {
  ObservedServer s;
  auto c = RespClient::Connect(s.server->port());
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"REFUSE", "secret"}).type, test::RespValue::Type::kError);
  EXPECT_EQ(c->Command({"PING"}).str, "PING");
  ASSERT_TRUE(WaitFor([&] { return !s.observer.reports().empty(); }));
  EXPECT_EQ(s.observer.names(), (std::vector<std::string>{"PING"}));
}

TEST(NetObserver, APostponedCommandIsNotReported) {
  ObservedServer s;
  auto c = RespClient::Connect(s.server->port());
  ASSERT_NE(c, nullptr);
  ASSERT_TRUE(c->Send({"POSTPONE"}));
  auto other = RespClient::Connect(s.server->port());
  ASSERT_NE(other, nullptr);
  EXPECT_EQ(other->Command({"PING"}).str, "PING");
  ASSERT_TRUE(WaitFor([&] { return !s.observer.reports().empty(); }));
  std::this_thread::sleep_for(20ms);
  EXPECT_EQ(s.observer.names(), (std::vector<std::string>{"PING"}));
}

TEST(NetObserver, NoObserverNoReports) {  // the default: Connection skips the clock reads
  ServerOptions o;
  o.port = 0;
  auto server = std::make_unique<Server>(std::move(o), [](Session&, const std::vector<std::string>& argv,
                                                          resp::ReplyBuilder& r) { r.Bulk(argv[0]); });
  ASSERT_TRUE(server->Start().ok());
  auto c = RespClient::Connect(server->port());
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"PING"}).str, "PING");
}

}  // namespace
}  // namespace larderkv::net
