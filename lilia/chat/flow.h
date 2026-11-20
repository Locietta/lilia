#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <lilia/store/store.h>
#include <lilia/config.h>

namespace lilia::chat {

// What waits for the model. Every batch of new messages gets a turn; the
// model decides whether she speaks.

/// Per-chat state between model runs.
struct Flow {
    /// Others' messages since the model last ran, oldest first.
    std::vector<store::StoredMessage> unseen;
    /// The newest unseen message that @s her, replies to her or is private:
    /// called batching timings apply (the model still decides).
    std::optional<i64> addressed;
    /// The newest unseen message that names her: called batching timings apply.
    std::optional<i64> named;
    std::optional<i64> first_arrival; ///< oldest unseen arrival, reset on consumption
    void arrive(store::StoredMessage message, i64 now);
    std::vector<store::StoredMessage> consume();
    i64 last_arrival = 0;    ///< unix seconds the newest message arrived
    i64 last_self_reply = 0; ///< unix seconds of her last outgoing message in this chat
};

/// Seconds until quiet, size or age starts the batch; zero means start now.
i64 debounce_wait(const Flow &flow, const ChatConfig &settings, i64 now);

/// Concise objective summary of recent chat cadence and lilia's recent
/// participation for the dynamic turn tail; empty when `rows` has no
/// non-notice messages.
std::string rhythm_summary(const std::vector<store::StoredMessage> &rows, i64 first_new_row, i64 now, i64 last_self_reply,
                           i64 active_window_seconds);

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
