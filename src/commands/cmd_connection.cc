#include <algorithm>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include "commands/all_commands.h"
#include "commands/block_args.h"
#include "commands/server_services.h"
#include "common/string_util.h"
#include "exec/engine.h"
#include "repl/replication.h"
#include "server/blocking.h"
#include "server/client_pause.h"
#include "server/client_registry.h"
#include "types/errors.h"

namespace larderkv {
namespace {

constexpr std::string_view kWrongPass = "WRONGPASS invalid username-password pair or user is disabled.";
constexpr std::string_view kBadName =
    "ERR Client names cannot contain spaces, newlines or special characters.";

void ArityError(ExecContext& ctx, std::string_view name) {
  ctx.reply.Error("ERR wrong number of arguments for '" + std::string(name) + "' command");
}

// nullopt on success, otherwise the error reply. `legacy_form` = AUTH <password>.
std::optional<std::string> CheckCredentials(ServerServices& server, std::string_view user,
                                            std::string_view pass, bool legacy_form) {
  const std::string required = server.config().Snapshot().requirepass;
  if (required.empty()) {
    if (legacy_form) {
      return "ERR AUTH <password> called without any password configured for the default user. "
             "Are you sure your configuration is correct?";
    }
    return user == "default" ? std::nullopt : std::optional<std::string>(kWrongPass);
  }
  if (user != "default" || !ConstantTimeEquals(pass, required)) return std::string(kWrongPass);
  return std::nullopt;
}

bool ValidClientName(std::string_view name) {
  for (char c : name) {
    if (c < '!' || c > '~') return false;
  }
  return true;
}

void Ping(ExecContext& ctx, const ArgList& argv) {
  if (argv.size() > 2) return ArityError(ctx, "ping");
  if (argv.size() == 2) {
    ctx.reply.Bulk(argv[1]);
  } else {
    ctx.reply.SimpleString("PONG");
  }
}

void Echo(ExecContext& ctx, const ArgList& argv) { ctx.reply.Bulk(argv[1]); }

void Quit(ExecContext& ctx, const ArgList&) {
  ctx.reply.SimpleString("OK");
  ctx.session.close_after_reply = true;
}

void Auth(ExecContext& ctx, const ArgList& argv) {
  if (argv.size() > 3) return ctx.reply.Error("ERR syntax error");
  const bool legacy = argv.size() == 2;
  const std::string_view user = legacy ? std::string_view("default") : std::string_view(argv[1]);
  if (auto err = CheckCredentials(ctx.server, user, argv.back(), legacy)) return ctx.reply.Error(*err);
  ctx.session.authenticated = true;
  ctx.reply.SimpleString("OK");
}

void WriteHelloReply(ExecContext& ctx) {
  resp::ReplyBuilder& r = ctx.reply;
  r.MapHeader(7);
  r.Bulk("server");
  r.Bulk("redis");
  r.Bulk("version");
  r.Bulk(kRedisCompatVersion);
  r.Bulk("proto");
  r.Integer(ctx.session.protocol);
  r.Bulk("id");
  r.Integer(static_cast<int64_t>(ctx.session.id));
  r.Bulk("mode");
  r.Bulk(ctx.server.config().Snapshot().cluster_enabled ? "cluster" : "standalone");  // HELLO is rare
  r.Bulk("role");
  r.Bulk(ctx.server.replication().IsReplica() ? "replica" : "master");
  r.Bulk("modules");
  r.ArrayHeader(0);
}

// Result of parsing HELLO options.
struct HelloOptions {
  int proto = 2;
  std::optional<std::pair<std::string_view, std::string_view>> auth{};  // user, pass
  std::optional<std::string_view> setname{};
};

// Parses "HELLO [protover [AUTH user pass] [SETNAME name]]". Collects options without applying.
// Returns error reply or nullopt on success (check options field).
std::optional<std::string> ParseHello(const ArgList& argv, int current_proto, HelloOptions* out) {
  out->proto = current_proto;
  size_t i = 1;
  if (argv.size() > 1) {
    int64_t v = 0;
    if (!ParseInt64(argv[1], &v)) return "ERR Protocol version is not an integer or out of range";
    if (v != 2 && v != 3) return "NOPROTO unsupported protocol version";
    out->proto = static_cast<int>(v);
    i = 2;
  }
  for (; i < argv.size(); ++i) {
    if (EqualsIgnoreCase(argv[i], "AUTH")) {
      if (i + 2 >= argv.size()) return "ERR Syntax error in HELLO option 'AUTH'";
      out->auth.emplace(argv[i + 1], argv[i + 2]);
      i += 2;
    } else if (EqualsIgnoreCase(argv[i], "SETNAME")) {
      if (i + 1 >= argv.size()) return "ERR Syntax error in HELLO option 'SETNAME'";
      out->setname.emplace(argv[i + 1]);
      ++i;
    } else {
      return "ERR Syntax error in HELLO option '" + argv[i] + "'";
    }
  }
  return std::nullopt;
}

void Hello(ExecContext& ctx, const ArgList& argv) {
  HelloOptions opts{};
  // Step a: Parse everything first, return error if syntax invalid (no session mutation)
  if (auto err = ParseHello(argv, ctx.session.protocol, &opts)) return ctx.reply.Error(*err);

  // Step b: If AUTH pair was given, validate credentials once (failure = error, session unchanged)
  if (opts.auth) {
    if (auto err = CheckCredentials(ctx.server, opts.auth->first, opts.auth->second, false)) {
      return ctx.reply.Error(*err);
    }
    ctx.session.authenticated = true;
  }

  // Step c: Check if authenticated (after optional auth)
  if (!ctx.session.authenticated) {
    return ctx.reply.Error(
        "NOAUTH HELLO must be called with the client already authenticated, otherwise the HELLO <proto> AUTH "
        "<user> <pass> option can be used to authenticate the client and select the RESP protocol version at "
        "the same time");
  }

  // Step d: Validate and apply SETNAME (name validation error doesn't undo authentication)
  if (opts.setname) {
    if (!ValidClientName(*opts.setname)) return ctx.reply.Error(kBadName);
    ctx.session.name = *opts.setname;
  }

  // Step e: Switch protocol and reply
  ctx.session.protocol = opts.proto;
  ctx.reply.SetProtocol(opts.proto);  // HELLO's own reply already uses the new protocol
  WriteHelloReply(ctx);
}

void ClientSetInfo(ExecContext& ctx, const ArgList& argv) {
  const std::string attr = ToLower(argv[2]);
  if (attr != "lib-name" && attr != "lib-ver")
    return ctx.reply.Error("ERR Unrecognized option '" + argv[2] + "'");
  if (!ValidClientName(argv[3])) return ctx.reply.Error(kBadName);
  (attr == "lib-name" ? ctx.session.lib_name : ctx.session.lib_ver) = argv[3];
  ctx.reply.SimpleString("OK");
}

// CLIENT UNBLOCK id [TIMEOUT|ERROR] (networking.c:3221): the reason is checked before the id.
void ClientUnblock(ExecContext& ctx, const ArgList& argv) {
  bool error = false;
  if (argv.size() == 4) {
    if (EqualsIgnoreCase(argv[3], "error")) {
      error = true;
    } else if (!EqualsIgnoreCase(argv[3], "timeout")) {
      return ctx.reply.Error(kErrUnblockReason);
    }
  }
  int64_t id = 0;
  if (!ParseInt64(argv[2], &id)) return ctx.reply.Error(kErrNotInteger);
  const auto target = ctx.server.blocking().Find(static_cast<uint64_t>(id));
  if (target == nullptr) return ctx.reply.Integer(0);
  resp::ReplyBuilder r(target->session().protocol);
  if (error) {
    r.Error(kErrUnblockedByClient);
  } else if (std::string t = target->TimeoutReply(); !t.empty()) {
    r.Raw(t);  // WAIT replies its count (D9)
  } else {
    r.NullArray();
  }
  // Inside EXEC the batch holds the gate, and a waiter being served holds its own lock while it
  // waits for that gate: calling Unblock here could deadlock (lock order, M5a G4). EXEC runs the
  // action after releasing the gate and before serving waiters.
  if (ctx.after_batch != nullptr) {
    ctx.after_batch->push_back([target, r = r.Take()]() mutable { target->Unblock(std::move(r)); });
    return ctx.reply.Integer(1);
  }
  ctx.reply.Integer(target->Unblock(r.Take()) ? 1 : 0);
}

// CLIENT PAUSE timeout [WRITE|ALL] (networking.c:285-303; M7a D21): the mode is checked before the timeout.
void ClientPauseCmd(ExecContext& ctx, const ArgList& argv) {
  ClientPause::Mode mode = ClientPause::Mode::kAll;
  if (argv.size() == 4) {
    if (EqualsIgnoreCase(argv[3], "write")) {
      mode = ClientPause::Mode::kWrite;
    } else if (!EqualsIgnoreCase(argv[3], "all")) {
      return ctx.reply.Error(kErrClientPauseMode);
    }
  }
  int64_t ms = 0;
  if (Status st = ParseMsTimeout(argv[2], ctx.server.engine().NowMs(), &ms); !st.ok()) {
    return ctx.reply.Error(st.message());
  }
  constexpr int64_t kMaxPauseMs = int64_t{100} * 365 * 24 * 3600 * 1000;  // steady_clock ns cannot hold more
  ClientPause& pause = ctx.server.pause();
  pause.Pause(ClientPause::Clock::now() + std::chrono::milliseconds(std::min(ms, kMaxPauseMs)), mode);
  // Nothing admitted before may commit after the OK (Redis is single-threaded; review fix 1). Inside EXEC the
  // batch holds the gate those writes may need: wait once it released it, leaving out the EXEC itself; the
  // rest of this transaction still runs, as in Redis.
  if (ctx.after_batch == nullptr) {
    pause.WaitForWrites(0);
  } else {
    const int own = ctx.session.write_in_flight ? 1 : 0;
    ctx.after_batch->push_back([&pause, own] { pause.WaitForWrites(own); });
  }
  ctx.reply.SimpleString("OK");
}

// The caller's record is refreshed from its session first: the connection updates it after each command, but
// Redis shows the caller as it is now (cmd=client|list, idle 0). A caller missing from the registry (unit
// tests without a connection) still gets a line from its session.
void RefreshOwn(const Session& session, int64_t now_ms, ClientRecord* r) {
  ApplySession(session, r);
  r->last_ms = now_ms;
}

ClientRecord OwnRecord(ExecContext& ctx, int64_t now_ms) {
  ClientRecord r;
  if (auto found = ctx.server.clients().Get(ctx.session.id)) {
    r = std::move(*found);
  } else {
    r.id = ctx.session.id;
    r.addr = ctx.session.peer;
    r.created_ms = now_ms;
  }
  RefreshOwn(ctx.session, now_ms, &r);
  return r;
}

// CLIENT INFO (networking.c:3075): the caller's line, newline-terminated, as a verbatim string.
void ClientInfo(ExecContext& ctx) {
  const int64_t now = ClientClockMs();
  ctx.reply.Verbatim(FormatClientLine(OwnRecord(ctx, now), now) + "\n");
}

// CLIENT LIST [TYPE normal|master|replica|pubsub] [ID id ...] (networking.c:3081). Only client connections
// are listed (spec decision A), all of type normal: the other types list nothing. Records are copied out of
// the registry first and formatted after, outside every lock.
void ClientList(ExecContext& ctx, const ArgList& argv) {
  bool none = false;
  std::vector<int64_t> ids;
  if (argv.size() == 4 && EqualsIgnoreCase(argv[2], "type")) {
    const std::string type = ToLower(argv[3]);
    if (type != "normal" && type != "master" && type != "replica" && type != "slave" && type != "pubsub") {
      return ctx.reply.Error("ERR Unknown client type '" + argv[3] + "'");
    }
    none = type != "normal";
  } else if (argv.size() > 3 && EqualsIgnoreCase(argv[2], "id")) {
    for (size_t i = 3; i < argv.size(); ++i) {
      int64_t id = 0;
      if (!ParseInt64(argv[i], &id)) return ctx.reply.Error("ERR Invalid client ID");
      ids.push_back(id);
    }
  } else if (argv.size() != 2) {
    return ctx.reply.Error(kErrSyntax);
  }
  if (none) return ctx.reply.Verbatim("");
  const int64_t now = ClientClockMs();
  std::vector<ClientRecord> records;
  if (ids.empty()) {
    records = ctx.server.clients().Snapshot([](const ClientRecord&) { return true; });
  } else {
    for (const int64_t id : ids) {  // argument order, repeats kept, unknown ids skipped (as Redis)
      if (auto r = ctx.server.clients().Get(static_cast<uint64_t>(id))) records.push_back(std::move(*r));
    }
  }
  std::string out;
  for (ClientRecord& r : records) {
    if (r.id == ctx.session.id) RefreshOwn(ctx.session, now, &r);
    out.append(FormatClientLine(r, now)).push_back('\n');
  }
  ctx.reply.Verbatim(out);
}

void Client(ExecContext& ctx, const ArgList& argv) {
  const std::string sub = ToLower(argv[1]);
  if (sub == "id" && argv.size() == 2) return ctx.reply.Integer(static_cast<int64_t>(ctx.session.id));
  if (sub == "getname" && argv.size() == 2) {
    return ctx.session.name.empty() ? ctx.reply.Null() : ctx.reply.Bulk(ctx.session.name);
  }
  if (sub == "setname" && argv.size() == 3) {
    if (!ValidClientName(argv[2])) return ctx.reply.Error(kBadName);
    ctx.session.name = argv[2];
    return ctx.reply.SimpleString("OK");
  }
  if (sub == "setinfo" && argv.size() == 4) return ClientSetInfo(ctx, argv);
  if (sub == "info" && argv.size() == 2) return ClientInfo(ctx);
  if (sub == "list") return ClientList(ctx, argv);
  if (sub == "unblock" && (argv.size() == 3 || argv.size() == 4)) return ClientUnblock(ctx, argv);
  if (sub == "pause" && (argv.size() == 3 || argv.size() == 4)) return ClientPauseCmd(ctx, argv);
  if (sub == "unpause" && argv.size() == 2) {
    ctx.server.pause().Unpause();
    return ctx.reply.SimpleString("OK");
  }
  ctx.reply.Error("ERR unknown subcommand or wrong number of arguments for '" + argv[1] +
                  "'. Try CLIENT HELP.");
}

}  // namespace

void RegisterConnectionCommands(CommandRegistry& r) {
  r.Register({"ping", -1, kCmdFast, 0, 0, 0, &Ping});
  r.Register({"echo", 2, kCmdFast | kCmdLoading | kCmdStale, 0, 0, 0, &Echo});
  r.Register({"quit", -1, kCmdNoAuth | kCmdFast | kCmdNoScript | kCmdAllowBusy | kCmdLoading | kCmdStale, 0,
              0, 0, &Quit});
  r.Register({"auth", -2, kCmdNoAuth | kCmdFast | kCmdNoScript | kCmdAllowBusy | kCmdLoading | kCmdStale, 0,
              0, 0, &Auth});
  r.Register({"hello", -1, kCmdNoAuth | kCmdFast | kCmdNoScript | kCmdAllowBusy | kCmdLoading | kCmdStale, 0,
              0, 0, &Hello});
  r.Register({"client", -2, kCmdNoScript | kCmdLoading | kCmdStale, 0, 0, 0, &Client});
}

}  // namespace larderkv
