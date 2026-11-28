#pragma once

#include "bloom_filter.hpp"
#include <string>
#include <vector>
#include <unordered_set>
#include <unordered_map>
#include <cstdint>
#include <nlohmann/json.hpp>

struct ChunkMeta {
    std::string id;
    std::string chunk_file_path;
    std::string meta_file_path;
    int64_t min_ts = 0;
    int64_t max_ts = 0;
    size_t count = 0;
    std::unordered_set<std::string> services;
    std::unordered_set<std::string> levels;
    std::unordered_set<std::string> tenants;
    std::unordered_map<std::string, size_t> service_counts;
    std::unordered_map<std::string, size_t> level_counts;
    size_t uncompressed_bytes = 0;
    size_t compressed_bytes = 0;
    bool has_bloom = false;
    BloomFilter bloom;

    bool can_skip(int64_t from_ts, int64_t to_ts, const std::string& service_filter, const std::string& level_filter, const std::string& tenant_filter = "") const noexcept {
        if (from_ts > 0 && max_ts < from_ts) return true;
        if (to_ts > 0 && min_ts > to_ts) return true;
        if (!service_filter.empty() && services.find(service_filter) == services.end()) return true;
        if (!level_filter.empty() && levels.find(level_filter) == levels.end()) return true;
        if (!tenant_filter.empty() && tenant_filter != "*" && !tenants.empty() && tenants.find(tenant_filter) == tenants.end()) return true;
        return false;
    }

    bool can_skip_terms(const std::vector<std::string>& required_terms) const noexcept {
        if (!has_bloom || required_terms.empty()) return false;
        for (const auto& term : required_terms) {
            if (!bloom.might_contain_text(term)) {
                return true;
            }
        }
        return false;
    }

    nlohmann::json to_json() const {
        nlohmann::json j{
            {"id", id},
            {"chunk_file", chunk_file_path},
            {"min_ts", min_ts},
            {"max_ts", max_ts},
            {"count", count},
            {"services", std::vector<std::string>(services.begin(), services.end())},
            {"levels", std::vector<std::string>(levels.begin(), levels.end())},
            {"tenants", std::vector<std::string>(tenants.begin(), tenants.end())},
            {"service_counts", service_counts},
            {"level_counts", level_counts},
            {"uncompressed_bytes", uncompressed_bytes},
            {"compressed_bytes", compressed_bytes}
        };
        if (has_bloom) {
            j["bloom"] = bloom.to_hex();
        }
        return j;
    }

    static ChunkMeta from_json(const nlohmann::json& j, const std::string& meta_path) {
        ChunkMeta m;
        m.id = j.value("id", "");
        m.chunk_file_path = j.value("chunk_file", "");
        m.meta_file_path = meta_path;
        m.min_ts = j.value("min_ts", static_cast<int64_t>(0));
        m.max_ts = j.value("max_ts", static_cast<int64_t>(0));
        m.count = j.value("count", static_cast<size_t>(0));
        m.uncompressed_bytes = j.value("uncompressed_bytes", static_cast<size_t>(0));
        m.compressed_bytes = j.value("compressed_bytes", static_cast<size_t>(0));
        if (j.contains("services") && j["services"].is_array()) {
            for (const auto& s : j["services"]) {
                m.services.insert(s.get<std::string>());
            }
        }
        if (j.contains("levels") && j["levels"].is_array()) {
            for (const auto& l : j["levels"]) {
                m.levels.insert(l.get<std::string>());
            }
        }
        if (j.contains("tenants") && j["tenants"].is_array()) {
            for (const auto& t : j["tenants"]) {
                m.tenants.insert(t.get<std::string>());
            }
        }
        if (j.contains("service_counts") && j["service_counts"].is_object()) {
            for (auto& [k, v] : j["service_counts"].items()) {
                if (v.is_number_unsigned()) m.service_counts[k] = v.get<size_t>();
            }
        }
        if (j.contains("level_counts") && j["level_counts"].is_object()) {
            for (auto& [k, v] : j["level_counts"].items()) {
                if (v.is_number_unsigned()) m.level_counts[k] = v.get<size_t>();
            }
        }
        if (j.contains("bloom") && j["bloom"].is_string()) {
            m.has_bloom = m.bloom.from_hex(j["bloom"].get<std::string>());
        }
        return m;
    }
};
