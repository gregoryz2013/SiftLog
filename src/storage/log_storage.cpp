#include "log_storage.hpp"
#include "search/tdigest.hpp"
#include <zstd.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <iomanip>
#include <ctime>
#include <future>
#include <algorithm>
#include <cmath>
#include <cctype>

namespace fs = std::filesystem;

namespace {
inline uint64_t fnv1a_lower(std::string_view s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(std::tolower(c));
        h *= 1099511628211ULL;
    }
    return h;
}
} // namespace

LogStorage::LogStorage(std::string data_dir,
                       size_t max_batch_size,
                       std::chrono::milliseconds flush_interval,
                       int retention_days,
                       std::shared_ptr<S3Client> s3_client,
                       std::shared_ptr<NoiseFilter> noise_filter,
                       std::shared_ptr<RcaEngine> rca_engine,
                       size_t cache_mb)
    : data_dir_(std::move(data_dir)),
      wal_path_((fs::path(data_dir_) / "wal.log").string()),
      wal_flushing_path_((fs::path(data_dir_) / "wal.flushing").string()),
      max_batch_size_(max_batch_size),
      flush_interval_(flush_interval),
      retention_days_(retention_days),
      s3_client_(std::move(s3_client)),
      noise_filter_(std::move(noise_filter)),
      rca_engine_(std::move(rca_engine)),
      last_retention_check_(std::chrono::steady_clock::now()),
      cache_budget_bytes_(cache_mb * 1024ULL * 1024ULL) {
    if (!noise_filter_) {
        noise_filter_ = std::make_shared<NoiseFilter>(true, 5);
    }
    if (!rca_engine_) {
        rca_engine_ = std::make_shared<RcaEngine>(60, 3);
    }
    fs::create_directories(data_dir_);
    load_existing_chunks();
    enforce_retention();
    flusher_thread_ = std::thread(&LogStorage::background_flusher, this);
}

LogStorage::~LogStorage() {
    stop();
}

void LogStorage::stop() {
    bool expected = true;
    if (running_.compare_exchange_strong(expected, false)) {
        cv_.notify_all();
        if (flusher_thread_.joinable()) {
            flusher_thread_.join();
        }
        flush();
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (wal_stream_.is_open()) {
            wal_stream_.close();
        }
    }
}

void LogStorage::append(const LogEntry& entry) {
    append_batch({entry});
}

void LogStorage::append_batch(const std::vector<LogEntry>& entries) {
    if (entries.empty()) return;

    std::vector<LogEntry> processed = entries;
    if (noise_filter_) {
        processed = noise_filter_->dedup_batch(std::move(processed));
    }
    if (rca_engine_) {
        rca_engine_->observe(processed);
    }

    if (processed.empty()) return;

    std::vector<std::string> batch_services;
    batch_services.reserve(8);
    {
        std::string wal_buf;
        wal_buf.reserve(processed.size() * 192);
        std::unordered_set<std::string_view> seen_svc_set;
        for (const auto& e : processed) {
            if (!e.raw_json.empty() && e.repeat_count == 1 && e.tenant == "default") {
                wal_buf.append(e.raw_json);
            } else {
                wal_buf.append(e.to_json().dump());
            }
            wal_buf.push_back('\n');
            if (batch_services.size() < 16) {
                bool seen = false;
                for (const auto& s : batch_services) {
                    if (s == e.service) { seen = true; break; }
                }
                if (!seen) batch_services.push_back(e.service);
            } else {
                if (seen_svc_set.empty()) {
                    for (const auto& s : batch_services) seen_svc_set.insert(s);
                }
                if (seen_svc_set.insert(e.service).second) {
                    batch_services.push_back(e.service);
                }
            }
        }
        size_t batch_count = processed.size();
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (!wal_stream_.is_open()) {
            wal_stream_.open(wal_path_, std::ios::app | std::ios::binary);
        }
        if (wal_stream_.is_open()) {
            wal_stream_.write(wal_buf.data(), static_cast<std::streamsize>(wal_buf.size()));
        }
        current_batch_.insert(current_batch_.end(),
                              std::make_move_iterator(processed.begin()),
                              std::make_move_iterator(processed.end()));
        total_logs_ingested_.fetch_add(batch_count, std::memory_order_relaxed);
    }
    {
        std::lock_guard<std::mutex> meta_lock(metadata_mutex_);
        for (auto& s : batch_services) {
            known_services_.insert(std::move(s));
        }
    }
    if (current_batch_.size() >= max_batch_size_) {
        cv_.notify_one();
    }
}

void LogStorage::flush() {
    std::vector<LogEntry> batch_to_flush;
    std::string rotated_wal;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (!current_batch_.empty()) {
            batch_to_flush.swap(current_batch_);
            if (wal_stream_.is_open()) {
                wal_stream_.close();
            }
            std::error_code ec;
            if (fs::exists(wal_path_, ec)) {
                fs::rename(wal_path_, wal_flushing_path_, ec);
                if (!ec) rotated_wal = wal_flushing_path_;
            }
        }
    }
    if (!batch_to_flush.empty()) {
        flush_batch_to_disk(batch_to_flush, rotated_wal);
    }
}

