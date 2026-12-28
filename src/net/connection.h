#pragma once
#include <array>
#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "net/command_observer.h"
#include "resp/reply_builder.h"
#include "resp/request_parser.h"
#include "server/blocking.h"
#include "server/client_registry.h"
#include "server/session.h"

namespace larderkv::net {

using CommandExecutor = std::function<void(Session&, const std::vector<std::string>&, resp::ReplyBuilder&)>;

struct ConnStats {
  std::atomic<uint64_t> connected{0};
  std::atomic<uint64_t> total_connections{0};
  std::atomic<uint64_t> total_commands{0};
  std::atomic<uint64_t> next_id{1};
};

// One client. Lives on exactly one worker io_context; kept alive by the
// shared_ptr captured in its pending async handler. While a command is blocked (session_.blocked set),
// parked off the worker (session_.parked set, issue #2) or postponed by CLIENT PAUSE (session_.postponed set,
// M7a D21) it executes nothing more but keeps reading, so pipelined input is buffered and EOF is detected
// (M4 F5).
class Connection : public std::enable_shared_from_this<Connection>, public ClientLink {
 public:
  Connection(asio::ip::tcp::socket socket, Session session, CommandExecutor executor,
             std::shared_ptr<ConnStats> stats, size_t query_buffer_limit,
             std::function<void(Session&)> on_disconnect = nullptr, CommandObserver* observer = nullptr,
             ClientRegistry* clients = nullptr);
  ~Connection() override;
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  void Start();
  void Unblock(std::string reply) override;          // ClientLink: any thread
  void UnblockAndClose(std::string reply) override;  // ClientLink: any thread
  void Resume() override;                            // ClientLink: any thread (CLIENT PAUSE ended, D21)
  void DeliverParked(std::string reply) override;    // ClientLink: any thread (issue #2)

 private:
  void DoRead();
  void OnRead(std::error_code ec, size_t n);
  void ProcessInput();
  bool Execute(const std::vector<std::string>& argv);  // false: the pipeline stops (it waits)
  void AfterInput();
  void StartWrite();
  void OnWrite(std::error_code ec);
  void ArmBlockTimer();
  void OnUnblocked(const std::string& reply, bool close_after);
  void ResumeAfterBlock();                       // the blocked command ended: run the pipeline again
  void OnParkedReply(const std::string& reply);  // the parked command's reply: append it, run the pipeline
  bool Waiting() const;  // blocked, parked or postponed: execute nothing, keep reading
  void CancelParked();   // closing or handing off: the parked call's reply is dropped
  void OnResume();       // the postponed command runs again, then the pipeline (D21)
  void Handoff();        // PSYNC's reply is flushed: give the socket to session_.takeover (M6a D10)
  void FinishHandoff();
  void Close();
  // Timing (CommandObserver): reports a command that ran to its reply in Execute, or keeps a parked one's
  // start until OnParkedReply reports it.
  void Observe(const std::vector<std::string>& argv, std::chrono::steady_clock::time_point start);
  void ReportParked();
  // CLIENT LIST: registers this client when it starts, then refreshes its record after each command and when
  // a block ends. Reset at Close, at the PSYNC hand-off and once CLUSTER IMPORT makes it an import link
  // (replication and migration links are not listed).
  void RegisterClient();
  void UpdateClient(int64_t now_ms);

  // A parked command's timing, from Execute until its reply arrives (reset when the park is cancelled).
  struct ParkedTiming {
    std::chrono::steady_clock::time_point start;
    int64_t worker_us = 0;
    std::vector<std::string> argv;
  };

  asio::ip::tcp::socket socket_;
  asio::steady_timer block_timer_;
  Session session_;
  CommandExecutor executor_;
  std::shared_ptr<ConnStats> stats_;
  size_t query_buffer_limit_;
  std::function<void(Session&)> on_disconnect_;
  CommandObserver* observer_;  // null: no timing, no clock reads
  std::optional<ParkedTiming> parked_timing_;
  ClientRegistry* clients_;        // null: not listed (unit tests)
  ClientRegistry::Handle client_;  // empty before Start and after Close/hand-off
  ClientRecord client_record_;     // this thread's copy; Update copies it into the registry's
  resp::RequestParser parser_;
  resp::ReplyBuilder reply_;
  std::string in_;
  std::string out_;
  std::array<char, size_t{16} * 1024> read_buf_{};
  bool closed_ = false;
  bool counted_ = true;           // in stats_->connected; false once the socket was handed off
  bool reading_ = false;          // at most one read in flight
  bool writing_ = false;          // at most one write in flight
  bool handoff_pending_ = false;  // Handoff() cancelled an in-flight read and waits for its completion
};

}  // namespace larderkv::net
