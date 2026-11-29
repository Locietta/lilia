#pragma once

#include <string>

#include <lighter/types.hpp>

#include <lilia/store/types.h>

namespace lilia::store {

using namespace lighter::types;

/// Which model calls a token sum covers; see Store::tokens_since.
enum struct TokenScope {
    ALL,
    CHATS,
    BACKGROUND,
};

struct LlmCall {
    i64 time = 0;
    ChatKey chat;
    std::string model;
    /// Uncached input tokens across all providers (excludes cache_read_tokens
    /// and cache_write_tokens). Total prompt tokens = input + cache_read + cache_write.
    u64 input_tokens = 0;
    u64 output_tokens = 0;
    u64 cache_read_tokens = 0;  ///< Cached prompt tokens read (weighted 0.1x in tokens_since).
    u64 cache_write_tokens = 0; ///< Cached prompt tokens created (weighted 1x in tokens_since).
    std::string stop;
    std::string request_id;
    std::string error;   ///< empty on success
    std::string purpose; ///< stable call role; planner is the chat turn
};

/// One planner round: what it saw and did. `to_her` is its reading of the
/// reply's target; `sent_message_ids` (comma-separated) what her reply sent.
struct PlannerTurn {
    i64 id = 0;
    i64 time = 0;
    ChatKey chat;
    u64 cycle = 0;
    i64 round = 0;
    i64 first_new_row = 0;
    i64 shown_row = 0;
    std::string tool;
    std::string argument; ///< feeling, query, sticker, her text, a reminder's note or number
    i64 target_message_id = 0;
    std::string to_her;
    std::string sent_message_ids;
    std::string analysis;
    std::string reason;
};

} // namespace lilia::store
