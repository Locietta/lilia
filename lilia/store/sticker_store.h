#pragma once

#include <string>

#include <lighter/types.hpp>

#include <lilia/store/types.h>

namespace lilia::store {

using namespace lighter::types;

/// A sticker seen in any group. `status`: "pending" (awaits tagging or popularity),
/// "registered" (may be sent) or "rejected". `path` is relative to the data
/// directory. `modified_by` is "USER" after a person edits the tags or
/// description and "MODEL" after the chat model edits them; machine tagging
/// then leaves those fields alone.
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
    std::string style; ///< Machine classification, independent of manual edits.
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
