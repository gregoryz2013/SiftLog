#include "search/query_parser.hpp"
#include <algorithm>
#include <cctype>

std::string LogSqlParser::to_lower(std::string_view str) {
    std::string out;
    out.reserve(str.size());
    for (char c : str) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

LogSqlParser::LogSqlParser(std::string_view query_str) {
    // Split on unquoted '|' for aggregation pipes (e.g. `level:ERROR | stats count() by service`)
    size_t pipe_pos = std::string_view::npos;
    char in_quote = 0;
    for (size_t i = 0; i < query_str.size(); ++i) {
        char c = query_str[i];
        if (in_quote) {
            if (c == in_quote) in_quote = 0;
        } else if (c == '"' || c == '\'') {
            in_quote = c;
        } else if (c == '|') {
            pipe_pos = i;
            break;
        }
    }

    if (pipe_pos != std::string_view::npos) {
        tokenize(query_str.substr(0, pipe_pos));
        parse_pipe(query_str.substr(pipe_pos + 1));
    } else {
        tokenize(query_str);
    }
}

void LogSqlParser::parse_pipe(std::string_view pipe_str) {
    std::string lower = to_lower(pipe_str);
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < lower.size()) {
        while (i < lower.size() && std::isspace(static_cast<unsigned char>(lower[i]))) ++i;
        size_t s = i;
        while (i < lower.size() && !std::isspace(static_cast<unsigned char>(lower[i]))) ++i;
        if (i > s) parts.push_back(lower.substr(s, i - s));
    }
    if (parts.empty()) return;

    if (parts[0] == "stats") {
        pipe_.kind = PipeSpec::Kind::STATS_COUNT;
        pipe_.group_by = "service";
        for (size_t idx = 1; idx < parts.size(); ++idx) {
            const auto& tok = parts[idx];
            if (tok == "by" && idx + 1 < parts.size()) {
                pipe_.group_by = parts[idx + 1];
                break;
            }
            // Parse avg(field), p50(field), p95(field), p99(field), quantile(0.95, field)
            auto lp = tok.find('(');
            auto rp = tok.find(')');
            if (lp != std::string::npos && rp != std::string::npos && rp > lp + 1) {
                std::string inner = tok.substr(lp + 1, rp - lp - 1);
                auto comma = inner.find(',');
                if (comma != std::string::npos) inner = inner.substr(comma + 1);
                while (!inner.empty() && (inner.front() == ' ' || inner.front() == ',')) inner.erase(inner.begin());
                if (!inner.empty() && inner != ")") pipe_.metric_field = inner;
            }
        }
    } else if (parts[0] == "rate") {
        pipe_.kind = PipeSpec::Kind::RATE;
        pipe_.group_by = "service";
        pipe_.rate_window_ms = 60000;
        for (size_t idx = 1; idx < parts.size(); ++idx) {
            if (parts[idx] == "by" && idx + 1 < parts.size()) {
                pipe_.group_by = parts[idx + 1];
                break;
            }
            if (parts[idx].back() == 's' && parts[idx].size() >= 2) {
                try { pipe_.rate_window_ms = std::max<int64_t>(1000, std::stoll(parts[idx]) * 1000LL); } catch (...) {}
            } else if (parts[idx].back() == 'm' && parts[idx].size() >= 2) {
                try { pipe_.rate_window_ms = std::max<int64_t>(60000, std::stoll(parts[idx]) * 60000LL); } catch (...) {}
            }
        }
    } else if (parts[0] == "top") {
        pipe_.kind = PipeSpec::Kind::TOP;
        pipe_.top_n = 10;
        pipe_.group_by = "message";
        if (parts.size() >= 2) {
            try {
                size_t n = std::stoull(parts[1]);
                pipe_.top_n = std::clamp<size_t>(n, 1, 100);
                if (parts.size() >= 3) pipe_.group_by = parts[2];
            } catch (...) {
                pipe_.group_by = parts[1];
            }
        }
    }
}

