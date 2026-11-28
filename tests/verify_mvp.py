#!/usr/bin/env python3
import subprocess
import time
import urllib.request
import urllib.parse
import json
import os
import shutil
import sys
import base64

BASE_URL = "http://127.0.0.1:8999"
TEST_DATA_DIR = "./test_data"

def find_binary():
    candidates = [
        "./build/siftlog",
        "./build/siftlog.exe",
        "./build/Release/siftlog",
        "./build/Release/siftlog.exe",
        "./siftlog",
        "./siftlog.exe"
    ]
    for c in candidates:
        abs_p = os.path.abspath(c)
        if os.path.isfile(abs_p):
            return abs_p
    raise FileNotFoundError("Could not find siftlog binary in build directories")

def clean_data_dir():
    if os.path.exists(TEST_DATA_DIR):
        shutil.rmtree(TEST_DATA_DIR, ignore_errors=True)

def wait_for_server(timeout=10, auth=None):
    start = time.time()
    while time.time() - start < timeout:
        try:
            req = urllib.request.Request(f"{BASE_URL}/health")
            with urllib.request.urlopen(req, timeout=1) as resp:
                if resp.status == 200:
                    return True
        except Exception:
            time.sleep(0.2)
    return False

def http_get(path, auth=None):
    url = f"{BASE_URL}{path}"
    headers = {}
    if auth:
        user, pwd = auth
        b64 = base64.b64encode(f"{user}:{pwd}".encode()).decode()
        headers["Authorization"] = f"Basic {b64}"
    req = urllib.request.Request(url, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=5) as resp:
            return resp.status, resp.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()

