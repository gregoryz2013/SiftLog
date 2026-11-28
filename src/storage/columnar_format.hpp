#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <zstd.h>
#include "log_entry.hpp"

namespace siftlog::columnar {

inline constexpr uint32_t SLC_MAGIC = 0x31434C53; // "SLC1"

enum class ColumnId : uint16_t {
    TIMESTAMP_MS = 0,
    SERVICE_DICT = 1,
    LEVEL_ENUM   = 2,
    TRACE_ID     = 3,
    MESSAGE      = 4,
    RAW_JSON     = 5,
    REPEAT_COUNT = 6,
    TENANT       = 7
};

#pragma pack(push, 1)
struct ColumnChunkMeta {
    uint16_t column_id;
    uint16_t reserved;
    uint64_t file_offset;
    uint64_t compressed_size;
    uint64_t uncompressed_size;
};

struct SlcFooter {
    int64_t  min_ts_ms;
    int64_t  max_ts_ms;
    uint32_t row_count;
    uint32_t column_count;
};
#pragma pack(pop)

// Column mask bits for Projection Pushdown (read only required columns from disk)
enum ColumnMask : uint32_t {
    COL_TIMESTAMP = 1u << 0,
    COL_SERVICE   = 1u << 1,
    COL_LEVEL     = 1u << 2,
    COL_TRACE_ID  = 1u << 3,
    COL_MESSAGE   = 1u << 4,
    COL_RAW_JSON  = 1u << 5,
    COL_REPEAT    = 1u << 6,
    COL_TENANT    = 1u << 7,
    COL_ALL       = 0xFFu
};

struct Codec {
    static constexpr uint64_t zigzag_encode(int64_t v) noexcept {
        return (static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63);
    }

    static constexpr int64_t zigzag_decode(uint64_t u) noexcept {
        return static_cast<int64_t>((u >> 1) ^ (~(u & 1ULL) + 1ULL));
    }

    static void encode_varint(uint64_t v, std::vector<uint8_t>& out) {
        while (v >= 0x80) {
            out.push_back(static_cast<uint8_t>(v | 0x80));
            v >>= 7;
        }
        out.push_back(static_cast<uint8_t>(v));
    }

    static bool decode_varint(std::span<const uint8_t>& in, uint64_t& out) noexcept {
        out = 0;
        unsigned shift = 0;
        for (size_t i = 0; i < in.size() && shift < 64; ++i) {
            uint8_t b = in[i];
            out |= static_cast<uint64_t>(b & 0x7F) << shift;
            if ((b & 0x80) == 0) {
                in = in.subspan(i + 1);
                return true;
            }
            shift += 7;
        }
        return false;
    }

    static std::vector<uint8_t> zstd_compress_vec(const void* data, size_t len) {
        if (len == 0) return {};
        std::vector<uint8_t> out(ZSTD_compressBound(len));
        size_t csz = ZSTD_compress(out.data(), out.size(), data, len, 3);
        if (ZSTD_isError(csz)) return {};
        out.resize(csz);
        return out;
    }

    static bool zstd_decompress_vec(std::span<const uint8_t> in, size_t expected_sz, std::vector<uint8_t>& out) {
        if (expected_sz == 0) {
            out.clear();
            return true;
        }
        out.resize(expected_sz);
        size_t dsz = ZSTD_decompress(out.data(), out.size(), in.data(), in.size());
        if (ZSTD_isError(dsz)) return false;
        out.resize(dsz);
        return true;
    }

    static std::vector<uint8_t> encode_timestamps_dod(const std::vector<LogEntry>& rows, size_t& raw_sz_out) {
        std::vector<uint8_t> raw;
        raw.reserve(rows.size() * 2 + 8);
        if (!rows.empty()) {
            int64_t prev_ts = rows[0].timestamp;
            int64_t prev_delta = 0;
            encode_varint(zigzag_encode(prev_ts), raw);
            for (size_t i = 1; i < rows.size(); ++i) {
                int64_t delta = rows[i].timestamp - prev_ts;
                int64_t dod = delta - prev_delta;
                encode_varint(zigzag_encode(dod), raw);
                prev_ts = rows[i].timestamp;
                prev_delta = delta;
            }
        }
        raw_sz_out = raw.size();
        return zstd_compress_vec(raw.data(), raw.size());
    }

