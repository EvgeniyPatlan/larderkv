# LarderKV

LarderKV is a Redis-compatible key-value server written in C++20. It stores data on disk, using the [TidesDB](https://github.com/tidesdb/tidesdb) storage engine.

It speaks RESP2 and RESP3 and follows Redis 7.2 semantics for the commands it supports. It also offers master–replica replication and a cluster mode that the [Apache Kvrocks](https://kvrocks.apache.org/) controller can manage.

The aim is a production alternative to Kvrocks: a dataset larger than RAM, durable writes, and existing Redis clients unchanged.

> **Status:** pre-1.0 (`0.1.1`). Milestones M0–M7b are done: the data types, transactions, Lua, replication, and cluster mode with slot migration. M8 remains, covering performance tuning, packaging and docs, and the v1.0 release gate. Interfaces and the on-disk format may still change.

## Features

**Data types**
- Strings, hashes, lists (including blocking pops and moves), sets and sorted sets.
- TTLs, with lazy expiry plus a background reaper.

**Keyspace**
- `SCAN`, `KEYS`, `RENAME`, `RANDOMKEY`, `DBSIZE`, `FLUSHDB` and `FLUSHALL`.
- `SELECT` across 16 databases.
- `DBSIZE` keeps a per-database key count, so it does not have to scan a large keyspace. If nothing was written since the last recount, it returns that count at once, which is exact. After writes, when the last recount took at most `dbsize-exact-under-ms` (default 100), it waits for a new recount, but at most that long (plus one chunk of the scan): a small keyspace therefore gets an exact count, as from Redis, and a keyspace that has grown since gets the stored count after about 100 ms. With `dbsize-max-age-ms` 0 it always waits for an exact count, however long the recount takes. Otherwise it returns the stored count at once, which can be behind, and when that count is older than `dbsize-max-age-ms` (default 60000) the call also starts a background recount, so a call after the recount ends returns the new count. While writes continue, the server also recounts in the background on its own, at most once a second and at most `dbsize-auto-recount-pct` (default 10) percent of the time: after a recount that took T, the next waits T x (100 - pct) / pct, so with the default about 9 x T; `0` turns this off. So after a bulk load a plain `DBSIZE` catches up within about ten times one recount's duration. This trade-off follows Kvrocks, whose `DBSIZE` returns the count of its last `DBSIZE SCAN`. `DBSIZE SCAN` starts a recount and replies `+OK`; `DBSIZE FRESH` always waits for a recount that started after the call. Before the first recount ends (at startup or after a full-sync load) `DBSIZE` waits for one that saw the caller's writes. `INFO keyspace` shows the same counts, never waits, and starts a recount as an old `DBSIZE` does; it always shows `expires=0,avg_ttl=0`. Flushes zero the count, replicas included. `COMMAND` shows `dbsize` with arity -1, where Redis shows 1, because of the extra arguments.
- `KEYS` and `DEBUG DIGEST` run on a scan pool (`scan-threads`, `scan-queue-max`), not on the network threads. `KEYS` still reads one snapshot, so it is point-in-time. `scan_jobs_running` in `INFO stats` counts the running scans.
- A replica's full-sync load cancels running scans and their clients get `-LOADING`. At shutdown every waiting client (`KEYS`, `DEBUG DIGEST`, `DBSIZE FRESH`, or a scan the stopping pool refuses) gets `-ERR server is shutting down` just before the connection closes. A client that disconnects cancels its own scan.
- One `SCAN` call examines at most 32768 entries, so a huge `COUNT` returns fewer keys per call, which Redis allows.
- `RANDOMKEY` does bounded work: it tries at most 100 times, each examining at most 1024 entries, so it can return nil while live keys remain behind a long run of expired keys the reaper has not removed yet.
- `KEYS` inside `MULTI` or Lua, and `DEBUG DIGEST` inside `MULTI`, run inline and block the server on a huge keyspace, as in Redis; a full-sync load or shutdown cancels them with the errors above, and the rest of the transaction or script runs. `DBSIZE` there follows plain `DBSIZE`'s rule, but cannot wait: on a small keyspace it counts inline and is exact, the transaction's own writes included, and on a large keyspace it can return the stored count, which leaves those writes out.

**Transactions and scripting**
- `MULTI`, `EXEC`, `DISCARD` and `WATCH`.
- Lua 5.1 scripting with `EVAL`, `EVALSHA`, `SCRIPT` and the read-only variants, matching Redis's sandbox and replies.

**Protocol and connections**
- RESP2 and RESP3 (`HELLO`).
- `AUTH`, `CLIENT`, `CONFIG GET/SET`, `INFO`, `COMMAND` and `DEBUG`.
- `SLOWLOG GET/LEN/RESET/HELP`, with Redis 7.2's reply format and configs (`slowlog-log-slower-than`, `slowlog-max-len`). A command's duration runs to its reply, so a `KEYS` that waits on the scan pool shows its full time, and passwords are logged as `(redacted)`. Unlike Redis, a transaction is one entry (`EXEC`) and a blocking command is logged when it blocks, without its wait.
- `CLIENT LIST` and `CLIENT INFO` in Redis 7.2's line format. Only client connections are listed: replication and slot-migration links are not, so `CLIENT LIST TYPE master|replica` is empty (`INFO replication` shows the replicas).
- `LATENCY LATEST/HISTORY/RESET/HELP` with Redis 7.2's reply format and `latency-monitor-threshold` (milliseconds, `0` = off). Events are `command` and `fast-command` as in Redis (but only the top-level command is sampled: `EXEC` or `EVAL`, not the commands inside it), plus `network-worker`, which is LarderKV-only: the time a command held its network thread. `LATENCY DOCTOR`, `GRAPH` and `HISTOGRAM` are not implemented.
- `MEMORY USAGE key [SAMPLES count]` and `MEMORY HELP`. The number is LarderKV's estimate of the key's encoded size in storage (key, metadata, and for a collection its element count times the average encoded size of the first `count` elements, default 5, `0` = every element), not Redis' RAM figure, so do not compare it with Redis'. A long walk (more than 64 elements, such as `SAMPLES 0` on a big hash) runs on the scan pool, so it does not hold up other clients, except inside `MULTI`/`EXEC` or Lua, where it runs inline like `KEYS` and blocks the server. `MEMORY STATS`, `DOCTOR`, `MALLOC-STATS` and `PURGE` are not implemented.

**Durability**
- Three sync modes:
  - `none`: no fsync, and a write can be acknowledged before its log record leaves the process.
  - `interval`: one fsync every `sync-interval-us`.
  - `full`: every acknowledged write is fsynced.

**Replication**
- `REPLICAOF`, full sync, and partial resync from a backlog (PSYNC2-style).
- `WAIT`, `min-replicas-to-write`, and failover with replica promotion.

**Cluster mode** (`cluster-enabled yes`)
- Redis Cluster routing: `MOVED`, `ASK`, `CROSSSLOT`, `CLUSTERDOWN` and `TRYAGAIN`.
- `CLUSTER` views, and topology pushed through Kvrocks's `CLUSTERX` protocol, so [kvrocks-controller](https://github.com/apache/kvrocks-controller) 1.3.0 can manage a LarderKV cluster.
- Online slot migration (`CLUSTERX MIGRATE`), with a per-slot write fence and no lost acknowledged writes.

**Not supported yet** (planned for v1.x): Streams, Bitmaps, HyperLogLog, Geo, Pub/Sub, JSON, Search, TLS and ACLs. `MOVE`, `COPY` and `SWAPDB` are also missing. On-disk compatibility with Redis RDB or Kvrocks is a non-goal. See the [roadmap](ROADMAP.md) for what comes next.

Run `COMMAND LIST` against a server for the exact command set.

For a guided demo and a tour of how LarderKV works, see the [tutorial](docs/tutorial.md).

## Quick start

### Build

You need Linux (x86_64 or arm64), CMake ≥ 3.24, Ninja, and GCC 13 or Clang 18. LZ4 and Zstd development headers are needed for compression. On Ubuntu 24.04:

```bash
sudo apt-get install -y cmake ninja-build build-essential git liblz4-dev libzstd-dev
cmake --preset release
cmake --build --preset release -j
```

The binary is `build/release/src/larderkv-server`. CMake fetches its dependencies, TidesDB, asio, spdlog and GoogleTest, at pinned versions. To build without compression libraries, add `-DLARDERKV_COMPRESSION=OFF`.

### Run

```bash
build/release/src/larderkv-server                       # defaults: 127.0.0.1:6666, data in ./data
build/release/src/larderkv-server larderkv.conf          # Redis-style "name value" config file
build/release/src/larderkv-server --port 6380 --dir /var/lib/larderkv --sync-mode full
```

Settings are applied in this order of precedence: config file < environment (`LARDERKV_REQUIREPASS`) < command-line `--name value` pairs.

Run the server as an ordinary user that owns the data directory. TidesDB refuses to open a database as root, so a start as root fails and the log says so. A data directory that an earlier version wrote as root has root-owned files: hand it to the server's user (`chown -R larderkv: /var/lib/larderkv`, say) before the first start.

Connect with any Redis client:

```bash
redis-cli -p 6666 SET greeting hello
redis-cli -p 6666 GET greeting
```

Exit codes: 0 on a clean shutdown, 1 for a configuration error, 2 when storage fails to open, 3 when it cannot listen.

## Configuration

These are the most used settings. `CONFIG GET *` lists all of them with their current values.

| Setting | Default | Meaning |
|---|---|---|
| `bind` / `port` | `127.0.0.1` / `6666` | Listen address |
| `dir` | `./data` | Data directory |
| `workers` | `0` (one per CPU) | Worker threads |
| `sync-mode` | `interval` | `none`, `interval` or `full` |
| `sync-interval-us` | `1000000` | fsync period for `interval` |
| `block-cache-size` | `4gb` | TidesDB block cache |
| `memtable-size` | `256mb` | TidesDB memtable size |
| `memtable-queue-max-memory` | `2gb` | Memory the queued (sealed, not yet flushed) memtables may hold. Queued memtables throttle writes from 3/4 of either `l0-stall-threshold` memtables or `memtable-queue-max-memory` bytes and hold a commit up to 2 s at either. `0` = the count alone; a smaller non-zero value is raised to 2 x `memtable-size` |
| `memtable-bloom` | `yes` | A whole-key bloom filter per memtable (1/64 of `memtable-size`, at least 64 KB) so a point read skips memtables that cannot hold the key |
| `l1-file-count-trigger` | `8` | Flush-tier tables per column family that start a merge |
| `l0-stall-threshold` | `64` | Write backpressure: queued memtables throttle writes from 3/4 of this count and block at it; flush-tier tables throttle from 1/2 and block at it |
| `compression` | `lz4` | `no`, `lz4` or `zstd` |
| `blind-set` | `yes` | Let a plain `SET` skip its pre-write read of a key that never was a collection or had a TTL (an in-memory filter built at start; `INFO stats` shows it as `blind_set_*`) |
| `requirepass` | empty | Password for `AUTH` |
| `maxclients` | `10000` | Connection limit |
| `lua-time-limit` | `5000` ms | When a long script starts answering `BUSY` |
| `replicaof` | empty | `<host> <port>` to start as a replica |
| `repl-backlog-size` | `1gb` | Backlog kept for partial resync |
| `repl-backlog-lazy` | `yes` | Keep no backlog until the first replica or slot migration (startup only) |
| `min-replicas-to-write` | `0` | Refuse writes without enough healthy replicas |
| `cluster-enabled` | `no` | Cluster mode (startup only) |

The replication and migration settings keep their Redis and Kvrocks names. Examples are `masterauth`, `replica-read-only`, `repl-timeout` and `migrate-batch-rate-limit-mb`.

## Replication

```bash
# on the replica
redis-cli -p 6667 REPLICAOF 127.0.0.1 6666
redis-cli -p 6667 ROLE
```

A new or diverged replica gets a full sync, which is a logical snapshot stream. After that it follows the master's replication log, and it resumes from the backlog after short disconnects.

`WAIT numreplicas timeout` reports how many replicas have acknowledged the writes so far. `REPLICAOF NO ONE` promotes a replica.

## Cluster mode

Start each node with `cluster-enabled yes`, then let a controller push the topology. Use [kvrocks-controller](https://github.com/apache/kvrocks-controller) with etcd, or call `CLUSTERX SETNODEID` and `CLUSTERX SETNODES` yourself. Nodes don't gossip with each other; the controller is the source of truth.

Redis Cluster clients work unchanged: they follow `MOVED` and `ASK`, and use `READONLY` on replicas.

To move slots between masters, use `CLUSTERX MIGRATE <slot|from-to> <target-node-id>`; the controller's migrate API calls it. The source streams the slot's data to the target. It then briefly fences writes to those slots (`TRYAGAIN`) while it sends the final changes, and the controller assigns the slots to the target. The target cleans up a half-finished import if anything fails.

## Development

```bash
cmake --preset debug && cmake --build --preset debug -j
ctest --preset debug -j8                                # unit, contract, integration, multinode, crash
cmake --preset asan  && cmake --build --preset asan -j && ctest --preset asan -j8
cmake --preset tsan  && cmake --build --preset tsan -j && ctest --preset tsan -j8
scripts/coverage.sh                                     # llvm-cov line coverage, gate 80 %
scripts/compat.sh build/release/src/larderkv-server      # Go compatibility suites (needs Go ≥ 1.22)
scripts/docker-ci.sh                                    # every CI job in a clean Ubuntu 24.04 container
```

The tests are layered as follows:

| Layer | Contents |
|---|---|
| `tests/unit` | GoogleTest unit tests |
| `tests/contract` | Storage contract suite, run against the in-memory and TidesDB backends |
| `tests/integration` | A real server over TCP |
| `tests/multinode` | Replication and cluster scenarios: failover, migration under load, kill -9 |
| `tests/crash` | Kill -9 durability checks |
| `tests/fuzz` | libFuzzer targets for the RESP parser and the replication codecs |
| `tests/compat` | Go ports of the Apache Kvrocks integration suites, plus a differential test against Redis 7.2 |

CI runs debug, release, ASan/UBSan, TSan, coverage, clang-format, clang-tidy, fuzzing, crash tests and the compat suites. See `.github/workflows/ci.yml`.

### Source layout

| Directory | Contents |
|---|---|
| `src/net`, `src/resp` | Networking (asio) and the RESP2/3 parser and writer |
| `src/commands` | Command table, routing and the command implementations |
| `src/exec` | The engine: the single write path, transactions and per-slot write fences |
| `src/types`, `src/encoding` | Data types and their key/value encodings |
| `src/storage` | The `Storage` interface, with TidesDB and in-memory backends |
| `src/expire` | The background expiry reaper |
| `src/script` | Lua scripting |
| `src/repl` | Replication: the replication log, full sync and PSYNC |
| `src/cluster`, `src/migrate` | Topology, slot routing and slot migration |
| `src/server`, `src/app` | Configuration, sessions and `main` |

## Benchmarks

The comparison benchmark against Kvrocks lives under `bench/compare/`. The first results are from a quick run on small
data, a check of behaviour rather than a performance claim: see
[docs/benchmarks/2026-11-16-quick](docs/benchmarks/2026-11-16-quick/README.md). Full-size results will follow.

## License

LarderKV is released under the [MIT License](LICENSE).

Some test code is derived from Apache Kvrocks and is licensed under the Apache License 2.0. `third_party/` contains Lua, fpconv and sha1 under their own licenses. See [NOTICE](NOTICE) for the attributions.
