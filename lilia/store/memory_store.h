#pragma once

#include <string>
#include <string_view>

#include <lighter/types.hpp>

#include <lilia/store/types.h>

namespace lilia::store {

using namespace lighter::types;

/// A few consecutive messages of one chat, for memory search. `text` is
/// shown ("[10-05 21:03] 名字: 内容" lines); `search_text` is embedded and
/// keyword-indexed (the same lines without times).
struct MemoryChunk {
    i64 id = 0;
    ChatKey chat;
    i64 first_row = 0; ///< messages.id range covered
    i64 last_row = 0;
    i64 start_time = 0;
    i64 end_time = 0;
    std::string text;
    std::string search_text;
};

/// Kinds of chat summary: every `summary_messages` messages, what is new and
/// worth keeping (searched); and what the planner's log window dropped, whole
/// enough to pick the talk up again (shown and recalled).
inline constexpr std::string_view k_rolling_summary = "rolling";
inline constexpr std::string_view k_window_summary = "window";

/// A summary of a stretch of chat (empty `summary`: nothing worth keeping, a
/// checkpoint only). `cues` are newline-separated recall cues.
struct ChatSummary {
    i64 id = 0;
    ChatKey chat;
    i64 first_row = 0;
    i64 last_row = 0;
    i64 start_time = 0;
    i64 end_time = 0;
    std::string summary;
    std::string cues;
    std::string kind = std::string(k_rolling_summary);
};

/// A stable fact about a person, quoted from their own message. `fact` is
/// written about "TA".
struct PersonFact {
    i64 id = 0;
    i64 person_id = 0; ///< QQ number
    std::string fact;
    std::string quote;
    ChatKey chat;
    i64 message_id = 0;
    i64 time = 0;
};

} // namespace lilia::store