    static bool decode_timestamps_dod(std::span<const uint8_t> comp, size_t raw_sz, size_t count, std::vector<int64_t>& out) {
        out.resize(count);
        if (count == 0) return true;
        std::vector<uint8_t> raw;
        if (!zstd_decompress_vec(comp, raw_sz, raw)) return false;
        std::span<const uint8_t> cur(raw.data(), raw.size());
        uint64_t u = 0;
        if (!decode_varint(cur, u)) return false;
        int64_t prev_ts = zigzag_decode(u);
        int64_t prev_delta = 0;
        out[0] = prev_ts;
        for (size_t i = 1; i < count; ++i) {
            if (!decode_varint(cur, u)) return false;
            int64_t delta = prev_delta + zigzag_decode(u);
            prev_ts += delta;
            prev_delta = delta;
            out[i] = prev_ts;
        }
        return true;
    }

    // Length-prefixed string column: [uint32 count][dict/len-prefixed strings]
    template <typename Extractor>
    static std::vector<uint8_t> encode_string_col(const std::vector<LogEntry>& rows, Extractor&& ext, size_t& raw_sz_out) {
        std::vector<uint8_t> raw;
        raw.reserve(rows.size() * 32);
        for (const auto& r : rows) {
            std::string_view sv = ext(r);
            encode_varint(sv.size(), raw);
            raw.insert(raw.end(), sv.begin(), sv.end());
        }
        raw_sz_out = raw.size();
        return zstd_compress_vec(raw.data(), raw.size());
    }

    static bool decode_string_col(std::span<const uint8_t> comp, size_t raw_sz, size_t count, std::vector<std::string>& out) {
        out.resize(count);
        if (count == 0) return true;
        std::vector<uint8_t> raw;
        if (!zstd_decompress_vec(comp, raw_sz, raw)) return false;
        std::span<const uint8_t> cur(raw.data(), raw.size());
        for (size_t i = 0; i < count; ++i) {
            uint64_t len = 0;
            if (!decode_varint(cur, len) || len > cur.size()) return false;
            out[i].assign(reinterpret_cast<const char*>(cur.data()), static_cast<size_t>(len));
            cur = cur.subspan(static_cast<size_t>(len));
        }
        return true;
    }

    // Dictionary-encoded column (ideal for service / tenant / level with high repetition)
    template <typename Extractor>
    static std::vector<uint8_t> encode_dict_col(const std::vector<LogEntry>& rows, Extractor&& ext, size_t& raw_sz_out) {
        std::unordered_map<std::string_view, uint32_t> dict_map;
        std::vector<std::string_view> dict_vals;
        std::vector<uint32_t> ids;
        ids.reserve(rows.size());
        for (const auto& r : rows) {
            std::string_view sv = ext(r);
            auto [it, inserted] = dict_map.emplace(sv, static_cast<uint32_t>(dict_vals.size()));
            if (inserted) dict_vals.push_back(sv);
            ids.push_back(it->second);
        }

        std::vector<uint8_t> raw;
        raw.reserve(dict_vals.size() * 16 + ids.size() * 2);
        encode_varint(dict_vals.size(), raw);
        for (auto sv : dict_vals) {
            encode_varint(sv.size(), raw);
            raw.insert(raw.end(), sv.begin(), sv.end());
        }
        for (uint32_t id : ids) {
            encode_varint(id, raw);
        }
        raw_sz_out = raw.size();
        return zstd_compress_vec(raw.data(), raw.size());
    }

