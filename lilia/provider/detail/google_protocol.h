#pragma once

#include <lilia/provider/google.h>

namespace lilia::google::protocol {

/// A root URL may include /v1/projects/{project}/locations/{location} for standard Vertex.
std::string request_url(const ClientOptions &options);
Result<std::string> encode_complete_request(const provider::History &history, const std::vector<provider::ToolDefinition> &tools,
                                            const ClientOptions &options);
Result<provider::ProviderCallCompletion> decode_response(std::string_view body, const provider::StreamCallbacks &callbacks,
                                                         std::string_view model);
Error decode_status_error(int status, std::string_view body, std::string request_id = {},
                          std::optional<std::chrono::milliseconds> retry_after = {});

} // namespace lilia::google::protocol
