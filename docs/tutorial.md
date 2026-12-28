# LarderKV tutorial

LarderKV is a Redis 7.2-compatible server that keeps its data on disk in [TidesDB](https://github.com/tidesdb/tidesdb), an LSM-tree storage engine. Any Redis client works unchanged, and the dataset can be larger than RAM.

This tutorial has two parts:

- [A guided demo](#part-1-guided-demo), five short acts that show LarderKV working end to end. It takes about 15 minutes, and every reply shown was checked against a LarderKV 0.1.0 server.
- [How LarderKV works](#part-2-how-larderkv-works): the architecture, the storage model, every supported command, and configuration.

## Contents

- [Part 1: guided demo](#part-1-guided-demo)
  - [Setup](#setup)
  - [Act 1: it speaks Redis](#act-1-it-speaks-redis)
  - [Act 2: transactions and scripts](#act-2-transactions-and-scripts)
  - [Act 3: pull the plug, keep the data](#act-3-pull-the-plug-keep-the-data)
  - [Act 4: replication](#act-4-replication)
  - [Act 5: cluster and live slot migration](#act-5-cluster-and-live-slot-migration)
  - [Clean up](#clean-up)
- [Part 2: how LarderKV works](#part-2-how-larderkv-works)
  - [Architecture](#architecture)
  - [Storage: Redis types on an LSM-tree](#storage-redis-types-on-an-lsm-tree)
  - [Durability](#durability)
  - [Expiry](#expiry)
  - [Replication](#replication)
  - [Cluster mode](#cluster-mode)
  - [Command reference](#command-reference)
  - [Configuration](#configuration)
  - [Observability](#observability)
  - [Using it from application code](#using-it-from-application-code)
  - [Differences from Redis](#differences-from-redis)
  - [Troubleshooting](#troubleshooting)

---

## Part 1: guided demo

### Setup

You need one terminal for each server and one for the client. The demo uses these ports:

| Port | Role |
|---|---|
| 6666 | master (LarderKV's default port, not Redis's 6379) |
| 6667 | replica |
| 7001, 7002 | cluster nodes |

1. Build the release binary. On Ubuntu 24.04:

   ```bash
   sudo apt-get install -y cmake ninja-build build-essential git liblz4-dev libzstd-dev redis-tools
   cmake --preset release
   cmake --build --preset release -j
   export LARDERKV=$PWD/build/release/src/larderkv-server
   ```

2. Start the server. `--sync-mode full` fsyncs every write before acknowledging it, which Act 3 relies on:

   ```bash
   mkdir -p /tmp/demo
   $LARDERKV --port 6666 --dir /tmp/demo/master --sync-mode full
   ```

3. In the client terminal, check that it answers:

   ```bash
   redis-cli -p 6666 PING          # PONG
   redis-cli -p 6666 INFO server   # version, uptime, process id
   ```

`redis-cli` comes from the `redis-tools` package. Without it, use the one in the Redis image:

```bash
alias redis-cli='docker run --rm -i --network host redis:7.2.5 redis-cli'
```

> **Talking point:** nothing here is LarderKV-specific. The stock Redis CLI connects, and so do redis-py, Jedis, go-redis and other Redis clients.

### Act 1: it speaks Redis

Open an interactive session with `redis-cli -p 6666` and type the commands below. The comments show the replies.

**Strings, counters and TTLs**

```
SET greeting hello                  # OK
GET greeting                        # "hello"
INCR page:views                     # 1
INCRBY page:views 10                # 11
SET session:42 alice EX 60          # OK  (expires in 60 s)
TTL session:42                      # 60, counting down
```

**Hashes: an object with fields**

```
HSET user:1 name Alice city Kyiv age 30   # 3
HGETALL user:1                            # age 30, city Kyiv, name Alice
HINCRBY user:1 age 1                      # 31
```

**Lists: a work queue**

```
RPUSH queue job1 job2 job3          # 3
LPOP queue                          # "job1"
LRANGE queue 0 -1                   # job2, job3
```

Blocking pops work too. In a second client, run `BLPOP jobs 0`. It waits until the first client runs `RPUSH jobs urgent`, then returns at once.

**Sets and sorted sets: tags and a leaderboard**

```
SADD tags db redis cpp                          # 3
SISMEMBER tags redis                            # 1
ZADD leaderboard 100 alice 85 bob 120 carol     # 3
ZRANGE leaderboard 0 -1 REV WITHSCORES          # carol 120, alice 100, bob 85
ZINCRBY leaderboard 50 bob                      # "135"
ZRANK leaderboard bob                           # 2  (now top of the board)
```

**Keyspace and protocol**

```
SCAN 0 MATCH user:* COUNT 100       # cursor 0, [user:1]
TYPE leaderboard                    # zset
DBSIZE                              # number of keys
SELECT 1                            # 16 databases, as in Redis
HELLO 3                             # switch this connection to RESP3
```

> **Talking point:** the replies follow Redis 7.2. In CI a differential test sends the same commands to LarderKV and to a real Redis 7.2 and compares the replies.

### Act 2: transactions and scripts

**MULTI / EXEC runs commands as one unit**

```
MULTI                 # OK
INCR counter          # QUEUED
INCR counter          # QUEUED
EXEC                  # 1, 2
```

**WATCH cancels a transaction if another client changed the key.** Use two clients, A and B:

```
A> SET balance 100
A> WATCH balance
A> MULTI
A> DECRBY balance 30          # QUEUED
B> SET balance 500            # another client changes it
A> EXEC                       # (nil)  the transaction was cancelled
A> GET balance                # "500"
```

**Lua scripts run atomically on the server.** This one is a rate limiter that allows 3 calls:

```
EVAL "local v = redis.call('INCR', KEYS[1]); if v > tonumber(ARGV[1]) then return redis.error_reply('rate limited') end; return v" 1 rl:alice 3
```

Run it four times. It returns 1, 2, 3, and then `(error) rate limited`. `SCRIPT LOAD` with `EVALSHA` caches a script by its SHA1, as in Redis.

Inside `MULTI` or a script, `KEYS` runs inline and blocks the server until it ends, as in Redis, so avoid it there on a large keyspace. `DBSIZE` there can return the stored key count instead of an exact one on a large keyspace.

> **Talking point:** scripts use Lua 5.1 with Redis's sandbox. A script that runs longer than `lua-time-limit` (5 s) makes other clients get `BUSY` until it finishes or `SCRIPT KILL` stops it.

### Act 3: pull the plug, keep the data

This is the strongest part of the demo. Redis keeps its data in RAM. LarderKV writes data to disk before acknowledging it.

1. Write a key. The server is running with `--sync-mode full`:

   ```bash
   redis-cli -p 6666 SET important saved-before-crash    # OK
   ```

2. Kill the server hard, so nothing gets a chance to flush. Only the master is running at this point:

   ```bash
   pkill -9 -x larderkv-server
   ```

3. Start it again on the same directory and read the data back:

   ```bash
   $LARDERKV --port 6666 --dir /tmp/demo/master --sync-mode full
   redis-cli -p 6666 GET important       # "saved-before-crash"
   redis-cli -p 6666 HGETALL user:1      # everything from Act 1 is still there
   redis-cli -p 6666 DBSIZE
   ```

> **Talking point:** `full` fsyncs every acknowledged write. The default, `interval`, fsyncs once a second and can lose up to the last second of writes. `none` never fsyncs and can lose acknowledged writes even when only the server process crashes. A crash test suite in CI kill -9s the server under `interval` and `full` and checks that no acknowledged write is lost.

### Act 4: replication

1. Start a second, empty server as the replica, in a new terminal:

   ```bash
   $LARDERKV --port 6667 --dir /tmp/demo/replica
   ```

2. Point it at the master. It gets a full copy of the data, then follows every new write:

   ```bash
   redis-cli -p 6667 REPLICAOF 127.0.0.1 6666   # OK
   redis-cli -p 6667 ROLE                       # slave 127.0.0.1 6666 connected <offset>
   redis-cli -p 6667 GET greeting               # "hello"  (copied by the full sync)
   ```

3. A replica is read-only:

   ```bash
   redis-cli -p 6667 SET x 1     # (error) READONLY You can't write against a read only replica.
   ```

4. Write on the master and wait for the replica to confirm it:

   ```bash
   redis-cli -p 6666 SET live-update from-master   # OK
   redis-cli -p 6666 WAIT 1 1000                   # 1  (one replica has it)
   redis-cli -p 6667 GET live-update               # "from-master"
   redis-cli -p 6666 ROLE                          # master, with the replica and its offset
   redis-cli -p 6667 INFO replication              # master_link_status:up, offsets
   ```

5. Fail over by promoting the replica:

   ```bash
   redis-cli -p 6667 REPLICAOF NO ONE    # OK
   redis-cli -p 6667 ROLE                # master
   ```

> **Talking point:** after a short disconnect, a replica resumes from the master's backlog (1 GB by default) and does not need a full copy again. `min-replicas-to-write` makes the master refuse writes when too few replicas are healthy.

### Act 5: cluster and live slot migration

LarderKV nodes don't gossip with each other. A controller tells every node the topology. In production that is [kvrocks-controller](https://github.com/apache/kvrocks-controller); here you play the controller by hand.

1. Start two nodes in cluster mode, in two terminals:

   ```bash
   $LARDERKV --port 7001 --dir /tmp/demo/c1 --cluster-enabled yes
   $LARDERKV --port 7002 --dir /tmp/demo/c2 --cluster-enabled yes
   ```

2. Give each node a 40-character ID, then push the same topology to both. Node 1 owns slots 0–8191 and node 2 owns slots 8192–16383:

   ```bash
   N1=$(printf 'a%.0s' {1..40}); N2=$(printf 'b%.0s' {1..40})
   TOPO="$N1 127.0.0.1 7001 master - 0-8191"$'\n'"$N2 127.0.0.1 7002 master - 8192-16383"
   redis-cli -p 7001 CLUSTERX SETNODEID $N1
   redis-cli -p 7002 CLUSTERX SETNODEID $N2
   redis-cli -p 7001 CLUSTERX SETNODES "$TOPO" 1
   redis-cli -p 7002 CLUSTERX SETNODES "$TOPO" 1
   redis-cli -p 7001 CLUSTER INFO      # cluster_state:ok, 16384 slots assigned, 2 nodes
   redis-cli -p 7001 CLUSTER NODES
   ```

3. Keys are routed by hash slot, as in Redis Cluster:

   ```bash
   redis-cli -p 7001 CLUSTER KEYSLOT user:1     # 10778  (owned by node 2)
   redis-cli -p 7001 SET user:1 alice           # (error) MOVED 10778 127.0.0.1:7002
   redis-cli -c -p 7001 SET user:1 alice        # -c follows the redirect: OK
   redis-cli -p 7001 MSET user:1 x greeting y   # (error) CROSSSLOT
   redis-cli -p 7001 SET {user}:a 1             # OK  (hash tag {user} = slot 5474, node 1)
   ```

4. Move slot 5474 from node 1 to node 2 while it holds data:

   ```bash
   redis-cli -p 7001 CLUSTERX MIGRATE 5474 $N2
   redis-cli -p 7001 CLUSTER INFO | grep migrating   # migrating_state: success
   redis-cli -p 7001 CLUSTERX SETSLOT 5474 NODE $N2 2
   redis-cli -p 7002 CLUSTERX SETSLOT 5474 NODE $N2 2
   redis-cli -p 7001 GET {user}:a               # (error) MOVED 5474 127.0.0.1:7002
   redis-cli -p 7002 GET {user}:a               # "1"  (the data moved with the slot)
   redis-cli -p 7002 CLUSTER SLOTS
   ```

   The last number of `SETNODES` and `SETSLOT` is the topology version. Each change must raise it.

> **Talking point:** writes to the slot keep working during a migration. Only the final moment, when the source sends the last changes, is fenced with a short `TRYAGAIN`, and no acknowledged write is lost. Apache Kvrocks's own migration test suites run against LarderKV in CI.

### Clean up

Stop the servers with Ctrl+C (or `redis-cli -p <port> SHUTDOWN`), then remove the demo data:

```bash
rm -rf /tmp/demo
```

---

## Part 2: how LarderKV works

### Architecture

Every command goes down one path. The router checks it, and in cluster mode it also checks that this node owns the key's slot. The engine runs the command under key locks as one atomic batch, and TidesDB writes that batch to its write-ahead log and memtable.

```mermaid
flowchart TD
    C["Redis clients<br/>redis-cli, redis-py, Jedis, go-redis"] --> N["Network layer (asio)<br/>one session per connection, RESP2/RESP3"]
    N --> R["Command table and router<br/>175 commands; MOVED / ASK in cluster mode"]
    R --> E["Engine: the single write path<br/>key locks, MULTI/EXEC, WATCH, Lua<br/>one atomic batch per commit, slot fences"]
    E --> T["Type encoding<br/>metadata record + one sub-key per field or member"]
    T --> S["TidesDB (LSM-tree)<br/>WAL + memtable, SSTables, block cache, compaction"]
    S --> D[("Disk")]
    E --> L["Replication log"] --> P["Replicas"]
    X["Expiry reaper"] --> E
    S --> M["Slot migrator"] --> O["Another cluster node"]
```

The source code follows the same layers:

| Directory | Layer |
|---|---|
| `src/net`, `src/resp` | Networking and the RESP2/RESP3 parser and writer |
| `src/commands` | The command table, routing, and every command |
| `src/exec` | The engine: the write path, transactions, key locks, slot fences, replication log |
| `src/types`, `src/encoding` | Data types and their key/value encodings |
| `src/storage` | The `Storage` interface, with TidesDB and in-memory backends |
| `src/expire` | The background expiry reaper |
| `src/script` | Lua scripting |
| `src/repl` | Replication: full sync and PSYNC |
| `src/cluster`, `src/migrate` | Topology, slot routing, slot migration |

### Storage: Redis types on an LSM-tree

TidesDB is a log-structured merge-tree (LSM-tree) engine, the same family as RocksDB, which Apache Kvrocks uses.

**How a write reaches disk:**

1. The engine hands TidesDB one batch per command, or per `EXEC` or script.
2. TidesDB appends the batch to its write-ahead log (WAL) and inserts it into the memtable, a sorted structure in memory (`memtable-size`, 256 MB by default; when flushing falls behind, full memtables queue in memory up to `memtable-queue-max-memory`, 2 GB by default, or `l0-stall-threshold` memtables, whichever comes first). The write is acknowledged.
3. A full memtable is flushed to disk as an immutable sorted file, an SSTable.
4. Background compaction merges SSTables into fewer, larger ones and drops overwritten or deleted entries.

**How a read finds data:** it checks the memtable first, then the SSTables from newest to oldest. Hot blocks stay in the block cache (`block-cache-size`, 4 GB by default). Data blocks are compressed with lz4 by default.

**What this design gives you:**

- Fast writes: a write is a log append plus an in-memory insert, never an in-place update on disk.
- Data larger than RAM: only the memtable and the cache live in memory.
- Cheap range scans: keys are stored sorted, so `SCAN`, `HGETALL`, `ZRANGE` and `LRANGE` read neighbouring entries.

**The trade-off:** compaction rewrites data more than once (write amplification), and a deleted key takes disk space until compaction removes it.

**The data model.** TidesDB stores only sorted byte keys and values. LarderKV keeps five column families, which are separate key spaces inside one TidesDB database:

| Column family | Key | Holds |
|---|---|---|
| `meta` | db, slot, key | One record per Redis key: type, TTL, size. A string's value is stored here too. |
| `subkey` | db, slot, object id, field | One entry per hash field, set member or list element |
| `zscore` | db, slot, object id, score, member | Sorted-set members ordered by score |
| `expire` | db, expiry time, slot, key | Keys with a TTL, ordered by when they expire |
| `replog` | sequence number | The replication log |

What follows from this layout:

- `HGET user:1 name` reads one `subkey` entry, not the whole hash, so large hashes, sets and sorted sets stay cheap.
- `ZRANGEBYSCORE` is a range scan over `zscore`, because scores are stored in an order-preserving encoding.
- The slot is in every key, so a cluster migration copies one slot with one prefix scan.
- Each collection has an object id in its sub-keys. `DEL` of a big hash removes all of its sub-keys with one range delete, not one delete per field. Once `compaction-collection-deletes` (default 1000) such deletes have happened, LarderKV compacts the `subkey` and `zscore` column families to reclaim the space, provided the deleted elements are at least `compaction-collection-dead-ratio` (default 0.2) of the live sub-keys. Deletes whose element count is unknown (on replicas, slot imports) skip that check, and it is also skipped once the delete count reaches 64 times the threshold, so a compaction is never deferred for good. Setting the ratio to 0 compacts at the count threshold alone.

### Durability

| `sync-mode` | When the WAL is fsynced | What a server crash or `kill -9` can lose | What a power loss can lose |
|---|---|---|---|
| `full` | Before every write is acknowledged | Nothing that was acknowledged | Nothing that was acknowledged |
| `interval` (default) | Every `sync-interval-us` (1 s) | Nothing that was acknowledged | Up to that interval of writes |
| `none` | When the OS decides | The last acknowledged writes, whose log records were still in process memory | Those, and whatever the OS had not flushed |

Use `full` for data you cannot lose, `interval` for most workloads, and `none` for caches and bulk loads. The mode is set at startup. Under `interval` a clean stop (`SHUTDOWN` or `SIGTERM`) syncs the value log and the logs before the server exits, so a power loss after it loses nothing that was acknowledged. A clean stop does not write the memtables out to tables: what they hold stays in the logs, and the next start replays it, as after a crash.

**When a sync fails.** If the disk reports an error when the log or the value log is synced, that sync is not tried again over the same data: the kernel reports such an error once and may already have dropped what it could not write, so a second sync could succeed without it. Every later sync of that log, or of the value log, fails too, and so do the flushes that need one. `INFO persistence` shows it (`flush_status:err`, `flush_failures`, `flush_last_error`), the server log says so (for the `interval` sync at once, then at most once a minute), and once `stop-writes-on-flush-error-after` has passed, commands that add data answer `-MISCONF`. Restart the server when the disk is dealt with: the start replays the logs.

**LarderKV refuses to start rather than serve a part of the data.** It then exits with code 2 and says why in its log (`logfile`, or standard error). TidesDB's own lines, which name the file or the family, always go to standard error. No such start removes or cuts a data file that the `MANIFEST` names, so the data is still there once the cause is dealt with. There are two causes: a file that cannot be read, and a `MANIFEST` that lost a name.

Whatever the cause:

- **Do not delete `MANIFEST` to get past it.** This version refuses every start without one, since no family has a name left. An older version removes every table file then, and uses up the logs.
- **Do not put an earlier copy of `MANIFEST` beside these files**, and do not copy another directory over this one. An earlier copy does not name the tables written since. A start then rebuilds the `MANIFEST` from the tables, which can bring back a deleted key, or, where it cannot tell, removes the tables it does not name (see below). Only an undamaged copy of this same `MANIFEST`, as it was when the server last stopped, can go back.
- **Do not start an older version on it.** An older version can start, with keys out of reach, and replace the damaged `MANIFEST`, cut or skip a table, or remove data files.
- The way on that always works is a copy of the whole data directory made while the server was stopped, or an empty directory and a full sync from a node that has the data (`REPLICAOF`). Keep the refused directory until that is done.

**When a file cannot be read.** At startup LarderKV reads the `MANIFEST`, every log (`*.log`) and every value log segment (`*.vlog`), and opens every table file (`*.klog`) the `MANIFEST` names. The start fails if one of these cannot be read, or if a table is missing or damaged where it is looked at (its header, its footer, its range deletes). Going on without the file would lose the keys and deletes in it.

- TidesDB names the file and the cause: an I/O error, a file that is damaged, a missing file, or not enough memory or file descriptors.
- An I/O error, missing memory or too few descriptors can be temporary: fix the cause (disk, limits, permissions) and start again. For a damaged or missing file, restore that file as it was when the server last stopped, or go on as above.
- A start that fails this way can leave an empty log or value log segment (8 bytes) behind, or remove one; they do not add up.
- A torn record at the end of a log, which a crash can leave, does not stop the start.
- A log that reads as zeros from its first byte, its 8-byte header included, does not stop the start either, when every byte of it is zero. With `sync-mode` `interval` or `none` a new log's header is not synced before the log grows, so a power loss can leave it that way (often 64 MiB of zeros) on ext4, for one. None of its writes reached the disk, so going on loses nothing more: the start makes it an empty log and TidesDB logs a warning naming it (an error line before it, that the header is not TidesDB's, does not stop the start). Older versions refused that start, and read the log again once this version has emptied it. If a byte after the zeros is not zero, records may lie behind a lost header, and the start is refused with no file changed; moving that log out of the directory lets it go on without the writes in it.
- A value log segment (`*.vlog`) that reads as zeros from its first byte to its last does not stop the start either. Before this version a power loss soon after a new segment was started under `interval` or `none` could leave one (64 MiB of zeros); this version syncs a new segment's header before the segment grows, ahead of time and off the path of the writes, and so does a start for the header it writes into a segment that a crash left shorter than one. None of its values reached the disk, so no table names one, and a log record that names one ends its log as described under "When a large value is lost". The start makes it an empty segment and TidesDB logs a warning naming it. If a byte after the zeros is not zero, or the segment cannot be read, the start is refused with no file changed.
- A store that an older version opened by skipping a table can refuse to start after an upgrade, because that table is now required.
- With `sync-mode none` a power loss can leave a table half written or missing. `full` and `interval` sync a table before the `MANIFEST` names it, so on a disk that keeps what it has synced only `none` is exposed to this. A server crash or `kill -9` does not cause it in any mode.

**When a large value is lost.** A value of about 1 KiB or more (a string payload of 1014 bytes or more) is kept apart from its key, in a value log segment (`*.vlog`). `full` writes it to disk before the write is acknowledged. `interval` and `none` leave it in the page cache like the log record that names it; `interval` syncs the value log before each log sync, and a log sync never completes before the values written ahead of it are on disk. A server crash or `kill -9` loses nothing this way in any mode. A power loss can:

- Keep a log record and lose the value it names (`interval` and `none`), since the disk may write the log's page first. A start under `interval` or `none` then takes that record as the end of its log: that write and those after it in the same log are not there, as if the power came off just before them. They are writes from the last interval, which `interval` may lose anyway. TidesDB logs a warning naming the log's generation (the number in its file name). A start under `full` does not: there a value is on disk before its record, so a missing one is damage, and its key is lost as described in the next point while the writes after it stay. A directory written under `interval` or `none` and started under `full` after such a power loss therefore serves those keys as lost. Damage to a segment, not only a power loss, ends a log the same way under `interval` and `none`: one value block that fails its checksum, or that a filesystem check cut, in a log still to be replayed drops that write and every later one in the log, even writes an earlier sync had made durable, with the same warning naming the generation. The rule follows the mode the server starts in, not the one the data was written in, so a directory written under `full` and started under `interval` or `none` after such damage loses those writes too. Starting it under `full` keeps them, and serves the key whose value is missing as lost.
- Lose the end of a segment while a table that names a value in it survives (`none` only; `full` and `interval` sync the values a table names before the table, so on a disk that keeps what it has synced they are not exposed). Such a key stays in the keyspace, and a string is the only kind of key whose own record is that large, so it is known to be a string, but not what it held, nor its deadline. What a command does with it follows from that. A command that replaces or removes it works: `SET` and its variants (`SET ... GET` and `KEEPTTL` read the old value and fail), `MSET`, `SETEX`, `DEL`, `UNLINK`, `RENAME` or `RENAMENX` onto it, the `STORE` forms of the set and sorted set commands, and `EXPIRE` with a deadline that has passed. A command that needs only that it exists or its type works: `EXISTS`, `TYPE`, `SET ... NX` and `XX`, `KEYS`, `SCAN` (it is a string), `RANDOMKEY` and `DBSIZE` (a key whose deadline cannot be read counts as live), and a command for another type answers `WRONGTYPE`. A command that needs the value or the deadline answers `-ERR the value of key 'name' cannot be read: it was lost from storage`, and changes nothing: `GET`, `APPEND`, `INCR`, `GETEX`, `GETDEL`, `TTL`, `PERSIST`, `EXPIRE` with a deadline still to come, `RENAME` of it to another key. A value lost from inside a hash or a list answers `-ERR a stored value cannot be read: it was lost from storage` when it is read; `DEL` of the key removes it. The deadline a lost key had cannot be read, so its entry in the expiry index stays until it falls due and is then dropped without removing the key (the expiry of other keys goes on), and a key lost with a deadline stays until it is replaced or removed; `FLUSHDB` removes everything. It never reads another key's value: older versions could give the lost value's place to a value written after the restart, and the old key then read that value, another key's, with no error. A key that already reads a wrong value that way keeps it, as nothing on disk says it is wrong, and an older version started on the directory again can again give those places away. To find the places still named, every start reads in full each table file that an older version wrote and that holds large values, until compaction rewrites it; if one cannot be read to its end, the start is refused as above.

**When a log cannot be removed.** Once the writes of a log are in tables the log is deleted. If the system refuses that, the log is emptied instead (8 bytes are left, which the next start tries to remove) and TidesDB logs a warning. If it cannot be emptied either, newer memtables stay in memory, where they are subject to the limits for queued memtables, until it can be: fix the cause (disk, permissions, file attributes), and the server goes on by itself. A crash meanwhile loses no more than the `sync-mode` allows, because their logs stay too. Older versions left the log as it was, and a later start could bring deleted keys back from it or make large values unreadable; a key that came back that way stays.

**When the `MANIFEST` has lost a column family's name.** `<dir>/db/MANIFEST` names the column families and the tables that belong to them. A data file carries only its family's number. If the `MANIFEST` is damaged, cut short, empty or missing, a name that was in the missing part is gone, and LarderKV would serve an empty family in place of the one that holds the keys. So it refuses when a family that has a table, or writes in a log, has no name left. TidesDB's lines give the family numbers and a file or log for each.

- Nothing is changed by such a start, and every later one, under a supervisor too, refuses the same way. A `LOCK` file is created if there was none, and a `logfile` set inside the data directory is still written to. The keys stay in the data files.
- A table file of a family the `MANIFEST` never had, such as one copied in from another directory, is refused as well, with the same message. If the file TidesDB names was put there by mistake, move it out of the directory and start again.
- Damage that takes no such name, and is not in the last block, does not stop the start: the rest of the `MANIFEST` is rebuilt from the tables and logs. The rebuild keeps the damaged `MANIFEST` until it is complete, and stops, with the start refused as above, at a table or log it cannot read and at a damaged table that the readable part still names; moving that file away lets the rebuild go on without the keys and deletes in it, so a key that it deleted can come back. A file it finds that is no whole table is renamed to end in `.unreadable` and kept. Put a file that ends in `.unreadable`, this one or one set aside as described below, back only into the directory it came from and only before the server has taken new writes there; otherwise its keys can read other keys' values. A family with no data has nothing to lose and is created anew. An empty directory starts as a new one.
- A `MANIFEST` cut off after the last name is noticed by the tables it does not name. With `sync-mode` `full` or `interval` a write-ahead log is removed, and the tables a merge read are deleted, only once the `MANIFEST` on disk names what replaced them. So a table that no log still holds and that is newer than every table the `MANIFEST` names was named in the part that is gone; so is a table a merge wrote, when a table of its family that the `MANIFEST` names is gone. Either one makes the start rebuild the `MANIFEST` as above, and the keys are kept. That holds for the tables written after a checkpoint or a backup too, which older versions swept instead. On a directory that an older version wrote, it does not yet hold for the writes that version had not flushed into tables when it last stopped: if the part that is gone names their tables, the start removes them. A table that the rest of the `MANIFEST` took out, but that is still on disk because a reader held it, is set aside (renamed to end in `.unreadable`), not adopted. A deleted key can still come back when the part that is gone held a merge that dropped the delete while a table it read is still on disk, or when such a table was taken out before the `MANIFEST` last rewrote itself whole (it does every few hundred changes). Under `interval` a flush syncs its write-ahead log before it writes a table, so a power loss does not make a start rebuild. With `sync-mode none` a crash can leave a table that no log holds, so only the second counts there; otherwise the server starts and removes the tables named after the cut: **that can be every key.** If the part that is gone holds a merge that wrote no table, the start is refused over the tables it merged away, which are gone, and nothing is removed.
- Damage in the last block of the `MANIFEST`, when it took no family's only name with it, is taken for such a cut: what that block named is kept as above, with `sync-mode none` too, since no kill leaves a last block that is whole and does not read. If that block committed a merge that wrote no table, the start is refused over the tables it merged away, and nothing is removed.
- With `sync-mode none` a power loss can leave a lost name, because nothing makes the `MANIFEST` reach the disk before the tables and logs of a family it names. `full` and `interval` sync it first, so they are not exposed on a disk that keeps what it has synced, and a server crash or `kill -9` does not cause it in any mode.
- A directory that an older version already rebuilt starts, because its `MANIFEST` is whole again. If the rebuild kept families without a name, LarderKV writes an error at every start that names them (`cf_` and a number): they may hold keys that are not served, and nothing deletes them. An older version that found no `MANIFEST` may have removed the tables instead, and then nothing is left to report. One that was killed during its rebuild can leave a directory that is refused, when a log holds writes of a family it had not registered yet. For the last, nothing recovers the directory in place: go on as above.

### Expiry

A key past its TTL is never returned: a read checks the TTL and treats an expired key as missing. A background reaper scans the `expire` column family in time order and deletes expired keys, so they don't take disk space forever.

### Replication

- A replica connects with `REPLICAOF host port`, or the `replicaof` setting at startup.
- A new or diverged replica gets a **full sync**: a logical snapshot streamed from the master.
- After that it follows the **replication log**: every committed batch, in commit order.
- After a short disconnect it resumes from the master's backlog (`repl-backlog-size`, 1 GB) without a new full sync. This is PSYNC2-style partial resync.
- `WAIT numreplicas timeout` returns how many replicas have acknowledged everything written so far.
- `min-replicas-to-write` and `min-replicas-max-lag` make the master refuse writes when too few replicas are healthy.
- `REPLICAOF NO ONE` promotes a replica to a master.

Replicas are read-only by default (`replica-read-only yes`).

### Cluster mode

- Start each node with `cluster-enabled yes`. This can only be set at startup.
- Keys map to 16384 hash slots, as in Redis Cluster. A `{hash tag}` in the key forces related keys into one slot.
- A controller pushes the topology to each node with `CLUSTERX SETNODEID` and `CLUSTERX SETNODES`. Nodes don't gossip. [kvrocks-controller](https://github.com/apache/kvrocks-controller) 1.3.0 can manage a LarderKV cluster.
- Redis Cluster clients work unchanged. They follow `MOVED` and `ASK` redirects and use `READONLY` to read from replicas.
- **Slot migration** (`CLUSTERX MIGRATE <slot|from-to> <target-node-id>`) works in four steps:
  1. The source streams the slot's data to the target.
  2. It fences writes to the slot for a moment (clients get `TRYAGAIN`) while it sends the last changes.
  3. The controller assigns the slot to the target with `CLUSTERX SETSLOT` or a new `SETNODES`.
  4. If anything fails, the target removes the half-imported data.

### Command reference

LarderKV supports 175 commands. They behave as in Redis 7.2, so the [Redis command docs](https://redis.io/docs/latest/commands/) apply to each one. `COMMAND LIST` on a running server prints the exact set.

| Group | Use | Commands |
|---|---|---|
| Strings | Values, counters, substrings | APPEND, DECR, DECRBY, GET, GETDEL, GETEX, GETRANGE, GETSET, INCR, INCRBY, INCRBYFLOAT, LCS, MGET, MSET, MSETNX, PSETEX, SET, SETEX, SETNX, SETRANGE, STRLEN, SUBSTR |
| Expiry | Time to live on any key | EXPIRE, EXPIREAT, EXPIRETIME, PERSIST, PEXPIRE, PEXPIREAT, PEXPIRETIME, PTTL, TTL |
| Hashes | Objects with fields | HDEL, HEXISTS, HGET, HGETALL, HINCRBY, HINCRBYFLOAT, HKEYS, HLEN, HMGET, HMSET, HRANDFIELD, HSCAN, HSET, HSETNX, HSTRLEN, HVALS |
| Lists | Queues and stacks | LINDEX, LINSERT, LLEN, LMOVE, LMPOP, LPOP, LPOS, LPUSH, LPUSHX, LRANGE, LREM, LSET, LTRIM, RPOP, RPOPLPUSH, RPUSH, RPUSHX |
| Blocking lists | Wait for an element | BLMOVE, BLMPOP, BLPOP, BRPOP, BRPOPLPUSH |
| Sets | Unique members, set algebra | SADD, SCARD, SDIFF, SDIFFSTORE, SINTER, SINTERCARD, SINTERSTORE, SISMEMBER, SMEMBERS, SMISMEMBER, SMOVE, SPOP, SRANDMEMBER, SREM, SSCAN, SUNION, SUNIONSTORE |
| Sorted sets | Rankings by score | ZADD, ZCARD, ZCOUNT, ZDIFF, ZDIFFSTORE, ZINCRBY, ZINTER, ZINTERCARD, ZINTERSTORE, ZLEXCOUNT, ZMPOP, ZMSCORE, ZPOPMAX, ZPOPMIN, ZRANDMEMBER, ZRANGE, ZRANGEBYLEX, ZRANGEBYSCORE, ZRANGESTORE, ZRANK, ZREM, ZREMRANGEBYLEX, ZREMRANGEBYRANK, ZREMRANGEBYSCORE, ZREVRANGE, ZREVRANGEBYLEX, ZREVRANGEBYSCORE, ZREVRANK, ZSCAN, ZSCORE, ZUNION, ZUNIONSTORE |
| Blocking sorted sets | Wait for a member | BZMPOP, BZPOPMAX, BZPOPMIN |
| Keyspace | Keys of any type | DEL, EXISTS, KEYS, RANDOMKEY, RENAME, RENAMENX, SCAN, TYPE, UNLINK, DBSIZE, SELECT, FLUSHDB, FLUSHALL, TOUCH, OBJECT (ENCODING, FREQ, REFCOUNT, HELP) |
| Transactions | Atomic groups, optimistic locking | MULTI, EXEC, DISCARD, WATCH, UNWATCH |
| Scripting | Lua 5.1 on the server | EVAL, EVALSHA, EVAL_RO, EVALSHA_RO, SCRIPT LOAD / EXISTS / FLUSH / KILL |
| Connection | Sessions and protocol | AUTH, CLIENT (ID, GETNAME, SETNAME, SETINFO, PAUSE, UNPAUSE, LIST, INFO), ECHO, HELLO, PING, QUIT, RESET |
| Server | Inspect and manage | COMMAND (COUNT, LIST, INFO, DOCS, …), CONFIG GET / SET, DEBUG, INFO, LASTSAVE, SHUTDOWN, SLOWLOG (GET, LEN, RESET, HELP), LATENCY (LATEST, HISTORY, RESET, HELP), MEMORY (USAGE, HELP), TIME |
| Replication | Master and replicas | REPLICAOF, SLAVEOF, ROLE, WAIT. PSYNC, SYNC and REPLCONF are used between servers. |
| Cluster | Routing and topology | CLUSTER (INFO, NODES, SLOTS, SHARDS, KEYSLOT, MYID, COUNTKEYSINSLOT, GETKEYSINSLOT, …), CLUSTERX (SETNODEID, SETNODES, SETSLOT, MIGRATE), READONLY, READWRITE, ASKING |

### Configuration

Settings are read in this order, and later sources win:

1. A config file, one `name value` per line, as in Redis: `larderkv-server larderkv.conf`.
2. The `LARDERKV_REQUIREPASS` environment variable.
3. Command-line pairs: `--port 6380 --dir /var/lib/larderkv`.

`CONFIG GET *` lists every setting. `CONFIG SET` changes the ones marked runtime below. The others need a restart.

| Setting | Default | Runtime | Meaning |
|---|---|---|---|
| `bind` / `port` | `127.0.0.1` / `6666` | no | Listen address |
| `dir` | `./data` | no | Data directory |
| `workers` | `0` (one per CPU) | no | Worker threads |
| `scan-threads` | `2` | no | Threads, apart from the workers, that run whole-keyspace scans, 1 to 64; how many run shows in `INFO stats` (`scan_jobs_running`) |
| `scan-queue-max` | `64` | no | Whole-keyspace scans that may wait for a scan thread, 1 to 1000000 |
| `dbsize-max-age-ms` | `60000` | yes | `DBSIZE` keeps a per-database key count. After writes it returns that stored count at once unless `dbsize-exact-under-ms` applies; once the count is older than this, the call (or `INFO keyspace`) also starts a background recount. While writes continue, `dbsize-auto-recount-pct` also recounts in the background. `0` makes every `DBSIZE` after writes wait for an exact count, however long the recount takes. 0 to 86400000 |
| `dbsize-exact-under-ms` | `100` | yes | After writes, when the last recount took at most this long, a plain `DBSIZE` waits up to this long (plus one scan chunk) for an exact recount, then returns the stored count; a small keyspace thus gets Redis's exact answer and a large one stays fast. `0` turns this rule off. 0 to 86400000 |
| `dbsize-auto-recount-pct` | `10` | yes | While writes continue, `DBSIZE`'s counts are recounted in the background, at most once a second and at most this percent of the time: after a recount that took T, the next waits T x (100 - pct) / pct (9 x T at 10, none at 100), so a plain `DBSIZE` catches up after a bulk load without `DBSIZE SCAN`. Each recount uses one scan thread. `0` turns it off. 0 to 100 |
| `sync-mode` | `interval` | no | `none`, `interval` or `full` |
| `sync-interval-us` | `1000000` | no | fsync period for `interval` |
| `block-cache-size` | `4gb` | no | TidesDB read cache; what it charges for the nodes it holds, and how many, show in `INFO persistence` (`storage_block_cache_bytes`, `storage_block_cache_entries`), with its lookups (`storage_block_cache_hits`, `storage_block_cache_misses`, `storage_block_cache_hit_rate`), which count from the server's start: `CONFIG RESETSTAT` does not reset them |
| `memtable-size` | `256mb` | no | TidesDB write buffer |
| `memtable-queue-max-memory` | `2gb` | no | Soft budget for the queued (sealed, not yet flushed) memtables, not a hard cap: queued memtables throttle writes from 3/4 of either `l0-stall-threshold` memtables or `memtable-queue-max-memory` bytes and hold a commit at either, but a held commit is admitted after 2 s, so the queue can grow past it while flushing stays behind. The active memtable and the memtable blooms are outside the budget, and a flushed memtable stays allocated until its last reader is done. Plan for about `block-cache-size` + `memtable-size` x (1 + queued memtables) + 1/64 of that for the blooms + up to 64 MB for the special-key filter + compaction. `0` = the count alone; a non-zero value below 2 x `memtable-size` is raised to that, so one sealed memtable never blocks writes on its own. The queue's bytes and the paced commits show in `INFO persistence` (`storage_memtable_queue_bytes`, `storage_writes_throttled`, `storage_writes_blocked`, `storage_write_stall_us`) |
| `memtable-bloom` | `yes` | no | Give each memtable a whole-key bloom filter, so a point read (`GET`, the read before a write) skips the memtables that cannot hold its key instead of searching each one. Each filter takes 1/64 of `memtable-size` (4 MB at the default), at least 64 KB, on top of it; `no` searches every memtable |
| `l1-file-count-trigger` | `8` | no | Flush-tier tables per column family that start a merge |
| `l0-stall-threshold` | `64` | no | Write backpressure: queued (unflushed) memtables throttle writes from 3/4 of this count and block at it; flush-tier tables throttle from 1/2 and block at it. A held commit is admitted anyway after 2 s |
| `compression` | `lz4` | no | `no`, `lz4` or `zstd` |
| `compression-start-level` | `0` | no | First level whose tables are compressed, 0 to 2 (a higher one could leave the largest level uncompressed: a deepening compaction moves files down without rewriting them); `0` compresses every level, `2` leaves the flush tier (level 1) uncompressed so a merge pays for the codec once. Tables of both kinds stay readable |
| `btree-block-size` | `4kb` | no | Size of a TidesDB btree node, 4kb to 64kb in multiples of 4kb; larger nodes mean fewer, bigger reads per lookup and more bytes read per miss |
| `blind-set` | `yes` | yes | Let a plain `SET` skip its pre-write read of a key that never was a collection or had a TTL. An in-memory filter of such keys (at most 64 MB) is built by a scan at start and rebuilt when it fills up or a full sync ends; until it is ready every `SET` reads. `INFO stats` shows it (`blind_set_filter_state`, `_keys`, `_bytes`, `_rebuilds`, `blind_set_skipped_reads`); `DEBUG SPECIAL-KEYS` checks it against the data |
| `stop-writes-on-flush-error` | `yes` | yes | Like Redis's `stop-writes-on-bgsave-error`. A memtable whose flush to disk fails is kept with its log, and every newer one waits behind it, so while flushes keep failing (a full or failing disk) memory and logs grow. Once they have failed for longer than `stop-writes-on-flush-error-after`, commands that add data answer `-MISCONF`; reads, `DEL`, `UNLINK`, `FLUSHDB`, `FLUSHALL` and admin commands still work, and writes are accepted again as soon as a flush succeeds. `INFO persistence` shows it (`flush_status`, `flush_failing_seconds`, `flush_failures`, `flush_last_error`, `flush_writes_stopped`) |
| `stop-writes-on-flush-error-after` | `60` | yes | Seconds flushes may fail before writes are refused, 0 to 86400; 0 refuses at the first failure |
| `requirepass` | empty | yes | Password for `AUTH` |
| `slowlog-log-slower-than` | `10000` | yes | `SLOWLOG` records commands that took at least this many microseconds; `0` records every command, `-1` none |
| `latency-monitor-threshold` | `0` | yes | `LATENCY` records events that took at least this many milliseconds; `0` turns the monitor off |
| `slowlog-max-len` | `128` | yes | How many entries `SLOWLOG` keeps (the newest), 0 to 9223372036854775807 |
| `maxclients` | `10000` | yes | Connection limit |
| `lua-time-limit` | `5000` ms | yes | When a long script starts answering `BUSY` |
| `replicaof` | empty | no (use `REPLICAOF`) | `<host> <port>` to start as a replica |
| `repl-backlog-size` | `1gb` | yes | Backlog kept for partial resync |
| `repl-backlog-lazy` | `yes` | no | Keep no backlog until the first replica or slot migration needs one |
| `min-replicas-to-write` | `0` | yes | Refuse writes without enough healthy replicas |
| `cluster-enabled` | `no` | no | Cluster mode |

Replication and migration settings keep their Redis and Kvrocks names, such as `masterauth`, `replica-read-only`, `repl-timeout` and `migrate-batch-rate-limit-mb`.

Exit codes: 0 for a clean shutdown, 1 for a configuration error, 2 when storage fails to open, 3 when the server cannot listen.

### Observability

- `INFO` has the sections `server`, `clients`, `memory`, `stats`, `persistence`, `replication`, `cluster` and `keyspace`. Use `INFO replication` for the replication state and offsets.
- `ROLE` shows the role compactly, with each replica's offset on a master.
- `CLUSTER INFO` shows the cluster state and the progress of any slot migration (`migrating_slot(s)`, `migrating_state`).
- `DBSIZE` and `INFO keyspace` show key counts.
- Changed in this version, for anything that reads `INFO persistence`: `storage_vlog_index_resizes` now counts the resizes of one of the value log index's 4096 shards, each a small step, not of the whole index, and `storage_vlog_index_tombstones` is always 0, since the index no longer leaves tombstones. `flush_status`, `flush_failing_seconds`, `flush_failures`, `flush_last_error` and `flush_writes_stopped` are new (see `stop-writes-on-flush-error`).

#### Seeing what the server does

- `SLOWLOG GET [count]` lists the slowest recent commands, newest first, in Redis 7.2's format: each entry is `[id, unix time, duration in microseconds, [arguments], "ip:port", client name]`, with at most 32 arguments of at most 128 bytes each. `SLOWLOG LEN` counts the entries, `SLOWLOG RESET` empties the log. Set the threshold with `CONFIG SET slowlog-log-slower-than <us>` (`0` logs everything) and the length with `slowlog-max-len`.
- A command's duration runs from the start of its execution to its reply. A `KEYS` or `DEBUG DIGEST` that runs on the scan pool therefore shows its whole time, queueing included, not just the moment it held a network thread. Only commands that reach their handler are logged, as in Redis: an unknown command, a wrong argument count, a `NOAUTH`, `LOADING`, cluster redirect or `BUSY` refusal, and a command answered `+QUEUED` are not. Two LarderKV differences: a transaction is one entry, `EXEC`, with the whole transaction's time (Redis logs the commands inside it instead), and a blocking command (`BLPOP` …) is logged once, when it blocks, with only that call's time (Redis logs it when it is unblocked); the write that wakes it includes the time it spent serving the waiters. `LATENCY` likewise samples only the top-level command (`EXEC`, `EVAL`), not the commands inside a transaction or script, where Redis samples each one.
- `LATENCY` keeps, per event class, one sample per second (the slowest of that second, the last 160 seconds) once `latency-monitor-threshold` is above 0. `LATENCY LATEST` returns `[event, unix time, latest ms, all-time max ms]` per event, `LATENCY HISTORY <event>` the `[unix time, ms]` samples (an unknown event gives an empty array), `LATENCY RESET [event ...]` forgets events and returns how many existed. `command` and `fast-command` (for commands flagged fast) use the same duration as `SLOWLOG`: start of execution to reply, scan-pool time included. `network-worker` exists only in LarderKV: the time a command held its network thread, which is what stalls every other connection on that thread. A `KEYS` parked on the scan pool therefore shows up in `command` but not in `network-worker`; a long script shows up in both. `LATENCY DOCTOR`, `GRAPH` and `HISTOGRAM` are not implemented.
- `CLIENT LIST` shows one line per client connection and `CLIENT INFO` the caller's own, in Redis 7.2's format and field order (`id addr laddr fd name age idle flags db … cmd user redir resp lib-name lib-ver`). `cmd` is the last command, `client|list` for a subcommand; `flags` shows `N`, `x` inside `MULTI`, `b` while blocked and `r` after `READONLY`; `multi` is -1 outside `MULTI`, else the number of queued commands. Fields LarderKV does not track (`sub`, `psub`, `ssub`, `argv-mem`, `multi-mem`, `rbs`, `rbp`) are 0, `user` is `default`. `CLIENT LIST TYPE normal` and `CLIENT LIST ID id …` filter as in Redis. Replication and cluster migration links are not listed: a replica's connection leaves the master's list once `PSYNC` succeeds, and a slot migration's import link leaves the target's once `CLUSTER IMPORT` makes it one, so `CLIENT LIST TYPE replica` and `TYPE master` are always empty. A client waiting for `CLIENT PAUSE` to end shows flag `b`, as in Redis. Use `INFO replication` or `ROLE` to see each replica and its offset.
- `MEMORY USAGE key [SAMPLES count]` answers an integer, or nil for a missing or expired key. It is LarderKV's estimate of the bytes the key takes in its storage encoding, not Redis' RAM number: the key's name, its metadata record and, for a string, the value; for a hash, set, list or sorted set, the element count in the metadata times the average encoded size (subkey and value; a sorted set member also counts its score-index entry) of the first `count` elements in storage order. `SAMPLES` defaults to 5, `0` reads every element (exact, but O(N)), and a negative or non-integer count is an error as in Redis. The same key and count give the same answer until the data changes. A walk of more than 64 elements runs on the scan pool, as `KEYS` does, so a `SAMPLES 0` on a huge hash parks only its own connection; inside `MULTI`/`EXEC` or a Lua script it runs inline, like `KEYS` there, and blocks the server for the whole walk. `MEMORY STATS`, `DOCTOR`, `MALLOC-STATS` and `PURGE` describe Redis' allocator and answer the unknown-subcommand error; `MEMORY HELP` lists only the subcommands that exist (`USAGE` and `HELP`).
- Passwords never reach the log: the arguments of `AUTH`, `HELLO … AUTH` and `CONFIG SET requirepass|masterauth|masteruser` show as `(redacted)`.

### Using it from application code

Use your usual Redis client. Only the port changes.

Python ([redis-py](https://github.com/redis/redis-py)):

```python
import redis

r = redis.Redis(host="127.0.0.1", port=6666, decode_responses=True)
r.set("greeting", "hello")
r.hset("user:1", mapping={"name": "Alice", "city": "Kyiv"})
print(r.get("greeting"), r.hgetall("user:1"))
```

Go ([go-redis](https://github.com/redis/go-redis)):

```go
rdb := redis.NewClient(&redis.Options{Addr: "127.0.0.1:6666"})
rdb.Set(ctx, "greeting", "hello", 0)
val, err := rdb.Get(ctx, "greeting").Result()
```

For cluster mode, use your client's cluster mode, such as `redis.RedisCluster` or `redis.NewClusterClient`, and give it any node's address.

### Differences from Redis

- **Not supported yet** (planned for v1.x): Streams, Bitmaps, HyperLogLog, Geo, Pub/Sub, JSON, Search, TLS, ACLs, and the commands `MOVE`, `COPY` and `SWAPDB`.
- **On-disk format:** LarderKV cannot read Redis RDB files or a Kvrocks data directory, and won't. Move data through a client instead. The project is pre-1.0, so the on-disk format may still change between versions.
- **Default port** is 6666, not 6379.
- **SLOWLOG:** a transaction is one entry (`EXEC`), not one per command inside it, and a blocking command is logged when it blocks, with only that call's time, not when it is unblocked. A command parked on the scan pool counts its time there.
- **MEMORY USAGE:** an estimate of the key's encoded size in storage, not of RAM; the numbers differ from Redis'. `MEMORY STATS`, `DOCTOR`, `MALLOC-STATS` and `PURGE` are not implemented.
- **CLIENT LIST:** only client connections are listed; replication links (a master's links to its replicas, a replica's link to its master) and cluster migration links are not, so `TYPE master` and `TYPE replica` return nothing.
- **Memory:** there is no `maxmemory` or eviction, because data lives on disk. Memory use is governed by `block-cache-size`, `memtable-size` and `memtable-queue-max-memory`.

### Troubleshooting

| Symptom | Cause and fix |
|---|---|
| `Could not connect to Redis at 127.0.0.1:6379` | redis-cli uses port 6379 by default. Add `-p 6666`. |
| The server exits with code 3 | The port is already in use. Choose another with `--port`. |
| The server exits with code 2 | The data directory cannot be opened. It may be held by another server or not be writable, or its `MANIFEST` or a data file may be damaged or unreadable (see [Durability](#durability)). |
| `READONLY You can't write against a read only replica.` | You are writing to a replica. Write to the master, or promote it with `REPLICAOF NO ONE`. |
| `MOVED <slot> <host:port>` | In cluster mode the key lives on another node. Use `redis-cli -c` or a cluster-aware client. |
| `CROSSSLOT Keys in request don't hash to the same slot` | A multi-key command spans slots. Put a common `{hash tag}` in the keys. |
| `TRYAGAIN` | A slot migration is finishing. Retry after a moment. |
| `BUSY` | A Lua script ran past `lua-time-limit`. Wait, or run `SCRIPT KILL`. |
| `can't set immutable config` | That setting can only be changed with a restart. |
