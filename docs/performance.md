---
sidebar_position: 7
---

# Performance

`apps/etherbench` boots the full stack (encrypted store, PostgreSQL, HTTP
server) in-process and drives it through the real client HTTP path.

```sh
./build/debug/apps/etherbench/etherbench [ops=N] [size_mib=N] [threads=N] [dsn]
```

## Budgets

| Budget | Target | Rationale |
| --- | --- | --- |
| Small API ops (list, mkdir) | p95 < 50 ms | interactive snappiness |
| Chunk pipeline throughput | ≥ 125 MiB/s each way | 1 Gbps-class sync |

`login` is measured but **not** budgeted: argon2id dominates its latency by
design (brute-force resistance), so it reflects the KDF, not server overhead.

## Reference numbers

Development machine, loopback, 8 MiB incompressible payloads, encryption on
(your numbers will vary — run the bench on the deployment target):

```text
login            p50=123.91 ms  p95=135.87 ms   (argon2id-bound)
list children    p50=  1.01 ms  p95=  1.26 ms
mkdir            p50=  1.54 ms  p95=  1.80 ms
upload 8 MiB     p50= 40.42 ms  p95= 44.57 ms
download 8 MiB   p50= 34.41 ms  p95= 36.42 ms
throughput       upload = 1550.9 MiB/s   download = 2307.3 MiB/s
PASS: all performance budgets met
```

The bench exits non-zero when a budget is missed, so it can gate a release
job.
