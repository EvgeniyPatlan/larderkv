# LarderKV vs Kvrocks

LarderKV `abc1234`, `apache/kvrocks:2.17.0`, `redislabs/memtier_benchmark:2.1.4`; size `quick`; warm-up 10s, timed 30s; server cpus `0-3`, memory `8g`; host test; t.

A ratio above 1 means LarderKV is ahead on throughput.

## Relaxed durability (LarderKV `sync-mode none` vs Kvrocks `rocksdb.write_options.sync no`)

| W | LarderKV ops/s | Kvrocks ops/s | ratio | LarderKV p50/p99/p999 ms | Kvrocks p50/p99/p999 ms |
|---|---|---|---|---|---|
| W1 | 138764 | 138764 | 1.00 | 0.015 / 0.039 / 0.135 | 0.015 / 0.039 / 0.135 |
| W2 | 138764 | 138764 | 1.00 | 0.015 / 0.039 / 0.135 | 0.015 / 0.039 / 0.135 |
| W3 | 139936 | 139936 | 1.00 | 0.015 / 0.031 / 0.119 | 0.015 / 0.031 / 0.119 |
| W4 | 139936 | 139936 | 1.00 | 0.015 / 0.031 / 0.119 | 0.015 / 0.031 / 0.119 |
| W5 | 139936 | 139936 | 1.00 | 0.015 / 0.031 / 0.119 | 0.015 / 0.031 / 0.119 |
| W6 | 138764 | 138764 | 1.00 | 0.015 / 0.039 / 0.135 | 0.015 / 0.039 / 0.135 |

| W | LarderKV CPU µs/op | Kvrocks CPU µs/op | LarderKV peak mem | Kvrocks peak mem | LarderKV settle s | Kvrocks settle s | LarderKV disk B/op | Kvrocks disk B/op | LarderKV compaction B/op |
|---|---|---|---|---|---|---|---|---|---|
| W1 | 14.4 | 14.4 | 2.00 GiB | 2.00 GiB | – | – |  |  |  |
| W2 | 14.4 | 14.4 | 2.00 GiB | 2.00 GiB | – | – |  |  |  |
| W3 | 14.3 | 14.3 | 2.00 GiB | 2.00 GiB | – | – |  |  |  |
| W4 | 14.3 | 14.3 | 2.00 GiB | 2.00 GiB | – | – |  |  |  |
| W5 | 14.3 | 14.3 | 2.00 GiB | 2.00 GiB | – | – |  |  |  |
| W6 | 14.4 | 14.4 | 2.00 GiB | 2.00 GiB | – | – |  |  |  |

W6 delete traffic: LarderKV 138764.0, Kvrocks 138764.0 DEL/s.

## Strict durability (LarderKV `sync-mode full` vs Kvrocks `rocksdb.write_options.sync yes`)

| W | LarderKV ops/s | Kvrocks ops/s | ratio | LarderKV p50/p99/p999 ms | Kvrocks p50/p99/p999 ms |
|---|---|---|---|---|---|
| W1 | 138764 | 138764 | 1.00 | 0.015 / 0.039 / 0.135 | 0.015 / 0.039 / 0.135 |
| W2 | 138764 | 138764 | 1.00 | 0.015 / 0.039 / 0.135 | 0.015 / 0.039 / 0.135 |
| W3 | 139936 | 139936 | 1.00 | 0.015 / 0.031 / 0.119 | 0.015 / 0.031 / 0.119 |
| W4 | 139936 | 139936 | 1.00 | 0.015 / 0.031 / 0.119 | 0.015 / 0.031 / 0.119 |
| W5 | 139936 | 139936 | 1.00 | 0.015 / 0.031 / 0.119 | 0.015 / 0.031 / 0.119 |
| W6 | 138764 | 138764 | 1.00 | 0.015 / 0.039 / 0.135 | 0.015 / 0.039 / 0.135 |

| W | LarderKV CPU µs/op | Kvrocks CPU µs/op | LarderKV peak mem | Kvrocks peak mem | LarderKV settle s | Kvrocks settle s | LarderKV disk B/op | Kvrocks disk B/op | LarderKV compaction B/op |
|---|---|---|---|---|---|---|---|---|---|
| W1 | 14.4 | 14.4 | 2.00 GiB | 2.00 GiB | – | – |  |  |  |
| W2 | 14.4 | 14.4 | 2.00 GiB | 2.00 GiB | – | – |  |  |  |
| W3 | 14.3 | 14.3 | 2.00 GiB | 2.00 GiB | – | – |  |  |  |
| W4 | 14.3 | 14.3 | 2.00 GiB | 2.00 GiB | – | – |  |  |  |
| W5 | 14.3 | 14.3 | 2.00 GiB | 2.00 GiB | – | – |  |  |  |
| W6 | 14.4 | 14.4 | 2.00 GiB | 2.00 GiB | – | – |  |  |  |

W6 delete traffic: LarderKV 138764.0, Kvrocks 138764.0 DEL/s.

## Disk and load

| Server | logical | after load | end | space amp (end/logical) | load time | settle after load | settle after restart |
|---|---|---|---|---|---|---|---|
| LarderKV | 1.00 GiB | 2.00 GiB | 3.00 GiB | 3.00 | 60s | – | – |
| Kvrocks | 1.00 GiB | 2.00 GiB | 3.00 GiB | 3.00 | 60s | – | – |

## Fairness

Settings read back from each running server with CONFIG GET.

### LarderKV

```
workers 4
```

### Kvrocks

```
workers 4
```

