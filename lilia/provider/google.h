#pragma once

#include <chrono>
#include <optional>
#include <string>

#include <lighter/http/http.h>

#include <lilia/provider/auth.h>
#include <lilia/provider/provider.h>

namespace lilia::google {

struct ClientOptions {
    provider::AuthResolver auth;
    std::string base_url = "https://generativelanguage.googleapis.com";
    std::string model;
    std::optional<std::string> service_tier;
    u32 max_tokens = 8192;
    /// Normalized by model generation: Gemini 3+ uses uppercase thinkingLevel;
    /// older models use thinkingBudget (LOW/MEDIUM/HIGH map to 1024/8192/24576).
    std::optional<glz::generic> thinking;
    std::string kind = "google";
    bool require_tool = false;
    usize max_retries = 2;
    std::chrono::milliseconds initial_retry_delay{500};
};

/// Buffered generateContent client; publishes completed items after validation.
struct Client {
    explicit Client(ClientOptions options);
    lighter::Task<provider::ProviderCallCompletion, Error> complete(const provider::History &history,
                                                                    const std::vector<provider::ToolDefinition> &tools,
                                                                    const provider::StreamCallbacks &callbacks,
                                                                    const provider::CallContext &context);

    ClientOptions options;
    lighter::http::Client http_client;
};

} // namespace lilia::google