void LogStorage::enforce_retention() {
    if (retention_days_ <= 0) return;

    int64_t now_ms = LogEntry::now_ms();
    int64_t cutoff_ms = now_ms - (static_cast<int64_t>(retention_days_) * 24 * 3600 * 1000LL);

    std::lock_guard<std::mutex> lock(metadata_mutex_);
    size_t pruned_count = 0;
    std::unordered_set<std::string> checked_dirs;

    auto it = chunks_.begin();
    while (it != chunks_.end()) {
        if (it->max_ts < cutoff_ms) {
            // Delete files
            std::error_code ec;
            if (fs::exists(it->chunk_file_path, ec)) {
                fs::remove(it->chunk_file_path, ec);
            }
            if (fs::exists(it->meta_file_path, ec)) {
                checked_dirs.insert(fs::path(it->meta_file_path).parent_path().string());
                fs::remove(it->meta_file_path, ec);
            }

            total_compressed_bytes_ -= it->compressed_bytes;
            total_uncompressed_bytes_ -= it->uncompressed_bytes;
            evict_cached_chunk(it->id);
            it = chunks_.erase(it);
            ++pruned_count;
        } else {
            ++it;
        }
    }

    // Clean up empty parent date directories
    for (const auto& dir : checked_dirs) {
        std::error_code ec;
        if (fs::exists(dir, ec) && fs::is_empty(dir, ec)) {
            fs::remove(dir, ec);
        }
    }

    if (pruned_count > 0) {
        std::cout << "[retention] pruned " << pruned_count
                  << " chunks older than " << retention_days_ << " days" << std::endl;
    }
}

void LogStorage::background_flusher() {
    while (running_) {
        std::vector<LogEntry> batch_to_flush;
        std::string rotated_wal;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            cv_.wait_for(lock, flush_interval_, [&] {
                return !running_ || current_batch_.size() >= max_batch_size_;
            });

            if (!current_batch_.empty()) {
                batch_to_flush.swap(current_batch_);
                if (wal_stream_.is_open()) {
                    wal_stream_.close();
                }
                std::error_code ec;
                if (fs::exists(wal_path_, ec)) {
                    fs::rename(wal_path_, wal_flushing_path_, ec);
                    if (!ec) rotated_wal = wal_flushing_path_;
                }
            } else if (!running_) {
                break;
            }
        }

        if (!batch_to_flush.empty()) {
            flush_batch_to_disk(batch_to_flush, rotated_wal);
        }

        // Check retention policy periodically (every 60s)
        auto now = std::chrono::steady_clock::now();
        if (retention_days_ > 0 &&
            std::chrono::duration_cast<std::chrono::seconds>(now - last_retention_check_).count() >= 60) {
            last_retention_check_ = now;
            enforce_retention();
        }
    }
}

std::string LogStorage::get_date_string(int64_t ts_ms) {
    std::time_t sec = static_cast<std::time_t>(ts_ms / 1000);
    std::tm tm_buf{};
#if defined(_WIN32)
    gmtime_s(&tm_buf, &sec);
#else
    gmtime_r(&sec, &tm_buf);
#endif
    std::ostringstream ss;
    ss << std::put_time(&tm_buf, "%Y-%m-%d");
    return ss.str();
}

void LogStorage::flush_batch_to_disk(const std::vector<LogEntry>& batch, const std::string& wal_flushing_path) {
    if (batch.empty()) return;

    int64_t min_ts = batch.front().timestamp;
    int64_t max_ts = batch.front().timestamp;
    std::unordered_set<std::string> services;
    std::unordered_set<std::string> levels;
    std::unordered_set<std::string> tenants;
    std::unordered_map<std::string, size_t> service_counts;
    std::unordered_map<std::string, size_t> level_counts;
    std::vector<std::string> trace_ids_for_idx;
    BloomFilter bloom;

    for (const auto& log : batch) {
        min_ts = std::min(min_ts, log.timestamp);
        max_ts = std::max(max_ts, log.timestamp);
        services.insert(log.service);
        levels.insert(log.level);
        tenants.insert(log.tenant.empty() ? "default" : log.tenant);
        service_counts[log.service] += log.repeat_count;
        level_counts[log.level] += log.repeat_count;
        bloom.add_token(log.service);
        if (!log.trace_id.empty()) {
            bloom.add_token(log.trace_id);
            trace_ids_for_idx.push_back(log.trace_id);
        }
        bloom.add_text(log.message);
        if (!log.raw_json.empty()) {
            bloom.add_text(log.raw_json);
        }
    }

    std::string date_dir_name = get_date_string(max_ts);
    fs::path target_dir = fs::path(data_dir_) / date_dir_name;
    fs::create_directories(target_dir);

    int64_t now_ts = LogEntry::now_ms();
    std::string chunk_id = "chunk_" + std::to_string(now_ts) + "_" + std::to_string(min_ts);
    fs::path chunk_path = target_dir / (chunk_id + ".slc");
    fs::path meta_path = target_dir / (chunk_id + ".meta");
    fs::path meta_tmp_path = target_dir / (chunk_id + ".meta.tmp");

    size_t uncompressed_size = 0;
    size_t compressed_size = 0;
    if (!siftlog::columnar::ColumnarFile::write_atomic(chunk_path, batch, uncompressed_size, compressed_size)) {
        std::cerr << "[storage] failed to write columnar chunk: " << chunk_path << std::endl;
        return;
    }

    ChunkMeta meta;
    meta.id = chunk_id;
    meta.chunk_file_path = chunk_path.string();
    meta.meta_file_path = meta_path.string();
    meta.min_ts = min_ts;
    meta.max_ts = max_ts;
    meta.count = batch.size();
    meta.services = std::move(services);
    meta.levels = std::move(levels);
    meta.tenants = std::move(tenants);
    meta.service_counts = std::move(service_counts);
    meta.level_counts = std::move(level_counts);
    meta.uncompressed_bytes = uncompressed_size;
    meta.compressed_bytes = compressed_size;
    meta.has_bloom = true;
    meta.bloom = std::move(bloom);

    {
        std::ofstream meta_file(meta_tmp_path);
        if (meta_file) {
            meta_file << meta.to_json().dump(2);
            meta_file.flush();
        }
    }
    {
        std::error_code ec;
        fs::rename(meta_tmp_path, meta_path, ec);
    }

    if (!wal_flushing_path.empty()) {
        std::error_code ec;
        fs::remove(wal_flushing_path, ec);
    }

    if (cache_budget_bytes_ > 0 && uncompressed_size * 2 <= cache_budget_bytes_) {
        put_cached_chunk(chunk_id, build_cached_chunk_data(batch), uncompressed_size * 2);
    }

    {
        std::lock_guard<std::mutex> lock(metadata_mutex_);
        total_compressed_bytes_ += compressed_size;
        total_uncompressed_bytes_ += uncompressed_size;
        for (const auto& s : meta.services) {
            known_services_.insert(s);
        }
        uint32_t c_idx = static_cast<uint32_t>(chunks_.size());
        for (const auto& tid : trace_ids_for_idx) {
            trace_index_.index_token(tid, c_idx);
        }
        chunks_.push_back(std::move(meta));
    }

    if (s3_client_ && s3_client_->is_enabled()) {
        std::string remote_slc = date_dir_name + "/" + chunk_id + ".slc";
        std::string remote_meta = date_dir_name + "/" + chunk_id + ".meta";
        s3_client_->upload_file_async(chunk_path.string(), remote_slc);
        s3_client_->upload_file_async(meta_path.string(), remote_meta);
    }
}