    static bool decode_dict_col(std::span<const uint8_t> comp, size_t raw_sz, size_t count, std::vector<std::string>& out) {
        out.resize(count);
        if (count == 0) return true;
        std::vector<uint8_t> raw;
        if (!zstd_decompress_vec(comp, raw_sz, raw)) return false;
        std::span<const uint8_t> cur(raw.data(), raw.size());

        uint64_t dict_sz = 0;
        if (!decode_varint(cur, dict_sz)) return false;
        std::vector<std::string> dict;
        dict.reserve(static_cast<size_t>(dict_sz));
        for (uint64_t i = 0; i < dict_sz; ++i) {
            uint64_t len = 0;
            if (!decode_varint(cur, len) || len > cur.size()) return false;
            dict.emplace_back(reinterpret_cast<const char*>(cur.data()), static_cast<size_t>(len));
            cur = cur.subspan(static_cast<size_t>(len));
        }
        for (size_t i = 0; i < count; ++i) {
            uint64_t id = 0;
            if (!decode_varint(cur, id) || id >= dict.size()) return false;
            out[i] = dict[static_cast<size_t>(id)];
        }
        return true;
    }

    static std::vector<uint8_t> encode_u64_col(const std::vector<LogEntry>& rows, size_t& raw_sz_out) {
        std::vector<uint8_t> raw;
        raw.reserve(rows.size() * 2);
        for (const auto& r : rows) {
            encode_varint(r.repeat_count, raw);
        }
        raw_sz_out = raw.size();
        return zstd_compress_vec(raw.data(), raw.size());
    }

