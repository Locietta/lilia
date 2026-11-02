#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <lilia/error.h>
#include <lilia/provider/anthropic.h>
#include <lilia/provider/common.h>
#include <lilia/provider/history.h>

namespace lilia::anthropic::protocol {

/// Encode one Anthropic Messages API request from the neutral transcript.
Result<std::string> encode_complete_request(const provider::History &history, const std::vector<provider::ToolDefinition> &tools,
                                            const ClientOptions &options);

/// Decode a non-2xx response body into an error, classifying context-window
/// rejections with ErrorCode::CONTEXT_EXHAUSTED.
Error decode_status_error(int status, std::string_view body, std::string request_id,
                          std::optional<std::chrono::milliseconds> retry_after = std::nullopt);

} // namespace lilia::anthropic::protocol
