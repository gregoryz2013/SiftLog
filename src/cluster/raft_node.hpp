#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

namespace siftlog::cluster {

enum class RaftRole : uint8_t { FOLLOWER, CANDIDATE, LEADER };

struct RaftLogEntry {
    uint64_t term = 0;
    uint64_t index = 0;
    std::string command;
};

class RaftNode {
public:
    RaftNode(uint32_t node_id, std::vector<std::string> peers)
        : node_id_(node_id), peers_(std::move(peers)) {
        log_.push_back(RaftLogEntry{0, 0, ""});
        role_ = peers_.empty() ? RaftRole::LEADER : RaftRole::FOLLOWER;
        if (role_ == RaftRole::LEADER) {
            leader_id_ = node_id_;
            leader_lease_until_ = std::chrono::steady_clock::now() + std::chrono::hours(24 * 365);
        }
        reset_election_deadline();
    }

    nlohmann::json on_request_vote(uint64_t term, uint32_t candidate_id, uint64_t last_idx, uint64_t last_term) {
        std::lock_guard<std::mutex> lock(mu_);
        if (term > current_term_) {
            current_term_ = term;
            role_ = RaftRole::FOLLOWER;
            voted_for_ = 0;
        }
        bool granted = false;
        if (term >= current_term_) {
            const uint64_t my_idx = log_.back().index;
            const uint64_t my_term = log_.back().term;
            const bool log_ok = (last_term > my_term) || (last_term == my_term && last_idx >= my_idx);
            if ((voted_for_ == 0 || voted_for_ == candidate_id) && log_ok) {
                voted_for_ = candidate_id;
                granted = true;
                reset_election_deadline();
            }
        }
        return {{"term", current_term_}, {"vote_granted", granted}};
    }

    nlohmann::json on_append_entries(uint64_t term, uint32_t leader_id, uint64_t prev_idx,
                                     uint64_t prev_term, uint64_t leader_commit,
                                     const std::vector<RaftLogEntry>& entries) {
        std::lock_guard<std::mutex> lock(mu_);
        if (term < current_term_) {
            return {{"term", current_term_}, {"success", false}, {"match_index", 0}};
        }
        if (term > current_term_ || role_ != RaftRole::FOLLOWER) {
            current_term_ = term;
            role_ = RaftRole::FOLLOWER;
            voted_for_ = 0;
        }
        leader_id_ = leader_id;
        reset_election_deadline();

        if (prev_idx >= log_.size() || log_[prev_idx].term != prev_term) {
            return {{"term", current_term_}, {"success", false}, {"match_index", 0}};
        }

        size_t pos = prev_idx + 1;
        for (size_t i = 0; i < entries.size(); ++i) {
            if (pos + i < log_.size()) {
                if (log_[pos + i].term != entries[i].term) {
                    log_.resize(pos + i);
                    log_.push_back(entries[i]);
                }
            } else {
                log_.push_back(entries[i]);
            }
        }
        if (leader_commit > commit_index_) {
            commit_index_ = std::min<uint64_t>(leader_commit, log_.back().index);
        }
        return {{"term", current_term_}, {"success", true}, {"match_index", log_.back().index}};
    }

    static uint32_t route_shard(std::string_view tenant, std::string_view service, uint32_t total_shards) noexcept {
        if (total_shards <= 1) return 0;
        uint64_t h = 14695981039346656037ULL;
        for (char c : tenant) { h ^= static_cast<unsigned char>(c); h *= 1099511628211ULL; }
        h ^= 0xFF;
        for (char c : service) { h ^= static_cast<unsigned char>(c); h *= 1099511628211ULL; }
        return static_cast<uint32_t>(h % total_shards);
    }

    nlohmann::json status() const {
        std::lock_guard<std::mutex> lock(mu_);
        std::string role_str = (role_ == RaftRole::LEADER) ? "LEADER" :
                               (role_ == RaftRole::CANDIDATE ? "CANDIDATE" : "FOLLOWER");
        return {
            {"node_id", node_id_},
            {"role", role_str},
            {"term", current_term_},
            {"leader_id", leader_id_},
            {"commit_index", commit_index_},
            {"quorum_size", ((1 + peers_.size()) / 2) + 1},
            {"peers_count", peers_.size()}
        };
    }

private:
    void reset_election_deadline() {
        thread_local std::mt19937 rng{std::random_device{}()};
        std::uniform_int_distribution<int> dist(150, 300);
        election_deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(dist(rng));
    }

    uint32_t node_id_;
    std::vector<std::string> peers_;
    mutable std::mutex mu_;
    RaftRole role_ = RaftRole::FOLLOWER;
    uint64_t current_term_ = 1;
    uint32_t voted_for_ = 0;
    uint32_t leader_id_ = 0;
    uint64_t commit_index_ = 0;
    std::vector<RaftLogEntry> log_;
    std::chrono::steady_clock::time_point election_deadline_;
    std::chrono::steady_clock::time_point leader_lease_until_;
};

} // namespace siftlog::cluster