    static bool decode_u64_col(std::span<const uint8_t> comp, size_t raw_sz, size_t count, std::vector<size_t>& out) {
        out.resize(count);
        if (count == 0) return true;
        std::vector<uint8_t> raw;
        if (!zstd_decompress_vec(comp, raw_sz, raw)) return false;
        std::span<const uint8_t> cur(raw.data(), raw.size());
        for (size_t i = 0; i < count; ++i) {
            uint64_t v = 1;
            if (!decode_varint(cur, v)) return false;
            out[i] = static_cast<size_t>(v);
        }
        return true;
    }
};

class ColumnarFile {
public:
    static bool write_atomic(const std::filesystem::path& final_path,
                             const std::vector<LogEntry>& rows,
                             size_t& total_uncompressed_out,
                             size_t& total_compressed_out) {
        if (rows.empty()) return false;
        std::filesystem::path tmp_path = final_path;
        tmp_path += ".tmp";

        std::ofstream out(tmp_path, std::ios::binary);
        if (!out) return false;

        uint32_t magic = SLC_MAGIC;
        out.write(reinterpret_cast<const char*>(&magic), sizeof(magic));

        struct EncCol {
            ColumnId id;
            std::vector<uint8_t> data;
            size_t raw_sz = 0;
        };

        std::vector<EncCol> cols(8);
        cols[0] = {ColumnId::TIMESTAMP_MS, Codec::encode_timestamps_dod(rows, cols[0].raw_sz), 0};
        // Re-assign raw_sz properly because struct init order evaluates args
        std::array<size_t, 8> raw_sizes{};
        cols[0].data = Codec::encode_timestamps_dod(rows, raw_sizes[0]);
        cols[1].id = ColumnId::SERVICE_DICT;
        cols[1].data = Codec::encode_dict_col(rows, [](const LogEntry& r) -> std::string_view { return r.service; }, raw_sizes[1]);
        cols[2].id = ColumnId::LEVEL_ENUM;
        cols[2].data = Codec::encode_dict_col(rows, [](const LogEntry& r) -> std::string_view { return r.level; }, raw_sizes[2]);
        cols[3].id = ColumnId::TRACE_ID;
        cols[3].data = Codec::encode_string_col(rows, [](const LogEntry& r) -> std::string_view { return r.trace_id; }, raw_sizes[3]);
        cols[4].id = ColumnId::MESSAGE;
        cols[4].data = Codec::encode_string_col(rows, [](const LogEntry& r) -> std::string_view { return r.message; }, raw_sizes[4]);
        cols[5].id = ColumnId::RAW_JSON;
        cols[5].data = Codec::encode_string_col(rows, [](const LogEntry& r) -> std::string_view { return r.raw_json; }, raw_sizes[5]);
        cols[6].id = ColumnId::REPEAT_COUNT;
        cols[6].data = Codec::encode_u64_col(rows, raw_sizes[6]);
        cols[7].id = ColumnId::TENANT;
        cols[7].data = Codec::encode_dict_col(rows, [](const LogEntry& r) -> std::string_view { return r.tenant; }, raw_sizes[7]);

        int64_t min_ts = rows.front().timestamp;
        int64_t max_ts = rows.front().timestamp;
        for (const auto& r : rows) {
            min_ts = std::min(min_ts, r.timestamp);
            max_ts = std::max(max_ts, r.timestamp);
        }

        std::vector<ColumnChunkMeta> metas;
        metas.reserve(8);
        size_t sum_raw = 0;

        for (size_t i = 0; i < 8; ++i) {
            uint64_t offset = static_cast<uint64_t>(out.tellp());
            if (!cols[i].data.empty()) {
                out.write(reinterpret_cast<const char*>(cols[i].data.data()),
                          static_cast<std::streamsize>(cols[i].data.size()));
            }
            metas.push_back(ColumnChunkMeta{
                static_cast<uint16_t>(cols[i].id),
                0,
                offset,
                static_cast<uint64_t>(cols[i].data.size()),
                static_cast<uint64_t>(raw_sizes[i])
            });
            sum_raw += raw_sizes[i];
        }

        uint64_t footer_offset = static_cast<uint64_t>(out.tellp());
        out.write(reinterpret_cast<const char*>(metas.data()),
                  static_cast<std::streamsize>(metas.size() * sizeof(ColumnChunkMeta)));

        SlcFooter footer{min_ts, max_ts, static_cast<uint32_t>(rows.size()), static_cast<uint32_t>(metas.size())};
        out.write(reinterpret_cast<const char*>(&footer), sizeof(footer));
        out.write(reinterpret_cast<const char*>(&footer_offset), sizeof(footer_offset));
        out.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
        out.flush();
        if (!out.good()) return false;

        total_compressed_out = static_cast<size_t>(out.tellp());
        total_uncompressed_out = sum_raw;
        out.close();

        std::error_code ec;
        std::filesystem::rename(tmp_path, final_path, ec);
        return !ec;
    }

