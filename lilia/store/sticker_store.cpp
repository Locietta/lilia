#include "store.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sqlite3.h>

#include <lighter/types.hpp>

#include <lilia/error.h>

namespace lilia::store {

namespace {

constexpr std::string_view k_sticker_columns = "id, sha1, path, media_type, bytes, description, tags, status, seen, used, first_seen, "
                                               "last_seen, last_used, modified_by, usage, usage_count, "
                                               "usage_inferred_count, tags_by, heat, heat_time";

Sticker read_sticker(const Statement &statement) {
    return {
        .id = statement.column_int(0),
        .sha1 = statement.column_text(1),
        .path = statement.column_text(2),
        .media_type = statement.column_text(3),
        .bytes = statement.column_int(4),
        .description = statement.column_text(5),
        .tags = statement.column_text(6),
        .status = statement.column_text(7),
        .seen = statement.column_int(8),
        .used = statement.column_int(9),
        .first_seen = statement.column_int(10),
        .last_seen = statement.column_int(11),
        .last_used = statement.column_int(12),
        .modified_by = statement.column_text(13),
        .usage = statement.column_text(14),
        .usage_count = statement.column_int(15),
        .usage_inferred_count = statement.column_int(16),
        .tags_by = statement.column_text(17),
        .heat = statement.column_double(18),
        .heat_time = statement.column_int(19),
    };
}

/// Adds `amount` to a sticker's heat at `time` (decayed first), along with
/// `counts`: assignments over ?1 (the id) and ?2 (the time).
Result<void> add_heat(Store &store, i64 id, i64 time, double amount, double half_life_days, std::string_view counts) {
    auto sticker = store.sticker_by_id(id);
    if (sticker.has_error()) return lighter::outcome_error(std::move(sticker).error());
    if (!*sticker) return lighter::outcome_error(Error::storage("no sticker " + std::to_string(id)));
    auto statement = store.database.prepare(std::format("UPDATE stickers SET {}, heat = ?3, heat_time = ?4 WHERE id = ?1", counts));
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, time);
    statement->bind_double(3, current_heat(**sticker, time, half_life_days) + amount);
    statement->bind(4, std::max(time, (*sticker)->heat_time));
    return statement->run();
}

} // namespace

