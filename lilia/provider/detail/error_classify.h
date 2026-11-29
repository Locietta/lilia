#pragma once

#include <glaze/json.hpp>

#include <lilia/error.h>

namespace lilia::provider::detail {

/// Classifies non-transient spending-cap, billing, or daily/monthly quota
/// rejections as ErrorCode::QUOTA_EXHAUSTED, leaving transient RPM/TPM 429s
/// retryable.
void classify_quota_error(Error &error);

/// Inspects Google RPC `error.details` (RetryInfo, ErrorInfo, QuotaFailure)
/// to populate `retry_after` (when absent) and classify `QUOTA_EXHAUSTED`.
void apply_google_error_details(const glz::generic &error_object, Error &error);

} // namespace lilia::provider::detail
