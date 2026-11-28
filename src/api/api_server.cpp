#include "api_server.hpp"
#include "../web_assets.hpp"
#include "../utils/base64.hpp"
#include "../search/tdigest.hpp"
#include <iostream>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <future>

ApiServer::ApiServer(std::shared_ptr<LogStorage> storage,
                     std::shared_ptr<AlertManager> alert_manager,
                     std::string host,
                     int port,
                     std::string auth_user,
                     std::string auth_password,
                     std::shared_ptr<PiiMasker> pii_masker,
                     EnterpriseLicense license,
                     std::shared_ptr<EnterpriseUpdater> updater,
                     std::shared_ptr<AuditLedger> audit_ledger,
                     std::vector<std::string> peers,
                     std::vector<std::string> replicate_to,
                     std::shared_ptr<siftlog::security::TenantRbacManager> rbac,
                     std::shared_ptr<siftlog::cluster::RaftNode> raft)
    : storage_(std::move(storage)),
      alert_manager_(std::move(alert_manager)),
      host_(std::move(host)),
      port_(port),
      auth_user_(std::move(auth_user)),
      auth_password_(std::move(auth_password)),
      pii_masker_(std::move(pii_masker)),
      license_(std::move(license)),
      updater_(std::move(updater)),
      audit_ledger_(std::move(audit_ledger)),
      peers_(std::move(peers)),
      replicate_to_(std::move(replicate_to)),
      rbac_(std::move(rbac)),
      raft_(std::move(raft)),
      start_time_(std::chrono::steady_clock::now()) {
    setup_routes();
}

nlohmann::json ApiServer::query_peer_json(const std::string& peer_url, const std::string& path_and_query, const httplib::Request& orig_req) {
    try {
        httplib::Client cli(peer_url);
        cli.set_connection_timeout(1, 500000);
        cli.set_read_timeout(3, 0);
        httplib::Headers hdrs;
        if (orig_req.has_header("Authorization")) {
            hdrs.emplace("Authorization", orig_req.get_header_value("Authorization"));
        }
        auto res = cli.Get(path_and_query, hdrs);
        if (res && res->status == 200) {
            return nlohmann::json::parse(res->body);
        }
    } catch (...) {}
    return nlohmann::json();
}

void ApiServer::replicate_entries_async(const std::vector<LogEntry>& entries, const httplib::Request& req) {
    if (replicate_to_.empty() || entries.empty()) return;
    if (req.has_header("X-SiftLog-Replica")) return;

    nlohmann::json batch_json = nlohmann::json::array();
    for (const auto& e : entries) {
        batch_json.push_back(e.to_json());
    }
    std::string body = batch_json.dump();
    auto targets = replicate_to_;
    std::string auth_hdr = req.has_header("Authorization") ? req.get_header_value("Authorization") : "";

    std::thread([targets = std::move(targets), body = std::move(body), auth_hdr = std::move(auth_hdr)]() {
        for (const auto& url : targets) {
            try {
                httplib::Client cli(url);
                cli.set_connection_timeout(1, 500000);
                cli.set_read_timeout(3, 0);
                httplib::Headers hdrs = {{"X-SiftLog-Replica", "1"}};
                if (!auth_hdr.empty()) hdrs.emplace("Authorization", auth_hdr);
                cli.Post("/api/v1/logs", hdrs, body, "application/json");
            } catch (...) {}
        }
    }).detach();
}

std::string ApiServer::get_tenant(const httplib::Request& req) {
    if (req.has_header("X-Scope-OrgID")) {
        std::string t = req.get_header_value("X-Scope-OrgID");
        if (!t.empty()) return t;
    }
    if (req.has_param("tenant")) {
        std::string t = req.get_param_value("tenant");
        if (!t.empty()) return t;
    }
    return "default";
}

bool ApiServer::check_auth(const httplib::Request& req, httplib::Response& res,
                           siftlog::security::Perm perm, std::string_view service) {
    std::string tenant = get_tenant(req);

    if (rbac_ && rbac_->is_enabled()) {
        std::string token;
        if (req.has_header("Authorization")) {
            std::string auth = req.get_header_value("Authorization");
            if (auth.rfind("Bearer ", 0) == 0) token = auth.substr(7);
        } else if (req.has_header("DD-API-KEY")) {
            token = req.get_header_value("DD-API-KEY");
        }
        if (!token.empty()) {
            if (rbac_->authorize(token, tenant, perm, service)) {
                return true;
            }
            res.status = 403;
            res.set_content(R"({"error":"forbidden"})", "application/json");
            return false;
        }
    }

    if (auth_user_.empty()) {
        if (rbac_ && rbac_->is_enabled()) {
            res.status = 401;
            res.set_content(R"({"error":"bearer token required"})", "application/json");
            return false;
        }
        return true;
    }

    if (req.has_header("Authorization")) {
        std::string auth = req.get_header_value("Authorization");
        if (auth.rfind("Basic ", 0) == 0) {
            std::string decoded = base64_decode(auth.substr(6));
            auto colon = decoded.find(':');
            if (colon != std::string::npos) {
                std::string u = decoded.substr(0, colon);
                std::string p = decoded.substr(colon + 1);
                if (u == auth_user_ && p == auth_password_) {
                    return true;
                }
            }
        }
    }

    res.status = 401;
    res.set_header("WWW-Authenticate", "Basic realm=\"SiftLog\"");
    res.set_content(R"({"error":"unauthorized"})", "application/json");
    return false;
}

std::string ApiServer::get_client_ip(const httplib::Request& req) {
    if (req.has_header("X-Forwarded-For")) {
        std::string xff = req.get_header_value("X-Forwarded-For");
        size_t comma = xff.find(',');
        return (comma != std::string::npos) ? xff.substr(0, comma) : xff;
    }
    if (req.has_header("X-Real-IP")) {
        return req.get_header_value("X-Real-IP");
    }
    return req.remote_addr;
}

