# Measured TCP benchmark

UTC: 2026-11-22T13:08:30.018294+00:00

Environment: Linux-6.18.54.1-microsoft-standard-WSL2-x86_64-with-glibc2.36; 12th Gen Intel(R) Core(TM) i5-12450H; 12 visible CPUs.
Python 3.11.2; OpenSSL 3.0.22 25 Aug 2026.

Each run: 240 connections, concurrency 24, 10 requests/connection, 4096 bytes/request. 3 repetitions.

Each table value is the median across runs; latency columns are medians of per-run percentiles.
RTT excludes setup; setup includes the TLS handshake where applicable. MiB/s counts request payload once (echo sends it in both directions).

| Variant | Requests/s | Payload MiB/s | RTT p50 ms | RTT p95 ms | RTT p99 ms | Setup p95 ms | Failed connections |
|---|---:|---:|---:|---:|---:|---:|---:|
| direct | 9316.846 | 36.394 | 1.842 | 3.826 | 5.149 | 4.658 | 0 |
| round-robin | 8766.002 | 34.242 | 1.892 | 4.456 | 5.915 | 5.284 | 0 |
| least-connections | 8813.661 | 34.428 | 1.891 | 4.435 | 5.992 | 5.261 | 0 |
| tls-round-robin | 4024.083 | 15.719 | 0.488 | 43.998 | 47.355 | 9.945 | 0 |
| tls-least-connections | 3708.666 | 14.487 | 0.732 | 44.363 | 48.792 | 15.044 | 0 |

Raw results, per-run durations, successful request counts, errors and executable SHA-256 hashes are in the adjacent JSON file.
Sticky and rate limiting are disabled for comparability. Both backends and the load generator run locally; results are a reproducible example, not a production capacity guarantee.
No synthetic latency values or retries that hide errors are used. Compare algorithms with the workload in mind: equal echo servers do not demonstrate the advantage of least-connections under uneven session lifetimes.
