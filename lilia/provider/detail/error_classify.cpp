#include "error_classify.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>

#include <lilia/json.h>
#include <lilia/text.h>

namespace lilia::provider::detail {
namespace {

using Json = glz::generic;

constexpr i64 k_max_retry_delay_seconds = 30 * 86'400;
constexpr usize k_max_error_snippet_bytes = 240;
constexpr double k_max_safe_json_int = 9'007'199'254'740'992.0; // 2^53

bool is_ascii_word_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

bool contains_word(std::string_view haystack, std::string_view word) {
    usize pos = 0;
    while ((pos = haystack.find(word, pos)) != std::string_view::npos) {
        const bool left_ok = pos == 0 || !is_ascii_word_char(haystack[pos - 1]);
        const bool right_ok = pos + word.size() == haystack.size() || !is_ascii_word_char(haystack[pos + word.size()]);
        if (left_ok && right_ok) return true;
        pos += word.size();
    }
    return false;
}

/// Parses protobuf JSON Duration strings such as "3600s" or "12.5s".
std::optional<std::chrono::milliseconds> parse_google_duration(std::string_view raw) {
    if (raw.size() < 2 || raw.back() != 's') return std::nullopt;
    raw.remove_suffix(1);
    if (raw.empty() || raw.front() == '-') return std::nullopt;

    const auto dot = raw.find('.');
    const auto sec_part = dot == std::string_view::npos ? raw : raw.substr(0, dot);
    if (sec_part.empty()) return std::nullopt;

    i64 seconds = 0;
    const auto sec_res = std::from_chars(sec_part.data(), sec_part.data() + sec_part.size(), seconds);
    if (sec_res.ec != std::errc{} || sec_res.ptr != sec_part.data() + sec_part.size() || seconds < 0) return std::nullopt;

    i64 millis = 0;
    if (dot != std::string_view::npos) {
        const auto frac = raw.substr(dot + 1);
        if (frac.empty()) return std::nullopt;
        for (const char c : frac) {
            if (c < '0' || c > '9') return std::nullopt;
        }
        i64 scale = 100;
        for (usize i = 0; i < std::min<usize>(frac.size(), 3); ++i, scale /= 10) {
            millis += static_cast<i64>(frac[i] - '0') * scale;
        }
    }

    const i64 clamped_seconds = std::min(seconds, k_max_retry_delay_seconds);
    const i64 total_ms = clamped_seconds * 1000 + (seconds > k_max_retry_delay_seconds ? 0 : millis);
    if (total_ms <= 0) return std::nullopt;
    return std::chrono::milliseconds(total_ms);
}

bool mentions_short_window(std::string_view lower) {
    static constexpr std::array<std::string_view, 8> k_short_phrases{
        "per minute", "per-minute", "per_minute", "perminute", "per second", "per-second", "per_second", "persecond",
    };
    for (const auto phrase : k_short_phrases) {
        if (lower.contains(phrase)) return true;
    }
    return contains_word(lower, "rpm") || contains_word(lower, "tpm");
}

bool is_zero_quota_value(const Json *value) {
    if (!value) return false;
    if (value->is_string()) return value->get_string() == "0";
    if (value->is_number()) return value->get_number() == 0.0;
    return false;
}

} // namespace

std::optional<std::chrono::milliseconds> parse_retry_after(std::optional<std::string_view> header) {
    if (!header) return std::nullopt;
    const auto cleaned = trim(*header);
    if (cleaned.empty()) return std::nullopt;
    u32 seconds = 0;
    const auto parsed = std::from_chars(cleaned.data(), cleaned.data() + cleaned.size(), seconds);
    if (parsed.ec != std::errc{} || parsed.ptr != cleaned.data() + cleaned.size()) return std::nullopt;
    return std::chrono::seconds(seconds);
}

std::string error_body_snippet(std::string_view raw) {
    const auto cleaned = trim(raw);
    if (cleaned.empty()) return {};
    const bool truncated = cleaned.size() > k_max_error_snippet_bytes;
    std::string out = bounded_utf8(cleaned, k_max_error_snippet_bytes);
    for (char &ch : out) {
        if (ch == '\r' || ch == '\n') ch = ' ';
    }
    if (truncated) out += "...";
    return out;
}

std::optional<int> safe_http_code(const glz::generic *value) {
    if (!value || !value->is_number()) return std::nullopt;
    const double number = value->get_number();
    if (!std::isfinite(number) || std::trunc(number) != number) return std::nullopt;
    if (number < 100.0 || number > 999.0) return std::nullopt;
    return static_cast<int>(number);
}

u64 safe_usage_count(const glz::generic *value) {
    if (!value || !value->is_number()) return 0;
    const double number = value->get_number();
    if (!std::isfinite(number) || number < 0.0 || number > k_max_safe_json_int) return 0;
    return static_cast<u64>(number);
}

void classify_content_blocked(Error &error) {
    if (error.code != ErrorCode::NONE || error.kind != ErrorKind::HTTP_STATUS || error.status != 400) return;
    const auto lower_type = to_lower_ascii(error.api_type);
    if (lower_type == "prohibited_content") {
        error.code = ErrorCode::CONTENT_BLOCKED;
        return;
    }
    const auto lower_detail = to_lower_ascii(error.detail);
    if (lower_detail.contains("prohibited_content") || lower_detail.contains("input blocked") || lower_detail.contains("violates google")) {
        error.code = ErrorCode::CONTENT_BLOCKED;
    }
}

void classify_google_context_exhausted(Error &error) {
    if (error.code != ErrorCode::NONE) return;
    if (error.status == 400 && error.api_type == "INVALID_ARGUMENT" && error.detail.contains("The input token count") &&
        error.detail.contains("exceeds")) {
        error.code = ErrorCode::CONTEXT_EXHAUSTED;
    }
}

void apply_google_error_details(const glz::generic &error_object, Error &error) {
    const auto *details = field(error_object, "details");
    if (!details || !details->is_array()) return;

    for (const auto &entry : details->get_array()) {
        if (!entry.is_object()) continue;
        const auto type = string_field(entry, "@type");
        if (type.ends_with("google.rpc.RetryInfo") || type.ends_with("/RetryInfo")) {
            if (!error.retry_after.has_value()) {
                if (const auto delay = parse_google_duration(string_field(entry, "retryDelay"))) {
                    error.retry_after = *delay;
                }
            }
        } else if (type.ends_with("google.rpc.ErrorInfo") || type.ends_with("/ErrorInfo")) {
            const auto reason = to_lower_ascii(string_field(entry, "reason"));
            if (reason.contains("spending_cap") || reason.contains("billing_disabled") || reason == "insufficient_quota" ||
                reason == "quota_exceeded_daily" || reason == "quota_exceeded_monthly") {
                if (error.code == ErrorCode::NONE) error.code = ErrorCode::QUOTA_EXHAUSTED;
            }
        } else if (type.ends_with("google.rpc.QuotaFailure") || type.ends_with("/QuotaFailure")) {
            const auto *violations = field(entry, "violations");
            if (!violations || !violations->is_array() || violations->get_array().empty()) continue;

            bool saw_violation = false;
            bool all_persistent = true;
            bool any_short_window = false;
            for (const auto &violation : violations->get_array()) {
                if (!violation.is_object()) continue;
                saw_violation = true;
                const auto quota_id = to_lower_ascii(string_field(violation, "quotaId"));
                const auto quota_metric = to_lower_ascii(string_field(violation, "quotaMetric"));
                const auto combined = quota_id + " " + quota_metric;
                if (mentions_short_window(combined)) {
                    any_short_window = true;
                    all_persistent = false;
                    continue;
                }
                const bool long_window = quota_id.contains("perday") || quota_id.contains("per_day") || quota_id.contains("daily") ||
                                         quota_id.contains("permonth") || quota_id.contains("per_month") || quota_id.contains("monthly");
                const bool zero_limit = is_zero_quota_value(field(violation, "quotaValue"));
                if (!long_window && !zero_limit) all_persistent = false;
            }
            if (saw_violation && all_persistent && !any_short_window && error.code == ErrorCode::NONE) {
                error.code = ErrorCode::QUOTA_EXHAUSTED;
            }
        }
    }
}

void classify_quota_error(Error &error) {
    if (error.code != ErrorCode::NONE) return;
    if (error.kind != ErrorKind::HTTP_STATUS) return;

    if (error.status == 402) {
        error.code = ErrorCode::QUOTA_EXHAUSTED;
        return;
    }

    const auto lower_type = to_lower_ascii(error.api_type);
    if (lower_type == "insufficient_quota" || lower_type == "billing_error" || lower_type == "spending_limit_reached" ||
        lower_type == "credit_balance_too_low") {
        error.code = ErrorCode::QUOTA_EXHAUSTED;
        return;
    }

    const bool rate_limit_envelope =
        error.status == 429 || (error.status == 0 && (lower_type == "rate_limit_error" || lower_type == "resource_exhausted"));
    if (!rate_limit_envelope) return;

    const auto lower_detail = to_lower_ascii(error.detail);
    if (mentions_short_window(lower_detail)) return;

    static constexpr std::array<std::string_view, 20> k_quota_phrases{
        "spending cap",          "spend cap",
        "spending limit",        "spend limit",
        "budget exceeded",       "monthly limit",
        "monthly quota",         "monthly usage limit",
        "daily limit",           "daily quota",
        "insufficient balance",  "insufficient_balance",
        "insufficient credit",   "credit balance is too low",
        "out of credits",        "insufficient_quota",
        "exceeded your monthly", "exceeded its monthly",
        "exceeded your daily",   "exceeded its daily",
    };
    for (const auto phrase : k_quota_phrases) {
        if (lower_detail.contains(phrase)) {
            error.code = ErrorCode::QUOTA_EXHAUSTED;
            return;
        }
    }

    if (lower_detail.contains("limit: 0") && (lower_type == "resource_exhausted" || lower_detail.contains("quota"))) {
        error.code = ErrorCode::QUOTA_EXHAUSTED;
    }
}

} // namespace lilia::provider::detail
