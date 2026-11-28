#pragma once

#include <string>
#include <cstdint>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <nlohmann/json.hpp>

struct LogEntry {
    int64_t timestamp = 0;
    std::string level = "INFO";
    std::string service = "default";
    std::string message;
    std::string raw_json;
    std::string trace_id;
    std::string tenant = "default";
    size_t repeat_count = 1;

    static int64_t now_ms() noexcept {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }

    static std::string normalize_level(std::string lvl) {
        std::transform(lvl.begin(), lvl.end(), lvl.begin(), [](unsigned char c) {
            return static_cast<char>(std::toupper(c));
        });
        return lvl.empty() ? "INFO" : lvl;
    }

    static bool from_ndjson_fast(std::string_view line, LogEntry& entry) noexcept {
        // Fast zero-DOM parser for flat JSON log lines without nested objects/escapes
        if (line.size() < 2 || line.front() != '{' || line.back() != '}') return false;
        if (line.find('\\') != std::string_view::npos) return false;
        if (line.find('{', 1) != std::string_view::npos) return false;

        entry = LogEntry{};
        size_t i = 1;
        const size_t n = line.size() - 1;
        auto skip_ws = [&]() {
            while (i < n && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) ++i;
        };
        auto read_str = [&](std::string_view& out) -> bool {
            if (i >= n || line[i] != '"') return false;
            size_t s = ++i;
            while (i < n && line[i] != '"') ++i;
            if (i >= n) return false;
            out = line.substr(s, i - s);
            ++i;
            return true;
        };

        while (i < n) {
            skip_ws();
            if (i < n && line[i] == ',') { ++i; skip_ws(); }
            if (i >= n) break;
            std::string_view key;
            if (!read_str(key)) return false;
            skip_ws();
            if (i >= n || line[i] != ':') return false;
            ++i;
            skip_ws();
            if (i >= n) return false;

            std::string_view val_sv;
            bool is_str = false;
            if (line[i] == '"') {
                if (!read_str(val_sv)) return false;
                is_str = true;
            } else {
                size_t s = i;
                while (i < n && line[i] != ',' && line[i] != '}') ++i;
                val_sv = line.substr(s, i - s);
                while (!val_sv.empty() && val_sv.back() == ' ') val_sv.remove_suffix(1);
            }

            if (key == "timestamp" || key == "time" || key == "@timestamp") {
                int64_t ts = 0;
                bool ok = !val_sv.empty();
                for (char c : val_sv) {
                    if (c < '0' || c > '9') { ok = false; break; }
                    ts = ts * 10 + (c - '0');
                }
                if (ok && ts > 0) {
                    if (ts < 10000000000LL) ts *= 1000LL;
                    entry.timestamp = ts;
                } else {
                    return false;
                }
            } else if (is_str && (key == "service" || key == "app")) {
                entry.service.assign(val_sv);
            } else if (is_str && (key == "level" || key == "lvl" || key == "severity")) {
                entry.level = normalize_level(std::string(val_sv));
            } else if (is_str && (key == "message" || key == "msg" || key == "log")) {
                entry.message.assign(val_sv);
            } else if (is_str && (key == "trace_id" || key == "traceId" || key == "request_id" || key == "requestId")) {
                entry.trace_id.assign(val_sv);
            } else if (is_str && key == "tenant") {
                if (!val_sv.empty()) entry.tenant.assign(val_sv);
            } else if (!is_str && key == "repeat_count") {
                size_t rc = 0;
                for (char c : val_sv) {
                    if (c >= '0' && c <= '9') rc = rc * 10 + static_cast<size_t>(c - '0');
                }
                if (rc > 0) entry.repeat_count = rc;
            }
        }
        if (entry.timestamp <= 0) entry.timestamp = now_ms();
        if (entry.message.empty()) entry.message.assign(line);
        entry.raw_json.assign(line);
        return true;
    }

