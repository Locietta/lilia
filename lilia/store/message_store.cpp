#include "store.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sqlite3.h>

#include <lighter/types.hpp>

#include <lilia/error.h>
#include <lilia/store/detail.h>

namespace lilia::store {

Result<void> Store::add_message(const StoredMessage &message) {
    auto statement = database.prepare("INSERT OR IGNORE INTO messages (chat_type, chat_id, message_id, sender_id, sender_name, time, "
                                      "segments, text, from_self) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, message.chat.type);
    statement->bind(2, message.chat.id);
    statement->bind(3, message.message_id);
    statement->bind(4, message.sender_id);
    statement->bind(5, message.sender_name);
    statement->bind(6, message.time);
    statement->bind(7, message.segments_json);
    statement->bind(8, message.text);
    statement->bind(9, i64{message.from_self ? 1 : 0});
    return statement->run();
}

Result<std::vector<StoredMessage>> Store::recent_messages(const ChatKey &chat, usize limit, bool count_others) {
    auto statement =
        database.prepare(count_others ? "SELECT message_id, sender_id, sender_name, time, segments, text, from_self, id FROM messages "
                                        "WHERE chat_type = ?1 AND chat_id = ?2 AND id >= COALESCE("
                                        "(SELECT id FROM messages WHERE chat_type = ?1 AND chat_id = ?2 AND from_self = 0 "
                                        "ORDER BY id DESC LIMIT 1 OFFSET (?3 - 1)), 0) "
                                        "ORDER BY id DESC" :
                                        "SELECT message_id, sender_id, sender_name, time, segments, text, from_self, id FROM messages "
                                        "WHERE chat_type = ?1 AND chat_id = ?2 ORDER BY time DESC, id DESC LIMIT ?3");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, static_cast<i64>(limit));

    std::vector<StoredMessage> messages;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        messages.push_back(detail::read_message(*statement, chat));
    }
    std::ranges::reverse(messages);
    return messages;
}

Result<std::vector<StoredMessage>> Store::messages_after(const ChatKey &chat, i64 after_row, usize limit) {
    auto statement = database.prepare("SELECT message_id, sender_id, sender_name, time, segments, text, from_self, id FROM messages "
                                      "WHERE chat_type = ?1 AND chat_id = ?2 AND id > ?3 ORDER BY id LIMIT ?4");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, after_row);
    statement->bind(4, static_cast<i64>(limit));
    std::vector<StoredMessage> messages;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        messages.push_back(detail::read_message(*statement, chat));
    }
    return messages;
}

Result<std::vector<StoredMessage>> Store::messages_before(const ChatKey &chat, i64 before_row, usize limit, bool count_others) {
    auto statement = database.prepare(
        count_others ? "SELECT message_id, sender_id, sender_name, time, segments, text, from_self, id FROM messages "
                       "WHERE chat_type = ?1 AND chat_id = ?2 AND id < ?3 AND id >= COALESCE("
                       "(SELECT id FROM messages WHERE chat_type = ?1 AND chat_id = ?2 AND id < ?3 AND from_self = 0 "
                       "ORDER BY id DESC LIMIT 1 OFFSET (?4 - 1)), 0) ORDER BY id" :
                       "SELECT message_id, sender_id, sender_name, time, segments, text, from_self, id FROM (SELECT * FROM "
                       "messages WHERE chat_type = ?1 AND chat_id = ?2 AND id < ?3 ORDER BY id DESC LIMIT ?4) ORDER BY id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, before_row);
    statement->bind(4, static_cast<i64>(limit));
    std::vector<StoredMessage> messages;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        messages.push_back(detail::read_message(*statement, chat));
    }
    return messages;
}

Result<std::vector<StoredMessage>> Store::messages_between(const ChatKey &chat, i64 first_row, i64 last_row) {
    auto statement = database.prepare("SELECT message_id, sender_id, sender_name, time, segments, text, from_self, id FROM messages "
                                      "WHERE chat_type = ?1 AND chat_id = ?2 AND id BETWEEN ?3 AND ?4 ORDER BY id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, first_row);
    statement->bind(4, last_row);
    std::vector<StoredMessage> messages;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        messages.push_back(detail::read_message(*statement, chat));
    }
    return messages;
}

Result<std::optional<StoredMessage>> Store::message(const ChatKey &chat, i64 message_id) {
    auto statement = database.prepare("SELECT message_id, sender_id, sender_name, time, segments, text, from_self, id FROM messages "
                                      "WHERE chat_type = ?1 AND chat_id = ?2 AND message_id = ?3");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, message_id);
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    if (!*row) return std::optional<StoredMessage>{};
    return std::optional<StoredMessage>(detail::read_message(*statement, chat));
}

Result<std::vector<std::string>> Store::sender_names(const ChatKey &chat) {
    auto statement =
        database.prepare("SELECT DISTINCT sender_name FROM messages WHERE chat_type = ?1 AND chat_id = ?2 AND sender_name != ''");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    std::vector<std::string> names;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        names.push_back(statement->column_text(0));
    }
    return names;
}

