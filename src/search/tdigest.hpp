#pragma once

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace siftlog::query {

class TDigest {
public:
    struct Centroid {
        double mean = 0.0;
        double weight = 0.0;
    };

    explicit TDigest(double compression = 100.0) : compression_(compression) {}

    void add(double x, double w = 1.0) {
        buffer_.push_back({x, w});
        total_weight_ += w;
        if (buffer_.size() >= 1024) compress();
    }

    double quantile(double q) {
        compress();
        if (centroids_.empty()) return 0.0;
        if (centroids_.size() == 1) return centroids_[0].mean;

        const double target = std::clamp(q, 0.0, 1.0) * total_weight_;
        double weight_so_far = 0.0;
        for (size_t i = 0; i < centroids_.size(); ++i) {
            const double half = centroids_[i].weight * 0.5;
            if (weight_so_far + half >= target) {
                if (i == 0) return centroids_[0].mean;
                double prev_mid = weight_so_far - centroids_[i - 1].weight * 0.5;
                double delta = (target - prev_mid) / std::max(1e-9, weight_so_far + half - prev_mid);
                return centroids_[i - 1].mean + delta * (centroids_[i].mean - centroids_[i - 1].mean);
            }
            weight_so_far += centroids_[i].weight;
        }
        return centroids_.back().mean;
    }

private:
    void compress() {
        if (buffer_.empty()) return;
        centroids_.insert(centroids_.end(), buffer_.begin(), buffer_.end());
        buffer_.clear();
        std::sort(centroids_.begin(), centroids_.end(),
                  [](const Centroid& a, const Centroid& b) { return a.mean < b.mean; });

        std::vector<Centroid> merged;
        merged.reserve(centroids_.size());
        Centroid cur = centroids_[0];
        double weight_so_far = 0.0;

        for (size_t i = 1; i < centroids_.size(); ++i) {
            double q = (weight_so_far + cur.weight + centroids_[i].weight) / std::max(1.0, total_weight_);
            double max_w = 4.0 * total_weight_ * q * (1.0 - q) / compression_;
            if (cur.weight + centroids_[i].weight <= std::max(1.0, max_w)) {
                double new_w = cur.weight + centroids_[i].weight;
                cur.mean = (cur.mean * cur.weight + centroids_[i].mean * centroids_[i].weight) / new_w;
                cur.weight = new_w;
            } else {
                merged.push_back(cur);
                weight_so_far += cur.weight;
                cur = centroids_[i];
            }
        }
        merged.push_back(cur);
        centroids_ = std::move(merged);
    }

    double compression_;
    double total_weight_ = 0.0;
    std::vector<Centroid> centroids_;
    std::vector<Centroid> buffer_;
};

// Fast linear number extractor for patterns like latency=142.5ms, "duration": 18, status=200
inline std::optional<double> extract_numeric_field(std::string_view text, std::string_view key) noexcept {
    if (key.empty() || text.empty()) return std::nullopt;
    size_t pos = text.find(key);
    while (pos != std::string_view::npos) {
        size_t after = pos + key.size();
        if (after < text.size() && (text[after] == '"' || text[after] == '\'')) ++after;
        while (after < text.size() && text[after] == ' ') ++after;
        if (after < text.size() && (text[after] == '=' || text[after] == ':')) {
            ++after;
            while (after < text.size() && (text[after] == ' ' || text[after] == '"')) ++after;
            double val = 0.0;
            double frac = 0.1;
            bool seen_digit = false;
            bool in_frac = false;
            bool neg = false;
            if (after < text.size() && text[after] == '-') { neg = true; ++after; }
            for (; after < text.size(); ++after) {
                char c = text[after];
                if (c >= '0' && c <= '9') {
                    seen_digit = true;
                    if (!in_frac) val = val * 10.0 + (c - '0');
                    else { val += (c - '0') * frac; frac *= 0.1; }
                } else if (c == '.' && !in_frac) {
                    in_frac = true;
                } else {
                    break;
                }
            }
            if (seen_digit) return neg ? -val : val;
        }
        pos = text.find(key, pos + 1);
    }
    return std::nullopt;
}

} // namespace siftlog::query