void LogStorage::recover_wal_file(const std::string& path) {
    std::error_code ec;
    if (!fs::exists(path, ec)) return;

    std::ifstream in(path);
    if (!in.is_open()) return;

    std::vector<LogEntry> recovered;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        try {
            nlohmann::json j = nlohmann::json::parse(line);
            recovered.push_back(LogEntry::from_json(j));
        } catch (...) {
            // Skip partial trailing line from an abrupt crash
        }
    }
    in.close();

    if (!recovered.empty()) {
        std::cout << "[wal] recovering " << recovered.size() << " uncommitted logs from " << path << std::endl;
        total_logs_ingested_.fetch_add(recovered.size(), std::memory_order_relaxed);
        flush_batch_to_disk(recovered, path);
    } else {
        fs::remove(path, ec);
    }
}

void LogStorage::load_existing_chunks() {
    {
        std::lock_guard<std::mutex> lock(metadata_mutex_);
        chunks_.clear();
        known_services_.clear();
        total_compressed_bytes_ = 0;
        total_uncompressed_bytes_ = 0;

        if (!fs::exists(data_dir_)) return;

        for (const auto& entry : fs::recursive_directory_iterator(data_dir_)) {
            if (!entry.is_regular_file()) continue;
            if (entry.path().extension() == ".tmp") {
                std::error_code ec;
                fs::remove(entry.path(), ec);
                continue;
            }
            if (entry.path().extension() == ".meta") {
                try {
                    std::ifstream f(entry.path());
                    if (!f) continue;
                    nlohmann::json j = nlohmann::json::parse(f);
                    ChunkMeta meta = ChunkMeta::from_json(j, entry.path().string());

                    if (!fs::exists(meta.chunk_file_path)) {
                        fs::path alt_slc = entry.path().parent_path() / (meta.id + ".slc");
                        fs::path alt_zst = entry.path().parent_path() / (meta.id + ".zst");
                        if (fs::exists(alt_slc)) {
                            meta.chunk_file_path = alt_slc.string();
                        } else if (fs::exists(alt_zst)) {
                            meta.chunk_file_path = alt_zst.string();
                        } else {
                            continue;
                        }
                    }

                    total_compressed_bytes_ += meta.compressed_bytes;
                    total_uncompressed_bytes_ += meta.uncompressed_bytes;
                    for (const auto& s : meta.services) {
                        known_services_.insert(s);
                    }
                    chunks_.push_back(std::move(meta));
                } catch (const std::exception& e) {
                    std::cerr << "[storage] failed to load meta " << entry.path() << ": " << e.what() << std::endl;
                }
            }
        }
    }

    // Replay any uncommitted WAL files left from an abrupt shutdown
    recover_wal_file(wal_flushing_path_);
    recover_wal_file(wal_path_);
}



bool LogStorage::matches_filter(const LogEntry& log, const SearchParams& params, const LogSqlParser* parser) {
    if (params.from_ts > 0 && log.timestamp < params.from_ts) return false;
    if (params.to_ts > 0 && log.timestamp > params.to_ts) return false;
    if (!params.tenant.empty() && params.tenant != "*" && log.tenant != params.tenant) return false;
    if (!params.service.empty() && log.service != params.service) return false;
    if (!params.level.empty() && log.level != params.level) return false;
    if (parser) {
        return parser->matches(log);
    }
    return true;
}

