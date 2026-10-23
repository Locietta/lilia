#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <lilia/store/store.h>

namespace lilia::chat {

// What waits for the planner. Every batch of new messages gets a turn; the
// planner decides whether she speaks.

/// Per-chat state between planner runs.
struct Flow {
    /// Others' messages since the planner last ran, oldest first.
    std::vector<store::StoredMessage> unseen;
    /// The newest unseen message that @s her, replies to her or is private:
    /// the planner looks at once (it still decides).
    std::optional<i64> addressed;
    /// The newest unseen message that names her: the planner looks at once.
    std::optional<i64> named;
    i64 last_arrival = 0; ///< unix seconds the newest message arrived
};

/// Text QQ users would repeat (复读): short, plain text (no media, mention or
/// command).
bool repeatable(std::string_view text);

/// A repeat chain at the end of `log` (oldest first): the newest message's
/// text and how many people in a row sent it. Nothing when it is hers, is not
/// repeatable, or she already joined this chain.
struct RepeatChain {
    std::string text;
    usize people = 0;
};
std::optional<RepeatChain> repeat_chain(const std::vector<store::StoredMessage> &log);

} // namespace lilia::chat
