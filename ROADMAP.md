# Roadmap

This is the plan from 0.1.0 to 1.0. It is ordered by what users hit first. Items are taken from the [use-case benchmark](bench/compare/README.md) and its command-coverage check against Redis 7.2. Versions are targets, not promises.

## 0.2: storage fixes and quick command wins

**Storage**
- **Reclaim the disk space of expired keys.** After a workload where every key expired, 1.14 GiB was still on disk. The reaper deletes the keys, but the space only comes back when compaction runs over those deletes.
- **Compress values of 1 KB and larger.** Today they are stored as written, while smaller values are compressed.
- **Manual compaction (`COMPACT`).** Lets an operator reclaim space on demand. Kvrocks has this.
- **Faster startup.** First PING after a restart takes 160–400 ms, about twice as long as Kvrocks.
- **Durable-write tail latency.** p99 at 8 connections with `sync-mode full` is 1.69 ms (Kvrocks: 0.50 ms). Look at group-commit batching.

**Observability**
- **Block cache hit and miss counters in `INFO`.** Cache efficiency can't be measured today.
- **`LATENCY DOCTOR`/`GRAPH`/`HISTOGRAM` and `MEMORY STATS`/`DOCTOR`/`MALLOC-STATS`/`PURGE`.** `SLOWLOG`, `LATENCY LATEST/HISTORY/RESET`, `CLIENT LIST`/`INFO` and `MEMORY USAGE` are done; these reports are not implemented.
- **Replication links in `CLIENT LIST`.** `CLIENT LIST` and `CLIENT INFO` show client connections only; a master's links to its replicas and a replica's link to its master could be listed too (flags `S` / `M`, `TYPE replica|master`).

**Whole-keyspace commands** (what is left after the issue #2 follow-ups)
- **`KEYS` inside `MULTI`/`EXEC` or Lua, `DEBUG DIGEST` inside `MULTI`/`EXEC`.** They run inline and block the server on a huge keyspace, as in Redis; a full sync's load and SIGTERM cancel them. (`DBSIZE` there returns the stored count on a large keyspace instead.)
- **`ZRANK`/`ZREVRANK`/`ZCOUNT` over a large range.** They walk the range; an order-statistic index would make them O(log N).
- **`RENAME`/`RENAMENX` of a collection across slots.** They copy the whole collection, in O(N); the fix comes with `COPY`/`MOVE`/`SWAPDB`, which need the same move.
- **`SCAN` among many keys longer than 1 MiB that share their first 1 MiB.** The cursor keeps only that prefix, so each call walks every key sharing it to find where to resume, whatever the `COUNT`.
- **`CLUSTERX SETNODES`/`SETSLOT` behind a long `CLUSTERX FLUSHSLOTS`.** They wait at most 2 s for the migration worker, so behind a long flush they reply before their slot transition has run.
- **`CLUSTERX FLUSHSLOTS` refuses and is refused instead of waiting** (LarderKV only). While one runs, `CLUSTERX MIGRATE`, a second `FLUSHSLOTS` and an incoming import are refused (`ERR FLUSHSLOTS is already running`, `ERR Can't import slot while FLUSHSLOTS is running`; the migration that sent the import fails and is retried), and `FLUSHSLOTS` is refused while an import is starting or one into its slots is running (`ERR Cannot flush slot when import is in progress`).
- **`REPLICAOF` waits behind a long `EXEC` or script.** Becoming a replica waits for a transaction or script that holds the server to finish.

**Small commands**
- **Keyspace:** `TOUCH`, `COPY`, `MOVE`, `SWAPDB`.
- **Server:** `TIME`, `LASTSAVE`, `OBJECT ENCODING`/`OBJECT FREQ`, `CONFIG GET databases`.
- **Introspection:** the shape of `COMMAND INFO` and `COMMAND DOCS` replies, to match Redis 7.2.

## 0.3: Pub/Sub, bit-level types, notifications

- **Pub/Sub:** `PUBLISH`, `SUBSCRIBE`, `PSUBSCRIBE`, `PUBSUB`, and sharded `SPUBLISH`/`SSUBSCRIBE` in cluster mode. It needs no storage, so it is the cheapest of the missing types.
- **Keyspace notifications:** `notify-keyspace-events`. Builds on Pub/Sub.
- **Bitmaps:** `SETBIT`, `GETBIT`, `BITCOUNT`, `BITPOS`, `BITOP`, `BITFIELD`.
- **HyperLogLog:** `PFADD`, `PFCOUNT`, `PFMERGE`, in Redis' encoding so `DUMP` payloads stay compatible.
- **Client-side caching:** `CLIENT TRACKING`.

## 0.4: Streams and the rest of the core

- **Streams:** `XADD`, `XRANGE`/`XREVRANGE`, `XREAD` (including blocking), `XLEN`, `XDEL`, `XTRIM`, consumer groups (`XGROUP`, `XREADGROUP`, `XACK`, `XPENDING`, `XCLAIM`, `XAUTOCLAIM`) and `XINFO`. The largest item on this list: it needs its own column-family layout and the blocking machinery that lists already use.
- **Geo:** `GEOADD`, `GEODIST`, `GEOPOS`, `GEOSEARCH`, `GEOHASH`. Built on sorted sets.
- **`SORT` / `SORT_RO`.**
- **`DUMP` / `RESTORE`:** for migration tools.
- **Functions:** `FUNCTION LOAD/LIST/DELETE`, `FCALL`, `FCALL_RO`. Built on the Lua engine.

## 1.0: release gate

- **Security:** TLS, and ACLs (`ACL SETUSER` and related commands, with per-user command and key permissions).
- **Packaging:** container image, `.deb`/`.rpm`, and a systemd unit.
- **Benchmark:**
  - Explain why Kvrocks' footprint after a bulk load varied by 2.6× between identical runs.
  - Report disk with and without Kvrocks' WAL archive.
  - Publish the full run: larger-than-RAM datasets, three repetitions.
- **Freeze:** the on-disk format and configuration names, with an upgrade path from 0.x.

## After 1.0

- **JSON** (`JSON.*`), **Search** (`FT.*`) and **Bloom filters** (`BF.*`). These are modules in Redis and built-ins in Kvrocks.

## Non-goals

- On-disk compatibility with Redis RDB or Kvrocks data directories.
