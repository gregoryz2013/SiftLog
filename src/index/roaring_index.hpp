#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace siftlog::index {

struct RoaringChunk {
    static constexpr size_t BITSET_WORDS = 1024; // 65536 bits = 8 KB
    enum class Kind : uint8_t { ARRAY, BITSET };

    Kind kind = Kind::ARRAY;
    uint32_t cardinality = 0;
    std::vector<uint16_t> array_vals;
    std::unique_ptr<std::array<uint64_t, BITSET_WORDS>> bitset;

    void add(uint16_t v) {
        if (kind == Kind::ARRAY) {
            auto it = std::lower_bound(array_vals.begin(), array_vals.end(), v);
            if (it != array_vals.end() && *it == v) return;
            if (array_vals.size() < 4096) {
                array_vals.insert(it, v);
                cardinality++;
                return;
            }
            upgrade_to_bitset();
        }
        size_t w = v >> 6;
        uint64_t bit = 1ULL << (v & 63);
        if (((*bitset)[w] & bit) == 0) {
            (*bitset)[w] |= bit;
            cardinality++;
        }
    }

    template <typename Fn>
    void for_each(uint32_t hi_base, Fn&& fn) const {
        if (kind == Kind::ARRAY) {
            for (uint16_t v : array_vals) fn(hi_base | v);
        } else {
            for (size_t w = 0; w < BITSET_WORDS; ++w) {
                uint64_t m = (*bitset)[w];
                while (m != 0) {
                    unsigned bit = static_cast<unsigned>(std::countr_zero(m));
                    fn(hi_base | static_cast<uint32_t>((w << 6) | bit));
                    m &= (m - 1);
                }
            }
        }
    }

private:
    void upgrade_to_bitset() {
        bitset = std::make_unique<std::array<uint64_t, BITSET_WORDS>>();
        bitset->fill(0);
        for (uint16_t v : array_vals) {
            (*bitset)[v >> 6] |= (1ULL << (v & 63));
        }
        array_vals.clear();
        array_vals.shrink_to_fit();
        kind = Kind::BITSET;
    }
};

class RoaringBitmap {
public:
    void add(uint32_t doc_id) {
        uint16_t hi = static_cast<uint16_t>(doc_id >> 16);
        uint16_t lo = static_cast<uint16_t>(doc_id & 0xFFFF);
        auto it = std::lower_bound(high_keys_.begin(), high_keys_.end(), hi);
        size_t idx = static_cast<size_t>(it - high_keys_.begin());
        if (it == high_keys_.end() || *it != hi) {
            high_keys_.insert(it, hi);
            chunks_.emplace(chunks_.begin() + static_cast<ptrdiff_t>(idx));
        }
        chunks_[idx].add(lo);
    }

    std::vector<uint32_t> to_vector() const {
        std::vector<uint32_t> out;
        for (size_t i = 0; i < high_keys_.size(); ++i) {
            uint32_t base = static_cast<uint32_t>(high_keys_[i]) << 16;
            chunks_[i].for_each(base, [&](uint32_t id) { out.push_back(id); });
        }
        return out;
    }

private:
    std::vector<uint16_t> high_keys_;
    std::vector<RoaringChunk> chunks_;
};

// High-Cardinality inverted index mapping hashed trace_ids / tokens -> chunk IDs via RoaringBitmap
class HighCardinalityIndex {
public:
    void index_token(std::string_view token, uint32_t chunk_idx) {
        if (token.empty()) return;
        uint64_t h = fnv1a_lower(token);
        auto it = hash_to_slot_.find(h);
        if (it == hash_to_slot_.end()) {
            uint32_t slot = static_cast<uint32_t>(postings_.size());
            hash_to_slot_.emplace(h, slot);
            postings_.emplace_back();
            postings_.back().add(chunk_idx);
        } else {
            postings_[it->second].add(chunk_idx);
        }
    }

    const RoaringBitmap* lookup(std::string_view token) const noexcept {
        if (token.empty()) return nullptr;
        auto it = hash_to_slot_.find(fnv1a_lower(token));
        return (it != hash_to_slot_.end()) ? &postings_[it->second] : nullptr;
    }

    void clear() {
        hash_to_slot_.clear();
        postings_.clear();
    }

private:
    static uint64_t fnv1a_lower(std::string_view s) noexcept {
        uint64_t h = 14695981039346656037ULL;
        for (char c : s) {
            unsigned char lc = static_cast<unsigned char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c);
            h ^= lc;
            h *= 1099511628211ULL;
        }
        return h;
    }

    std::unordered_map<uint64_t, uint32_t> hash_to_slot_;
    std::vector<RoaringBitmap> postings_;
};

} // namespace siftlog::index
