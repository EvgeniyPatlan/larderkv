#include "server/client_registry.h"

#include <gtest/gtest.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace larderkv {
namespace {

ClientRecord Fixed() {
  ClientRecord r;
  r.id = 5;
  r.addr = "127.0.0.1:50000";
  r.laddr = "127.0.0.1:6666";
  r.fd = 9;
  r.name = "w1";
  r.lib_name = "redis-py";
  r.lib_ver = "5.0";
  r.created_ms = 1000;
  r.last_ms = 4000;
  r.flags = "N";
  r.db = 3;
  r.multi = -1;
  r.qbuf = 26;
  r.qbuf_free = 16358;
  r.obl = 0;
  r.oll = 0;
  r.omem = 0;
  r.tot_mem = 20480;
  r.last_cmd = "client|list";
  r.resp = 2;
  return r;
}

TEST(ClientRegistry, FormatClientLineFieldOrder) {
  EXPECT_EQ(FormatClientLine(Fixed(), 11500),
            "id=5 addr=127.0.0.1:50000 laddr=127.0.0.1:6666 fd=9 name=w1 age=10 idle=7 flags=N db=3 sub=0 "
            "psub=0 ssub=0 multi=-1 qbuf=26 qbuf-free=16358 argv-mem=0 multi-mem=0 rbs=0 rbp=0 obl=0 oll=0 "
            "omem=0 tot-mem=20480 events=r cmd=client|list user=default redir=-1 resp=2 lib-name=redis-py "
            "lib-ver=5.0");
  ClientRecord fresh;  // before its first command: cmd=NULL, empty name and library
  fresh.id = 1;
  fresh.addr = "1.2.3.4:5";
  fresh.laddr = "1.2.3.4:6";
  fresh.fd = 7;
  EXPECT_EQ(FormatClientLine(fresh, 0),
            "id=1 addr=1.2.3.4:5 laddr=1.2.3.4:6 fd=7 name= age=0 idle=0 flags=N db=0 sub=0 psub=0 ssub=0 "
            "multi=-1 qbuf=0 qbuf-free=0 argv-mem=0 multi-mem=0 rbs=0 rbp=0 obl=0 oll=0 omem=0 tot-mem=0 "
            "events=r cmd=NULL user=default redir=-1 resp=2 lib-name= lib-ver=");
}

TEST(ClientRegistry, ApplySessionFlagsMultiAndCommand) {
  Session s;
  s.name = "n";
  s.db = 2;
  s.protocol = 3;
  s.last_cmd = "get";
  ClientRecord r;
  ApplySession(s, &r);
  EXPECT_EQ(r.flags, "N");
  EXPECT_EQ(r.multi, -1);
  EXPECT_EQ(r.last_cmd, "get");
  EXPECT_EQ(r.name, "n");
  EXPECT_EQ(r.db, 2);
  EXPECT_EQ(r.resp, 3);
  s.multi.active = true;
  s.multi.queued.push_back({"SET", "k", "v"});
  s.readonly_reads = true;
  ApplySession(s, &r);
  EXPECT_EQ(r.flags, "xr");  // Redis' letter order: x, b, ..., r
  EXPECT_EQ(r.multi, 1);
  s.last_cmd = {};
  ApplySession(s, &r);
  EXPECT_EQ(r.last_cmd, "");
}

TEST(ClientRegistry, HandleUnregistersOnDestroy) {
  ClientRegistry reg;
  {
    ClientRecord r = Fixed();
    ClientRegistry::Handle h = reg.Add(r);
    EXPECT_EQ(reg.size(), 1u);
    r.name = "renamed";
    h.Update(r);
    ASSERT_TRUE(reg.Get(5).has_value());
    EXPECT_EQ(reg.Get(5)->name, "renamed");
    ClientRegistry::Handle moved = std::move(h);
    EXPECT_EQ(reg.size(), 1u);
  }
  EXPECT_EQ(reg.size(), 0u);
  EXPECT_FALSE(reg.Get(5).has_value());
  ClientRegistry::Handle h = reg.Add(Fixed());
  h.Reset();
  EXPECT_EQ(reg.size(), 0u);
}

TEST(ClientRegistry, HandleMayOutliveRegistry) {
  ClientRegistry::Handle h;
  {
    ClientRegistry reg;
    h = reg.Add(Fixed());
  }
  h.Update(Fixed());
  h.Reset();
}

TEST(ClientRegistry, SnapshotFilters) {
  ClientRegistry reg;
  std::vector<ClientRegistry::Handle> hs;
  for (uint64_t id : {3, 1, 2}) {
    ClientRecord r = Fixed();
    r.id = id;
    r.db = static_cast<int>(id);
    hs.push_back(reg.Add(r));
  }
  const auto all = reg.Snapshot([](const ClientRecord&) { return true; });
  ASSERT_EQ(all.size(), 3u);
  EXPECT_EQ(all[0].id, 1u);  // by id
  EXPECT_EQ(all[2].id, 3u);
  const auto some = reg.Snapshot([](const ClientRecord& r) { return r.db >= 2; });
  ASSERT_EQ(some.size(), 2u);
  EXPECT_EQ(some[0].id, 2u);
  EXPECT_EQ(some[1].id, 3u);
}

// Connections come and go and update their records while another thread lists them (meaningful under TSAN).
TEST(ClientRegistry, ListWhileClientsChurn) {
  ClientRegistry reg;
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> next_id{1};
  std::vector<std::thread> clients;
  for (int t = 0; t < 4; ++t) {
    clients.emplace_back([&] {
      for (int i = 0; i < 300; ++i) {
        ClientRecord r = Fixed();
        r.id = next_id.fetch_add(1);
        ClientRegistry::Handle h = reg.Add(r);
        for (int u = 0; u < 5; ++u) {
          r.last_cmd = u % 2 == 0 ? "get" : "a-much-longer-command-name|sub";
          r.db = u;
          h.Update(r);
        }
      }
    });
  }
  std::thread lister([&] {
    size_t lines = 0;
    while (!stop.load()) {
      for (const ClientRecord& r : reg.Snapshot([](const ClientRecord&) { return true; })) {
        lines += FormatClientLine(r, 0).size() > 0 ? 1 : 0;
      }
    }
    EXPECT_GE(lines, 0u);
  });
  for (auto& c : clients) c.join();
  stop = true;
  lister.join();
  EXPECT_EQ(reg.size(), 0u);
}

}  // namespace
}  // namespace larderkv
