#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include "cluster/cluster_errors.h"
#include "cluster/slot_states.h"
#include "support/cluster_harness.h"
#include "support/key_layout_skip.h"
#include "support/migration_harness.h"
#include "types/errors.h"

namespace larderkv::test {
namespace {

TEST(ClusterCmd, DisabledModeAnswersRedisText) {  // cluster.c:5995
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  EXPECT_EQ(h.Run({"CLUSTER", "INFO"}), Err("ERR This instance has cluster support disabled"));
  EXPECT_EQ(h.Run({"CLUSTER", "KEYSLOT", "foo"}), Err("ERR This instance has cluster support disabled"));
}

TEST(ClusterCmd, BeforeAnyTopologyOnlyLocalSubcommandsWork) {  // D12
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  ClusterHarness c(h);
  for (const char* sub : {"INFO", "NODES", "SLOTS", "SHARDS"}) {
    EXPECT_EQ(h.Run({"CLUSTER", sub}), Err("CLUSTERDOWN The cluster is not initialized")) << sub;
  }
  EXPECT_EQ(h.Run({"CLUSTER", "REPLICAS", kNodeA}), Err("CLUSTERDOWN The cluster is not initialized"));
  EXPECT_EQ(h.Run({"CLUSTER", "KEYSLOT", "foo"}), Int(12182));
  EXPECT_EQ(h.Run({"CLUSTER", "MYID"}), Bulk(""));
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "0"}), Int(0));
}

TEST(ClusterCmd, SubcommandAndArgumentErrors) {  // D18, cluster.c:6341-6375
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  ClusterHarness c(h);
  EXPECT_EQ(h.Run({"CLUSTER", "NOPE"}),
            Err("ERR unknown subcommand or wrong number of arguments for 'NOPE'. Try CLUSTER HELP."));
  EXPECT_EQ(h.Run({"CLUSTER", "nodes", "x"}),
            Err("ERR unknown subcommand or wrong number of arguments for 'nodes'. Try CLUSTER HELP."));
  EXPECT_EQ(h.Run({"CLUSTER", "RESET", "x"}), Err("ERR syntax error"));
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "x"}), Err("ERR value is not an integer or out of range"));
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "16384"}), Err("ERR Invalid slot"));
  EXPECT_EQ(h.Run({"CLUSTER", "GETKEYSINSLOT", "0", "-1"}), Err("ERR Invalid slot or number of keys"));
  EXPECT_EQ(h.Run({"CLUSTER", "GETKEYSINSLOT", "x", "1"}),
            Err("ERR value is not an integer or out of range"));
}

TEST(ClusterCmd, InfoAndNodesAreBulkInResp2AndVerbatimInResp3) {
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  ClusterHarness c(h);
  c.Push(kThreeNodes, 4);
  const std::string info = h.Run({"CLUSTER", "INFO"});
  EXPECT_EQ(info.rfind("$", 0), 0u);
  EXPECT_NE(info.find("cluster_current_epoch:4\r\n"), std::string::npos);
  h.Resp3();
  EXPECT_EQ(h.Run({"CLUSTER", "NODES"}).rfind("=", 0), 0u);
  EXPECT_NE(h.Run({"CLUSTER", "INFO"}).find("txt:cluster_state:ok\r\n"), std::string::npos);
}

TEST(ClusterCmd, SlotsUseKvrocksThreeElementNodes) {  // D12, cmd_cluster.cc:76-94
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  ClusterHarness c(h);
  c.Push(kThreeNodes, 1);
  const auto node = [](uint16_t port, const std::string& id) {
    return Arr({Bulk("127.0.0.1"), Int(port), Bulk(id)});
  };
  EXPECT_EQ(h.Run({"CLUSTER", "SLOTS"}),
            Arr({Arr({Int(0), Int(8191), node(7000, kNodeA), node(7002, kNodeC)}),
                 Arr({Int(8192), Int(16383), node(7001, kNodeB)})}));
}

