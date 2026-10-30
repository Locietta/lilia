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
    u64 input_tokens = 0;
    u64 output_tokens = 0;
    u64 cache_read_tokens = 0;
    u64 cache_write_tokens = 0;
    std::string stop;
    std::string request_id;
    std::string error;   ///< empty on success
    std::string purpose; ///< stable call role; planner is the chat turn
};

/// One planner round: what it saw and did. `to_her` is its reading of the
/// reply's target; `sent_message_ids` (comma-separated) what her reply sent;
/// `hint` what the addressee prior said (feedback/).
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
    std::string hint;
};

/// Whether a line was said to her, judged in hindsight (or by a person), with
/// the line's features (chat/addressee.h, `feature_version`) as JSON numbers.
struct AddresseeLabel {
    ChatKey chat;
    i64 message_id = 0;
    i64 row_id = 0;
    i64 time = 0;
    i64 feature_version = 0;
    std::string features;
    bool label = false;
    std::string source; ///< "judge" or "manual"
    double prior = -1;  ///< what the model said then; -1: nothing
    /// Whom it was said to: "her", "other" (someone else), "group" (everyone,
    /// no one in particular) or "self" (no one: an exclamation, a reaction);
    /// empty for labels from before 2026-10-13, which kept only `label`.
    std::string addressee;
};

/// How one of her messages went down, judged in hindsight.
struct ReplyEffect {
    ChatKey chat;
    i64 her_message_id = 0;
    i64 target_message_id = 0;
    std::string kind; ///< "text" or "sticker"
    i64 sticker_id = 0;
    std::string to_her;            ///< the planner's reading
    std::string for_her;           ///< "yes", "no", "unclear"
    std::string answered_by_other; ///< "yes", "no", "unclear"
    std::string stance;
    std::string contribution;
    double reward = 0;
    i64 time = 0;
};

/// A fitted addressee model: per chat, or global (chat type "", id 0).
struct AddresseeModel {
    ChatKey chat;
    i64 feature_version = 0;
    std::string weights; ///< JSON numbers
    i64 rows = 0;
    i64 positives = 0;
    double log_loss = 0;
    i64 fitted_at = 0;
};

} // namespace lilia::store
