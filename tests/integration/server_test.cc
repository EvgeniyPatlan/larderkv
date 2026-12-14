#include <gtest/gtest.h>

#include <chrono>
#include <thread>

#include "support/test_server.h"

// Designated initializers deliberately leave most TestServer::Options fields defaulted.
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

namespace larderkv::test {
namespace {

using Type = RespValue::Type;

TEST(ServerIT, PingEchoAndBinarySafety) {  // Review Focus #3
  TestServer s(LARDERKV_SERVER_BIN);
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"PING"}).str, "PONG");
  const std::string bin("\0\r\n\xff", 4);
  EXPECT_EQ(c->Command({"ECHO", bin}).str, bin);
}

TEST(ServerIT, InlineAndPipelinedRequests) {
  TestServer s(LARDERKV_SERVER_BIN);
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  ASSERT_TRUE(c->SendRaw("PING\r\nPING\r\n"));
  for (int i = 0; i < 2; ++i) {
    auto r = c->Read();
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->str, "PONG");
  }
  std::string batch;
  for (int i = 0; i < 50; ++i) batch += EncodeCommand({"ECHO", std::to_string(i)});
  ASSERT_TRUE(c->SendRaw(batch));
  for (int i = 0; i < 50; ++i) {
    auto r = c->Read();
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->str, std::to_string(i));
  }
}

TEST(ServerIT, Hello3ReturnsMap) {
  TestServer s(LARDERKV_SERVER_BIN);
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  const RespValue r = c->Command({"HELLO", "3"});
  ASSERT_EQ(r.type, Type::kMap) << ToDebugString(r);
  EXPECT_EQ(r.elements[0].str, "server");
  EXPECT_EQ(r.elements[1].str, "redis");
}

TEST(ServerIT, RequirePassFlow) {
  TestServer s(LARDERKV_SERVER_BIN, {.extra_args = {"--requirepass", "s3cret"}});
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"PING"}).str, "NOAUTH Authentication required.");
  EXPECT_EQ(c->Command({"AUTH", "nope"}).type, Type::kError);
  EXPECT_EQ(c->Command({"AUTH", "s3cret"}).str, "OK");
  EXPECT_EQ(c->Command({"PING"}).str, "PONG");
}

TEST(ServerIT, ConfigSetRequirepassAffectsNewConnectionsOnly) {
  TestServer s(LARDERKV_SERVER_BIN);
  auto c1 = s.Connect();
  ASSERT_NE(c1, nullptr);
  EXPECT_EQ(c1->Command({"CONFIG", "SET", "requirepass", "x"}).str, "OK");
  EXPECT_EQ(c1->Command({"PING"}).str, "PONG");
  auto c2 = s.Connect();
  ASSERT_NE(c2, nullptr);
  EXPECT_EQ(c2->Command({"PING"}).str, "NOAUTH Authentication required.");
}

TEST(ServerIT, UnknownCommandAndProtocolError) {
  TestServer s(LARDERKV_SERVER_BIN);
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"NOPE"}).str, "ERR unknown command 'NOPE', with args beginning with: ");
  ASSERT_TRUE(c->SendRaw("*1\r\n$abc\r\n"));
  auto r = c->Read();
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->str, "ERR Protocol error: invalid bulk length");
  EXPECT_TRUE(c->WaitForClose());
}

