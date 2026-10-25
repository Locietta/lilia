#pragma once

#include <string>

#include <lighter/types.hpp>

#include <lilia/store/types.h>

namespace lilia::store {

using namespace lighter::types;

/// A sticker seen in any group. `status`: "pending" (not described yet),
/// "registered" (may be sent), "spare" (fine but outside the pool) or
/// "rejected". `path` is relative to the data directory. `modified_by` is
/// "USER" once a person has edited the tags or description, which machine
/// tagging then leaves alone.
struct Sticker {
    i64 id = 0;
    std::string sha1;
    std::string path;
    std::string media_type;
    i64 bytes = 0;
    std::string description;
    std::string tags; ///< "无语、震惊"
    std::string status = "pending";
    i64 seen = 1;
    i64 used = 0;
    i64 first_seen = 0;
    i64 last_seen = 0;
    i64 last_used = 0;
    std::string modified_by = "AI";
    /// What people send it for, learned from the chats it turns up in
    /// (sticker_evidence); usage_count snippets so far, the last inference at
    /// usage_inferred_count. tags_by: "VISION" or "USAGE".
    std::string usage;
    i64 usage_count = 0;
    i64 usage_inferred_count = 0;
    std::string tags_by = "VISION";
    /// Decayed popularity: what it had at heat_time halves every
    /// stickers.half_life_days; a sighting adds 1 and her send 2 (see
    /// current_heat).
    double heat = 1;
    i64 heat_time = 0;
};

/// A sticker's heat at `now`, halved for every `half_life_days` since its
/// heat_time (not grown when `now` is earlier; 0 days: no decay).
double current_heat(const Sticker &sticker, i64 now, double half_life_days);

/// How her sends of a sticker went down, from its reply_effects: sends
/// judged, and those with a positive reward.
struct StickerReward {
    i64 judged = 0;
    i64 welcomed = 0;
};

/// An anonymised snippet of a chat a sticker turned up in; `own` when lilia
/// sent it.
struct StickerEvidence {
    i64 id = 0;
    i64 sticker_id = 0;
    ChatKey chat;
    std::string snippet;
    bool own = false;
    i64 time = 0;
};

} // namespace lilia::store