Result<std::string> Store::sender_name(const ChatKey &chat, i64 user_id) {
    auto statement = database.prepare("SELECT sender_name FROM messages WHERE chat_type = ?1 AND chat_id = ?2 AND sender_id = ?3 "
                                      "ORDER BY id DESC LIMIT 1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, user_id);
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    return *row ? statement->column_text(0) : std::string();
}

Result<void> Store::update_message_text(const ChatKey &chat, i64 message_id, std::string_view text) {
    auto statement = database.prepare("UPDATE messages SET text = ?4 WHERE chat_type = ?1 AND chat_id = ?2 AND message_id = ?3");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, message_id);
    statement->bind(4, text);
    return statement->run();
}

Result<void> Store::add_media(const MediaRecord &media) {
    // A retry after a failure replaces the earlier row for the same segment.
    auto statement = database.prepare("INSERT OR REPLACE INTO media (chat_type, chat_id, message_id, segment_index, kind, status, sha1, "
                                      "path, bytes, name, source, error, time, description) "
                                      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, media.chat.type);
    statement->bind(2, media.chat.id);
    statement->bind(3, media.message_id);
    statement->bind(4, media.segment_index);
    statement->bind(5, media.kind);
    statement->bind(6, media.status);
    statement->bind(7, media.sha1);
    statement->bind(8, media.path);
    statement->bind(9, media.bytes);
    statement->bind(10, media.name);
    statement->bind(11, media.source);
    statement->bind(12, media.error);
    statement->bind(13, media.time);
    statement->bind(14, media.description);
    return statement->run();
}

Result<std::vector<MediaRecord>> Store::message_media(const ChatKey &chat, i64 message_id) {
    auto statement =
        database.prepare("SELECT segment_index, kind, status, sha1, path, bytes, name, source, error, time, description FROM media "
                         "WHERE chat_type = ?1 AND chat_id = ?2 AND message_id = ?3 ORDER BY segment_index");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, message_id);

    std::vector<MediaRecord> media;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        media.push_back({
            .chat = chat,
            .message_id = message_id,
            .segment_index = statement->column_int(0),
            .kind = statement->column_text(1),
            .status = statement->column_text(2),
            .sha1 = statement->column_text(3),
            .path = statement->column_text(4),
            .bytes = statement->column_int(5),
            .name = statement->column_text(6),
            .source = statement->column_text(7),
            .error = statement->column_text(8),
            .time = statement->column_int(9),
            .description = statement->column_text(10),
        });
    }
    return media;
}

Result<i64> Store::add_reminder(const Reminder &reminder) {
    auto statement = database.prepare("INSERT INTO reminders (chat_type, chat_id, created, due, note) VALUES (?1, ?2, ?3, ?4, ?5)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, reminder.chat.type);
    statement->bind(2, reminder.chat.id);
    statement->bind(3, reminder.created);
    statement->bind(4, reminder.due);
    statement->bind(5, reminder.note);
    if (auto ran = statement->run(); ran.has_error()) return lighter::outcome_error(std::move(ran).error());
    return sqlite3_last_insert_rowid(database.value);
}

namespace {

Result<std::vector<Reminder>> read_reminders(Statement &statement) {
    std::vector<Reminder> out;
    for (;;) {
        auto row = statement.step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        out.push_back({.id = statement.column_int(0),
                       .chat = {.type = statement.column_text(1), .id = statement.column_int(2)},
                       .created = statement.column_int(3),
                       .due = statement.column_int(4),
                       .note = statement.column_text(5)});
    }
    return out;
}

} // namespace

Result<std::vector<Reminder>> Store::pending_reminders(const ChatKey &chat) {
    auto statement = database.prepare("SELECT id, chat_type, chat_id, created, due, note FROM reminders WHERE state = 'pending' AND "
                                      "chat_type = ?1 AND chat_id = ?2 ORDER BY due, id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    return read_reminders(*statement);
}

Result<std::vector<Reminder>> Store::due_reminders(i64 now) {
    auto statement = database.prepare(
        "SELECT id, chat_type, chat_id, created, due, note FROM reminders WHERE state = 'pending' AND due <= ?1 ORDER BY due, id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, now);
    return read_reminders(*statement);
}

Result<bool> Store::end_reminder(const ChatKey &chat, i64 id, std::string_view state) {
    auto statement =
        database.prepare("UPDATE reminders SET state = ?4 WHERE id = ?3 AND chat_type = ?1 AND chat_id = ?2 AND state = 'pending'");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, id);
    statement->bind(4, state);
    if (auto ran = statement->run(); ran.has_error()) return lighter::outcome_error(std::move(ran).error());
    return sqlite3_changes(database.value) > 0;
}

} // namespace lilia::store
