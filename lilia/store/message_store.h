#pragma once

#include <string>

#include <lighter/types.hpp>

#include <lilia/store/types.h>

namespace lilia::store {

using namespace lighter::types;

struct StoredMessage {
    ChatKey chat;
    i64 message_id = 0;
    i64 sender_id = 0;
    std::string sender_name;
    i64 time = 0; ///< unix seconds
    std::string segments_json;
    std::string text; ///< onebot::render_plain projection
    bool from_self = false;
    i64 row_id = 0; ///< messages.id; filled by queries that need an order key
};

/// One archived (or failed) media segment of a stored message.
struct MediaRecord {
    ChatKey chat;
    i64 message_id = 0;
    i64 segment_index = 0;
    std::string kind;   ///< archive::to_string(MediaKind)
    std::string status; ///< "stored", "failed" or "too_large"
    std::string sha1;   ///< content hash; empty unless stored
    std::string path;   ///< relative to the data directory; empty unless stored
    i64 bytes = 0;
    std::string name;   ///< original file name, when known
    std::string source; ///< url or OneBot container path the bytes came from
    std::string error;
    i64 time = 0;
    /// Learned sticker description copied into media records; empty for ordinary images.
    std::string description;
};

/// Something she set herself to come back to (the planner's set_reminder).
struct Reminder {
    i64 id = 0;
    ChatKey chat;
    i64 created = 0; ///< unix seconds
    i64 due = 0;     ///< unix seconds
    std::string note;
};

} // namespace lilia::store