bool LogSqlParser::wildcard_match(std::string_view text, std::string_view pat) noexcept {
    size_t ti = 0, pi = 0, star = std::string_view::npos, match_ti = 0;
    while (ti < text.size()) {
        if (pi < pat.size() && (pat[pi] == text[ti] || pat[pi] == '?')) {
            ++ti;
            ++pi;
        } else if (pi < pat.size() && pat[pi] == '*') {
            star = pi++;
            match_ti = ti;
        } else if (star != std::string_view::npos) {
            pi = star + 1;
            ti = ++match_ti;
        } else {
            return false;
        }
    }
    while (pi < pat.size() && pat[pi] == '*') ++pi;
    return pi == pat.size();
}

void LogSqlParser::tokenize(std::string_view query_str) {
    tokens_.clear();
    size_t i = 0;
    const size_t n = query_str.size();

    while (i < n) {
        // Skip whitespace
        while (i < n && std::isspace(static_cast<unsigned char>(query_str[i]))) {
            ++i;
        }
        if (i >= n) break;

        // Check for NOT / !
        if (query_str[i] == '!') {
            tokens_.push_back({TokenType::NOT, "!", ""});
            ++i;
            continue;
        }

        // Quoted string
        if (query_str[i] == '"' || query_str[i] == '\'') {
            char quote = query_str[i++];
            size_t start = i;
            while (i < n && query_str[i] != quote) {
                ++i;
            }
            std::string text(query_str.substr(start, i - start));
            if (i < n) ++i; // skip closing quote
            tokens_.push_back({TokenType::STRING, to_lower(text), ""});
            continue;
        }

        // Read word
        size_t start = i;
        while (i < n && !std::isspace(static_cast<unsigned char>(query_str[i])) && query_str[i] != '"' && query_str[i] != '\'') {
            ++i;
        }
        std::string_view word = query_str.substr(start, i - start);

        // Check keywords
        if (word == "AND" || word == "and" || word == "&&") {
            tokens_.push_back({TokenType::AND, "AND", ""});
        } else if (word == "OR" || word == "or" || word == "||") {
            tokens_.push_back({TokenType::OR, "OR", ""});
        } else if (word == "NOT" || word == "not") {
            tokens_.push_back({TokenType::NOT, "NOT", ""});
        } else {
            // Check field filter (e.g. service:auth or level:ERROR)
            auto colon = word.find(':');
            if (colon != std::string_view::npos && colon > 0 && colon + 1 < word.size()) {
                std::string field = to_lower(word.substr(0, colon));
                std::string val = to_lower(word.substr(colon + 1));
                tokens_.push_back({TokenType::FIELD_FILTER, val, field});
            } else {
                tokens_.push_back({TokenType::STRING, to_lower(word), ""});
            }
        }
    }
}

