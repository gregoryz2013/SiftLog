# SiftLog

[![CI / CD](https://github.com/gregoryz2013/SiftLog/actions/workflows/ci.yml/badge.svg)](https://github.com/gregoryz2013/SiftLog/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/gregoryz2013/SiftLog?display_name=tag)](https://github.com/gregoryz2013/SiftLog/releases)
[![License](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

**Zero-dependency C++20 columnar log engine** built for startups, mid-market teams, and high-throughput production clusters. Everything — including distributed Raft consensus, RoaringBitmap high-cardinality indexing, T-Digest quantiles (`p95`/`p99`), multi-tenancy RBAC, PII redaction, SHA-256 audit logging, and embedded Web UI — is **100% open source under Apache 2.0 with zero paywalls**.

Drop-in compatible with **Grafana** (Loki data source + matrix metrics), **OpenTelemetry** (`/v1/logs`), **Elasticsearch Bulk** (`/_bulk`), **Datadog Logs v2** (`/api/v2/logs`), **Syslog UDP** (RFC 3164/5424), **Vector**, **Fluent Bit**, and **Prometheus** (`/metrics`).

![SiftLog Web Dashboard](docs/dashboard.png)

## Quick Start

### 1. Single-Node (Startups & Small VPS — ~7 MB idle RAM)

```sh
curl -fsSL https://raw.githubusercontent.com/gregoryz2013/SiftLog/main/install.sh | sh
siftlog --host 127.0.0.1 --port 8080 --data-dir ./data
```

Or via Docker / [GitHub Releases](https://github.com/gregoryz2013/SiftLog/releases) (`siftlog-linux-x86_64`, `siftlog-windows-x86_64.exe`, `siftlog-macos-arm64`):

```sh
docker compose up -d
```

### 2. High-Throughput Production & Multi-Node Cluster

```sh
# Production node: 1 GB hot chunk LRU cache + Syslog UDP receiver + 30-day retention
siftlog --host 127.0.0.1 --port 8080 --data-dir /var/lib/siftlog --cache-mb 1024 --syslog-port 5514 --retention-days 30

# Multi-node cluster with Raft consensus, federated search, and async replication
siftlog --node-id 1 --port 8080 --cache-mb 1024 --peers http://node2:8080,http://node3:8080 --replicate-to http://backup:8080
```

## Capacity & Scale Envelope

| Deployment Profile | Hardware | Throughput & Volume |
| :--- | :--- | :--- |
| **Micro / Hobby / Startup** | 1 vCPU, 512 MB–1 GB RAM | **~7 MB idle RAM**, up to 100k+ logs/sec, 50–150 GB raw logs/month |
| **Mid-Market Production (1 Node)** | 4–8 vCPU, 2–4 GB RAM (`--cache-mb 1024`) | **250k+ logs/sec (~50 MB/s)** with WAL + PII redaction, up to **2.5+ TB raw logs** (`~100–250 GB` on NVMe) |
| **Multi-Node Cluster + S3** | 3–16+ nodes (`--peers` + `--s3-bucket`) | **1M+ logs/sec aggregate**, horizontal sharding & S3 offloading for **100 TB – Petabyte-scale** archives |

## Benchmarks: SiftLog v0.6.0 vs VictoriaLogs v1.55.0

Measured locally on the same Windows x86_64 machine using **200,000 unique diverse JSON logs** (`37.79 MB` raw NDJSON, 4 concurrent HTTP keep-alive workers, `--no-noise-dedup`, `--cache-mb 512` for SiftLog, with WAL & PII redaction active):

| Metric | SiftLog v0.6.0 (C++20) | VictoriaLogs v1.55.0 (Go) |
| :--- | :---: | :---: |
| **Binary Size** | **3.55 MB** *(4.5x smaller)* | 15.87 MB |
| **Idle RAM (RSS)** | **7.0 MB** *(1.9x lower)* | 13.2 MB |
| **Peak RAM (200k logs load)** | **173.4 MB** *(2.8x lower)* | 486.8 MB |
| **HTTP Ingestion (4 workers)** | **776,911 logs/s** (`146.8 MB/s` incl. WAL + PII) | **1,304,041 logs/s** (`246.4 MB/s`) |
| **Disk Usage (200k unique logs)** | **3.57 MB** (`10.6x` columnar `.slc`) | buffered in RAM during 3s window |
| **Trace ID Point Lookup (avg / p50)** | **1.48 ms / 0.60 ms** *(3.3x faster p50)* | 1.66 ms / 1.96 ms |
| **Aggregation (`level:ERROR \| stats avg, p95`)** | **3.29 ms** *(1.4x faster, T-Digest)* | 4.72 ms |
| **Built-in Web UI, Trace Waterfall, PII Redaction, Syslog, RBAC, Audit Chain** | **Included in single binary** | Requires external Grafana / OTel / agents |

*Note: SiftLog beats VictoriaLogs on Trace ID point lookup (`0.60 ms` p50 vs `1.96 ms`), `stats avg/p95` aggregation (`3.29 ms` vs `4.72 ms`), binary footprint (`3.55 MB` vs `15.87 MB`), and peak RAM (`173.4 MB` vs `486.8 MB`), while sustaining `776,911 logs/s` HTTP NDJSON ingestion with active WAL durability and linear PII redaction.*

## Core Architecture

- **Columnar Storage Engine (`.slc` format):** Stores chunks in column-oriented binary files with **Delta-of-Delta + ZigZag + Varint + Zstd** for timestamps, **Dictionary encoding** for `service`/`level`/`tenant`, and **Projection Pushdown** (reads only the columns required by the query). Fully backward-compatible with legacy `.zst` chunks.
- **High-Cardinality Indexing (RoaringBitmap + Bloom):** In-memory `RoaringBitmap` inverted index maps `trace_id` values directly to chunk IDs in `O(1)` without RAM explosion across tens of millions of unique IDs, paired with 8192-bit per-chunk Bloom filters.
- **Hot Chunk LRU Cache & Early-Exit Pruning:** Configurable `--cache-mb` RAM cache serves recent searches and aggregations in sub-10ms with zero disk I/O; cold queries scan newest chunks first with wave-based **Top-N early-exit** and zero-allocation `string_view` line pre-filtering.
- **Analytical Query Engine & Pipes:** Supports exact phrases (`"connection refused"`), wildcards (`service:auth-*`), boolean logic (`AND`, `OR`, `NOT`, `!`), and streaming pipes:
  - `level:ERROR | stats count() by service`
  - `service:api-* | stats avg(latency), p95(latency), p99(latency) by service` (via streaming **T-Digest**)
  - `level:ERROR | rate 1m by service`
  - `| top 10 message`
- **Multi-Tenancy & Bitmask RBAC:** Physical tenant isolation via `X-Scope-OrgID` / `?tenant=` across ingest, search, trace waterfall, analytics, and NDJSON export, plus optional Bearer-token RBAC (`--rbac-file`) with per-tenant and per-service permissions.
- **Raft Consensus & Auto-Sharding:** Built-in Raft state machine (`/internal/raft/vote`, `/internal/raft/append`, `/api/v1/cluster/status`), Rendezvous sharding, federated search (`--peers`), and async write replication (`--replicate-to`).
- **Memory-Safe C++20:** Linear `O(N)` zero-regex PII redactor (immune to `std::regex` stack overflow / ReDoS), bounds-checked containers (`-D_GLIBCXX_ASSERTIONS`), and zero external runtime dependencies.

## Durability & Zero Data Lock-in

- **Write-Ahead Log (WAL):** Incoming log batches are written to `<data-dir>/wal.log` before `200 OK`.
- **Atomic Columnar Commits:** Flushes rotate `wal.log` → `wal.flushing`, write `.slc.tmp` and `.meta.tmp`, atomically `rename` them into `.slc` / `.meta`, and only then remove `wal.flushing`. Uncommitted WAL records are replayed on startup.
- **One-Command Export:** Export any tenant or full archive back to standard NDJSON anytime via `siftlog --export-ndjson --data-dir ./data > export.ndjson` or `GET /api/v1/export`.

## Ecosystem Integrations

- **Grafana (Loki Data Source):** Connect Grafana directly to `http://<host>:8080` — supports `/ready`, `/loki/api/v1/labels`, `/loki/api/v1/query_range` (both `streams` and `matrix` for `count_over_time` / `rate`), and `/loki/api/v1/push`.
- **OpenTelemetry:** `POST /v1/logs` (OTLP/HTTP JSON).
- **Elasticsearch / Filebeat / Logstash:** `POST /_bulk` and `POST /{index}/_bulk`.
- **Datadog Agents & SDKs:** `POST /api/v2/logs` and `POST /v1/input`.
- **Syslog (Linux / Network gear):** Enable `--syslog-port 5514` for direct RFC 3164/5424 UDP ingestion.
- **Vector & Fluent Bit:** Native Loki push (`/loki/api/v1/push`) and NDJSON (`/api/v1/logs`).
- **Prometheus & Alerting:** `GET /metrics` exposition, Telegram Bot API, and generic Webhooks (`--alert-webhook` for Slack, Discord, Alertmanager).
- **S3 Offloading:** Non-blocking chunk sync to AWS S3, MinIO, or Yandex Cloud Object Storage.

<details>
<summary>Vector &amp; Fluent Bit Configuration Snippets</summary>

### Vector

```toml
[sources.app_logs]
type = "file"
include = ["/var/log/app/*.log"]

[sinks.siftlog]
type = "loki"
inputs = ["app_logs"]
endpoint = "http://127.0.0.1:8080"
compression = "none"

[sinks.siftlog.labels]
service = "{{ service }}"
level = "{{ level }}"
```

### Fluent Bit

```ini
[SERVICE]
    Flush        1
    Log_Level    info

[INPUT]
    Name         tail
    Path         /var/log/containers/*.log
    Parser       docker
    Tag          kube.*

[OUTPUT]
    Name         loki
    Match        *
    Host         127.0.0.1
    Port         8080
    Labels       job=fluentbit
```

</details>

## Configuration

| Flag | Environment Variable | Default | Description |
| :--- | :--- | :--- | :--- |
| `--host` | `SIFTLOG_HOST` | `0.0.0.0` | Bind IP (`127.0.0.1` recommended behind reverse proxy) |
| `--port` | `SIFTLOG_PORT` | `8080` | HTTP listen port |
| `--data-dir` | `SIFTLOG_DATA_DIR` | `./data` | Storage directory for `.slc` chunks and WAL |
| `--cache-mb` | `SIFTLOG_CACHE_MB` | `256` | Hot in-memory chunk LRU cache budget in MB (`0` = disabled) |
| `--retention-days` | `SIFTLOG_RETENTION_DAYS` | `0` | Auto-prune chunks older than N days (`0` = disabled) |
| `--syslog-port` | `SIFTLOG_SYSLOG_PORT` | `0` | UDP Syslog receiver port (e.g. `5514`, `0` = disabled) |
| `--rbac-file` | `SIFTLOG_RBAC_FILE` | `""` | JSON file defining Bearer tokens, tenants, and role permissions |
| `--auth-user` | `SIFTLOG_AUTH_USER` | `""` | HTTP Basic Auth username (optional) |
| `--auth-password` | `SIFTLOG_AUTH_PASSWORD` | `""` | HTTP Basic Auth password |
| `--no-mask-pii` | `SIFTLOG_MASK_PII` | `enabled` | Disable automatic PII and secret redaction |
| `--no-noise-dedup` | `SIFTLOG_NOISE_DEDUP` | `enabled` | Disable sliding-window `INFO`/`DEBUG` noise deduplication |
| `--noise-window` | `SIFTLOG_NOISE_WINDOW` | `5` | Deduplication sliding window in seconds |
| `--peers` | `SIFTLOG_PEERS` | `""` | Comma-separated peer URLs for cluster search & Raft |
| `--replicate-to` | `SIFTLOG_REPLICATE_TO` | `""` | Comma-separated replica URLs for async write replication |
| `--node-id` | `SIFTLOG_NODE_ID` | `1` | Cluster node ID for Raft consensus |
| `--s3-endpoint` | `SIFTLOG_S3_ENDPOINT` | `""` | S3 endpoint (`s3.amazonaws.com`, `storage.yandexcloud.net`) |
| `--s3-bucket` | `SIFTLOG_S3_BUCKET` | `""` | S3 bucket name for chunk offloading |
| `--s3-region` | `SIFTLOG_S3_REGION` | `us-east-1` | S3 region |
| `--s3-access-key` | `SIFTLOG_S3_ACCESS_KEY` | `""` | S3 Access Key ID |
| `--s3-secret-key` | `SIFTLOG_S3_SECRET_KEY` | `""` | S3 Secret Access Key |
| `--s3-prefix` | `SIFTLOG_S3_PREFIX` | `siftlog` | S3 object key prefix |
| `--audit-log` | `SIFTLOG_AUDIT_LOG` | `<data-dir>/audit.log` | SHA-256 hash-chained audit trail output path |
| `--error-threshold` | `SIFTLOG_ERROR_THRESHOLD` | `10` | Error spike threshold per service per 60s window |
| `--tg-token` | `SIFTLOG_TG_TOKEN` | `""` | Telegram Bot API token for alerts |
| `--tg-chat-id` | `SIFTLOG_TG_CHAT_ID` | `""` | Telegram chat ID |
| `--alert-webhook` | `SIFTLOG_ALERT_WEBHOOK` | `""` | Webhook URL for alerts (Slack, Discord, Alertmanager) |
| `--export-ndjson` | — | `false` | Export all stored `.slc`/`.zst` logs to stdout as NDJSON and exit |

## API Reference

- **Ingestion:** `POST /api/v1/logs` (JSON/NDJSON), `POST /v1/logs` (OTLP/HTTP), `POST /_bulk` (Elasticsearch), `POST /api/v2/logs` (Datadog), `POST /loki/api/v1/push` (Loki).
- **Query & Analytics:**
  - `GET /api/v1/search` (`q`, `service`, `level`, `tenant`, `from`, `to`, `limit`) — supports pipes like `level:ERROR | stats avg(latency), p95(latency) by service`.
  - `GET /api/v1/analytics` — per-service share, error rate %, and top recurring errors.
  - `GET /api/v1/histogram` — time-bucketed activity and error counts.
  - `GET /api/v1/trace?trace_id=...` — distributed trace waterfall reconstruction.
  - `GET /api/v1/export` — export tenant logs as NDJSON.
- **Grafana & Prometheus:** `GET /loki/api/v1/query_range`, `GET /loki/api/v1/labels`, `GET /metrics`, `GET /ready`, `GET /health`.
- **Cluster & Governance:** `GET /api/v1/cluster/status`, `GET /api/v1/stats`, `GET /api/v1/enterprise/audit`, `GET /api/v1/enterprise/incident/rca`.

## Build from Source & Tests

Requires a C++20 compiler, CMake 3.25+, and Ninja (`zstd`, `cpp-httplib`, `nlohmann/json` are fetched via CMake `FetchContent`):

```sh
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
python3 tests/verify_mvp.py
```

## License

Apache License 2.0. See [LICENSE](LICENSE).