    static LogEntry from_json(const nlohmann::json& j) {
        LogEntry entry;

        // 1. Timestamp extraction (supports ms, s, float seconds, ISO strings)
        if (j.contains("timestamp")) {
            if (j["timestamp"].is_number_integer()) {
                entry.timestamp = j["timestamp"].get<int64_t>();
                // If timestamp looks like seconds (< 10000000000), convert to ms
                if (entry.timestamp > 0 && entry.timestamp < 10000000000LL) {
                    entry.timestamp *= 1000LL;
                }
            } else if (j["timestamp"].is_number_float()) {
                entry.timestamp = static_cast<int64_t>(j["timestamp"].get<double>() * 1000.0);
            } else if (j["timestamp"].is_string()) {
                try {
                    entry.timestamp = std::stoll(j["timestamp"].get<std::string>());
                    if (entry.timestamp > 0 && entry.timestamp < 10000000000LL) {
                        entry.timestamp *= 1000LL;
                    }
                } catch (...) {
                    entry.timestamp = now_ms();
                }
            }
        } else if (j.contains("time")) {
            if (j["time"].is_number_integer()) {
                entry.timestamp = j["time"].get<int64_t>();
                if (entry.timestamp > 0 && entry.timestamp < 10000000000LL) {
                    entry.timestamp *= 1000LL;
                }
            } else if (j["time"].is_number_float()) {
                entry.timestamp = static_cast<int64_t>(j["time"].get<double>() * 1000.0);
            }
        } else if (j.contains("date")) { // Fluent Bit date field
            if (j["date"].is_number_float()) {
                entry.timestamp = static_cast<int64_t>(j["date"].get<double>() * 1000.0);
            } else if (j["date"].is_number_integer()) {
                entry.timestamp = j["date"].get<int64_t>();
                if (entry.timestamp > 0 && entry.timestamp < 10000000000LL) {
                    entry.timestamp *= 1000LL;
                }
            }
        } else if (j.contains("@timestamp") && j["@timestamp"].is_number_integer()) {
            entry.timestamp = j["@timestamp"].get<int64_t>();
        }

        if (entry.timestamp <= 0) {
            entry.timestamp = now_ms();
        }

        // 2. Level extraction
        if (j.contains("level") && j["level"].is_string()) {
            entry.level = normalize_level(j["level"].get<std::string>());
        } else if (j.contains("lvl") && j["lvl"].is_string()) {
            entry.level = normalize_level(j["lvl"].get<std::string>());
        } else if (j.contains("severity") && j["severity"].is_string()) {
            entry.level = normalize_level(j["severity"].get<std::string>());
        } else if (j.contains("stream") && j["stream"].is_string()) {
            // Docker / k8s stream detection
            std::string st = j["stream"].get<std::string>();
            entry.level = (st == "stderr") ? "ERROR" : "INFO";
        }

        // 3. Service / Application extraction (Kubernetes, Docker, Vector, Fluent Bit)
        if (j.contains("service") && j["service"].is_string()) {
            entry.service = j["service"].get<std::string>();
        } else if (j.contains("app") && j["app"].is_string()) {
            entry.service = j["app"].get<std::string>();
        } else if (j.contains("kubernetes") && j["kubernetes"].is_object()) {
            const auto& k = j["kubernetes"];
            if (k.contains("container_name") && k["container_name"].is_string()) {
                entry.service = k["container_name"].get<std::string>();
            } else if (k.contains("pod_name") && k["pod_name"].is_string()) {
                entry.service = k["pod_name"].get<std::string>();
            }
        } else if (j.contains("container_name") && j["container_name"].is_string()) {
            entry.service = j["container_name"].get<std::string>();
        } else if (j.contains("logger") && j["logger"].is_string()) {
            entry.service = j["logger"].get<std::string>();
        } else if (j.contains("tag") && j["tag"].is_string()) {
            entry.service = j["tag"].get<std::string>();
        }

        // 4. Message extraction
        if (j.contains("message") && j["message"].is_string()) {
            entry.message = j["message"].get<std::string>();
        } else if (j.contains("log") && j["log"].is_string()) { // Docker / Fluent Bit log line
            entry.message = j["log"].get<std::string>();
        } else if (j.contains("msg") && j["msg"].is_string()) {
            entry.message = j["msg"].get<std::string>();
        } else if (j.contains("error") && j["error"].is_string()) {
            entry.message = j["error"].get<std::string>();
        } else {
            entry.message = j.dump();
        }

        // 5. Trace / Request ID extraction
        if (j.contains("trace_id") && j["trace_id"].is_string()) {
            entry.trace_id = j["trace_id"].get<std::string>();
        } else if (j.contains("traceId") && j["traceId"].is_string()) {
            entry.trace_id = j["traceId"].get<std::string>();
        } else if (j.contains("request_id") && j["request_id"].is_string()) {
            entry.trace_id = j["request_id"].get<std::string>();
        } else if (j.contains("requestId") && j["requestId"].is_string()) {
            entry.trace_id = j["requestId"].get<std::string>();
        } else if (j.contains("correlation_id") && j["correlation_id"].is_string()) {
            entry.trace_id = j["correlation_id"].get<std::string>();
        }

        // 6. Repeat count & tenant extraction
        if (j.contains("repeat_count") && j["repeat_count"].is_number_integer()) {
            entry.repeat_count = j["repeat_count"].get<size_t>();
        }
        if (j.contains("tenant") && j["tenant"].is_string()) {
            entry.tenant = j["tenant"].get<std::string>();
            if (entry.tenant.empty()) entry.tenant = "default";
        }

        entry.raw_json = j.dump();
        return entry;
    }

    nlohmann::json to_json() const {
        nlohmann::json j = {
            {"timestamp", timestamp},
            {"level", level},
            {"service", service},
            {"message", message},
            {"raw_json", raw_json},
            {"repeat_count", repeat_count}
        };
        if (!trace_id.empty()) {
            j["trace_id"] = trace_id;
        }
        if (tenant != "default" && !tenant.empty()) {
            j["tenant"] = tenant;
        }
        return j;
    }
};