bool LogSqlParser::matches(const LogEntry& entry) const {
    if (tokens_.empty()) return true;

    auto ascii_lower = [](char c) noexcept -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    auto ci_contains = [&](std::string_view hay, std::string_view lower_needle) noexcept -> bool {
        if (lower_needle.empty()) return true;
        if (hay.size() < lower_needle.size()) return false;
        const size_t limit = hay.size() - lower_needle.size();
        const char first = lower_needle[0];
        for (size_t i = 0; i <= limit; ++i) {
            if (ascii_lower(hay[i]) == first) {
                bool ok = true;
                for (size_t j = 1; j < lower_needle.size(); ++j) {
                    if (ascii_lower(hay[i + j]) != lower_needle[j]) {
                        ok = false;
                        break;
                    }
                }
                if (ok) return true;
            }
        }
        return false;
    };
    auto ci_equals = [&](std::string_view hay, std::string_view lower_needle) noexcept -> bool {
        if (hay.size() != lower_needle.size()) return false;
        for (size_t i = 0; i < hay.size(); ++i) {
            if (ascii_lower(hay[i]) != lower_needle[i]) return false;
        }
        return true;
    };
    auto ci_wildcard = [&](std::string_view text, std::string_view lower_pat) noexcept -> bool {
        size_t ti = 0, pi = 0, star = std::string_view::npos, match_ti = 0;
        while (ti < text.size()) {
            if (pi < lower_pat.size() && (lower_pat[pi] == ascii_lower(text[ti]) || lower_pat[pi] == '?')) {
                ++ti; ++pi;
            } else if (pi < lower_pat.size() && lower_pat[pi] == '*') {
                star = pi++; match_ti = ti;
            } else if (star != std::string_view::npos) {
                pi = star + 1; ti = ++match_ti;
            } else {
                return false;
            }
        }
        while (pi < lower_pat.size() && lower_pat[pi] == '*') ++pi;
        return pi == lower_pat.size();
    };

    auto eval_token = [&](const QueryToken& t) -> bool {
        if (t.type == TokenType::FIELD_FILTER) {
            if (t.field == "service" || t.field == "app") {
                if (t.value.find('*') != std::string::npos || t.value.find('?') != std::string::npos) {
                    return ci_wildcard(entry.service, t.value);
                }
                return ci_equals(entry.service, t.value) || ci_contains(entry.service, t.value);
            }
            if (t.field == "level" || t.field == "lvl") {
                return ci_equals(entry.level, t.value);
            }
            if (t.field == "trace_id" || t.field == "traceid") {
                return ci_equals(entry.trace_id, t.value) || ci_contains(entry.trace_id, t.value);
            }
            if (ci_contains(entry.message, t.value)) return true;
            std::string needle = "\"" + t.field + "\":\"" + t.value + "\"";
            if (ci_contains(entry.raw_json, needle)) return true;
            std::string needle_num = "\"" + t.field + "\":" + t.value;
            return ci_contains(entry.raw_json, needle_num);
        }
        if (t.type == TokenType::STRING) {
            if (t.value.find('*') != std::string::npos || t.value.find('?') != std::string::npos) {
                return ci_wildcard(entry.message, t.value) || ci_wildcard(entry.raw_json, t.value);
            }
            if (!entry.trace_id.empty() && ci_equals(entry.trace_id, t.value)) return true;
            return ci_contains(entry.message, t.value) || ci_contains(entry.raw_json, t.value);
        }
        return true;
    };

    // Evaluator with support for AND, OR, NOT
    bool overall_result = true;
    bool current_or_branch = false;
    bool has_or = false;
    bool negate_next = false;

    for (size_t i = 0; i < tokens_.size(); ++i) {
        const auto& t = tokens_[i];

        if (t.type == TokenType::NOT) {
            negate_next = true;
            continue;
        }
        if (t.type == TokenType::AND) {
            continue; // AND is default conjunction
        }
        if (t.type == TokenType::OR) {
            has_or = true;
            continue;
        }

        bool match = eval_token(t);
        if (negate_next) {
            match = !match;
            negate_next = false;
        }

        if (has_or) {
            current_or_branch = current_or_branch || match;
            has_or = false;
        } else {
            if (i > 0 && (tokens_[i - 1].type == TokenType::STRING || tokens_[i - 1].type == TokenType::FIELD_FILTER)) {
                // Default implicit AND
                overall_result = overall_result && match;
            } else {
                current_or_branch = match;
            }
        }
    }

    return overall_result && current_or_branch;
}

std::vector<std::string> LogSqlParser::required_terms() const {
    std::vector<std::string> terms;
    // If query uses OR, we cannot safely require any single term across the whole chunk
    for (const auto& t : tokens_) {
        if (t.type == TokenType::OR) {
            return {};
        }
    }

    bool negate_next = false;
    for (const auto& t : tokens_) {
        if (t.type == TokenType::NOT) {
            negate_next = true;
            continue;
        }
        if (t.type == TokenType::AND) {
            continue;
        }
        if (negate_next) {
            negate_next = false;
            continue;
        }
        if (t.type == TokenType::STRING && t.value.size() >= 2 && t.value.find('*') == std::string::npos) {
            terms.push_back(t.value);
        } else if (t.type == TokenType::FIELD_FILTER && t.field != "level" && t.field != "lvl" &&
                   t.value.size() >= 2 && t.value.find('*') == std::string::npos) {
            terms.push_back(t.value);
        }
    }
    return terms;
}
