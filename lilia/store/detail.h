#pragma once

#include <lighter/types.hpp>

#include <lilia/store/message_store.h>
#include <lilia/store/sqlite.h>
#include <lilia/store/types.h>

namespace lilia::store::detail {

using namespace lighter::types;

/// SQLite treats a negative LIMIT as no limit.
inline i64 sql_limit(usize limit) { return limit == 0 ? -1 : static_cast<i64>(limit); }

inline StoredMessage read_message(const Statement &statement, const ChatKey &chat) {
    return {
        .chat = chat,
        .message_id = statement.column_int(0),
        .sender_id = statement.column_int(1),
        .sender_name = statement.column_text(2),
        .time = statement.column_int(3),
        .segments_json = statement.column_text(4),
        .text = statement.column_text(5),
        .from_self = statement.column_int(6) != 0,
        .row_id = statement.column_int(7),
    };
}

} // namespace lilia::store::detail