std::shared_ptr<const LogStorage::CachedChunkData> LogStorage::build_cached_chunk_data(std::vector<LogEntry> entries) {
    auto data = std::make_shared<CachedChunkData>();
    data->entries = std::move(entries);
    data->trace_rows.reserve(data->entries.size() / 2 + 16);
    for (uint32_t i = 0; i < static_cast<uint32_t>(data->entries.size()); ++i) {
        const auto& e = data->entries[i];
        if (!e.trace_id.empty()) {
            data->trace_rows[fnv1a_lower(e.trace_id)].push_back(i);
        }
        if (e.level == "ERROR" || e.level == "FATAL") {
            data->error_rows.push_back(i);
        }
    }
    return data;
}

std::shared_ptr<const LogStorage::CachedChunkData> LogStorage::get_cached_chunk(const std::string& chunk_id) {
    if (cache_budget_bytes_ == 0) return nullptr;
    std::lock_guard<std::mutex> lock(cache_mutex_);
    auto it = cache_map_.find(chunk_id);
    if (it == cache_map_.end()) return nullptr;
    cache_lru_.splice(cache_lru_.begin(), cache_lru_, it->second);
    return it->second->data;
}

void LogStorage::put_cached_chunk(const std::string& chunk_id, std::shared_ptr<const CachedChunkData> data, size_t approx_bytes) {
    if (cache_budget_bytes_ == 0 || approx_bytes > cache_budget_bytes_) return;
    std::lock_guard<std::mutex> lock(cache_mutex_);
    auto existing = cache_map_.find(chunk_id);
    if (existing != cache_map_.end()) {
        cache_used_bytes_ -= existing->second->bytes;
        cache_lru_.erase(existing->second);
        cache_map_.erase(existing);
    }
    while (!cache_lru_.empty() && cache_used_bytes_ + approx_bytes > cache_budget_bytes_) {
        auto& back = cache_lru_.back();
        cache_used_bytes_ -= back.bytes;
        cache_map_.erase(back.id);
        cache_lru_.pop_back();
    }
    cache_lru_.push_front(CachedChunk{chunk_id, std::move(data), approx_bytes});
    cache_map_[chunk_id] = cache_lru_.begin();
    cache_used_bytes_ += approx_bytes;
}

void LogStorage::evict_cached_chunk(const std::string& chunk_id) {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    auto it = cache_map_.find(chunk_id);
    if (it == cache_map_.end()) return;
    cache_used_bytes_ -= it->second->bytes;
    cache_lru_.erase(it->second);
    cache_map_.erase(it);
}

