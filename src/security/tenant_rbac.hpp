#pragma once

#include <cstdint>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <nlohmann/json.hpp>

namespace siftlog::security {

enum class Perm : uint32_t {
    NONE        = 0,
    INGEST      = 1u << 0,
    READ        = 1u << 1,
    TRACE       = 1u << 2,
    ANALYTICS   = 1u << 3,
    AUDIT       = 1u << 4,
    ADMIN       = 1u << 5,
    ALL         = 0x3Fu
};

constexpr bool has_perm(uint32_t mask, Perm req) noexcept {
    return (mask & static_cast<uint32_t>(req)) == static_cast<uint32_t>(req);
}

struct RbacPrincipal {
    std::string subject;
    std::string tenant; // "*" means cross-tenant admin
    uint32_t perm_mask = static_cast<uint32_t>(Perm::ALL);
    std::unordered_set<std::string> allowed_services;
};

class TenantRbacManager {
public:
    bool is_enabled() const noexcept { return enabled_; }

    bool load_file(const std::string& path) {
        if (path.empty()) return false;
        std::ifstream f(path);
        if (!f) return false;
        try {
            nlohmann::json j = nlohmann::json::parse(f);
            std::unique_lock<std::shared_mutex> lock(mu_);
            tokens_.clear();
            if (j.contains("tokens") && j["tokens"].is_array()) {
                for (const auto& item : j["tokens"]) {
                    std::string tok = item.value("token", "");
                    if (tok.empty()) continue;
                    RbacPrincipal p;
                    p.subject = item.value("subject", "token");
                    p.tenant = item.value("tenant", "default");
                    p.perm_mask = parse_roles(item);
                    if (item.contains("services") && item["services"].is_array()) {
                        for (const auto& s : item["services"]) {
                            if (s.is_string()) p.allowed_services.insert(s.get<std::string>());
                        }
                    }
                    tokens_[tok] = std::move(p);
                }
            }
            enabled_ = !tokens_.empty();
            return enabled_;
        } catch (...) {
            return false;
        }
    }

    bool authorize(std::string_view token, std::string_view req_tenant, Perm req_perm, std::string_view req_service = "") const {
        if (!enabled_) return true;
        std::shared_lock<std::shared_mutex> lock(mu_);
        auto it = tokens_.find(std::string(token));
        if (it == tokens_.end()) return false;
        const auto& p = it->second;
        if (p.tenant != "*" && p.tenant != req_tenant) return false;
        if (!has_perm(p.perm_mask, req_perm)) return false;
        if (!req_service.empty() && !p.allowed_services.empty()) {
            return p.allowed_services.count(std::string(req_service)) > 0;
        }
        return true;
    }

private:
    static uint32_t parse_roles(const nlohmann::json& item) {
        uint32_t mask = 0;
        if (item.contains("roles") && item["roles"].is_array()) {
            for (const auto& r : item["roles"]) {
                if (!r.is_string()) continue;
                std::string role = r.get<std::string>();
                if (role == "admin") mask |= static_cast<uint32_t>(Perm::ALL);
                else if (role == "ingest") mask |= static_cast<uint32_t>(Perm::INGEST);
                else if (role == "read") mask |= static_cast<uint32_t>(Perm::READ) | static_cast<uint32_t>(Perm::TRACE) | static_cast<uint32_t>(Perm::ANALYTICS);
                else if (role == "audit") mask |= static_cast<uint32_t>(Perm::AUDIT);
            }
        }
        return mask == 0 ? static_cast<uint32_t>(Perm::ALL) : mask;
    }

    bool enabled_ = false;
    mutable std::shared_mutex mu_;
    std::unordered_map<std::string, RbacPrincipal> tokens_;
};

} // namespace siftlog::security
