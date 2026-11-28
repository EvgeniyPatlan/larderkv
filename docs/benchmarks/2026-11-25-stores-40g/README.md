# LarderKV vs Kvrocks, Valkey and Lavik: 30M keys under a 30 GB cap, 24–25 Nov 2026

> **One run per setup.** Every point ran once, on one laptop. Throughput gaps of 1.3× and more are well above the
> noise; gaps around 10% are not. A repeated point (Kvrocks zstd, uniform) measured 133k and then 119k ops/s.
> Stall and tail-latency figures are the least repeatable part of the study.

LarderKV at commit e063d8e against `apache/kvrocks` 2.17.0 (pinned digest), driven by kvbench from
[kv-compress-bench](https://github.com/EvgeniyPatlan/kv-compress-bench) at c9965c8 with the plan
`bench/plans/stores-docker-40g.json`. A second plan, `bench/plans/stores-docker-40g-extra.json`, ran Valkey 9.2 with
compression in the client and Lavik 0.3.2 the same way on 25 Nov (see [Valkey and Lavik](#valkey-and-lavik-on-the-same-laptop)). The machine-readable results are in [summary.json](summary.json). The charts
are built from it by [make_charts.py](make_charts.py).

## Setup

| | |
|---|---|
| Host | i9-12900HK, 62 GB RAM, NVMe, Linux 6.8 |
| Server | Docker container, 6 cores (2–7), **30 GB memory cap including page cache**, no swap |
| Client | kvbench in its own container, 4 cores (8–11), 4 threads × 16 connections, loopback |
| Data | 30M keys, 1 KB values, 10% of each value random (so values compress well), about 30 GB raw |
| Mix | 90% GET, 10% SET |
| Each point | settle until two 30 s chunks agree within 2% (max 30 min), 60 s warm-up, 120 s measured |
| Durability | LarderKV `sync-mode=none`; Kvrocks default (WAL without fsync per write) |

Eight setups, each loaded fresh after a wipe and a page-cache drop:

| Setup | Configuration |
|---|---|
| LarderKV lz4 | defaults (lz4 compression) + `sync-mode=none`, 6 workers |
| LarderKV zstd | `sync-mode=none compression=zstd`, 6 workers |
| Kvrocks stock | shipped `kvrocks.conf` (snappy, 4 GB block cache), 6 workers |
| Kvrocks lz4 | stock + `rocksdb.compression=lz4` |
| Kvrocks zstd | stock + `rocksdb.compression=zstd` |
| Valkey + client lz4 | `valkey/valkey:9.2.0`, no persistence, `io-threads 1`; kvbench compresses each value with lz4 before sending it |
| Valkey + client zstd 3 | the same with zstd level 3 |
| Lavik 0.3.2 | release binary, 6 pinned workers, 120 GB preallocated data file (upstream used 300 GB) |

Each setup ran four key distributions with as much load as the client could send (closed loop), then two at a fixed
50,000 ops/s. The laptop slept during the first Kvrocks zstd run, so that whole setup was rerun from a fresh load on
25 Nov. All Kvrocks zstd figures come from the rerun.

## Summary

- **Throughput:** LarderKV zstd is 1.3–2.6× faster than Kvrocks zstd, the like-for-like comparison. Against the
  best Kvrocks setup for each workload it is 1.35–1.7× faster, except on zipfian, where the two are level (3%).
- **Latency at a steady 50k ops/s:** LarderKV zstd has the lowest p99 of all eight setups, about 60 µs
  against 0.4–14 ms for Kvrocks.
- **Loading** is 2–4× faster, and LarderKV writes 5–10× fewer bytes per second to disk under full load, while
  serving more operations.
- **Disk:** LarderKV zstd settles at about 20 GB, against 25–29 GB for Kvrocks.
- **Memory is where LarderKV loses:** Kvrocks used 5.5 GB and Lavik 2.0 GB, against 11.8–17.8 GB for LarderKV.
- **LarderKV still stalled on 24–25 Nov.** At full load, LarderKV lz4 almost stopped serving for 35 s in one run (hotspot) and 10 s
  in another (normal), and LarderKV zstd for 4 s. Throughput fell below 10% of normal and disk I/O went quiet apart
  from short write bursts, the pattern the upstream report describes. Kvrocks had one such second in its 18 runs. See
  [stalls at full load](#stalls-at-full-load). **Fixed as of 28 Nov:** on a rerun at e269a71 no LarderKV run lost
  throughput for even one second, and lz4 hotspot went from 230k to 366k ops/s. See
  [the rerun](#rerun-with-the-stall-fixes-28-nov-2026).
- **LarderKV lz4, the default, is the weak setup here** (24–25 Nov; on the 28 Nov rerun its p99 at 50k ops/s fell to
  65–77 µs, though its p99.9 is still 18–30 ms). Besides those stalls, its resident memory grew to
  17.8 GB, so its files and its memory no longer fit the 30 GB cap together. Reads go to disk, and at a steady
  50k ops/s it spends most seconds above 10 ms p99.
- **Valkey with compression in the client** fits all 30M keys in 9.5–15.3 GB of RAM and ran at 230–250k ops/s
  with no stalls and p99.9 of 0.7–2.7 ms at full load. LarderKV zstd was 1.2–1.4× faster, but stalled where Valkey
  did not. Valkey's single main thread (`io-threads 1`, as upstream) was its limit.
- **Lavik**, on NVMe here, reached 0.65–1.01× Kvrocks lz4, up from 0.49–0.65× on upstream's SATA SSDs. It used
  the least memory (2 GB) but read 650–1,030 MB/s from disk, and at 50k ops/s its server-side p99 was 1.7 ms, against
  about 50 µs for LarderKV zstd.
- **Against the upstream report** (Valkey, Lavik, Kvrocks, TidesKV on a Xeon with SATA SSDs), the store ranking
  is the same on both machines once each store is measured against Kvrocks lz4 on its own host. See
  [compared with the kv-compress-bench report](#compared-with-the-kv-compress-bench-report).

## Rerun with the stall fixes, 28 Nov 2026

LarderKV at e269a71 (image `larderkv:respill-copy`) reran its two setups with the same plan on 28 Nov. Two
fixes landed in between:

- 790c29f: vlog index purges no longer hold the index write lock for a whole-table scan, and deletions no longer leave
  tombstones that force the index to double in size. This was the cause of the stalls described in
  [stalls at full load](#stalls-at-full-load).
- e269a71: a merge copies the stored block of a value from a draining vlog segment instead of decoding and re-encoding
  it. One zstd merge had spent 194 s re-compressing about 3 GB.

Each kvbench call waited for 10 min with no other containers on the host. No other containers ran during any
measured point. The CPU ran at 2.8–3.2 GHz and 101–105 °C, so it was throttling, as it does under this load.
Kvrocks, Valkey and Lavik were not rerun. Compare them with the tables below at the 1.3× noise level, not 10%.

ops/s at full load, 24–25 Nov (e063d8e) → 28 Nov (e269a71), with the 28 Nov p99 / p99.9 in µs:

| Workload | LarderKV lz4 | LarderKV zstd |
|---|---|---|
| uniform | 363k → **380k** (653 / 1,602) | 314k → 300k (934 / 2,808) |
| zipfian 0.99 | 326k → **361k** (1,030 / 2,238) | 296k → 304k (859 / 2,286) |
| hotspot 10%/90% | 230k → **366k** (756 / 1,959) | 326k → 296k (899 / 2,312) |
| normal | 337k → 322k (948 / 2,124) | 300k → **312k** (786 / 2,187) |

- **No run lost throughput.** No second of any 28 Nov run fell below 10% of its median. Before the fixes, 48 seconds
  did across four runs. The slowest single request was 2.4 s (zstd, zipfian) and 1.4 s for lz4. Those are single
  waits, with no drop in throughput around them.
- **LarderKV lz4 hotspot** went from 230k with a 35 s stall to 366k with none.
- **zstd** moved by −9% to +4%. That is inside this study's noise. Before e269a71, zstd hotspot reruns had measured
  218–277k.
- **Remaining lz4 weakness:** reclaiming vlog space waits for a meta merge. In the normal run no meta merge started for
  the whole 3 minutes, so the vlog grew from 24 to 28 GB against 13–14 GB of live values, close to the 30 GB cap.
  lz4 read 23–35 MB/s from disk at full load, and zstd read almost nothing. The lz4 zipfian run spent its first 20 s at
  243k before levelling at about 405k.

At a fixed 50,000 ops/s, p99 / p99.9 in µs, and the number of the 120 measured seconds whose p99 exceeded 1 ms and 10 ms:

| Workload | LarderKV lz4 | LarderKV zstd |
|---|---|---|
| uniform | 77 / 29,934 (was 34,603 / 63,865); 30 and 5 seconds (was 101 and 82) | 49 / 1,500; 1 and 1 |
| zipfian 0.99 | 65 / 17,564 (was 2,230 / 461,898); 6 and 3 seconds (was 94 and 1) | 46 / 1,261; 0 and 0 |

LarderKV lz4's p99 at 50k is now at zstd's level, about 50–80 µs. Its p99.9 is still 18–30 ms, because of a few
slow seconds (worst request 57 ms). This rerun did not log resident memory, so the 17.8 GB figure below has not been
remeasured.

## Throughput at full load

![Throughput at full load](charts/throughput.svg)

The chart includes Valkey and Lavik. Their figures are in [their own section](#valkey-and-lavik-on-the-same-laptop).
ops/s, with p99 / p99.9 in µs:

| Workload | LarderKV lz4 | LarderKV zstd | Kvrocks stock | Kvrocks lz4 | Kvrocks zstd |
|---|---|---|---|---|---|
| uniform | **363k** (759 / 2,664) | 314k (760 / 3,232) | 183k (3,242 / 5,059) | 187k (3,287 / 5,714) | 119k (3,561 / 6,566) |
| zipfian 0.99 | **326k** (1,187 / 2,636) | 296k (1,116 / 3,166) | 282k (484 / 3,664) | 286k (633 / 3,869) | 227k (3,203 / 5,034) |
| hotspot 10%/90% | 230k (944 / 3,013) | **326k** (379 / 3,072) | 201k (3,029 / 4,542) | 209k (3,121 / 5,464) | 165k (3,369 / 6,324) |
| normal | **337k** (826 / 2,073) | 300k (819 / 3,121) | 217k (965 / 4,157) | 222k (1,763 / 4,358) | 159k (3,443 / 6,730) |

The narrowest gap is zipfian, where a small set of hot keys fits easily in Kvrocks's 4 GB block cache. LarderKV
lz4's hotspot figure is low because of a 35 s stall, described next. Its median second in that run was 271k ops/s.
LarderKV zstd reads nothing from disk in any workload.

### Stalls at full load

Seconds of the 120 measured in which throughput fell below 10% of that run's median:

| Run | Seconds | When |
|---|---|---|
| LarderKV lz4, hotspot | 32 | measured seconds 0–29 and 75–76; the stall began 6 s before measurement, so it lasted about 35 s |
| LarderKV lz4, normal | 10 | seconds 24–33 |
| LarderKV lz4, uniform | 2 | seconds 118–119 |
| LarderKV zstd, normal | 4 | seconds 15–18 |
| Kvrocks zstd, uniform | 1 | second 14 |
| every other run | 0 | |

During LarderKV's hotspot stall, throughput fell from about 280k to 50–3,000 ops/s, and some requests waited up to
1.4 s. Disk reads and writes mostly stopped, apart from three write bursts of 240–270 MB/s. Throughput came back
at once when the stall ended. This matches the upstream report's description of TidesKV stalls ("throughput falls
to 1–13% of normal …, disk writes stop, then the backlog clears in a burst with a write burst of 240–310 MB/s"),
but lasted longer. So the stalls are still present at e063d8e.

Kvrocks's worst single wait in the whole study was 1.0 s (zstd), and it never lost throughput for more than one second.

![p99.9 at full load](charts/latency-full-load.svg)

At full load LarderKV's p99.9 is 2.1–3.2 ms. For Kvrocks it is 3.5–6.7 ms.

## Latency at a fixed 50,000 ops/s

All eight setups held the target rate. The tables here cover the first five; Valkey and Lavik are in
[their own section](#valkey-and-lavik-on-the-same-laptop), because most of their tail at this rate is client send lag. This is where latency is compared fairly, at equal offered load.

![Latency at 50k ops/s](charts/latency-50k.svg)

p99 / p99.9 in µs:

| Workload | LarderKV lz4 | LarderKV zstd | Kvrocks stock | Kvrocks lz4 | Kvrocks zstd |
|---|---|---|---|---|---|
| uniform | 34,603 / 63,865 | **61 / 3,256** | 1,122 / 4,850 | 487 / 18,661 | 360 / 21,021 |
| zipfian 0.99 | 2,230 / 461,898 | **55 / 2,458** | 778 / 3,539 | 689 / 39,518 | 13,951 / 43,516 |

The per-second p99 shows where the tail comes from:

![Per-second p99 at 50k ops/s](charts/timeline-50k.svg)

Seconds of the 120 measured whose p99 exceeded 1 ms and 10 ms:

| Workload | LarderKV lz4 | LarderKV zstd | Kvrocks stock | Kvrocks lz4 | Kvrocks zstd |
|---|---|---|---|---|---|
| uniform, > 1 ms | 101 | **6** | 22 | 13 | 14 |
| uniform, > 10 ms | 82 | 2 | **1** | 3 | 3 |
| zipfian, > 1 ms | 94 | **6** | 22 | 17 | 102 |
| zipfian, > 10 ms | 1 | **0** | 1 | 3 | 28 |
| worst second | 871 ms (zipfian) | 36 ms | 25 ms | 113 ms | 69 ms |

- **LarderKV zstd** sits near 60 µs, with a handful of isolated spikes, two of them above 10 ms (36 ms worst).
- **Kvrocks stock, lz4 and zstd** have short periodic spikes, mostly 1–100 ms, typical of RocksDB flushes and
  compactions. Kvrocks zstd on zipfian was elevated for a sustained 40 s stretch.
- **LarderKV lz4** is slow throughout the uniform run: it read 60 MB/s from disk, while every other setup read
  close to nothing. By then its resident memory had grown to 17.8 GB, leaving about 12 GB of the 30 GB cap for
  page cache, less than its lz4 files need (their size was not logged; zstd's were about 20 GB), so reads miss the
  page cache. Its zipfian run had one 871 ms second, which accounts for the
  462 ms p99.9.

## Resources

![Resources](charts/resources.svg)

| | LarderKV lz4 | LarderKV zstd | Kvrocks stock | Kvrocks lz4 | Kvrocks zstd |
|---|---|---|---|---|---|
| Load time, 30M keys | **145 s** | 217 s | 524 s | 639 s | 466 s |
| Peak resident memory | 17.8 GB | 11.8 GB | 5.5 GB | 5.5 GB | 5.5 GB |
| Disk, settled | not logged | **19.6 GB** | 29.0 GB | 28.6 GB | 24.9 GB |
| Disk, peak | not logged | **21.8 GB** | 41.7 GB | 40.4 GB | 38.1 GB |
| Disk writes at full load | 16–23 MB/s | **13–19 MB/s** | 123–137 MB/s | 122–140 MB/s | 90–106 MB/s |

Load time is kvbench's own timer. The study log rounds it slightly differently (155 s, 224 s, 526 s, 641 s,
469 s). "Settled" disk is the median of the last ten 60 s samples of each setup. Disk writes are host-wide device
rates, so they include other activity on the laptop. They are still comparable across setups because the host was
otherwise idle.

![Disk use over time](charts/disk-over-time.svg)

Kvrocks grows to about 40 GB during the load and drops back to 22–29 GB with each large compaction, so a single
snapshot of its disk use can land anywhere in that range. LarderKV zstd stays between 15 and 22 GB.

Memory needs a caveat. Kvrocks's resident memory is bounded by its 4 GB block cache, and it relies on the page cache
for the rest. LarderKV's resident memory is not bounded by a setting. It grew from 11.6 to 17.8 GB during the
lz4 run, and that growth is what pushed that setup's reads to disk.

## Valkey and Lavik on the same laptop

Same data, workloads, container limits and kvbench settings as above. Valkey ran as upstream did (no persistence,
`io-threads 1`), with kvbench's `--client-compress` so that the compressed values fit in RAM: lz4 shrank the data
3.3×, zstd 3 4.3×. Lavik needs io_uring, so its container ran with Docker's seccomp filter disabled.

Full load, ops/s with p99 / p99.9 in µs:

| Workload | Valkey + client lz4 | Valkey + client zstd 3 | Lavik 0.3.2 | LarderKV zstd, for reference |
|---|---|---|---|---|
| uniform | 243k (519 / 1,044) | 234k (532 / 2,728) | 145k (3,639 / 5,358) | **314k** (760 / 3,232) |
| zipfian 0.99 | 250k (500 / 1,137) | 239k (520 / 1,655) | 185k (3,338 / 5,341) | **296k** (1,116 / 3,166) |
| hotspot 10%/90% | 243k (515 / 1,302) | 230k (530 / 1,403) | 212k (1,785 / 3,736) | **326k** (379 / 3,072) |
| normal | 238k (531 / 1,678) | 244k (495 / 655) | 197k (1,790 / 3,394) | **300k** (819 / 3,121) |

At a fixed 50k ops/s, p99 / p99.9 in µs. kvbench measures latency from each request's scheduled send time; the
server's own share ("service", from the actual send) is shown separately because the two differ widely here:

| | Valkey + client lz4 | Valkey + client zstd 3 | Lavik 0.3.2 | LarderKV zstd |
|---|---|---|---|---|
| uniform, measured | 1,820 / 3,199 | 1,083 / 3,058 | 2,220 / 6,283 | **61 / 3,256** |
| uniform, service only | 124 / 1,220 | 118 / 322 | 1,744 / 6,119 | **55 / 2,458** |
| zipfian, measured | 2,204 / 3,473 | 2,648 / 3,428 | 2,292 / 6,455 | **55 / 2,458** |
| zipfian, service only | 188 / 2,529 | 164 / 760 | 1,684 / 6,304 | **48 / 235** |

| | Valkey + client lz4 | Valkey + client zstd 3 | Lavik 0.3.2 |
|---|---|---|---|
| Load time, 30M keys | 25 s | 61 s | 145 s |
| Peak resident memory | 15.3 GB | 9.5 GB | 2.0 GB |
| Server CPU, µs/op (uniform, full load) | 4.1 | 4.3 | 27.2 |
| Disk reads at full load | 0–4 MB/s | 0–2 MB/s | 656–1,029 MB/s |
| Stall seconds (any wait > 100 ms), all 6 points | 0 | 0 | 7 |
| Seconds below 10% of median throughput | 0 | 0 | 2 (zipfian) |

- **Valkey is limited by one thread.** It used exactly 1.0 core at full load in every workload, so its throughput is
  flat at 230–250k whatever the key distribution. Its server CPU per operation is a quarter of LarderKV's, because
  compression happens in the client (kvbench used 1.1 cores with lz4 and 1.8 with zstd for it). Upstream did not
  try more I/O threads, and neither did this run.
- **LarderKV zstd against Valkey:** 1.2–1.4× the throughput with similar memory (11.8 GB against 9.5–15.3 GB), and
  a lower p99 at 50k ops/s even counting only Valkey's service time. Valkey's service p99.9 with zstd was lower
  than LarderKV's on uniform (322 against 2,458 µs). Valkey had no stalls at all, while LarderKV zstd had a 4 s one (normal) and LarderKV lz4
  a 35 s one.
- **Valkey's tail at 50k ops/s is mostly the client sending late,** not Valkey. Its service-time p99 was
  118–188 µs, but the measured p99 alternates second by second between about 45 µs and 1.5–2.6 ms, and the
  difference is send lag: requests went out late in 31–114 of the 120 seconds. The LarderKV and Kvrocks runs show
  this in 4–25 seconds, except Kvrocks zstd on zipfian (96).
  Only the Valkey runs used client compression, so kvbench's compression path is a candidate, but the cause was not
  investigated. Treat Valkey's measured p99 at 50k as an upper bound.
- **Valkey's memory grew under SETs with lz4:** 11.6 GB after the load, 15.3 GB by the end. With zstd it stayed at
  9.5 GB. Not investigated.
- **Lavik** reads values from its data file with direct I/O, bypassing the page cache, so it needs little RAM
  (2 GB) but reads 650 MB/s to 1 GB/s from NVMe at full load. It is the slowest store on zipfian, behind all but
  Kvrocks zstd on uniform, and level with Kvrocks lz4 on hotspot. It is faster than Kvrocks zstd in three of the four
  workloads. At 50k ops/s its service p99 was 1.7 ms, the disk read time, against 55 µs for LarderKV zstd.
- **Lavik caveats.** On this kernel (6.8) Lavik's io_uring buffer-ring setup failed with `-22` at startup and it
  fell back to per-connection io_uring receives, which may cost it some network throughput. Its data file was
  120 GB rather than upstream's 300 GB. Its disk footprint is not comparable with the others because it writes into a
  preallocated file.

## Compared with the kv-compress-bench report

The [upstream report](https://github.com/Percona-Lab/kv-compress-bench/blob/main/RESULTS.md) (commit 292c1c0) ran
the same data set, workloads and kvbench settings with Valkey 9.2 + zram, Lavik 0.3.2, Kvrocks 2.17 and TidesKV, which
is LarderKV before its rename (commit c598261, the same code as e063d8e apart from names). Its numbers are in
[upstream-40g.json](upstream-40g.json).

The hosts differ, so absolute numbers do not carry over:

| | Upstream report | This study |
|---|---|---|
| CPU | Xeon E-2286G, turbo off, CPU mitigations on | i9-12900HK |
| Disk | SATA SSD, about 350 MB/s reads | NVMe |
| Memory for the server | whole host, 31 GB | Docker cgroup capped at 30 GB |
| Kvrocks lz4, uniform | 115.5k ops/s | 187k ops/s |

Kvrocks ran with the same configurations on both, so each store is shown relative to Kvrocks lz4 on its own host.
Lavik ran on both. Valkey ran with zram upstream and with client compression here, so its two figures are different
setups and only the upstream one is in the chart.

![Relative to Kvrocks lz4](charts/vs-upstream.svg)

Full-load ops/s ÷ Kvrocks lz4's on the same host, as upstream / this study:

| Store | uniform | zipfian 0.99 | hotspot | normal |
|---|---|---|---|---|
| Valkey + zram lz4 | 0.93 / – | 0.87 / – | 1.12 / – | 1.10 / – |
| Valkey + client lz4 | – / 1.30 | – / 0.88 | – / 1.16 | – / 1.07 |
| Valkey + client zstd 3 | – / 1.25 | – / 0.84 | – / 1.10 | – / 1.10 |
| Lavik 0.3.2 | 0.65 / 0.78 | 0.49 / 0.65 | 0.55 / 1.01 | 0.55 / 0.89 |
| Kvrocks stock (snappy) | 0.79 / 0.98 | 0.92 / 0.99 | 0.84 / 0.96 | 0.87 / 0.97 |
| Kvrocks zstd | 0.76 / 0.64 | 0.81 / 0.79 | 0.70 / 0.79 | 0.83 / 0.72 |
| LarderKV lz4 | 1.88 / 1.94 | 1.45 / 1.14 | 1.30 / 1.10 | 1.51 / 1.51 |
| LarderKV zstd | 1.43 / 1.68 | 0.93 / 1.04 | 1.42 / 1.56 | 1.32 / 1.35 |

- **The ranking is the same on both hosts.** LarderKV lz4 is the fastest store in three of the four workloads on
  both, and Kvrocks zstd is the slowest Kvrocks setup on both. LarderKV's lead over Kvrocks lz4 agrees within 0.1
  on uniform and normal. Our lower zipfian and hotspot ratios for LarderKV lz4 include the stalls above.
- **Kvrocks's compression choice matters less here.** Upstream, lz4 beat snappy by 8–26%. Here the two are within
  4%, probably because the faster CPU makes the codec a smaller share of each operation.
- **Valkey.** Upstream, on the same host, LarderKV lz4 ran 1.2–2.0× faster than Valkey with zram, and LarderKV zstd
  1.1–1.5× faster. Valkey had the better latency at 50k ops/s there: p99 99 / 70 µs (uniform / zipfian) against
  131 / 142 µs for TidesKV zstd. Valkey also had no stalls in any run. Upstream's best Valkey option, compressing
  values in the client so that everything fits in RAM, reached 150–158k ops/s on uniform and zipfian (hotspot
  was not reported). On that host, LarderKV lz4 was faster than that: 217k and 230k. Here, with client compression,
  LarderKV zstd was 1.2–1.4× faster than Valkey.
- **Lavik** was limited by the SATA SSDs upstream: every GET reads from disk, and it reached half to two-thirds of
  Kvrocks lz4's throughput. On NVMe here it reached 0.65–1.01×, a clear gain but still behind LarderKV and Valkey.
- **Server CPU per operation** (uniform, full load) keeps the same proportions. LarderKV used about half of
  Kvrocks's CPU on both hosts:

  | | LarderKV lz4 | LarderKV zstd | Kvrocks stock | Kvrocks lz4 | Kvrocks zstd |
  |---|---|---|---|---|---|
  | upstream, µs/op | 27.5 | 35.3 | 64.9 | 51.5 | 68.0 |
  | this study, µs/op | 15.1 | 18.5 | 32.1 | 31.2 | 48.2 |

- **Stall seconds cannot be compared across hosts.** Under upstream's definition (measured seconds in which some
  request waited over 100 ms, summed over all 6 points), upstream counted 29 for TidesKV lz4, 4 for TidesKV zstd and 0
  for every Kvrocks setup. Here the counts are 53, 8, 39 (stock), 29 (lz4) and 24 (zstd). The laptop adds 100 ms
  waits to every store, so the count only ranks stores within one host. On both hosts, LarderKV lz4 stalled the
  most and LarderKV zstd stalled less than any Kvrocks setup on this laptop.

## Where LarderKV did better

- Throughput with zstd 1.3–2.6× above Kvrocks zstd, and 1.35–1.7× above the best Kvrocks setup in three of the
  four workloads (level on zipfian).
- At a steady 50k ops/s, p99 of 55–61 µs with zstd, against 0.4–14 ms for Kvrocks.
- Loading 30M keys 2–4× faster than Kvrocks (Valkey and Lavik loaded as fast or faster).
- With zstd, throughput 1.2–1.4× above Valkey with client compression and 1.5–2.2× above Lavik.
- 5–10× fewer bytes written to disk per second under full load, and the smallest disk footprint.

## Where the others did better, or LarderKV falls short

- Stalls: LarderKV almost stopped serving for 4–35 s in three of its 12 runs. Kvrocks never lost throughput
  for more than one second.
- Memory: Kvrocks 5.5 GB and Lavik 2.0 GB against 11.8–17.8 GB, and Kvrocks's memory is bounded by configuration.
- Valkey with client compression never stalled and never waited more than 28 ms in any run, against LarderKV's
  4–35 s stalls.
- With its default lz4, LarderKV degrades badly once its files and memory stop fitting together: 82 of 120 seconds above 10 ms
  p99 at 50k uniform. All three Kvrocks setups, including stock snappy, stayed within the same cap without
  reading from disk.
- Isolated LarderKV zstd spikes still reach 36 ms. They are rarer than Kvrocks's but not absent.

## What these numbers do not show

- **Repeatability.** One run per setup. A repeated point varied by 10%.
- **Valkey with zram on this machine.** Only the client-compression variants ran here; zram needs host root.
- **Valkey with more than one I/O thread.** Both reports ran `io-threads 1`, which caps Valkey at one core.
- **The cause of the send lag** in Valkey's 50k runs (see [Valkey and Lavik](#valkey-and-lavik-on-the-same-laptop)).
- **Durable writes.** Both servers ran without fsync per write.
- **Larger values, other mixes, or write-heavy loads.** Only 1 KB values and 90% reads were tested.
- **Disk use of LarderKV lz4.** The disk logger started after that setup had run.
- **Memory growth.** Why LarderKV's resident memory grew to 17.8 GB in the lz4 run, but stayed at 11.8 GB with zstd, is not yet explained.

## Reproducing

```bash
# in kv-compress-bench at c9965c8, with the larderkv:e063d8e and kvbench:local images built
# (the Valkey/Lavik support in bench/docker/ and the -extra plan are local changes not yet committed there)
bench/docker/run.sh bench/plans/stores-docker-40g.json ~/kvcb-results/stores-docker-40g
bench/docker/run.sh bench/plans/stores-docker-40g.json ~/kvcb-results/stores-docker-40g-kvrocks-zstd --only 4
# Valkey and Lavik: build the Lavik image first (bench/docker/lavik.Dockerfile, tag lavik:0.3.2)
bench/docker/run.sh bench/plans/stores-docker-40g-extra.json ~/kvcb-results/stores-docker-40g-extra

# here; the disk-size logs (*-du.log) come from a 60 s `du` loop run alongside the study
python3 make_charts.py extract ~/kvcb-results
python3 make_charts.py charts
```