std::vector<LogEntry> LogStorage::search_chunk_file(const ChunkMeta& meta, const SearchParams& params, const LogSqlParser* parser) {
    std::vector<LogEntry> matches;

    // Fast path: serve directly from hot in-memory LRU cache (zero disk I/O, zero Zstd, zero JSON parse)
    if (auto cached = get_cached_chunk(meta.id)) {
        if (parser) {
            auto req_terms = parser->required_terms();
            if (req_terms.size() == 1 && !cached->trace_rows.empty()) {
                bool is_trace_query = (params.query.find("trace_id:") != std::string::npos) ||
                                      (params.query.find("trace:") != std::string::npos);
                auto it = cached->trace_rows.find(fnv1a_lower(req_terms[0]));
                if (it != cached->trace_rows.end()) {
                    for (uint32_t row_idx : it->second) {
                        const auto& entry = cached->entries[row_idx];
                        if (matches_filter(entry, params, parser)) {
                            matches.push_back(entry);
                        }
                    }
                    return matches;
                } else if (is_trace_query) {
                    return matches;
                }
            }
        }
        if (params.level == "ERROR") {
            for (uint32_t row_idx : cached->error_rows) {
                const auto& entry = cached->entries[row_idx];
                if (matches_filter(entry, params, parser)) {
                    matches.push_back(entry);
                }
            }
            return matches;
        }
        for (const auto& entry : cached->entries) {
            if (matches_filter(entry, params, parser)) {
                matches.push_back(entry);
            }
        }
        return matches;
    }

    // Columnar (.slc) path with Projection Pushdown + cache population
    if (meta.chunk_file_path.size() >= 4 &&
        meta.chunk_file_path.compare(meta.chunk_file_path.size() - 4, 4, ".slc") == 0) {
        bool should_cache = (cache_budget_bytes_ > 0 && meta.uncompressed_bytes * 2 <= cache_budget_bytes_);
        uint32_t col_mask = siftlog::columnar::COL_ALL;
        if (!should_cache && (!parser || parser->required_terms().empty())) {
            // Projection pushdown when cache is bypassed and no text scan is needed
            col_mask = siftlog::columnar::COL_TIMESTAMP | siftlog::columnar::COL_SERVICE |
                       siftlog::columnar::COL_LEVEL | siftlog::columnar::COL_REPEAT |
                       siftlog::columnar::COL_TENANT;
            if (parser && parser->has_pipe() && !parser->pipe().metric_field.empty()) {
                col_mask |= siftlog::columnar::COL_MESSAGE | siftlog::columnar::COL_RAW_JSON;
            }
        }

        std::vector<LogEntry> rows;
        if (siftlog::columnar::ColumnarFile::read_projected(meta.chunk_file_path, col_mask, rows)) {
            for (const auto& entry : rows) {
                if (matches_filter(entry, params, parser)) {
                    matches.push_back(entry);
                }
            }
            if (should_cache && col_mask == siftlog::columnar::COL_ALL && !rows.empty()) {
                put_cached_chunk(meta.id, build_cached_chunk_data(std::move(rows)), meta.uncompressed_bytes * 2);
            }
        }
        return matches;
    }

    std::ifstream file(meta.chunk_file_path, std::ios::binary);
    if (!file) return matches;

    file.seekg(0, std::ios::end);
    size_t file_size = file.tellg();
    file.seekg(0, std::ios::beg);
    if (file_size == 0) return matches;

    std::vector<char> compressed(file_size);
    file.read(compressed.data(), static_cast<std::streamsize>(file_size));

    size_t uncompressed_capacity = meta.uncompressed_bytes > 0 ? meta.uncompressed_bytes : file_size * 10;
    std::vector<char> decompressed(uncompressed_capacity);
    size_t d_size = ZSTD_decompress(
        decompressed.data(), decompressed.size(),
        compressed.data(), compressed.size()
    );

    if (ZSTD_isError(d_size)) {
        std::cerr << "[storage] decompress error on " << meta.chunk_file_path
                  << ": " << ZSTD_getErrorName(d_size) << std::endl;
        return matches;
    }

    bool should_cache = (cache_budget_bytes_ > 0 && d_size * 2 <= cache_budget_bytes_);
    std::vector<LogEntry> parsed_all;
    if (should_cache) {
        parsed_all.reserve(meta.count > 0 ? meta.count : 1024);
    }

    std::vector<std::string> req_terms = parser ? parser->required_terms() : std::vector<std::string>{};
    auto ci_contains = [](std::string_view hay, std::string_view needle) -> bool {
        if (needle.empty()) return true;
        auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
            [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
            });
        return it != hay.end();
    };

    std::string_view sv(decompressed.data(), d_size);
    size_t start = 0;
    while (start < sv.size()) {
        size_t end = sv.find('\n', start);
        if (end == std::string_view::npos) end = sv.size();
        std::string_view line = sv.substr(start, end - start);
        start = end + 1;
        if (line.empty()) continue;

        if (!should_cache) {
            // Zero-allocation fast line pre-filter when chunk won't be cached
            if (!params.service.empty() && line.find(params.service) == std::string_view::npos) continue;
            if (!params.level.empty() && !ci_contains(line, params.level)) continue;
            bool terms_ok = true;
            for (const auto& t : req_terms) {
                if (t.find('*') == std::string::npos && !ci_contains(line, t)) {
                    terms_ok = false;
                    break;
                }
            }
            if (!terms_ok) continue;
        }

        try {
            nlohmann::json j = nlohmann::json::parse(line);
            LogEntry entry = LogEntry::from_json(j);

            if (matches_filter(entry, params, parser)) {
                matches.push_back(entry);
            }
            if (should_cache) {
                parsed_all.push_back(std::move(entry));
            }
        } catch (...) {
        }
    }

    if (should_cache && !parsed_all.empty()) {
        put_cached_chunk(meta.id, build_cached_chunk_data(std::move(parsed_all)), d_size * 2);
    }

    return matches;
}

SearchResult LogStorage::search(const SearchParams& params) {
    auto start_time = std::chrono::steady_clock::now();
    SearchResult result;

    std::unique_ptr<LogSqlParser> parser;
    std::vector<std::string> req_terms;
    if (!params.query.empty()) {
        parser = std::make_unique<LogSqlParser>(params.query);
        req_terms = parser->required_terms();
    }

    std::vector<ChunkMeta> candidate_chunks;
    {
        std::lock_guard<std::mutex> lock(metadata_mutex_);
        result.total_scanned_chunks = chunks_.size();
        // Fast O(1) RoaringBitmap lookup if query contains an exact indexed trace_id token
        bool used_roaring = false;
        if (req_terms.size() == 1) {
            if (const auto* bm = trace_index_.lookup(req_terms[0])) {
                used_roaring = true;
                for (uint32_t idx : bm->to_vector()) {
                    if (idx < chunks_.size()) {
                        const auto& ch = chunks_[idx];
                        if (!ch.can_skip(params.from_ts, params.to_ts, params.service, params.level, params.tenant)) {
                            candidate_chunks.push_back(ch);
                        }
                    }
                }
            }
        }
        if (!used_roaring) {
            for (const auto& ch : chunks_) {
                if (!ch.can_skip(params.from_ts, params.to_ts, params.service, params.level, params.tenant) &&
                    !ch.can_skip_terms(req_terms)) {
                    candidate_chunks.push_back(ch);
                }
            }
        }
    }
    std::sort(candidate_chunks.begin(), candidate_chunks.end(), [](const ChunkMeta& a, const ChunkMeta& b) {
        return a.max_ts > b.max_ts;
    });
    result.matched_chunks = candidate_chunks.size();

    std::vector<LogEntry> all_matches;

    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        for (const auto& entry : current_batch_) {
            if (matches_filter(entry, params, parser.get())) {
                all_matches.push_back(entry);
            }
        }
    }

    auto can_early_exit = [&](size_t next_chunk_idx) -> bool {
        if (next_chunk_idx >= candidate_chunks.size()) return true;
        if (all_matches.size() < params.limit) return false;
        std::nth_element(all_matches.begin(),
                         all_matches.begin() + static_cast<ptrdiff_t>(params.limit - 1),
                         all_matches.end(),
                         [](const LogEntry& a, const LogEntry& b) { return a.timestamp > b.timestamp; });
        int64_t kth_ts = all_matches[params.limit - 1].timestamp;
        return candidate_chunks[next_chunk_idx].max_ts < kth_ts;
    };

    // Wave-based bounded parallel scan with Top-N early exit (newest chunks first)
    size_t hw = std::thread::hardware_concurrency();
    size_t wave_size = std::min<size_t>(std::max<size_t>(hw, 2), 8);
    size_t cursor = 0;

    while (cursor < candidate_chunks.size()) {
        if (can_early_exit(cursor)) {
            break;
        }
        size_t end_idx = std::min(candidate_chunks.size(), cursor + wave_size);
        size_t count = end_idx - cursor;

        if (count == 1) {
            auto chunk_matches = search_chunk_file(candidate_chunks[cursor], params, parser.get());
            all_matches.insert(all_matches.end(),
                               std::make_move_iterator(chunk_matches.begin()),
                               std::make_move_iterator(chunk_matches.end()));
        } else {
            std::vector<std::vector<LogEntry>> wave_results(count);
            std::vector<std::thread> workers;
            workers.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                workers.emplace_back([&, i, idx = cursor + i]() {
                    wave_results[i] = search_chunk_file(candidate_chunks[idx], params, parser.get());
                });
            }
            for (auto& t : workers) t.join();
            for (auto& wr : wave_results) {
                all_matches.insert(all_matches.end(),
                                   std::make_move_iterator(wr.begin()),
                                   std::make_move_iterator(wr.end()));
            }
        }
        cursor = end_idx;
    }

    result.total_matched = all_matches.size();

    std::sort(all_matches.begin(), all_matches.end(), [](const LogEntry& a, const LogEntry& b) {
        return a.timestamp > b.timestamp;
    });

    if (all_matches.size() > params.limit) {
        all_matches.resize(params.limit);
    }
    result.logs = std::move(all_matches);

    auto end_time = std::chrono::steady_clock::now();
    result.duration_ms = std::chrono::duration<double, std::milli>(end_time - start_time).count();

    return result;
}