    // Projection pushdown reader: reads ONLY columns specified by mask
    static bool read_projected(const std::filesystem::path& path, uint32_t col_mask, std::vector<LogEntry>& out_rows) {
        std::ifstream in(path, std::ios::binary);
        if (!in) return false;
        in.seekg(0, std::ios::end);
        size_t file_sz = static_cast<size_t>(in.tellg());
        size_t tail_sz = sizeof(SlcFooter) + sizeof(uint64_t) + sizeof(uint32_t);
        if (file_sz < sizeof(uint32_t) + tail_sz) return false;

        in.seekg(static_cast<std::streamoff>(file_sz - tail_sz));
        SlcFooter footer{};
        uint64_t footer_offset = 0;
        uint32_t magic = 0;
        in.read(reinterpret_cast<char*>(&footer), sizeof(footer));
        in.read(reinterpret_cast<char*>(&footer_offset), sizeof(footer_offset));
        in.read(reinterpret_cast<char*>(&magic), sizeof(magic));
        if (magic != SLC_MAGIC || footer_offset >= file_sz) return false;

        std::vector<ColumnChunkMeta> metas(footer.column_count);
        in.seekg(static_cast<std::streamoff>(footer_offset));
        in.read(reinterpret_cast<char*>(metas.data()),
                static_cast<std::streamsize>(metas.size() * sizeof(ColumnChunkMeta)));
        if (!in.good()) return false;

        size_t n = footer.row_count;
        out_rows.assign(n, LogEntry{});
        if (n == 0) return true;

        auto read_col_bytes = [&](ColumnId id, size_t& raw_sz_out) -> std::vector<uint8_t> {
            for (const auto& m : metas) {
                if (m.column_id == static_cast<uint16_t>(id)) {
                    raw_sz_out = static_cast<size_t>(m.uncompressed_size);
                    std::vector<uint8_t> buf(static_cast<size_t>(m.compressed_size));
                    if (!buf.empty()) {
                        in.seekg(static_cast<std::streamoff>(m.file_offset));
                        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
                    }
                    return buf;
                }
            }
            raw_sz_out = 0;
            return {};
        };

        if (col_mask & COL_TIMESTAMP) {
            size_t rsz = 0;
            auto b = read_col_bytes(ColumnId::TIMESTAMP_MS, rsz);
            std::vector<int64_t> ts;
            if (!Codec::decode_timestamps_dod(b, rsz, n, ts)) return false;
            for (size_t i = 0; i < n; ++i) out_rows[i].timestamp = ts[i];
        }
        if (col_mask & COL_SERVICE) {
            size_t rsz = 0;
            auto b = read_col_bytes(ColumnId::SERVICE_DICT, rsz);
            std::vector<std::string> svcs;
            if (!Codec::decode_dict_col(b, rsz, n, svcs)) return false;
            for (size_t i = 0; i < n; ++i) out_rows[i].service = std::move(svcs[i]);
        }
        if (col_mask & COL_LEVEL) {
            size_t rsz = 0;
            auto b = read_col_bytes(ColumnId::LEVEL_ENUM, rsz);
            std::vector<std::string> lvls;
            if (!Codec::decode_dict_col(b, rsz, n, lvls)) return false;
            for (size_t i = 0; i < n; ++i) out_rows[i].level = std::move(lvls[i]);
        }
        if (col_mask & COL_TRACE_ID) {
            size_t rsz = 0;
            auto b = read_col_bytes(ColumnId::TRACE_ID, rsz);
            std::vector<std::string> trcs;
            if (!Codec::decode_string_col(b, rsz, n, trcs)) return false;
            for (size_t i = 0; i < n; ++i) out_rows[i].trace_id = std::move(trcs[i]);
        }
        if (col_mask & COL_MESSAGE) {
            size_t rsz = 0;
            auto b = read_col_bytes(ColumnId::MESSAGE, rsz);
            std::vector<std::string> msgs;
            if (!Codec::decode_string_col(b, rsz, n, msgs)) return false;
            for (size_t i = 0; i < n; ++i) out_rows[i].message = std::move(msgs[i]);
        }
        if (col_mask & COL_RAW_JSON) {
            size_t rsz = 0;
            auto b = read_col_bytes(ColumnId::RAW_JSON, rsz);
            std::vector<std::string> raws;
            if (!Codec::decode_string_col(b, rsz, n, raws)) return false;
            for (size_t i = 0; i < n; ++i) out_rows[i].raw_json = std::move(raws[i]);
        }
        if (col_mask & COL_REPEAT) {
            size_t rsz = 0;
            auto b = read_col_bytes(ColumnId::REPEAT_COUNT, rsz);
            std::vector<size_t> reps;
            if (!Codec::decode_u64_col(b, rsz, n, reps)) return false;
            for (size_t i = 0; i < n; ++i) out_rows[i].repeat_count = reps[i];
        }
        if (col_mask & COL_TENANT) {
            size_t rsz = 0;
            auto b = read_col_bytes(ColumnId::TENANT, rsz);
            if (rsz > 0) {
                std::vector<std::string> tenants;
                if (!Codec::decode_dict_col(b, rsz, n, tenants)) return false;
                for (size_t i = 0; i < n; ++i) out_rows[i].tenant = std::move(tenants[i]);
            }
        }
        return true;
    }
};

} // namespace siftlog::columnar
