#pragma once

#include <string_view>

#include <lilia/provider/anthropic.h>
#include <lilia/provider/provider.h>

namespace lilia::opencode {

/// OpenCode Go's API root; each protocol lives under it ("/anthropic",
/// "/openai", ...).
inline constexpr std::string_view k_base_url = "https://opencode.ai/inference/go";

/// The Anthropic client set up for OpenCode: `options.base_url` is the API
/// root (k_base_url, or a stand-in in tests), requests go to its Anthropic
/// route, and each carries the conversation (CallContext::session) in
/// "x-opencode-session", without which OpenCode refuses it, and lilia's
/// User-Agent, as OpenCode asks of clients.
///
/// Every model lilia uses is served on the Anthropic route: Claude, Qwen and
/// MiniMax by OpenCode's docs, DeepSeek as well though they list it under
/// Chat Completions (checked 2026-10-22). Should a model come only as Chat
/// Completions or Responses, this is where its protocol gets chosen.
anthropic::ClientOptions client_options(anthropic::ClientOptions options);

provider::Provider make_client(anthropic::ClientOptions options);

} // namespace lilia::opencode