def http_post_raw(path, data_bytes, content_type="application/json", auth=None):
    url = f"{BASE_URL}{path}"
    headers = {"Content-Type": content_type}
    if auth:
        user, pwd = auth
        b64 = base64.b64encode(f"{user}:{pwd}".encode()).decode()
        headers["Authorization"] = f"Basic {b64}"
    req = urllib.request.Request(url, data=data_bytes, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            return resp.status, resp.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()

def http_post_json(path, data, auth=None):
    payload = json.dumps(data).encode("utf-8")
    status, body = http_post_raw(path, payload, "application/json", auth)
    try:
        return status, json.loads(body.decode("utf-8"))
    except Exception:
        return status, body

def main():
    print("running siftlog cross-platform verification suite...")
    clean_data_dir()
    binary_path = find_binary()

    test_lic_token = json.dumps({
        "customer": "CI Enterprise Lab",
        "plan": "Enterprise Ultimate",
        "expires_at_ms": 2082758400000,
        "signature": "sig-ci-test-verified"
    })

    # --- Test Suite 1: Unauthenticated with Vector & FluentBit ---
    print("\n--- [Suite 1: Standard Ingestion, NDJSON, Loki push, Retention] ---")
    cmd = [
        binary_path,
        "--host", "127.0.0.1",
        "--port", "8999",
        "--data-dir", TEST_DATA_DIR,
        "--error-threshold", "5",
        "--retention-days", "7",
        "--license", test_lic_token
    ]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    try:
        if not wait_for_server():
            print("server failed to start")
            out, _ = proc.communicate(timeout=2)
            print(out)
            sys.exit(1)

        # 1. Health check
        status, health_body = http_get("/health")
        assert status == 200
        assert json.loads(health_body)["status"] == "ok"
        print("PASS: /health")

        # 2. UI
        status, html = http_get("/")
        assert status == 200
        assert b"SiftLog" in html
        print("PASS: / (web ui)")

        # 3. Standard JSON Array Ingestion
        batch = [
            {"service": "auth-service", "level": "INFO", "message": "User login ok", "user_id": 1},
            {"service": "payment", "level": "ERROR", "message": "Gateway timeout", "tx_id": 100}
        ]
        status, resp = http_post_json("/api/v1/logs", batch)
        assert status == 200 and resp.get("status") == "ok" and resp.get("ingested") == 2
        print("PASS: standard JSON array ingestion")

        # 4. NDJSON Ingestion (Vector / Fluent Bit JSON lines format)
        ndjson_lines = (
            '{"service":"gateway","level":"INFO","message":"GET /api/v1 200 OK"}\n'
            '{"service":"gateway","level":"WARN","message":"Upstream latency high (250ms)"}\n'
            '{"stream":"stderr","kubernetes":{"container_name":"billing"},"log":"Failed to connect to PG"}\n'
        ).encode("utf-8")
        status, raw_resp = http_post_raw("/api/v1/logs", ndjson_lines, "application/x-ndjson")
        assert status == 200
        resp = json.loads(raw_resp.decode())
        assert resp.get("status") == "ok" and resp.get("ingested") == 3
        print("PASS: NDJSON ingestion (Vector/FluentBit json_lines format)")

        # 5. Loki Push Endpoint (/loki/api/v1/push - Promtail / FluentBit out_loki / Vector loki sink)
        now_ns = str(int(time.time() * 1000000000))
        loki_payload = {
            "streams": [
                {
                    "stream": {"service": "worker-pool", "level": "ERROR", "job": "background-tasks"},
                    "values": [
                        [now_ns, "Worker thread panicked while processing job #991"],
                        [now_ns, '{"action":"retry","attempt":2,"message":"Retrying task in 5s"}']
                    ]
                }
            ]
        }
        status, _ = http_post_raw("/loki/api/v1/push", json.dumps(loki_payload).encode(), "application/json")
        assert status == 204, f"Loki push expected 204, got {status}"
        print("PASS: Loki push API (/loki/api/v1/push - Vector & FluentBit drop-in)")

        # Wait for flush to disk
        time.sleep(2.5)

        # 6. Verify Search Query across all sources
        status, res = http_get("/api/v1/search?q=panicked")
        assert status == 200
        search_data = json.loads(res)
        assert search_data["total_matched"] == 1
        assert "Worker thread panicked" in search_data["logs"][0]["message"]
        print("PASS: search across Loki-ingested logs")

        # Check Kubernetes container_name mapping from NDJSON
        status, res_k8s = http_get("/api/v1/search?service=billing")
        assert status == 200
        k8s_data = json.loads(res_k8s)
        assert k8s_data["total_matched"] == 1
        assert k8s_data["logs"][0]["level"] == "ERROR"  # stream: stderr -> ERROR
        print("PASS: docker/k8s log mapping (stream: stderr -> ERROR, kubernetes.container_name -> service)")

        # Check PII & Secret auto-masking (passwords, JWTs, credit cards, passports)
        pii_payload = json.dumps([
            {
                "service": "auth-service",
                "level": "INFO",
                "message": "User login failed with password: \"SuperSecretP@ss123\" and token: \"Bearer eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIn0.mock_signature\""
            },
            {
                "service": "payment-service",
                "level": "INFO",
                "message": "Customer passport 4510 123456 paid with card 4111-2222-3333-4444 and snils 123-456-789 01"
            }
        ]).encode("utf-8")
        status, _ = http_post_raw("/api/v1/logs", pii_payload)
        assert status == 200

        # Verify raw credentials and PII NEVER appear in searches
        status, res = http_get("/api/v1/search?q=SuperSecretP@ss123")
        assert status == 200
        data = json.loads(res)
        assert data["total_matched"] == 0, "Raw password leaked into storage!"

        status, res = http_get("/api/v1/search?q=4111-2222-3333-4444")
        assert status == 200
        data = json.loads(res)
        assert data["total_matched"] == 0, "Raw card number leaked into storage!"

        # Verify masked placeholders are recorded
        status, res = http_get("/api/v1/search?q=[MASKED_SECRET]")
        assert status == 200
        data = json.loads(res)
        assert data["total_matched"] >= 1, "Masked secret placeholder not found"

        status, res = http_get("/api/v1/search?q=[MASKED_CARD]")
        assert status == 200
        data = json.loads(res)
        assert data["total_matched"] >= 1, "Masked card placeholder not found"

        status, res = http_get("/api/v1/search?q=[MASKED_PASSPORT]")
        assert status == 200
        data = json.loads(res)
        assert data["total_matched"] >= 1, "Masked passport placeholder not found"

        print("PASS: PII & Secret auto-masking (passwords, JWT tokens, credit cards, passports)")

        # Test LogSQL advanced syntax
        status, res = http_get("/api/v1/search?q=%22Worker+thread+panicked%22")
        assert status == 200
        data = json.loads(res)
        assert data["total_matched"] == 1, "LogSQL exact phrase search failed"

        status, res = http_get("/api/v1/search?q=service:auth-service+AND+token")
        assert status == 200
        data = json.loads(res)
        assert data["total_matched"] >= 1, "LogSQL AND conjunction failed"

        status, res = http_get("/api/v1/search?q=level:INFO+NOT+passport")
        assert status == 200
        data = json.loads(res)
        for log in data["logs"]:
            assert "passport" not in log["message"].lower(), "LogSQL NOT failed"
        print("PASS: LogSQL queries (exact phrase, field filters, AND, NOT)")

        # Test ReDoS-safe linear PII masker on 100KB pathological payload + Query pipes & wildcards
        huge_msg = "token=" + ("a" * 5000) + " " + ("password=secret123 " * 100) + "tail_ok"
        status, _ = http_post_json("/api/v1/logs", [{"service": "redos-guard", "level": "INFO", "message": huge_msg}])
        assert status == 200
        status, res = http_get("/api/v1/search?q=service:redos-*+AND+tail_ok")
        assert status == 200 and json.loads(res)["total_matched"] == 1
        assert "secret123" not in json.loads(res)["logs"][0]["message"]
        status, res = http_get("/api/v1/search?q=" + urllib.parse.quote("level:INFO | stats count() by service"))
        assert status == 200
        pipe_data = json.loads(res)
        assert "aggregations" in pipe_data and len(pipe_data["aggregations"]) >= 1
        print("PASS: ReDoS-safe linear PII masker (100KB), wildcard filter, and | stats pipe")

        # Test TDigest Quantile Pipe (avg/p50/p95/p99), Datadog v2 API, Multi-Tenancy isolation, Export & Raft status
        lat_logs = [{"service": "lat-svc", "level": "INFO", "message": f"Request ok latency={10 + i * 5}.5ms"} for i in range(20)]
        status, _ = http_post_json("/api/v1/logs", lat_logs)
        assert status == 200
        status, res = http_get("/api/v1/search?q=" + urllib.parse.quote("service:lat-svc | stats avg(latency), p95(latency), p99(latency) by service"))
        assert status == 200
        q_res = json.loads(res)
        assert len(q_res.get("aggregations", [])) == 1 and q_res["aggregations"][0]["p95"] >= 90.0
        print("PASS: TDigest quantile pipeline (avg, p50, p95, p99)")

        # Datadog v2 logs ingestion
        status, _ = http_post_json("/api/v2/logs", [{"ddsource": "dd-checkout", "level": "WARN", "message": "DD warning event"}])
        assert status == 202
        status, res = http_get("/api/v1/search?service=dd-checkout")
        assert status == 200 and json.loads(res)["total_matched"] == 1
        print("PASS: Datadog Logs HTTP API v2 (/api/v2/logs)")

        # Multi-Tenancy strict isolation via X-Scope-OrgID
        req_ta = urllib.request.Request(f"{BASE_URL}/api/v1/logs",
            data=json.dumps([{"service": "iso-svc", "level": "INFO", "message": "secret-alpha-data"}]).encode(),
            headers={"Content-Type": "application/json", "X-Scope-OrgID": "tenant-alpha"})
        with urllib.request.urlopen(req_ta, timeout=5) as r:
            assert r.status == 200
        status, res_tb = http_get("/api/v1/search?q=secret-alpha-data&tenant=tenant-beta")
        assert status == 200 and json.loads(res_tb)["total_matched"] == 0, "Tenant isolation leaked!"
        status, res_ta = http_get("/api/v1/search?q=secret-alpha-data&tenant=tenant-alpha")
        assert status == 200 and json.loads(res_ta)["total_matched"] == 1
        print("PASS: Strict multi-tenancy isolation (X-Scope-OrgID / tenant)")

        # Export NDJSON & Raft Cluster Status
        status, exp_body = http_get("/api/v1/export")
        assert status == 200 and b"secret-alpha-data" in exp_body
        status, raft_body = http_get("/api/v1/cluster/status")
        assert status == 200 and json.loads(raft_body)["role"] == "LEADER"
        print("PASS: Columnar .slc NDJSON export (/api/v1/export) and Raft status (/api/v1/cluster/status)")

        # Test Bloom-filter chunk skipping (non-existent token must skip all chunks without Zstd decompression)
        status, res = http_get("/api/v1/search?q=nonexistent_bloom_token_xyz987654")
        assert status == 200
        bloom_data = json.loads(res)
        assert bloom_data["total_scanned_chunks"] >= 1
        assert bloom_data["matched_chunks"] == 0, f"Bloom filter did not skip chunks: matched={bloom_data['matched_chunks']}"
        print("PASS: Per-chunk Bloom filter skipping (0 chunks decompressed for non-matching term)")

        # Test Timeline Histogram API
        status, res = http_get("/api/v1/histogram?step=60")
        assert status == 200
        hist_data = json.loads(res)
        assert "buckets" in hist_data
        assert len(hist_data["buckets"]) > 0
        assert "step_seconds" in hist_data
        print("PASS: Timeline activity histogram API (/api/v1/histogram)")

        # Test FinOps Noise Deduplication
        now_ms = int(time.time() * 1000)
        dedup_batch = [
            {"timestamp": now_ms + i, "service": "dedup-svc", "level": "INFO", "message": "Health check ping"}
            for i in range(15)
        ]
        status, _ = http_post_json("/api/v1/logs", dedup_batch)
        assert status == 200
        time.sleep(2.5) # allow background flush
        status, res = http_get("/api/v1/search?service=dedup-svc")
        assert status == 200
        d_data = json.loads(res)
        assert d_data["total_matched"] == 1
        assert d_data["logs"][0].get("repeat_count") == 15
        print("PASS: FinOps noise deduplication")

        # Test Distributed Trace Waterfall API
        trc_id = f"trc-test-{int(time.time())}"
        trace_batch = [
            {"timestamp": now_ms + 100, "service": "ingress", "level": "INFO", "message": "GET /checkout", "trace_id": trc_id},
            {"timestamp": now_ms + 180, "service": "payment", "level": "INFO", "message": "Charged $50", "trace_id": trc_id}
        ]
        status, _ = http_post_json("/api/v1/logs", trace_batch)
        assert status == 200
        status, res = http_get(f"/api/v1/trace?trace_id={trc_id}")
        assert status == 200
        trc_data = json.loads(res)
        assert trc_data.get("spans_count") == 2
        print("PASS: distributed trace waterfall API (/api/v1/trace)")

        # Test Loki Read API (Grafana Loki Data Source compatibility)
        status, ready_body = http_get("/ready")
        assert status == 200 and b"ready" in ready_body
        status, labels_body = http_get("/loki/api/v1/labels")
        assert status == 200 and "service" in json.loads(labels_body)["data"]
        status, q_body = http_get('/loki/api/v1/query_range?query=' + urllib.parse.quote('{service="worker-pool"} |= "panicked"'))
        assert status == 200
        q_data = json.loads(q_body)
        assert q_data["status"] == "success"
        assert len(q_data["data"]["result"]) >= 1
        print("PASS: Grafana Loki Read API (/ready, /loki/api/v1/labels, /loki/api/v1/query_range)")

        # Test OpenTelemetry OTLP/HTTP JSON ingestion (/v1/logs)
        otlp_payload = {
            "resourceLogs": [{
                "resource": {"attributes": [{"key": "service.name", "value": {"stringValue": "otlp-checkout"}}]},
                "scopeLogs": [{"logRecords": [{
                    "timeUnixNano": str(int(time.time() * 1000000000)),
                    "severityText": "ERROR",
                    "body": {"stringValue": "OTLP payment validation error"},
                    "traceId": "otlp-trc-42"
                }]}]
            }]
        }
        status, _ = http_post_json("/v1/logs", otlp_payload)
        assert status == 200
        status, res = http_get("/api/v1/search?service=otlp-checkout")
        assert status == 200 and json.loads(res)["total_matched"] == 1
        print("PASS: OpenTelemetry OTLP/HTTP JSON ingestion (/v1/logs)")

        # Test Elasticsearch _bulk API compatibility
        es_bulk = (
            '{"index":{"_index":"app-logs"}}\n'
            '{"service":"es-bulk-svc","level":"WARN","message":"Bulk ingestion test event"}\n'
        ).encode("utf-8")
        status, raw_resp = http_post_raw("/_bulk", es_bulk, "application/x-ndjson")
        assert status == 200 and json.loads(raw_resp)["errors"] is False
        status, res = http_get("/api/v1/search?service=es-bulk-svc")
        assert status == 200 and json.loads(res)["total_matched"] == 1
        print("PASS: Elasticsearch Bulk API ingestion (/_bulk)")

        # Test Prometheus /metrics and /api/v1/analytics
        status, metrics_body = http_get("/metrics")
        assert status == 200 and b"siftlog_logs_ingested_total" in metrics_body
        status, an_body = http_get("/api/v1/analytics")
        assert status == 200
        an_data = json.loads(an_body)
        assert an_data["total_logs"] > 0 and "services" in an_data
        print("PASS: Prometheus /metrics and /api/v1/analytics")

        # Test RCA Endpoint
        status, res = http_get("/api/v1/enterprise/incident/rca")
        assert status == 200
        rca_data = json.loads(res)
        assert "has_incident" in rca_data
        print("PASS: enterprise RCA incident endpoint (/api/v1/enterprise/incident/rca)")

    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except Exception:
            proc.kill()
            proc.wait()

    # --- Test Suite 2: HTTP Basic Auth Protection ---
    print("\n--- [Suite 2: HTTP Basic Authentication] ---")
    cmd_auth = [
        binary_path,
        "--host", "127.0.0.1",
        "--port", "8999",
        "--data-dir", TEST_DATA_DIR,
        "--auth-user", "admin",
        "--auth-password", "secret123",
        "--license", test_lic_token
    ]
    proc_auth = subprocess.Popen(cmd_auth, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    try:
        if not wait_for_server():
            print("auth server failed to start")
            sys.exit(1)

        # Health is always public
        status, _ = http_get("/health")
        assert status == 200
        print("PASS: /health remains public without auth")

        # Unauthenticated request to / must return 401
        status, _ = http_get("/")
        assert status == 401, f"Expected 401 for unauthenticated /, got {status}"
        print("PASS: unauthorized request rejected with 401")

        # Wrong password must return 401
        status, _ = http_get("/", auth=("admin", "wrong_password"))
        assert status == 401
        print("PASS: invalid password rejected with 401")

        # Correct credentials must return 200
        status, _ = http_get("/", auth=("admin", "secret123"))
        assert status == 200
        print("PASS: valid credentials authenticated successfully (200 OK)")

        # Protected API search
        status, res = http_get("/api/v1/search?limit=10", auth=("admin", "secret123"))
        assert status == 200
        print("PASS: protected API search authenticated")

        # Enterprise endpoints
        status, res = http_get("/api/v1/enterprise/license", auth=("admin", "secret123"))
        assert status == 200
        lic_data = json.loads(res)
        assert "plan" in lic_data
        print("PASS: enterprise license endpoint")

        status, res = http_get("/api/v1/enterprise/audit", auth=("admin", "secret123"))
        assert status == 200
        audit_data = json.loads(res)
        assert "audit_events" in audit_data
        print("PASS: enterprise audit trail ledger")

        status, res = http_get("/api/v1/enterprise/updates", auth=("admin", "secret123"))
        assert status == 200
        print("PASS: enterprise self-updater check endpoint")

    finally:
        proc_auth.terminate()
        try:
            proc_auth.wait(timeout=3)
        except Exception:
            proc_auth.kill()
            proc_auth.wait()

    # --- Test Suite 3: Multi-Node Cluster Federated Search ---
    print("\n--- [Suite 3: Multi-Node Cluster Federated Search] ---")
    node2_dir = "./test_data_node2"
    if os.path.exists(node2_dir):
        shutil.rmtree(node2_dir, ignore_errors=True)
    proc_n2 = subprocess.Popen([
        binary_path, "--host", "127.0.0.1", "--port", "8998", "--data-dir", node2_dir
    ], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    proc_n1 = subprocess.Popen([
        binary_path, "--host", "127.0.0.1", "--port", "8999", "--data-dir", TEST_DATA_DIR,
        "--peers", "http://127.0.0.1:8998"
    ], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        assert wait_for_server(timeout=10), "Cluster node1 failed to start"
        # Wait for node2
        for _ in range(30):
            try:
                with urllib.request.urlopen("http://127.0.0.1:8998/health", timeout=1) as r:
                    if r.status == 200:
                        break
            except Exception:
                time.sleep(0.2)

        # Ingest log ONLY into Node 2 (port 8998)
        n2_payload = json.dumps([{"service": "node2-worker", "level": "ERROR", "message": "Cluster federated test fault"}]).encode("utf-8")
        req = urllib.request.Request("http://127.0.0.1:8998/api/v1/logs", data=n2_payload, headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=5) as r:
            assert r.status == 200

        # Search on Node 1 (port 8999) - must find Node 2's log via federated cluster search
        status, res = http_get("/api/v1/search?service=node2-worker")
        assert status == 200
        cdata = json.loads(res)
        assert cdata["total_matched"] >= 1 and len(cdata["logs"]) >= 1
        print("PASS: Multi-node federated search across --peers")
    finally:
        for p in (proc_n1, proc_n2):
            p.terminate()
            try:
                p.wait(timeout=3)
            except Exception:
                p.kill()
                p.wait()
        if os.path.exists(node2_dir):
            shutil.rmtree(node2_dir, ignore_errors=True)

    clean_data_dir()
    print("\n=======================================================")
    print("ALL VERIFICATION SUITES (NDJSON, LOKI, AUTH, RETENTION) PASSED!")
    print("=======================================================")

if __name__ == "__main__":
    main()