TEST(ServerIT, InfoReportsPortAndClients) {
  TestServer s(LARDERKV_SERVER_BIN);
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  // WaitReady's probe connection is released asynchronously; poll until it is gone.
  std::string info;
  for (int i = 0; i < 100; ++i) {
    info = c->Command({"INFO"}).str;
    if (info.find("connected_clients:1") != std::string::npos) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_NE(info.find("tcp_port:" + std::to_string(s.port())), std::string::npos) << info;
  EXPECT_NE(info.find("connected_clients:1"), std::string::npos) << info;
  EXPECT_NE(info.find("storage_engine:tidesdb"), std::string::npos) << info;
}

TEST(ServerIT, ShutdownCommandExitsZero) {
  TestServer s(LARDERKV_SERVER_BIN);
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  ASSERT_TRUE(c->Send({"SHUTDOWN"}));
  EXPECT_TRUE(c->WaitForClose());
  EXPECT_EQ(s.Wait(), 0) << s.Stderr();
}

TEST(ServerIT, SigtermExitsZeroWithClientsConnected) {  // Review Focus #4
  TestServer s(LARDERKV_SERVER_BIN);
  auto idle = s.Connect();
  auto partial = s.Connect();
  ASSERT_NE(idle, nullptr);
  ASSERT_NE(partial, nullptr);
  ASSERT_TRUE(partial->SendRaw("*2\r\n$4\r\nECHO\r\n"));
  EXPECT_EQ(s.Terminate(), 0) << s.Stderr();
}

TEST(ServerIT, AbruptClientDisconnectDoesNotAffectServer) {  // Review Focus #4
  TestServer s(LARDERKV_SERVER_BIN);
  {
    auto c = s.Connect();
    ASSERT_NE(c, nullptr);
    ASSERT_TRUE(c->SendRaw("*2\r\n$4\r\nECHO\r\n$100\r\nabc"));
  }
  auto c2 = s.Connect();
  ASSERT_NE(c2, nullptr);
  EXPECT_EQ(c2->Command({"PING"}).str, "PONG");
}

TEST(ServerIT, SecondInstanceOnSameDirExitsWithCode2) {  // Review Focus #5
  TestServer first(LARDERKV_SERVER_BIN);
  TestServer second(LARDERKV_SERVER_BIN, {.dir = first.dir(), .wait_ready = false});
  EXPECT_EQ(second.Wait(), 2);
  EXPECT_NE(second.Stderr().find("locked"), std::string::npos) << second.Stderr();
  auto c = first.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"PING"}).str, "PONG");
}

TEST(ServerIT, RestartReusesDataDirectory) {  // Review Focus #5
  TempDir dir("larderkv-it-restart");
  {
    TestServer a(LARDERKV_SERVER_BIN, {.dir = dir.str()});
    EXPECT_EQ(a.Terminate(), 0) << a.Stderr();
  }
  TestServer b(LARDERKV_SERVER_BIN, {.dir = dir.str()});
  auto c = b.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"PING"}).str, "PONG");
}

TEST(ServerIT, PortInUseExitsWithCode3) {
  TestServer first(LARDERKV_SERVER_BIN);
  TestServer second(LARDERKV_SERVER_BIN, {.port = first.port(), .wait_ready = false});
  EXPECT_EQ(second.Wait(), 3) << second.Stderr();
}

TEST(ServerIT, BadConfigExitsWithCode1) {
  TestServer s(LARDERKV_SERVER_BIN, {.extra_args = {"--port", "0"}, .wait_ready = false});
  EXPECT_EQ(s.Wait(), 1) << s.Stderr();
}

TEST(ServerIT, RequirepassFromEnvironment) {
  TestServer s(LARDERKV_SERVER_BIN, {.env = {{"LARDERKV_REQUIREPASS", "envpw"}}});
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"PING"}).str, "NOAUTH Authentication required.");
  EXPECT_EQ(c->Command({"AUTH", "envpw"}).str, "OK");
  EXPECT_EQ(s.Stderr().find("envpw"), std::string::npos);  // never logged
}

// Issue #2: a parked command (DEBUG PARK stands in for an offloaded scan) holds back only its own pipeline.
using SteadyClock = std::chrono::steady_clock;

int64_t MsSince(SteadyClock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - start).count();
}

TEST(ServerIT, PipelineAfterParkedCallKeepsOrder) {
  TestServer s(LARDERKV_SERVER_BIN, {.extra_args = {"--debug-park-command", "yes"}});
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  ASSERT_EQ(c->Command({"SET", "k", "v"}).str, "OK");
  const auto start = SteadyClock::now();
  ASSERT_TRUE(c->SendRaw(EncodeCommand({"DEBUG", "PARK", "300"}) + EncodeCommand({"GET", "k"})));
  auto parked = c->Read();
  ASSERT_TRUE(parked.has_value());
  EXPECT_EQ(parked->type, Type::kSimple) << ToDebugString(*parked);
  EXPECT_EQ(parked->str, "OK");
  auto get = c->Read();
  ASSERT_TRUE(get.has_value());
  EXPECT_EQ(get->str, "v");
  EXPECT_GE(MsSince(start), 300);
}