double current_heat(const Sticker &sticker, i64 now, double half_life_days) {
    if (half_life_days <= 0 || now <= sticker.heat_time) return sticker.heat;
    return sticker.heat * std::exp2(-static_cast<double>(now - sticker.heat_time) / (half_life_days * 86'400));
}

Result<std::optional<Sticker>> Store::sticker_by_hash(std::string_view sha1) {
    auto statement = database.prepare(std::format("SELECT {} FROM stickers WHERE sha1 = ?1", k_sticker_columns));
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, sha1);
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    if (!*row) return std::optional<Sticker>{};
    return std::optional<Sticker>{read_sticker(*statement)};
}

Result<std::optional<Sticker>> Store::sticker_by_id(i64 id) {
    auto statement = database.prepare(std::format("SELECT {} FROM stickers WHERE id = ?1", k_sticker_columns));
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    if (!*row) return std::optional<Sticker>{};
    return std::optional<Sticker>{read_sticker(*statement)};
}

Result<i64> Store::add_sticker(const Sticker &sticker) {
    auto statement =
        database.prepare("INSERT INTO stickers (sha1, path, media_type, bytes, description, tags, status, seen, used, first_seen, "
                         "last_seen, last_used, modified_by, heat, heat_time) "
                         "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, sticker.sha1);
    statement->bind(2, sticker.path);
    statement->bind(3, sticker.media_type);
    statement->bind(4, sticker.bytes);
    statement->bind(5, sticker.description);
    statement->bind(6, sticker.tags);
    statement->bind(7, sticker.status);
    statement->bind(8, sticker.seen);
    statement->bind(9, sticker.used);
    statement->bind(10, sticker.first_seen);
    statement->bind(11, sticker.last_seen);
    statement->bind(12, sticker.last_used);
    statement->bind(13, sticker.modified_by);
    statement->bind_double(14, sticker.heat);
    statement->bind(15, sticker.heat_time);
    if (auto ran = statement->run(); ran.has_error()) return lighter::outcome_error(std::move(ran).error());
    return sqlite3_last_insert_rowid(database.value);
}

Result<Sticker> Store::sticker_seen(i64 id, i64 time, double half_life_days) {
    if (auto added = add_heat(*this, id, time, 1, half_life_days, "seen = seen + 1, last_seen = ?2"); added.has_error()) {
        return lighter::outcome_error(std::move(added).error());
    }
    auto sticker = sticker_by_id(id);
    if (sticker.has_error()) return lighter::outcome_error(std::move(sticker).error());
    if (!*sticker) return lighter::outcome_error(Error::storage("no sticker " + std::to_string(id)));
    return **sticker;
}

Result<void> Store::describe_sticker(i64 id, std::string_view description, std::string_view tags, std::string_view status) {
    // A person's edit outlasts machine tagging; the status still moves.
    auto statement = database.prepare("UPDATE stickers SET description = iif(modified_by = 'USER', description, ?2), "
                                      "tags = iif(modified_by = 'USER', tags, ?3), status = ?4 WHERE id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, description);
    statement->bind(3, tags);
    statement->bind(4, status);
    if (auto ran = statement->run(); ran.has_error()) return ran;
    // A rejected sticker is never sent: its usage snippets go too.
    if (status != "rejected") return {};
    auto evidence = database.prepare("DELETE FROM sticker_evidence WHERE sticker_id = ?1");
    if (evidence.has_error()) return lighter::outcome_error(std::move(evidence).error());
    evidence->bind(1, id);
    return evidence->run();
}

Result<void> Store::edit_sticker(i64 id, std::string_view tags, std::string_view description) {
    auto statement = database.prepare("UPDATE stickers SET tags = ?2, description = ?3, modified_by = 'USER' WHERE id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, tags);
    statement->bind(3, description);
    return statement->run();
}

Result<Sticker> Store::add_sticker_evidence(i64 id, const ChatKey &chat, std::string_view snippet, bool own, i64 time, usize keep) {
    auto statement = database.prepare("INSERT INTO sticker_evidence (sticker_id, chat_type, chat_id, snippet, own, time) "
                                      "VALUES (?1, ?2, ?3, ?4, ?5, ?6)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, chat.type);
    statement->bind(3, chat.id);
    statement->bind(4, snippet);
    statement->bind(5, i64{own ? 1 : 0});
    statement->bind(6, time);
    if (auto ran = statement->run(); ran.has_error()) return lighter::outcome_error(std::move(ran).error());
    auto pruned = database.prepare("DELETE FROM sticker_evidence WHERE sticker_id = ?1 AND id NOT IN "
                                   "(SELECT id FROM sticker_evidence WHERE sticker_id = ?1 ORDER BY time DESC, id DESC LIMIT ?2)");
    if (pruned.has_error()) return lighter::outcome_error(std::move(pruned).error());
    pruned->bind(1, id);
    pruned->bind(2, static_cast<i64>(std::max<usize>(keep, 1)));
    if (auto ran = pruned->run(); ran.has_error()) return lighter::outcome_error(std::move(ran).error());
    auto counted = database.prepare("UPDATE stickers SET usage_count = usage_count + 1 WHERE id = ?1");
    if (counted.has_error()) return lighter::outcome_error(std::move(counted).error());
    counted->bind(1, id);
    if (auto ran = counted->run(); ran.has_error()) return lighter::outcome_error(std::move(ran).error());
    auto sticker = sticker_by_id(id);
    if (sticker.has_error()) return lighter::outcome_error(std::move(sticker).error());
    if (!*sticker) return lighter::outcome_error(Error::storage("no sticker " + std::to_string(id)));
    return **sticker;
}

Result<std::vector<StickerEvidence>> Store::sticker_evidence(i64 id, usize limit) {
    auto statement = database.prepare("SELECT id, sticker_id, chat_type, chat_id, snippet, own, time FROM (SELECT * FROM sticker_evidence "
                                      "WHERE sticker_id = ?1 ORDER BY time DESC, id DESC LIMIT ?2) ORDER BY time, id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, static_cast<i64>(limit));
    std::vector<StickerEvidence> out;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        out.push_back({.id = statement->column_int(0),
                       .sticker_id = statement->column_int(1),
                       .chat = {.type = statement->column_text(2), .id = statement->column_int(3)},
                       .snippet = statement->column_text(4),
                       .own = statement->column_int(5) != 0,
                       .time = statement->column_int(6)});
    }
    return out;
}

Result<void> Store::set_sticker_usage(i64 id, std::optional<std::string_view> usage, std::optional<std::string_view> tags, i64 at_count) {
    auto statement = database.prepare("UPDATE stickers SET usage = coalesce(?2, usage), usage_inferred_count = ?4, "
                                      "tags = iif(?3 IS NULL OR modified_by = 'USER', tags, ?3), "
                                      "tags_by = iif(?3 IS NULL OR modified_by = 'USER', tags_by, 'USAGE') WHERE id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    if (usage) statement->bind(2, *usage);
    if (tags) statement->bind(3, *tags);
    statement->bind(4, at_count);
    return statement->run();
}

Result<i64> Store::delete_sticker_evidence_of_group(i64 chat_id) {
    auto statement = database.prepare("DELETE FROM sticker_evidence WHERE chat_type = 'group' AND chat_id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat_id);
    if (auto ran = statement->run(); ran.has_error()) return lighter::outcome_error(std::move(ran).error());
    return static_cast<i64>(sqlite3_changes(database.value));
}

Result<void> Store::set_sticker_status(i64 id, std::string_view status) {
    auto statement = database.prepare("UPDATE stickers SET status = ?2 WHERE id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, status);
    return statement->run();
}

Result<void> Store::sticker_used(i64 id, i64 time, double half_life_days) {
    return add_heat(*this, id, time, 2, half_life_days, "used = used + 1, last_used = ?2");
}

Result<std::vector<Sticker>> Store::stickers(std::string_view status) {
    auto statement =
        database.prepare(std::format("SELECT {} FROM stickers WHERE status = ?1 ORDER BY seen DESC, last_seen DESC", k_sticker_columns));
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, status);
    std::vector<Sticker> stickers;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        stickers.push_back(read_sticker(*statement));
    }
    return stickers;
}

} // namespace lilia::store