TEST(ClusterCmd, ShardsAreRedisMapsFlatInResp2) {  // redis cluster.c:5771-5876
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  ClusterHarness c(h);
  c.Push(kThreeNodes, 1);
  const std::string resp2 = h.Run({"CLUSTER", "SHARDS"});
  EXPECT_EQ(
      resp2.rfind("*2\r\n*4\r\n$5\r\nslots\r\n*2\r\n:0\r\n:8191\r\n$5\r\nnodes\r\n*2\r\n*14\r\n$2\r\nid\r\n",
                  0),
      0u)
      << resp2;
  EXPECT_NE(resp2.find("$4\r\nrole\r\n$7\r\nreplica\r\n"), std::string::npos);
  EXPECT_NE(resp2.find("$6\r\nhealth\r\n$6\r\nonline\r\n"), std::string::npos);
  h.Resp3();
  EXPECT_EQ(h.Run({"CLUSTER", "SHARDS"}).rfind("*2\r\n%2\r\n$5\r\nslots\r\n", 0), 0u);
}

TEST(ClusterCmd, CountAndGetKeysInSlotReadThisNodesDbZero) {
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  ClusterHarness c(h);
  c.Push(kThreeNodes, 1);
  ASSERT_EQ(h.Run({"SET", "b", "1"}), kOk);
  ASSERT_EQ(h.Run({"SET", "{b}x", "1"}), kOk);
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "3300"}), Int(2));
  EXPECT_EQ(h.Run({"CLUSTER", "GETKEYSINSLOT", "3300", "1"}), Arr({Bulk("b")}));
  EXPECT_EQ(h.Run({"CLUSTER", "GETKEYSINSLOT", "3300", "10"}), Arr({Bulk("b"), Bulk("{b}x")}));
  EXPECT_EQ(h.Run({"CLUSTER", "GETKEYSINSLOT", "3300", "0"}), "*0\r\n");
}

// Issue #2: the slot scans run on the scan pool; the reply comes through the parked call, and a full-sync
// load cancels a queued job (-LOADING).
TEST(ClusterCmd, CountKeysInSlotRunsOffWorker) {
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  ClusterHarness c(h);
  c.Push(kThreeNodes, 1);
  ASSERT_EQ(h.Run({"SET", "b", "1"}), kOk);
  EXPECT_EQ(h.Dispatch({"CLUSTER", "COUNTKEYSINSLOT", "3300"}), "");  // parked: nothing written on the worker
  ASSERT_NE(h.session.parked, nullptr);
  EXPECT_EQ(h.TakeParked(std::chrono::seconds(10)), std::vector<std::string>{Int(1)});
  EXPECT_EQ(h.link->parked_deliveries(), 1);
}

TEST(ClusterCmd, GetKeysInSlotRunsOffWorker) {
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  ClusterHarness c(h);
  c.Push(kThreeNodes, 1);
  ASSERT_EQ(h.Run({"SET", "b", "1"}), kOk);
  ASSERT_EQ(h.Run({"SET", "{b}x", "1"}), kOk);
  EXPECT_EQ(h.Dispatch({"CLUSTER", "GETKEYSINSLOT", "3300", "10"}), "");
  ASSERT_NE(h.session.parked, nullptr);
  EXPECT_EQ(h.TakeParked(std::chrono::seconds(10)), std::vector<std::string>{Arr({Bulk("b"), Bulk("{b}x")})});
  EXPECT_EQ(h.link->parked_deliveries(), 1);
}

TEST(ClusterCmd, SlotScansCancelledByALoadAreLoading) {
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  ClusterHarness c(h);
  c.Push(kThreeNodes, 1);
  ASSERT_EQ(h.Run({"SET", "b", "1"}), kOk);
  for (const ArgList& cmd :
       {ArgList{"CLUSTER", "COUNTKEYSINSLOT", "3300"}, ArgList{"CLUSTER", "GETKEYSINSLOT", "3300", "10"}}) {
    ScanPoolHold hold(h.services.scans());
    EXPECT_EQ(h.Dispatch(cmd), "");
    std::thread barrier([&] { h.services.scans().CancelAllAndWait(); });  // waits for the hold too
    EXPECT_EQ(h.TakeParked(std::chrono::seconds(10)), std::vector<std::string>{Err(kErrLoading)});
    hold.Release();
    barrier.join();
  }
}

