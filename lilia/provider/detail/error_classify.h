#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

#include <glaze/json.hpp>

#include <lighter/types.hpp>

#include <lilia/error.h>

namespace lilia::provider::detail {

using namespace lighter::types;

/// Parses a non-negative integer `Retry-After` header in seconds.
std::optional<std::chrono::milliseconds> parse_retry_after(std::optional<std::string_view> header);

/// Returns a bounded, valid-UTF-8 single-line snippet of an error response body.
std::string error_body_snippet(std::string_view raw);

/// Extracts a finite integer HTTP status code in [100, 999] from a JSON value.
std::optional<int> safe_http_code(const glz::generic *value);

/// Extracts a finite non-negative integer token count <= 2^53 from a JSON value.
u64 safe_usage_count(const glz::generic *value);

/// Classifies non-transient spending-cap, billing, or daily/monthly quota
/// rejections as ErrorCode::QUOTA_EXHAUSTED, leaving transient RPM/TPM 429s
/// retryable.
void classify_quota_error(Error &error);

/// Classifies Google safety/prohibited-content HTTP 400 rejections as
/// ErrorCode::CONTENT_BLOCKED.
void classify_content_blocked(Error &error);

/// Classifies Google input-token-count overflow HTTP 400 rejections as
/// ErrorCode::CONTEXT_EXHAUSTED.
void classify_google_context_exhausted(Error &error);

/// Inspects Google RPC `error.details` (RetryInfo, ErrorInfo, QuotaFailure)
/// to populate `retry_after` (when absent) and classify `QUOTA_EXHAUSTED`.
void apply_google_error_details(const glz::generic &error_object, Error &error);

} // namespace lilia::provider::detail