nlohmann::json LogStorage::aggregate(const SearchParams& params, const LogSqlParser& parser) {
    auto start_time = std::chrono::steady_clock::now();
    const auto& pipe = parser.pipe();
    std::vector<std::string> req_terms = parser.required_terms();

    std::vector<ChunkMeta> candidate_chunks;
    size_t total_scanned = 0;
    {
        std::lock_guard<std::mutex> lock(metadata_mutex_);
        total_scanned = chunks_.size();
        for (const auto& ch : chunks_) {
            if (!ch.can_skip(params.from_ts, params.to_ts, params.service, params.level, params.tenant) &&
                !ch.can_skip_terms(req_terms)) {
                candidate_chunks.push_back(ch);
            }
        }
    }

    struct AggGroup {
        size_t count = 0;
        double sum = 0.0;
        size_t metric_count = 0;
        siftlog::query::TDigest digest{100.0};
    };
    std::unordered_map<std::string, AggGroup> groups;
    size_t total_matched = 0;

    auto accumulate_entry = [&](const LogEntry& log) {
        total_matched += log.repeat_count;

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
    };

    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        for (const auto& entry : current_batch_) {
            if (matches_filter(entry, params, &parser)) {
                accumulate_entry(entry);
            }
        }
    }

    bool error_only = (params.level == "ERROR");
    bool exact_level_error_query = false;
    if (!params.query.empty()) {
        std::string_view qv(params.query);
        auto pipe_pos = qv.find('|');
        if (pipe_pos != std::string_view::npos) qv = qv.substr(0, pipe_pos);
        while (!qv.empty() && std::isspace(static_cast<unsigned char>(qv.front()))) qv.remove_prefix(1);
        while (!qv.empty() && std::isspace(static_cast<unsigned char>(qv.back()))) qv.remove_suffix(1);
        if (qv.size() == 11) {
            std::string q_low(qv);
            for (char& c : q_low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (q_low == "level:error") {
                error_only = true;
                exact_level_error_query = true;
            }
        }
    }
    const bool skip_parser_on_error_rows = exact_level_error_query &&
        params.service.empty() && params.level.empty() &&
        params.tenant.empty() && params.from_ts == 0 && params.to_ts == 0;

    for (const auto& ch : candidate_chunks) {
        if (auto cached = get_cached_chunk(ch.id)) {
            if (error_only) {
                for (uint32_t row_idx : cached->error_rows) {
                    const auto& entry = cached->entries[row_idx];
                    if (skip_parser_on_error_rows || matches_filter(entry, params, &parser)) {
                        accumulate_entry(entry);
                    }
                }
            } else {
                for (const auto& entry : cached->entries) {
                    if (matches_filter(entry, params, &parser)) {
                        accumulate_entry(entry);
                    }
                }
            }
        } else {
            auto chunk_matches = search_chunk_file(ch, params, &parser);
            for (const auto& entry : chunk_matches) {
                accumulate_entry(entry);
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

    nlohmann::json aggregations_json = nlohmann::json::array();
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

    auto end_time = std::chrono::steady_clock::now();
    double duration_ms = std::chrono::duration<double, std::milli>(end_time - start_time).count();
    std::string pkind = (pipe.kind == PipeSpec::Kind::TOP) ? "top" :
                        (pipe.kind == PipeSpec::Kind::RATE ? "rate" : "stats");

    return nlohmann::json{
        {"total_scanned_chunks", total_scanned},
        {"matched_chunks", candidate_chunks.size()},
        {"total_matched", total_matched},
        {"duration_ms", duration_ms},
        {"logs", nlohmann::json::array()},
        {"pipe", {
            {"kind", pkind},
            {"group_by", pipe.group_by},
            {"metric_field", pipe.metric_field}
        }},
        {"aggregations", std::move(aggregations_json)}
    };
}

HistogramResult LogStorage::get_histogram(const SearchParams& params, int64_t step_seconds) {
    auto start_time = std::chrono::steady_clock::now();
    HistogramResult res;

    int64_t now_ms = LogEntry::now_ms();
    int64_t from_ts = params.from_ts > 0 ? params.from_ts : (now_ms - 3600 * 1000LL);
    int64_t to_ts = params.to_ts > 0 ? params.to_ts : now_ms;
    if (to_ts <= from_ts) {
        to_ts = from_ts + 3600 * 1000LL;
    }

    int64_t range_ms = to_ts - from_ts;
    int64_t step_ms = step_seconds > 0 ? (step_seconds * 1000LL) : std::max<int64_t>(1000LL, range_ms / 30LL);
    res.step_seconds = step_ms / 1000LL;

    size_t num_buckets = static_cast<size_t>(range_ms / step_ms) + 1;
    if (num_buckets > 500) num_buckets = 500;
    res.buckets.resize(num_buckets);
    for (size_t i = 0; i < num_buckets; ++i) {
        res.buckets[i].timestamp = from_ts + static_cast<int64_t>(i) * step_ms;
    }

    std::unique_ptr<LogSqlParser> parser;
    std::vector<std::string> req_terms;
    if (!params.query.empty()) {
        parser = std::make_unique<LogSqlParser>(params.query);
        req_terms = parser->required_terms();
    }

    auto record_entry = [&](const LogEntry& entry) {
        if (!matches_filter(entry, params, parser.get())) return;
        if (entry.timestamp < from_ts || entry.timestamp > to_ts) return;
        size_t b_idx = static_cast<size_t>((entry.timestamp - from_ts) / step_ms);
        if (b_idx < res.buckets.size()) {
            res.buckets[b_idx].total++;
            if (entry.level == "ERROR" || entry.level == "FATAL") {
                res.buckets[b_idx].error++;
            } else if (entry.level == "WARN") {
                res.buckets[b_idx].warn++;
            } else {
                res.buckets[b_idx].info++;
            }
        }
    };

    std::vector<ChunkMeta> candidate_chunks;
    {
        std::lock_guard<std::mutex> lock(metadata_mutex_);
        for (const auto& ch : chunks_) {
            if (!ch.can_skip(from_ts, to_ts, params.service, params.level, params.tenant) &&
                !ch.can_skip_terms(req_terms)) {
                candidate_chunks.push_back(ch);
            }
        }
    }

    for (const auto& ch : candidate_chunks) {
        auto logs = search_chunk_file(ch, params, parser.get());
        for (const auto& log : logs) {
            record_entry(log);
        }
    }

    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        for (const auto& entry : current_batch_) {
            record_entry(entry);
        }
    }

    auto end_time = std::chrono::steady_clock::now();
    res.duration_ms = std::chrono::duration<double, std::milli>(end_time - start_time).count();
    return res;
}

StorageStats LogStorage::get_stats() {
    StorageStats stats;
    stats.total_logs_ingested = total_logs_ingested_.load(std::memory_order_relaxed);
    stats.disk_bytes_compressed = total_compressed_bytes_.load(std::memory_order_relaxed);
    stats.disk_bytes_uncompressed = total_uncompressed_bytes_.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> clock(cache_mutex_);
        stats.cache_used_bytes = cache_used_bytes_;
        stats.cache_budget_bytes = cache_budget_bytes_;
    }

    std::lock_guard<std::mutex> lock(metadata_mutex_);
    stats.total_chunks_on_disk = chunks_.size();
    stats.known_services.assign(known_services_.begin(), known_services_.end());
    std::sort(stats.known_services.begin(), stats.known_services.end());
    return stats;
}

AnalyticsResult LogStorage::get_analytics(int64_t from_ts, int64_t to_ts, const std::string& tenant) {
    auto start_time = std::chrono::steady_clock::now();
    AnalyticsResult res;
    std::vector<ChunkMeta> error_chunks;

    {
        std::lock_guard<std::mutex> lock(metadata_mutex_);
        for (const auto& ch : chunks_) {
            if (from_ts > 0 && ch.max_ts < from_ts) continue;
            if (to_ts > 0 && ch.min_ts > to_ts) continue;
            if (!tenant.empty() && tenant != "*" && !ch.tenants.empty() && !ch.tenants.count(tenant)) continue;

            if (!ch.service_counts.empty()) {
                for (const auto& [svc, cnt] : ch.service_counts) {
                    res.service_totals[svc] += cnt;
                }
            } else if (!ch.services.empty()) {
                size_t per_svc = std::max<size_t>(1, ch.count / ch.services.size());
                for (const auto& svc : ch.services) {
                    res.service_totals[svc] += per_svc;
                }
            }

            if (!ch.level_counts.empty()) {
                for (const auto& [lvl, cnt] : ch.level_counts) {
                    res.level_totals[lvl] += cnt;
                    res.total_logs += cnt;
                    if (lvl == "ERROR" || lvl == "FATAL") res.total_errors += cnt;
                    else if (lvl == "WARN") res.total_warns += cnt;
                }
            } else {
                res.total_logs += ch.count;
            }

            if (ch.levels.count("ERROR") || ch.levels.count("FATAL")) {
                error_chunks.push_back(ch);
            }
        }
    }

    std::unordered_map<std::string, size_t> err_msg_counts;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        for (const auto& e : current_batch_) {
            if (from_ts > 0 && e.timestamp < from_ts) continue;
            if (to_ts > 0 && e.timestamp > to_ts) continue;
            res.service_totals[e.service] += e.repeat_count;
            res.level_totals[e.level] += e.repeat_count;
            res.total_logs += e.repeat_count;
            if (e.level == "ERROR" || e.level == "FATAL") {
                res.total_errors += e.repeat_count;
                err_msg_counts[e.service + ": " + e.message] += e.repeat_count;
            } else if (e.level == "WARN") {
                res.total_warns += e.repeat_count;
            }
        }
    }

    // Sample up to 8 most recent error chunks for top error messages without scanning the full archive
    std::sort(error_chunks.begin(), error_chunks.end(), [](const ChunkMeta& a, const ChunkMeta& b) {
        return a.max_ts > b.max_ts;
    });
    if (error_chunks.size() > 8) error_chunks.resize(8);

    SearchParams err_params;
    err_params.from_ts = from_ts;
    err_params.to_ts = to_ts;
    err_params.level = "ERROR";
    for (const auto& ch : error_chunks) {
        for (const auto& log : search_chunk_file(ch, err_params, nullptr)) {
            err_msg_counts[log.service + ": " + log.message] += log.repeat_count;
        }
    }

    res.top_errors.assign(err_msg_counts.begin(), err_msg_counts.end());
    std::sort(res.top_errors.begin(), res.top_errors.end(), [](const auto& a, const auto& b) {
        return a.second > b.second;
    });
    if (res.top_errors.size() > 10) res.top_errors.resize(10);

    auto end_time = std::chrono::steady_clock::now();
    res.duration_ms = std::chrono::duration<double, std::milli>(end_time - start_time).count();
    return res;
}