TEST(ClusterCmd, ResetNeedsAnEmptyKeyspace) {  // cluster.cc:960-1000
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  ClusterHarness c(h);
  c.Push(kThreeNodes, 1);
  ASSERT_EQ(h.Run({"SET", "b", "1"}), kOk);
  EXPECT_EQ(h.Run({"CLUSTER", "RESET", "HARD"}), Err("ERR Can't reset cluster while database is not empty"));
  ASSERT_EQ(h.Run({"DEL", "b"}), Int(1));
  EXPECT_EQ(h.Run({"CLUSTER", "RESET", "soft"}), kOk);
  EXPECT_EQ(h.Run({"CLUSTERX", "VERSION"}), Bulk("-1"));
}

TEST(ClusterCmd, ReplicasAndHelp) {
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  ClusterHarness c(h);
  c.Push(kThreeNodes, 1);
  EXPECT_NE(h.Run({"CLUSTER", "REPLICAS", kNodeA}).find(kNodeC + " 127.0.0.1:7002@17002 slave " + kNodeA),
            std::string::npos);
  EXPECT_EQ(h.Run({"CLUSTER", "REPLICAS", kNodeC}), Err("ERR The node isn't a master"));
  EXPECT_NE(
      h.Run({"CLUSTER", "HELP"}).find("CLUSTER <subcommand> [<arg> [value] [opt] ...]. Subcommands are:"),
      std::string::npos);
}

TEST(ClusterCmd, InfoShowsTheMigrationBlocksOfThePublishedStates) {  // D15
  LARDERKV_SKIP_IF_SLOTLESS();
  CommandHarness h;
  ClusterHarness c(h);
  c.Push(kThreeNodes, 1);
  auto s = std::make_shared<cluster::SlotStates>();
  s->job = cluster::SourceJob{{3300, 3300}, kNodeB, "127.0.0.1", 7001, cluster::MigrateState::kStart};
  c.PublishStates(s);
  const std::string info = h.Run({"CLUSTER", "INFO"});
  EXPECT_NE(info.find("cluster_my_epoch:1\r\nmigrating_slot(s): 3300\r\ndestination_node: " + kNodeB +
                      "\r\nmigrating_state: start\r\n"),
            std::string::npos)
      << info;
  h.services.replication_.set_role(ReplRole::kReplica);  // replicating: no block (cluster.cc:440)
  EXPECT_EQ(h.Run({"CLUSTER", "INFO"}).find("migrating_slot"), std::string::npos);
}