void ApiServer::setup_routes() {
    svr_.set_payload_max_length(50 * 1024 * 1024);

    svr_.Options(".*", [](const httplib::Request&, httplib::Response& res) {
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        res.set_header("Access-Control-Allow-Headers", "Content-Type, Authorization, X-Requested-With");
        res.status = 204;
    });

    // Health checks (always public, no auth required)
    svr_.Get("/health", [](const httplib::Request&, httplib::Response& res) {
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Cache-Control", "no-cache");
        res.set_content(R"({"status":"ok"})", "application/json");
    });
    svr_.Get("/healthz", [](const httplib::Request&, httplib::Response& res) {
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Cache-Control", "no-cache");
        res.set_content(R"({"status":"ok"})", "application/json");
    });
    svr_.Get("/ready", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("ready\n", "text/plain");
    });

    // Web Dashboard
    svr_.Get("/", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Cache-Control", "no-cache");
        res.set_content(INDEX_HTML.data(), INDEX_HTML.size(), "text/html; charset=utf-8");
    });

    // Ingestion API (JSON array, single object, or NDJSON from Vector/FluentBit)
    svr_.Post("/api/v1/logs", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Cache-Control", "no-cache");

        if (req.body.empty()) {
            res.status = 400;
            res.set_content(R"({"error":"empty request body"})", "application/json");
            return;
        }

        std::vector<LogEntry> entries;
        bool parsed_json = false;
        std::string_view body_sv(req.body);
        size_t first_non_ws = body_sv.find_first_not_of(" \t\r\n");

        // Fast NDJSON path: if body starts with '{' and has newlines, try line-by-line zero-DOM parser first
        // to avoid throwing a nlohmann::json exception on every NDJSON batch.
        if (first_non_ws != std::string_view::npos && body_sv[first_non_ws] == '{' &&
            body_sv.find('\n', first_non_ws) != std::string_view::npos) {
            size_t start = 0;
            bool first_line_failed = false;
            while (start < body_sv.size()) {
                size_t end = body_sv.find('\n', start);
                if (end == std::string_view::npos) end = body_sv.size();
                std::string_view line = body_sv.substr(start, end - start);
                start = end + 1;
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                if (line.empty()) continue;

                LogEntry entry;
                if (LogEntry::from_ndjson_fast(line, entry)) {
                    if (pii_masker_) pii_masker_->mask_entry(entry);
                    alert_manager_->record_log(entry);
                    entries.push_back(std::move(entry));
                } else {
                    try {
                        nlohmann::json item = nlohmann::json::parse(line);
                        if (item.is_object()) {
                            entry = LogEntry::from_json(item);
                            if (pii_masker_) pii_masker_->mask_entry(entry);
                            alert_manager_->record_log(entry);
                            entries.push_back(std::move(entry));
                        }
                    } catch (...) {
                        if (entries.empty()) {
                            first_line_failed = true;
                            break;
                        }
                    }
                }
            }
            if (!first_line_failed && !entries.empty()) {
                parsed_json = true;
            } else if (first_line_failed) {
                entries.clear();
            }
        }

        // Standard JSON parse (arrays, {"logs":[...]}, single object, or pretty-printed JSON)
        if (!parsed_json) {
            try {
                nlohmann::json j = nlohmann::json::parse(req.body);
                parsed_json = true;
                if (j.is_array()) {
                    entries.reserve(j.size());
                    for (const auto& item : j) {
                        if (item.is_object()) {
                            LogEntry entry = LogEntry::from_json(item);
                            if (pii_masker_) pii_masker_->mask_entry(entry);
                            alert_manager_->record_log(entry);
                            entries.push_back(std::move(entry));
                        }
                    }
                } else if (j.is_object()) {
                    if (j.contains("logs") && j["logs"].is_array()) {
                        entries.reserve(j["logs"].size());
                        for (const auto& item : j["logs"]) {
                            if (item.is_object()) {
                                LogEntry entry = LogEntry::from_json(item);
                                if (pii_masker_) pii_masker_->mask_entry(entry);
                                alert_manager_->record_log(entry);
                                entries.push_back(std::move(entry));
                            }
                        }
                    } else {
                        LogEntry entry = LogEntry::from_json(j);
                        if (pii_masker_) pii_masker_->mask_entry(entry);
                        alert_manager_->record_log(entry);
                        entries.push_back(std::move(entry));
                    }
                }
            } catch (...) {
                parsed_json = false;
            }
        }

        // Fallback: parse NDJSON if standard JSON parse failed (e.g. mixed/malformed first line)
        if (!parsed_json) {
            size_t start = 0;
            while (start < body_sv.size()) {
                size_t end = body_sv.find('\n', start);
                if (end == std::string_view::npos) end = body_sv.size();
                std::string_view line = body_sv.substr(start, end - start);
                start = end + 1;
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                if (line.empty()) continue;

                LogEntry entry;
                if (LogEntry::from_ndjson_fast(line, entry)) {
                    if (pii_masker_) pii_masker_->mask_entry(entry);
                    alert_manager_->record_log(entry);
                    entries.push_back(std::move(entry));
                    continue;
                }
                try {
                    nlohmann::json item = nlohmann::json::parse(line);
                    entry = LogEntry::from_json(item);
                    if (pii_masker_) pii_masker_->mask_entry(entry);
                    alert_manager_->record_log(entry);
                    entries.push_back(std::move(entry));
                } catch (...) {}
            }
        }

        if (entries.empty()) {
            res.status = 400;
            res.set_content(R"({"error":"could not parse valid json logs"})", "application/json");
            return;
        }

        std::string req_tenant = get_tenant(req);
        if (req_tenant != "default") {
            for (auto& e : entries) {
                if (e.tenant == "default") e.tenant = req_tenant;
            }
        }
        size_t count = entries.size();
        storage_->append_batch(entries);
        replicate_entries_async(entries, req);
        if (audit_ledger_) audit_ledger_->record_event(get_client_ip(req), "INGEST", "count=" + std::to_string(count));

        nlohmann::json response = {
            {"status", "ok"},
            {"ingested", count}
        };

        res.status = 200;
        res.set_content(response.dump(), "application/json");
    });

    // Loki-compatible push API (Standard for Fluent Bit out_loki, Vector loki sink, Promtail)
    svr_.Post("/loki/api/v1/push", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");

        nlohmann::json j;
        try {
            j = nlohmann::json::parse(req.body);
        } catch (...) {
            res.status = 400;
            res.set_content("Invalid Loki JSON", "text/plain");
            return;
        }

        std::vector<LogEntry> entries;
        if (j.contains("streams") && j["streams"].is_array()) {
            for (const auto& stream_obj : j["streams"]) {
                std::string stream_service = "default";
                std::string stream_level = "INFO";

                if (stream_obj.contains("stream") && stream_obj["stream"].is_object()) {
                    const auto& st = stream_obj["stream"];
                    if (st.contains("service") && st["service"].is_string()) stream_service = st["service"];
                    else if (st.contains("app") && st["app"].is_string()) stream_service = st["app"];
                    else if (st.contains("job") && st["job"].is_string()) stream_service = st["job"];
                    else if (st.contains("container") && st["container"].is_string()) stream_service = st["container"];

                    if (st.contains("level") && st["level"].is_string()) stream_level = LogEntry::normalize_level(st["level"]);
                }

                if (stream_obj.contains("values") && stream_obj["values"].is_array()) {
                    for (const auto& val_pair : stream_obj["values"]) {
                        if (val_pair.is_array() && val_pair.size() >= 2) {
                            int64_t ts_ms = LogEntry::now_ms();
                            std::string ts_str = val_pair[0].is_string() ? val_pair[0].get<std::string>() : val_pair[0].dump();
                            try {
                                int64_t ns = std::stoll(ts_str);
                                ts_ms = ns / 1000000LL;
                            } catch (...) {}

                            std::string line = val_pair[1].is_string() ? val_pair[1].get<std::string>() : val_pair[1].dump();

                            LogEntry entry;
                            entry.timestamp = ts_ms;
                            entry.service = stream_service;
                            entry.level = stream_level;

                            // Check if line itself is JSON
                            try {
                                nlohmann::json line_j = nlohmann::json::parse(line);
                                entry = LogEntry::from_json(line_j);
                                if (entry.service == "default") entry.service = stream_service;
                                if (entry.timestamp <= 0) entry.timestamp = ts_ms;
                            } catch (...) {
                                entry.message = line;
                                entry.raw_json = nlohmann::json{
                                    {"timestamp", ts_ms},
                                    {"service", stream_service},
                                    {"level", stream_level},
                                    {"message", line}
                                }.dump();
                            }

                            if (pii_masker_) pii_masker_->mask_entry(entry);
                            alert_manager_->record_log(entry);
                            entries.push_back(std::move(entry));
                        }
                    }
                }
            }
        }

        if (!entries.empty()) {
            std::string req_tenant = get_tenant(req);
            if (req_tenant != "default") {
                for (auto& e : entries) {
                    if (e.tenant == "default") e.tenant = req_tenant;
                }
            }
            storage_->append_batch(entries);
            replicate_entries_async(entries, req);
        }

        // Standard Loki push response is 204 No Content
        res.status = 204;
    });

    // Datadog Logs HTTP API v2 compatibility (/api/v2/logs and /v1/input)
    auto handle_datadog = [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res, siftlog::security::Perm::INGEST)) return;
        res.set_header("Access-Control-Allow-Origin", "*");

        std::vector<LogEntry> entries;
        std::string req_tenant = get_tenant(req);
        try {
            nlohmann::json j = nlohmann::json::parse(req.body);
            auto push_dd = [&](const nlohmann::json& item) {
                if (!item.is_object()) return;
                LogEntry entry = LogEntry::from_json(item);
                if (item.contains("ddsource") && item["ddsource"].is_string() && entry.service == "default") {
                    entry.service = item["ddsource"].get<std::string>();
                }
                if (entry.tenant == "default") entry.tenant = req_tenant;
                if (pii_masker_) pii_masker_->mask_entry(entry);
                alert_manager_->record_log(entry);
                entries.push_back(std::move(entry));
            };
            if (j.is_array()) {
                for (const auto& item : j) push_dd(item);
            } else if (j.is_object()) {
                push_dd(j);
            }
        } catch (...) {
            res.status = 400;
            res.set_content(R"({"error":"invalid datadog payload"})", "application/json");
            return;
        }
        if (!entries.empty()) {
            storage_->append_batch(entries);
            replicate_entries_async(entries, req);
        }
        res.status = 202;
        res.set_content("{}", "application/json");
    };
    svr_.Post("/api/v2/logs", handle_datadog);
    svr_.Post("/v1/input", handle_datadog);
    svr_.Post(R"(/v1/input/([^/]+))", handle_datadog);

    // OpenTelemetry OTLP/HTTP JSON Logs ingestion (/v1/logs)
    svr_.Post("/v1/logs", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");

        nlohmann::json j;
        try {
            j = nlohmann::json::parse(req.body);
        } catch (...) {
            res.status = 400;
            res.set_content(R"({"error":"invalid OTLP JSON"})", "application/json");
            return;
        }

        std::vector<LogEntry> entries;
        if (j.contains("resourceLogs") && j["resourceLogs"].is_array()) {
            for (const auto& rl : j["resourceLogs"]) {
                std::string svc = "otlp";
                if (rl.contains("resource") && rl["resource"].contains("attributes") && rl["resource"]["attributes"].is_array()) {
                    for (const auto& attr : rl["resource"]["attributes"]) {
                        if (attr.value("key", "") == "service.name" && attr.contains("value") && attr["value"].contains("stringValue")) {
                            svc = attr["value"]["stringValue"].get<std::string>();
                        }
                    }
                }
                if (!rl.contains("scopeLogs") || !rl["scopeLogs"].is_array()) continue;
                for (const auto& sl : rl["scopeLogs"]) {
                    if (!sl.contains("logRecords") || !sl["logRecords"].is_array()) continue;
                    for (const auto& lr : sl["logRecords"]) {
                        LogEntry entry;
                        entry.service = svc;
                        entry.timestamp = LogEntry::now_ms();
                        if (lr.contains("timeUnixNano")) {
                            try {
                                std::string ns_str = lr["timeUnixNano"].is_string() ? lr["timeUnixNano"].get<std::string>() : lr["timeUnixNano"].dump();
                                int64_t ns = std::stoll(ns_str);
                                if (ns > 0) entry.timestamp = ns / 1000000LL;
                            } catch (...) {}
                        }
                        if (lr.contains("severityText") && lr["severityText"].is_string()) {
                            entry.level = LogEntry::normalize_level(lr["severityText"].get<std::string>());
                        }
                        if (lr.contains("body") && lr["body"].is_object() && lr["body"].contains("stringValue") && lr["body"]["stringValue"].is_string()) {
                            entry.message = lr["body"]["stringValue"].get<std::string>();
                        } else if (lr.contains("body")) {
                            entry.message = lr["body"].dump();
                        }
                        if (lr.contains("traceId") && lr["traceId"].is_string()) {
                            entry.trace_id = lr["traceId"].get<std::string>();
                        }
                        entry.raw_json = lr.dump();
                        if (pii_masker_) pii_masker_->mask_entry(entry);
                        alert_manager_->record_log(entry);
                        entries.push_back(std::move(entry));
                    }
                }
            }
        }

        if (!entries.empty()) {
            storage_->append_batch(entries);
            replicate_entries_async(entries, req);
        }
        res.status = 200;
        res.set_content("{}", "application/json");
    });

    // Elasticsearch Bulk API compatible ingestion (/_bulk and /:index/_bulk)
    auto handle_es_bulk = [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");

        std::vector<LogEntry> entries;
        std::string_view sv(req.body);
        size_t start = 0;
        bool expect_doc = false;
        while (start < sv.size()) {
            size_t end = sv.find('\n', start);
            if (end == std::string_view::npos) end = sv.size();
            std::string_view line = sv.substr(start, end - start);
            start = end + 1;
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (line.empty()) continue;

            try {
                nlohmann::json item = nlohmann::json::parse(line);
                if (!expect_doc && item.is_object() &&
                    (item.contains("index") || item.contains("create") || item.contains("update") || item.contains("delete"))) {
                    expect_doc = !item.contains("delete");
                    continue;
                }
                expect_doc = false;
                if (item.is_object()) {
                    LogEntry entry = LogEntry::from_json(item);
                    if (pii_masker_) pii_masker_->mask_entry(entry);
                    alert_manager_->record_log(entry);
                    entries.push_back(std::move(entry));
                }
            } catch (...) {
                expect_doc = false;
            }
        }

        if (!entries.empty()) {
            storage_->append_batch(entries);
            replicate_entries_async(entries, req);
        }
        nlohmann::json resp = {
            {"took", 1},
            {"errors", false},
            {"items", nlohmann::json::array()}
        };
        res.status = 200;
        res.set_content(resp.dump(), "application/json");
    };
    svr_.Post("/_bulk", handle_es_bulk);
    svr_.Post(R"(/([^/]+)/_bulk)", handle_es_bulk);

    // Loki-compatible Read API for Grafana Loki Data Source
    svr_.Get("/loki/api/v1/labels", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_content(R"({"status":"success","data":["service","level"]})", "application/json");
    });

    svr_.Get(R"(/loki/api/v1/label/([^/]+)/values)", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        std::string label = req.matches[1];
        nlohmann::json vals = nlohmann::json::array();
        if (label == "service" || label == "app" || label == "job") {
            for (const auto& s : storage_->get_stats().known_services) {
                vals.push_back(s);
            }
        } else if (label == "level") {
            vals = {"INFO", "WARN", "ERROR", "DEBUG", "FATAL"};
        }
        res.set_content(nlohmann::json{{"status", "success"}, {"data", vals}}.dump(), "application/json");
    });

    auto handle_loki_query = [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");

        SearchParams params;
        params.limit = 500;
        if (req.has_param("limit")) {
            try {
                params.limit = std::clamp<size_t>(std::stoull(req.get_param_value("limit")), 1, 1000);
            } catch (...) {}
        }

        auto parse_loki_ts_ms = [](const std::string& val) -> int64_t {
            try {
                int64_t n = std::stoll(val);
                if (n > 1000000000000000LL) return n / 1000000LL; // nanoseconds -> ms
                if (n > 100000000000LL) return n;                  // milliseconds
                return n * 1000LL;                                 // seconds -> ms
            } catch (...) { return 0; }
        };
        if (req.has_param("start")) params.from_ts = parse_loki_ts_ms(req.get_param_value("start"));
        if (req.has_param("end")) params.to_ts = parse_loki_ts_ms(req.get_param_value("end"));

        bool is_metric_query = false;
        if (req.has_param("query")) {
            std::string lql = req.get_param_value("query");
            if (lql.find("count_over_time") != std::string::npos || lql.find("rate(") != std::string::npos) {
                is_metric_query = true;
            }
            auto extract_label = [&](const std::string& key) -> std::string {
                for (const std::string& pat : {key + "=\"", key + "=~\"", key + "='"}) {
                    auto p = lql.find(pat);
                    if (p != std::string::npos) {
                        size_t s = p + pat.size();
                        char q = pat.back();
                        size_t e = lql.find(q, s);
                        if (e != std::string::npos) return lql.substr(s, e - s);
                    }
                }
                return "";
            };
            std::string svc = extract_label("service");
            if (svc.empty()) svc = extract_label("app");
            if (!svc.empty()) params.service = svc;

            std::string lvl = extract_label("level");
            if (!lvl.empty()) params.level = LogEntry::normalize_level(lvl);

            std::string lql_terms;
            auto pipe_pos = lql.find("|=");
            if (pipe_pos != std::string::npos) {
                auto q1 = lql.find('"', pipe_pos);
                auto q2 = (q1 != std::string::npos) ? lql.find('"', q1 + 1) : std::string::npos;
                if (q1 != std::string::npos && q2 != std::string::npos) {
                    lql_terms = "\"" + lql.substr(q1 + 1, q2 - q1 - 1) + "\"";
                }
            }
            auto neg_pos = lql.find("!=");
            if (neg_pos != std::string::npos) {
                auto q1 = lql.find('"', neg_pos);
                auto q2 = (q1 != std::string::npos) ? lql.find('"', q1 + 1) : std::string::npos;
                if (q1 != std::string::npos && q2 != std::string::npos) {
                    if (!lql_terms.empty()) lql_terms += " ";
                    lql_terms += "NOT \"" + lql.substr(q1 + 1, q2 - q1 - 1) + "\"";
                }
            }
            if (!lql_terms.empty()) params.query = lql_terms;
        }

        std::string req_tenant = get_tenant(req);
        if (req_tenant != "default") params.tenant = req_tenant;

        if (is_metric_query) {
            HistogramResult hist = storage_->get_histogram(params, 60);
            nlohmann::json vals = nlohmann::json::array();
            for (const auto& b : hist.buckets) {
                vals.push_back({static_cast<double>(b.timestamp) / 1000.0, std::to_string(b.total)});
            }
            nlohmann::json resp = {
                {"status", "success"},
                {"data", {
                    {"resultType", "matrix"},
                    {"result", {{
                        {"metric", {{"service", params.service.empty() ? "all" : params.service}}},
                        {"values", vals}
                    }}}
                }}
            };
            res.status = 200;
            res.set_content(resp.dump(), "application/json");
            return;
        }

        SearchResult sr = storage_->search(params);
        std::map<std::pair<std::string, std::string>, nlohmann::json> streams;
        for (const auto& log : sr.logs) {
            auto key = std::make_pair(log.service, log.level);
            if (streams.find(key) == streams.end()) {
                streams[key] = nlohmann::json::array();
            }
            std::string ns = std::to_string(log.timestamp * 1000000LL);
            std::string line = log.raw_json.empty() ? log.message : log.raw_json;
            streams[key].push_back({ns, line});
        }

        nlohmann::json result_arr = nlohmann::json::array();
        for (auto& [k, vals] : streams) {
            result_arr.push_back({
                {"stream", {{"service", k.first}, {"level", k.second}}},
                {"values", std::move(vals)}
            });
        }

        nlohmann::json resp = {
            {"status", "success"},
            {"data", {
                {"resultType", "streams"},
                {"result", result_arr}
            }}
        };
        res.status = 200;
        res.set_content(resp.dump(), "application/json");
    };
    svr_.Get("/loki/api/v1/query_range", handle_loki_query);
    svr_.Get("/loki/api/v1/query", handle_loki_query);

    // Search API
    svr_.Get("/api/v1/search", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Cache-Control", "no-cache");

        SearchParams params;
        std::string req_tenant = get_tenant(req);
        if (req_tenant != "default") params.tenant = req_tenant;
        if (req.has_param("q")) {
            params.query = req.get_param_value("q");
        }
        if (req.has_param("service")) {
            params.service = req.get_param_value("service");
        }
        if (req.has_param("level")) {
            params.level = LogEntry::normalize_level(req.get_param_value("level"));
        }
        if (req.has_param("from")) {
            try {
                params.from_ts = std::stoll(req.get_param_value("from"));
            } catch (...) {}
        }
        if (req.has_param("to")) {
            try {
                params.to_ts = std::stoll(req.get_param_value("to"));
            } catch (...) {}
        }
        if (req.has_param("limit")) {
            try {
                size_t l = std::stoull(req.get_param_value("limit"));
                params.limit = std::clamp<size_t>(l, 1, 1000);
            } catch (...) {}
        }

        size_t requested_limit = params.limit;
        LogSqlParser qparser(params.query);
        if (qparser.has_pipe() && (req.has_param("local") || peers_.empty())) {
            nlohmann::json response = storage_->aggregate(params, qparser);
            if (audit_ledger_) {
                size_t matched = response.value("total_matched", static_cast<size_t>(0));
                audit_ledger_->record_event(get_client_ip(req), "SEARCH", "q=" + params.query + " service=" + params.service + " matched=" + std::to_string(matched));
            }
            res.status = 200;
            res.set_content(response.dump(), "application/json");
            return;
        }
        if (qparser.has_pipe()) {
            params.limit = 10000;
        }

        SearchResult search_result = storage_->search(params);

        std::vector<LogEntry> merged_logs = std::move(search_result.logs);
        size_t total_scanned = search_result.total_scanned_chunks;
        size_t matched_chunks = search_result.matched_chunks;
        size_t total_matched = search_result.total_matched;

        if (!req.has_param("local") && !peers_.empty()) {
            std::string qs = req.target;
            qs += (qs.find('?') == std::string::npos) ? "?local=1" : "&local=1";
            std::vector<std::future<nlohmann::json>> futs;
            for (const auto& p : peers_) {
                futs.push_back(std::async(std::launch::async, [this, p, qs, &req]() {
                    return query_peer_json(p, qs, req);
                }));
            }
            for (auto& f : futs) {
                auto pj = f.get();
                if (!pj.is_object()) continue;
                total_scanned += pj.value("total_scanned_chunks", static_cast<size_t>(0));
                matched_chunks += pj.value("matched_chunks", static_cast<size_t>(0));
                total_matched += pj.value("total_matched", static_cast<size_t>(0));
                if (pj.contains("logs") && pj["logs"].is_array()) {
                    for (const auto& item : pj["logs"]) {
                        merged_logs.push_back(LogEntry::from_json(item));
                    }
                }
            }
            std::sort(merged_logs.begin(), merged_logs.end(), [](const LogEntry& a, const LogEntry& b) {
                return a.timestamp > b.timestamp;
            });
            if (!qparser.has_pipe() && merged_logs.size() > requested_limit) {
                merged_logs.resize(requested_limit);
            }
        }

        nlohmann::json aggregations_json = nlohmann::json::array();
        if (qparser.has_pipe()) {
            const auto& pipe = qparser.pipe();
            struct AggGroup {
                size_t count = 0;
                double sum = 0.0;
                size_t metric_count = 0;
                siftlog::query::TDigest digest{100.0};
            };
            std::unordered_map<std::string, AggGroup> groups;

            for (const auto& log : merged_logs) {
                std::string k;
                if (pipe.group_by == "service" || pipe.group_by == "app") k = log.service;
                else if (pipe.group_by == "level" || pipe.group_by == "lvl") k = log.level;
                else if (pipe.group_by == "trace_id") k = log.trace_id.empty() ? "(none)" : log.trace_id;
                else k = log.message;

                if (pipe.kind == PipeSpec::Kind::RATE) {
                    int64_t bucket_ms = (log.timestamp / pipe.rate_window_ms) * pipe.rate_window_ms;
                    k += " @" + std::to_string(bucket_ms);
                }

                auto& grp = groups[k];
                grp.count += log.repeat_count;

                if (!pipe.metric_field.empty()) {
                    auto val = siftlog::query::extract_numeric_field(log.message, pipe.metric_field);
                    if (!val && !log.raw_json.empty()) {
                        val = siftlog::query::extract_numeric_field(log.raw_json, pipe.metric_field);
                    }
                    if (val) {
                        grp.sum += *val;
                        grp.metric_count++;
                        grp.digest.add(*val);
                    }
                }
            }

            std::vector<std::pair<std::string, AggGroup>> sorted;
            sorted.reserve(groups.size());
            for (auto& kv : groups) {
                sorted.emplace_back(kv.first, std::move(kv.second));
            }
            std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
                return a.second.count > b.second.count;
            });
            size_t max_rows = (pipe.kind == PipeSpec::Kind::TOP) ? pipe.top_n : 100;
            if (sorted.size() > max_rows) sorted.resize(max_rows);
            for (auto& [k, grp] : sorted) {
                nlohmann::json row = {{"key", k}, {"count", grp.count}};
                if (pipe.kind == PipeSpec::Kind::RATE) {
                    double sec = static_cast<double>(pipe.rate_window_ms) / 1000.0;
                    row["rate_per_sec"] = std::round((static_cast<double>(grp.count) / sec) * 100.0) / 100.0;
                }
                if (grp.metric_count > 0) {
                    row["avg"] = std::round((grp.sum / static_cast<double>(grp.metric_count)) * 100.0) / 100.0;
                    row["p50"] = std::round(grp.digest.quantile(0.50) * 100.0) / 100.0;
                    row["p95"] = std::round(grp.digest.quantile(0.95) * 100.0) / 100.0;
                    row["p99"] = std::round(grp.digest.quantile(0.99) * 100.0) / 100.0;
                }
                aggregations_json.push_back(std::move(row));
            }
            if (merged_logs.size() > requested_limit) {
                merged_logs.resize(requested_limit);
            }
        }

        nlohmann::json logs_json = nlohmann::json::array();
        for (const auto& log : merged_logs) {
            logs_json.push_back(log.to_json());
        }

        nlohmann::json response = {
            {"total_scanned_chunks", total_scanned},
            {"matched_chunks", matched_chunks},
            {"total_matched", total_matched},
            {"duration_ms", search_result.duration_ms},
            {"logs", logs_json}
        };
        if (qparser.has_pipe()) {
            std::string pkind = (qparser.pipe().kind == PipeSpec::Kind::TOP) ? "top" :
                                (qparser.pipe().kind == PipeSpec::Kind::RATE ? "rate" : "stats");
            response["pipe"] = {
                {"kind", pkind},
                {"group_by", qparser.pipe().group_by},
                {"metric_field", qparser.pipe().metric_field}
            };
            response["aggregations"] = aggregations_json;
        }

        if (audit_ledger_) {
            audit_ledger_->record_event(get_client_ip(req), "SEARCH", "q=" + params.query + " service=" + params.service + " matched=" + std::to_string(search_result.total_matched));
        }

        res.status = 200;
        res.set_content(response.dump(), "application/json");
    });

    // Histogram Timeline API
    svr_.Get("/api/v1/histogram", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Cache-Control", "no-cache");

        SearchParams params;
        std::string req_tenant = get_tenant(req);
        if (req_tenant != "default") params.tenant = req_tenant;
        if (req.has_param("q")) params.query = req.get_param_value("q");
        if (req.has_param("service")) params.service = req.get_param_value("service");
        if (req.has_param("level")) params.level = LogEntry::normalize_level(req.get_param_value("level"));
        if (req.has_param("from")) {
            try { params.from_ts = std::stoll(req.get_param_value("from")); } catch (...) {}
        }
        if (req.has_param("to")) {
            try { params.to_ts = std::stoll(req.get_param_value("to")); } catch (...) {}
        }

        int64_t step_seconds = 0;
        if (req.has_param("step")) {
            try { step_seconds = std::stoll(req.get_param_value("step")); } catch (...) {}
        }

        HistogramResult hist = storage_->get_histogram(params, step_seconds);

        nlohmann::json buckets_json = nlohmann::json::array();
        for (const auto& b : hist.buckets) {
            buckets_json.push_back(b.to_json());
        }

        nlohmann::json response = {
            {"step_seconds", hist.step_seconds},
            {"duration_ms", hist.duration_ms},
            {"buckets", buckets_json}
        };

        res.status = 200;
        res.set_content(response.dump(), "application/json");
    });

    // Server Stats API
    svr_.Get("/api/v1/stats", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Cache-Control", "no-cache");

        auto now = std::chrono::steady_clock::now();
        int64_t uptime_sec = std::chrono::duration_cast<std::chrono::seconds>(now - start_time_).count();

        StorageStats stats = storage_->get_stats();
        std::set<std::string> merged_services(stats.known_services.begin(), stats.known_services.end());
        size_t total_ingested = stats.total_logs_ingested;
        size_t total_chunks = stats.total_chunks_on_disk;
        size_t bytes_comp = stats.disk_bytes_compressed;
        size_t bytes_uncomp = stats.disk_bytes_uncompressed;
        size_t saved_events = storage_->get_noise_filter() ? storage_->get_noise_filter()->get_saved_events() : 0;

        if (!req.has_param("local") && !peers_.empty()) {
            std::vector<std::future<nlohmann::json>> futs;
            for (const auto& p : peers_) {
                futs.push_back(std::async(std::launch::async, [this, p, &req]() {
                    return query_peer_json(p, "/api/v1/stats?local=1", req);
                }));
            }
            for (auto& f : futs) {
                auto pj = f.get();
                if (!pj.is_object()) continue;
                total_ingested += pj.value("total_logs_ingested", static_cast<size_t>(0));
                total_chunks += pj.value("total_chunks_on_disk", static_cast<size_t>(0));
                bytes_comp += pj.value("disk_bytes_compressed", static_cast<size_t>(0));
                bytes_uncomp += pj.value("disk_bytes_uncompressed", static_cast<size_t>(0));
                saved_events += pj.value("finops_saved_events", static_cast<size_t>(0));
                if (pj.contains("services") && pj["services"].is_array()) {
                    for (const auto& s : pj["services"]) {
                        if (s.is_string()) merged_services.insert(s.get<std::string>());
                    }
                }
            }
        }

        double ratio = 1.0;
        if (bytes_comp > 0) {
            ratio = static_cast<double>(bytes_uncomp) / static_cast<double>(bytes_comp);
        }

        std::ostringstream ratio_ss;
        ratio_ss << std::fixed << std::setprecision(1) << ratio << "x";

        nlohmann::json alerts_json = nlohmann::json::array();
        for (const auto& alert : alert_manager_->get_recent_alerts()) {
            alerts_json.push_back(alert.to_json());
        }

        nlohmann::json response = {
            {"uptime_seconds", uptime_sec},
            {"cluster_nodes", 1 + peers_.size()},
            {"total_logs_ingested", total_ingested},
            {"total_chunks_on_disk", total_chunks},
            {"disk_bytes_compressed", bytes_comp},
            {"disk_bytes_uncompressed", bytes_uncomp},
            {"cache_used_bytes", stats.cache_used_bytes},
            {"cache_budget_bytes", stats.cache_budget_bytes},
            {"compression_ratio", ratio_ss.str()},
            {"services", std::vector<std::string>(merged_services.begin(), merged_services.end())},
            {"pii_masking", pii_masker_ ? pii_masker_->is_enabled() : false},
            {"noise_filter_enabled", storage_->get_noise_filter() ? storage_->get_noise_filter()->is_enabled() : false},
            {"finops_saved_events", saved_events},
            {"enterprise_plan", license_.plan},
            {"license_active", license_.is_active()},
            {"recent_alerts", alerts_json}
        };

        res.status = 200;
        res.set_content(response.dump(), "application/json");
    });

    // Analytics & Aggregations API (per-service breakdown, error rates, top errors)
    svr_.Get("/api/v1/analytics", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Cache-Control", "no-cache");

        int64_t from_ts = 0, to_ts = 0;
        if (req.has_param("from")) { try { from_ts = std::stoll(req.get_param_value("from")); } catch (...) {} }
        if (req.has_param("to")) { try { to_ts = std::stoll(req.get_param_value("to")); } catch (...) {} }

        std::string req_tenant = get_tenant(req);
        AnalyticsResult ar = storage_->get_analytics(from_ts, to_ts, req_tenant == "default" ? "" : req_tenant);
        std::unordered_map<std::string, size_t> svc_totals = ar.service_totals;
        std::unordered_map<std::string, size_t> lvl_totals = ar.level_totals;
        std::unordered_map<std::string, size_t> err_map;
        for (const auto& [msg, cnt] : ar.top_errors) err_map[msg] += cnt;
        size_t total_logs = ar.total_logs;
        size_t total_errors = ar.total_errors;
        size_t total_warns = ar.total_warns;

        if (!req.has_param("local") && !peers_.empty()) {
            std::string qs = req.target;
            qs += (qs.find('?') == std::string::npos) ? "?local=1" : "&local=1";
            std::vector<std::future<nlohmann::json>> futs;
            for (const auto& p : peers_) {
                futs.push_back(std::async(std::launch::async, [this, p, qs, &req]() {
                    return query_peer_json(p, qs, req);
                }));
            }
            for (auto& f : futs) {
                auto pj = f.get();
                if (!pj.is_object()) continue;
                total_logs += pj.value("total_logs", static_cast<size_t>(0));
                total_errors += pj.value("total_errors", static_cast<size_t>(0));
                total_warns += pj.value("total_warns", static_cast<size_t>(0));
                if (pj.contains("services") && pj["services"].is_array()) {
                    for (const auto& item : pj["services"]) {
                        svc_totals[item.value("service", "unknown")] += item.value("count", static_cast<size_t>(0));
                    }
                }
                if (pj.contains("levels") && pj["levels"].is_object()) {
                    for (auto& [k, v] : pj["levels"].items()) {
                        lvl_totals[k] += v.get<size_t>();
                    }
                }
                if (pj.contains("top_errors") && pj["top_errors"].is_array()) {
                    for (const auto& item : pj["top_errors"]) {
                        err_map[item.value("message", "")] += item.value("count", static_cast<size_t>(0));
                    }
                }
            }
        }

        std::vector<std::pair<std::string, size_t>> svcs_sorted(svc_totals.begin(), svc_totals.end());
        std::sort(svcs_sorted.begin(), svcs_sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        nlohmann::json svcs_json = nlohmann::json::array();
        for (const auto& [s, c] : svcs_sorted) {
            double share = total_logs > 0 ? (static_cast<double>(c) * 100.0 / static_cast<double>(total_logs)) : 0.0;
            svcs_json.push_back({{"service", s}, {"count", c}, {"share_pct", std::round(share * 10.0) / 10.0}});
        }

        std::vector<std::pair<std::string, size_t>> errs_sorted(err_map.begin(), err_map.end());
        std::sort(errs_sorted.begin(), errs_sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        if (errs_sorted.size() > 10) errs_sorted.resize(10);
        nlohmann::json errs_json = nlohmann::json::array();
        for (const auto& [m, c] : errs_sorted) {
            errs_json.push_back({{"message", m}, {"count", c}});
        }

        double err_rate = total_logs > 0 ? (static_cast<double>(total_errors) * 100.0 / static_cast<double>(total_logs)) : 0.0;
        nlohmann::json resp = {
            {"total_logs", total_logs},
            {"total_errors", total_errors},
            {"total_warns", total_warns},
            {"error_rate_pct", std::round(err_rate * 100.0) / 100.0},
            {"duration_ms", ar.duration_ms},
            {"levels", lvl_totals},
            {"services", svcs_json},
            {"top_errors", errs_json}
        };
        res.status = 200;
        res.set_content(resp.dump(), "application/json");
    });

    // Prometheus Metrics Exposition Endpoint
    svr_.Get("/metrics", [this](const httplib::Request&, httplib::Response& res) {
        StorageStats stats = storage_->get_stats();
        AnalyticsResult ar = storage_->get_analytics();
        double ratio = stats.disk_bytes_compressed > 0
            ? static_cast<double>(stats.disk_bytes_uncompressed) / static_cast<double>(stats.disk_bytes_compressed)
            : 1.0;

        std::ostringstream out;
        out << "# HELP siftlog_logs_ingested_total Total log entries ingested\n"
            << "# TYPE siftlog_logs_ingested_total counter\n"
            << "siftlog_logs_ingested_total " << stats.total_logs_ingested << "\n"
            << "# HELP siftlog_chunks_total Total compressed chunks on disk\n"
            << "# TYPE siftlog_chunks_total gauge\n"
            << "siftlog_chunks_total " << stats.total_chunks_on_disk << "\n"
            << "# HELP siftlog_disk_bytes_compressed Compressed bytes stored on disk\n"
            << "# TYPE siftlog_disk_bytes_compressed gauge\n"
            << "siftlog_disk_bytes_compressed " << stats.disk_bytes_compressed << "\n"
            << "# HELP siftlog_cache_used_bytes Hot LRU RAM cache bytes used\n"
            << "# TYPE siftlog_cache_used_bytes gauge\n"
            << "siftlog_cache_used_bytes " << stats.cache_used_bytes << "\n"
            << "# HELP siftlog_compression_ratio Zstandard compression ratio\n"
            << "# TYPE siftlog_compression_ratio gauge\n"
            << "siftlog_compression_ratio " << std::fixed << std::setprecision(2) << ratio << "\n"
            << "# HELP siftlog_errors_total Total ERROR/FATAL log entries\n"
            << "# TYPE siftlog_errors_total counter\n"
            << "siftlog_errors_total " << ar.total_errors << "\n"
            << "# HELP siftlog_service_logs_total Total log entries per service\n"
            << "# TYPE siftlog_service_logs_total counter\n";
        for (const auto& [svc, cnt] : ar.service_totals) {
            out << "siftlog_service_logs_total{service=\"" << svc << "\"} " << cnt << "\n";
        }
        res.status = 200;
        res.set_content(out.str(), "text/plain; version=0.0.4; charset=utf-8");
    });

    // Enterprise: License Info
    svr_.Get("/api/v1/enterprise/license", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Cache-Control", "no-cache");
        nlohmann::json resp = {
            {"plan", license_.plan},
            {"customer", license_.customer.empty() ? "Community Edition" : license_.customer},
            {"is_active", license_.is_active()},
            {"expires_at_ms", license_.expires_ms},
            {"features", {
                {"finops_dedup", license_.has_feature("finops_dedup")},
                {"rca", license_.has_feature("rca")},
                {"waterfall", license_.has_feature("waterfall")},
                {"audit_ledger", license_.has_feature("audit_ledger")},
                {"updater", license_.has_feature("updater")}
            }}
        };
        res.status = 200;
        res.set_content(resp.dump(), "application/json");
    });

    // Enterprise: Check Updates
    svr_.Get("/api/v1/enterprise/updates", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Cache-Control", "no-cache");
        if (!updater_) {
            res.status = 200;
            res.set_content(R"({"update_available":false,"message":"Updater not configured"})", "application/json");
            return;
        }
        auto check = updater_->check_update(license_.raw_token);
        res.status = 200;
        res.set_content(check.to_json().dump(), "application/json");
    });

    // Enterprise: Apply Update
    svr_.Post("/api/v1/enterprise/updates/apply", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        if (!updater_) {
            res.status = 400;
            res.set_content(R"({"error":"Updater not configured"})", "application/json");
            return;
        }
        std::string err;
        std::string url;
        try {
            auto j = nlohmann::json::parse(req.body);
            if (j.contains("download_url") && j["download_url"].is_string()) {
                url = j["download_url"].get<std::string>();
            }
        } catch (...) {}

        if (url.empty()) {
            auto check = updater_->check_update(license_.raw_token);
            url = check.download_url;
        }

        bool ok = updater_->apply_update(url, err);
        nlohmann::json resp = {
            {"success", ok},
            {"error", err}
        };
        res.status = ok ? 200 : 500;
        res.set_content(resp.dump(), "application/json");
    });

    // Audit Log (open to all users)
    svr_.Get("/api/v1/enterprise/audit", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res, siftlog::security::Perm::AUDIT)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Cache-Control", "no-cache");

        nlohmann::json arr = nlohmann::json::array();
        if (audit_ledger_) {
            for (const auto& ev : audit_ledger_->get_recent_events(50)) {
                arr.push_back(ev.to_json());
            }
        }
        res.status = 200;
        res.set_content(nlohmann::json{{"audit_events", arr}}.dump(), "application/json");
    });

    // Root Cause Analysis (RCA) Incident API (open to all users)
    svr_.Get("/api/v1/enterprise/incident/rca", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res, siftlog::security::Perm::READ)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Cache-Control", "no-cache");

        IncidentAnalysis incident;
        if (storage_->get_rca_engine()) {
            incident = storage_->get_rca_engine()->get_current_incident();
        }

        res.status = 200;
        res.set_content(incident.to_json().dump(), "application/json");
    });

    // Export NDJSON API (Zero Data Lock-in)
    svr_.Get("/api/v1/export", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res, siftlog::security::Perm::READ)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        std::ostringstream oss;
        storage_->export_ndjson(oss, get_tenant(req) == "default" ? "" : get_tenant(req));
        res.status = 200;
        res.set_content(oss.str(), "application/x-ndjson");
    });

    // Raft Consensus Status & RPC Endpoints
    svr_.Get("/api/v1/cluster/status", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res, siftlog::security::Perm::READ)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        nlohmann::json resp = raft_ ? raft_->status() : nlohmann::json{{"role", "LEADER"}, {"peers_count", peers_.size()}};
        res.status = 200;
        res.set_content(resp.dump(), "application/json");
    });

    svr_.Post("/internal/raft/vote", [this](const httplib::Request& req, httplib::Response& res) {
        if (!raft_) { res.status = 404; return; }
        try {
            auto j = nlohmann::json::parse(req.body);
            auto resp = raft_->on_request_vote(
                j.value("term", uint64_t(0)),
                j.value("candidate_id", uint32_t(0)),
                j.value("last_log_index", uint64_t(0)),
                j.value("last_log_term", uint64_t(0)));
            res.status = 200;
            res.set_content(resp.dump(), "application/json");
        } catch (...) { res.status = 400; }
    });

    svr_.Post("/internal/raft/append", [this](const httplib::Request& req, httplib::Response& res) {
        if (!raft_) { res.status = 404; return; }
        try {
            auto j = nlohmann::json::parse(req.body);
            std::vector<siftlog::cluster::RaftLogEntry> ents;
            if (j.contains("entries") && j["entries"].is_array()) {
                for (const auto& e : j["entries"]) {
                    ents.push_back({e.value("term", uint64_t(0)), e.value("index", uint64_t(0)), e.value("command", "")});
                }
            }
            auto resp = raft_->on_append_entries(
                j.value("term", uint64_t(0)),
                j.value("leader_id", uint32_t(0)),
                j.value("prev_log_index", uint64_t(0)),
                j.value("prev_log_term", uint64_t(0)),
                j.value("leader_commit", uint64_t(0)),
                ents);
            res.status = 200;
            res.set_content(resp.dump(), "application/json");
        } catch (...) { res.status = 400; }
    });

    // Distributed Trace Stitching & Waterfall API (open to all users)
    svr_.Get("/api/v1/trace", [this](const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res, siftlog::security::Perm::TRACE)) return;
        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Cache-Control", "no-cache");

        if (!req.has_param("trace_id") || req.get_param_value("trace_id").empty()) {
            res.status = 400;
            res.set_content(R"({"error":"missing trace_id parameter"})", "application/json");
            return;
        }

        std::string trace_id = req.get_param_value("trace_id");
        std::string req_tenant = get_tenant(req);
        std::vector<LogEntry> logs = storage_->get_trace(trace_id, req_tenant == "default" ? "" : req_tenant);

        if (!req.has_param("local") && !peers_.empty()) {
            std::string qs = req.target;
            qs += (qs.find('?') == std::string::npos) ? "?local=1" : "&local=1";
            std::vector<std::future<nlohmann::json>> futs;
            for (const auto& p : peers_) {
                futs.push_back(std::async(std::launch::async, [this, p, qs, &req]() {
                    return query_peer_json(p, qs, req);
                }));
            }
            for (auto& f : futs) {
                auto pj = f.get();
                if (!pj.is_object() || !pj.contains("spans") || !pj["spans"].is_array()) continue;
                for (const auto& sp : pj["spans"]) {
                    LogEntry e;
                    e.service = sp.value("service", "default");
                    e.level = sp.value("level", "INFO");
                    e.message = sp.value("message", "");
                    e.timestamp = sp.value("timestamp_ms", static_cast<int64_t>(0));
                    e.repeat_count = sp.value("repeat_count", static_cast<size_t>(1));
                    e.trace_id = trace_id;
                    logs.push_back(std::move(e));
                }
            }
            std::sort(logs.begin(), logs.end(), [](const LogEntry& a, const LogEntry& b) {
                return a.timestamp < b.timestamp;
            });
        }

        int64_t start_ms = logs.empty() ? 0 : logs.front().timestamp;
        int64_t end_ms = logs.empty() ? 0 : logs.back().timestamp;
        int64_t total_duration = std::max<int64_t>(1, end_ms - start_ms);

        nlohmann::json spans = nlohmann::json::array();
        for (size_t i = 0; i < logs.size(); ++i) {
            const auto& entry = logs[i];
            int64_t offset = entry.timestamp - start_ms;
            int64_t dur = 1;
            if (i + 1 < logs.size()) {
                dur = std::max<int64_t>(1, logs[i + 1].timestamp - entry.timestamp);
            }
            spans.push_back({
                {"service", entry.service},
                {"level", entry.level},
                {"message", entry.message},
                {"timestamp_ms", entry.timestamp},
                {"offset_ms", offset},
                {"duration_ms", dur},
                {"repeat_count", entry.repeat_count}
            });
        }

        nlohmann::json resp = {
            {"trace_id", trace_id},
            {"spans_count", logs.size()},
            {"start_time_ms", start_ms},
            {"end_time_ms", end_ms},
            {"total_duration_ms", total_duration},
            {"spans", spans}
        };

        if (audit_ledger_) {
            audit_ledger_->record_event(get_client_ip(req), "TRACE_VIEW", "trace_id=" + trace_id + " spans=" + std::to_string(logs.size()));
        }

        res.status = 200;
        res.set_content(resp.dump(), "application/json");
    });
}

void ApiServer::start() {
    std::cout << "[server] listening on " << host_ << ":" << port_ << std::endl;
    if (!auth_user_.empty()) {
        std::cout << "[server] basic auth: enabled (user: " << auth_user_ << ")" << std::endl;
    }
    if (pii_masker_ && pii_masker_->is_enabled()) {
        std::cout << "[server] pii & secret masking: enabled" << std::endl;
    }
    if (license_.valid) {
        std::cout << "[server] enterprise plan: " << license_.plan << " (customer: " << license_.customer << ")" << std::endl;
    }
    svr_.listen(host_, port_);
}

void ApiServer::stop() {
    svr_.stop();
}