TEST(ServerIT, ScanPoolIsConfiguredAndReported) {  // issue #2
  TestServer s(LARDERKV_SERVER_BIN, {.extra_args = {"--scan-threads", "1", "--scan-queue-max", "8"}});
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  const RespValue threads = c->Command({"CONFIG", "GET", "scan-threads"});
  ASSERT_EQ(threads.elements.size(), 2u) << ToDebugString(threads);
  EXPECT_EQ(threads.elements[1].str, "1");
  const RespValue queue = c->Command({"CONFIG", "GET", "scan-queue-max"});
  ASSERT_EQ(queue.elements.size(), 2u) << ToDebugString(queue);
  EXPECT_EQ(queue.elements[1].str, "8");
  const std::string info = c->Command({"INFO", "stats"}).str;
  EXPECT_NE(info.find("scan_jobs_running:0\r\n"), std::string::npos) << info;
}

TEST(ServerIT, ParkedCallIsNotBlocked) {
  TestServer s(LARDERKV_SERVER_BIN, {.extra_args = {"--debug-park-command", "yes"}});
  auto parked = s.Connect();
  auto other = s.Connect();
  ASSERT_NE(parked, nullptr);
  ASSERT_NE(other, nullptr);
  const int64_t id = parked->Command({"CLIENT", "ID"}).integer;
  ASSERT_TRUE(parked->Send({"DEBUG", "PARK", "2000"}));
  std::this_thread::sleep_for(std::chrono::milliseconds(200));  // the park has surely started
  const std::string info = other->Command({"INFO", "clients"}).str;
  EXPECT_NE(info.find("blocked_clients:0\r\n"), std::string::npos) << info;
  // No CLIENT LIST exists yet, so there is no `b` flag to check.
  const RespValue unblock = other->Command({"CLIENT", "UNBLOCK", std::to_string(id)});
  EXPECT_EQ(unblock.type, Type::kInteger) << ToDebugString(unblock);
  EXPECT_EQ(unblock.integer, 0);
  auto r = parked->Read();
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->str, "OK");
}

TEST(ServerIT, OtherClientsOnSameWorkerAnswerWhileParked) {
  TestServer s(LARDERKV_SERVER_BIN, {.extra_args = {"--workers", "1", "--debug-park-command", "yes"}});
  auto parked = s.Connect();
  auto other = s.Connect();
  ASSERT_NE(parked, nullptr);
  ASSERT_NE(other, nullptr);
  ASSERT_EQ(other->Command({"PING"}).str, "PONG");
  ASSERT_TRUE(parked->Send({"DEBUG", "PARK", "5000"}));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const auto start = SteadyClock::now();
  EXPECT_EQ(other->Command({"PING"}).str, "PONG");
  // Loose enough for a sanitized build on a slow runner; a worker blocked by the park waits ~4.9 s.
  EXPECT_LT(MsSince(start), 1000);
  auto r = parked->Read();
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->str, "OK");
}

// The reply of a call whose client went away is dropped; the server goes on.
TEST(ServerIT, ParkedReplyAfterDisconnectIsDropped) {
  TestServer s(LARDERKV_SERVER_BIN, {.extra_args = {"--workers", "1", "--debug-park-command", "yes"}});
  auto parked = s.Connect();
  ASSERT_NE(parked, nullptr);
  ASSERT_TRUE(parked->Send({"DEBUG", "PARK", "200"}));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  parked->Close();
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  auto other = s.Connect();
  ASSERT_NE(other, nullptr);
  EXPECT_EQ(other->Command({"PING"}).str, "PONG");
  EXPECT_TRUE(s.IsRunning());
}

TEST(ServerIT, DebugParkNeedsItsStartupOption) {
  TestServer s(LARDERKV_SERVER_BIN);
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"DEBUG", "PARK", "10"}).str,
            "ERR unknown subcommand or wrong number of arguments for 'PARK'. Try DEBUG HELP.");
}

}  // namespace
}  // namespace larderkv::test