std::vector<LogEntry> LogStorage::get_trace(const std::string& trace_id, const std::string& tenant) {
    if (trace_id.empty()) return {};

    std::vector<LogEntry> matched;

    // 1. Scan in-memory batch
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        for (const auto& log : current_batch_) {
            if (!tenant.empty() && tenant != "*" && log.tenant != tenant) continue;
            if (log.trace_id == trace_id ||
                log.message.find(trace_id) != std::string::npos ||
                log.raw_json.find(trace_id) != std::string::npos) {
                matched.push_back(log);
            }
        }
    }

    // 2. Use RoaringBitmap High-Cardinality Index + Bloom fallback for candidate chunks
    std::vector<ChunkMeta> candidate_chunks;
    {
        std::lock_guard<std::mutex> lock(metadata_mutex_);
        if (const auto* bm = trace_index_.lookup(trace_id)) {
            for (uint32_t idx : bm->to_vector()) {
                if (idx < chunks_.size()) {
                    const auto& ch = chunks_[idx];
                    if (!tenant.empty() && tenant != "*" && !ch.tenants.empty() && !ch.tenants.count(tenant)) continue;
                    candidate_chunks.push_back(ch);
                }
            }
        } else {
            for (const auto& ch : chunks_) {
                if (!tenant.empty() && tenant != "*" && !ch.tenants.empty() && !ch.tenants.count(tenant)) continue;
                if (ch.has_bloom && !ch.bloom.might_contain_text(trace_id)) continue;
                candidate_chunks.push_back(ch);
            }
        }
    }

    SearchParams trc_params;
    trc_params.tenant = tenant;
    trc_params.query = "\"" + trace_id + "\"";
    LogSqlParser trc_parser(trc_params.query);
    for (const auto& ch : candidate_chunks) {
        auto rows = search_chunk_file(ch, trc_params, &trc_parser);
        for (auto& r : rows) {
            matched.push_back(std::move(r));
        }
    }

    // Sort chronologically (earliest span first)
    std::sort(matched.begin(), matched.end(), [](const LogEntry& a, const LogEntry& b) {
        return a.timestamp < b.timestamp;
    });

    return matched;
}

void LogStorage::export_ndjson(std::ostream& out, const std::string& tenant) {
    std::vector<ChunkMeta> chunks_copy;
    {
        std::lock_guard<std::mutex> lock(metadata_mutex_);
        chunks_copy = chunks_;
    }
    SearchParams p;
    p.tenant = tenant;
    for (const auto& ch : chunks_copy) {
        if (!tenant.empty() && tenant != "*" && !ch.tenants.empty() && !ch.tenants.count(tenant)) continue;
        for (const auto& entry : search_chunk_file(ch, p, nullptr)) {
            out << entry.to_json().dump() << '\n';
        }
    }
    std::lock_guard<std::mutex> qlock(queue_mutex_);
    for (const auto& entry : current_batch_) {
        if (!tenant.empty() && tenant != "*" && entry.tenant != tenant) continue;
        out << entry.to_json().dump() << '\n';
    }
}