TEST(ClusterCmd, ResetIsRefusedWhileMigratingOrImporting) {  // D20, cluster.cc:963-965
  LARDERKV_SKIP_IF_SLOTLESS();
  MigrationPair p;
  ASSERT_TRUE(p.source.services.config_.Set("migrate-delay-ms", "60000", true).ok());
  ASSERT_EQ(p.source.Run({"CLUSTERX", "MIGRATE", "3300", kNodeB}), kOk);
  EXPECT_EQ(p.source.Run({"CLUSTER", "RESET"}), Err(cluster::kErrResetWhileMigrating));
  for (int i = 0; i < 1000 && !p.target_migration().ImportRunning(); ++i) {  // IMPORT start comes later
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(p.target.Run({"CLUSTER", "RESET"}), Err(cluster::kErrResetWhileImporting));
  p.source_migration().migrator().Stop();
}

TEST(ClusterCmd,
     ResetChecksEmptinessUnderTheFenceAndClearsTheStates) {  // D20, gocase
  LARDERKV_SKIP_IF_SLOTLESS();
  // TestClusterResetPreservesForbiddenSlot
  MigrationPair p;
  ASSERT_EQ(p.source.Run({"CLUSTERX", "MIGRATE", "3300", kNodeB}), kOk);
  ASSERT_TRUE(p.source_migration().migrator().WaitIdle(std::chrono::seconds(10)));
  ASSERT_TRUE(p.source.services.engine_.SlotFenced(3300));
  ASSERT_EQ(p.source.Run({"SET", "bar", "1"}), kOk);
  EXPECT_EQ(p.source.Run({"CLUSTER", "RESET", "HARD"}), Err(cluster::kErrResetNotEmpty));
  EXPECT_TRUE(p.source.services.engine_.SlotFenced(3300)) << "a refused reset restores the fence";
  EXPECT_FALSE(p.source.services.engine_.SlotFenced(5061));
  ASSERT_EQ(p.source.Run({"FLUSHALL"}), kOk);
  ASSERT_EQ(p.source.Run({"CLUSTER", "RESET", "HARD"}), kOk);
  EXPECT_FALSE(p.source.services.engine_.SlotFenced(3300));
  const auto s = p.source_cluster.manager->States();
  EXPECT_FALSE(s->job.has_value()) << "RESET clears a success block (D15)";
  EXPECT_TRUE(s->migrated.empty());
  p.source_cluster.Push(kThreeNodes, 2);  // the slot is back on this node: writable at once
  EXPECT_EQ(p.source.Run({"SET", "b", "1"}), kOk);
}

// Task 11 fix round 1: a fence-changing Mutate (a cleanup finishing, a SETNODES) between RESET's fence and
// cm.Reset never lowers the all-slots fence, so no write commits after the emptiness check.
TEST(ClusterCmd, AFenceChangeDuringResetKeepsEverySlotFenced) {
  LARDERKV_SKIP_IF_SLOTLESS();
  MigrationPair p;
  migrate::MigrationService& m = p.source_migration();
  SecondClient writer(p.source);
  std::string write;
  const Status st = m.ResetCluster([&] {
    EXPECT_TRUE(m.Mutate([](cluster::SlotStates& s) { cluster::SetFenced(s, {100, 100}, true); }).ok());
    EXPECT_TRUE(m.Mutate([](cluster::SlotStates& s) { cluster::SetFenced(s, {100, 100}, false); }).ok());
    write = writer.Run({"SET", "b", "1"});
    return Status::Ok();
  });
  EXPECT_TRUE(st.ok()) << st.ToString();
  EXPECT_EQ(write, Err(kErrTryAgain));
  EXPECT_FALSE(p.source.services.engine_.SlotFenced(3300)) << "the release restores the states' fence";
  EXPECT_EQ(p.source.Run({"SET", "b", "1"}), kOk);
}

// Task 11 fix round 1 (controller ruling): RESET's running checks, the reset and OnReset run under
// migrate_mu_, so a MIGRATE cannot publish start in between (OnReset would then lift the job's fence).
TEST(ClusterCmd, ResetAndMigrateAreSerialised) {
  LARDERKV_SKIP_IF_SLOTLESS();
  MigrationPair p;
  ASSERT_TRUE(p.source.services.config_.Set("migrate-delay-ms", "60000", true).ok());
  migrate::MigrationService& m = p.source_migration();
  std::promise<void> entered;
  std::promise<void> go;
  std::shared_future<void> released = go.get_future().share();
  std::thread resetter([&] {
    EXPECT_TRUE(m.ResetCluster([&] {
                   entered.set_value();
                   released.wait();
                   return Status::Ok();
                 }).ok());
  });
  entered.get_future().wait();
  auto migrate = std::async(std::launch::async, [&] { return m.Migrate({{3300, 3300}}, kNodeB, nullptr); });
  EXPECT_EQ(migrate.wait_for(std::chrono::milliseconds(200)), std::future_status::timeout)
      << "MIGRATE waits for the reset";
  go.set_value();
  resetter.join();
  EXPECT_TRUE(migrate.get().ok());
  m.migrator().Stop();
}

}  // namespace
}  // namespace larderkv::test
