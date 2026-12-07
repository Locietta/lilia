#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

#include <lighter/http/http.h>

#include <lilia/provider/auth.h>
#include <lilia/provider/decision.h>

namespace lilia::google_decision {

struct ClientOptions {
    provider::AuthResolver auth;
    /// "google" (Gemini Decisions /v1beta/decisions) or "opencode" (SystemOne /systemone/v1/systemone).
    std::string provider = "google";
    std::string base_url = "https://generativelanguage.googleapis.com";
    std::string model = "gemini-decision-1";
    usize max_retries = 1;
    std::chrono::milliseconds initial_retry_delay{300};
};

namespace protocol {

std::string request_url(const ClientOptions &options);
Result<std::string> encode_request(const provider::DecisionRequest &request, const ClientOptions &options);
Result<provider::DecisionResult> decode_response(std::string_view body, const provider::DecisionRequest &request, std::string_view model);
Error decode_status_error(int status, std::string_view body, std::string request_id = {},
                          std::optional<std::chrono::milliseconds> retry_after = {});

} // namespace protocol

/// Client for Gemini Decisions (/v1beta/decisions) and OpenCode SystemOne (/systemone/v1/systemone).
struct Client {
    explicit Client(ClientOptions options);
    lighter::Task<provider::DecisionResult, Error> decide(const provider::DecisionRequest &request);

    ClientOptions options;
    lighter::http::Client http_client;
};

} // namespace lilia::google_decision
