#include "store.h"

#include <algorithm>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sqlite3.h>

#include <lighter/types.hpp>

#include <lilia/error.h>
#include <lilia/text.h>

namespace lilia::store {

namespace {

std::vector<std::string_view> split_tags(std::string_view text) {
    std::vector<std::string_view> out;
    while (!text.empty()) {
        const auto at = text.find("、");
        auto item = trim(at == std::string_view::npos ? text : text.substr(0, at));
        if (!item.empty()) out.push_back(item);
        if (at == std::string_view::npos) break;
        text = text.substr(at + std::string_view("、").size());
    }
    return out;
}

std::string merge_tags(std::string_view existing, std::string_view incoming) {
    auto current = split_tags(existing);
    auto additions = split_tags(incoming);
    std::string result(existing);
    for (const auto &add : additions) {
        bool exists = false;
        for (const auto &cur : current) {
            if (cur == add) {
                exists = true;
                break;
            }
        }
        if (!exists) {
            if (!result.empty()) result += "、";
            result.append(add.data(), add.size());
            current.push_back(add);
        }
    }
    return result;
}

std::string merge_usage(std::string_view existing, std::string_view incoming) {
    if (existing.empty()) return std::string(incoming);
    if (incoming.empty()) return std::string(existing);
    if (existing.find(incoming) != std::string_view::npos) return std::string(existing);
    return std::format("{}；{}", existing, incoming);
}

constexpr std::string_view k_sticker_columns = "id, sha1, path, media_type, bytes, description, tags, status, seen, used, first_seen, "
                                               "last_seen, last_used, modified_by, usage, usage_count, "
                                               "usage_inferred_count, tags_by";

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
    };
}

} // namespace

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
                         "last_seen, last_used, modified_by) "
                         "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13)");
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
    if (auto ran = statement->run(); ran.has_error()) return lighter::outcome_error(std::move(ran).error());
    return sqlite3_last_insert_rowid(database.value);
}

Result<Sticker> Store::sticker_seen(i64 id, i64 time) {
    auto statement = database.prepare("UPDATE stickers SET seen = seen + 1, last_seen = ?2 WHERE id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, time);
    if (auto ran = statement->run(); ran.has_error()) return lighter::outcome_error(std::move(ran).error());
    auto sticker = sticker_by_id(id);
    if (sticker.has_error()) return lighter::outcome_error(std::move(sticker).error());
    if (!*sticker) return lighter::outcome_error(Error::storage("no sticker " + std::to_string(id)));
    return **sticker;
}

Result<void> Store::describe_sticker(i64 id, std::string_view description, std::string_view tags, std::string_view status) {
    // A person's or the chat model's edit outlasts machine tagging; the status
    // still moves.
    auto statement = database.prepare("UPDATE stickers SET description = iif(modified_by IN ('USER', 'MODEL'), description, ?2), "
                                      "tags = iif(modified_by IN ('USER', 'MODEL'), tags, ?3), status = ?4 WHERE id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, description);
    statement->bind(3, tags);
    statement->bind(4, status);
    if (auto ran = statement->run(); ran.has_error()) return ran;
    // A rejected sticker is never sent: its usage snippets go too.
    if (status != "rejected") return {};
    if (auto begun = database.execute("BEGIN"); begun.has_error()) return begun;
    auto evidence = database.prepare("DELETE FROM sticker_evidence WHERE sticker_id = ?1");
    if (evidence.has_error()) {
        (void) database.execute("ROLLBACK");
        return lighter::outcome_error(std::move(evidence).error());
    }
    evidence->bind(1, id);
    if (auto ran = evidence->run(); ran.has_error()) {
        (void) database.execute("ROLLBACK");
        return ran;
    }
    auto bound = database.prepare("DELETE FROM sticker_evidence_boundaries WHERE sticker_id = ?1");
    if (bound.has_error()) {
        (void) database.execute("ROLLBACK");
        return lighter::outcome_error(std::move(bound).error());
    }
    bound->bind(1, id);
    if (auto ran = bound->run(); ran.has_error()) {
        (void) database.execute("ROLLBACK");
        return ran;
    }
    return database.execute("COMMIT");
}

Result<void> Store::edit_sticker(i64 id, std::string_view tags, std::string_view description) {
    if (auto begun = database.execute("BEGIN"); begun.has_error()) return begun;
    auto statement = database.prepare("UPDATE stickers SET tags = ?2, description = ?3, modified_by = 'USER', "
                                      "usage_inferred_count = usage_count WHERE id = ?1");
    if (statement.has_error()) {
        (void) database.execute("ROLLBACK");
        return lighter::outcome_error(std::move(statement).error());
    }
    statement->bind(1, id);
    statement->bind(2, tags);
    statement->bind(3, description);
    if (auto ran = statement->run(); ran.has_error()) {
        (void) database.execute("ROLLBACK");
        return ran;
    }
    auto bound = database.prepare("INSERT INTO sticker_evidence_boundaries (sticker_id, evidence_id) "
                                  "VALUES (?1, coalesce((SELECT max(id) FROM sticker_evidence WHERE sticker_id = ?1), 0)) "
                                  "ON CONFLICT(sticker_id) DO UPDATE SET evidence_id = excluded.evidence_id");
    if (bound.has_error()) {
        (void) database.execute("ROLLBACK");
        return lighter::outcome_error(std::move(bound).error());
    }
    bound->bind(1, id);
    if (auto ran = bound->run(); ran.has_error()) {
        (void) database.execute("ROLLBACK");
        return ran;
    }
    return database.execute("COMMIT");
}

Result<void> Store::edit_sticker_model(i64 id, std::string_view tags, std::string_view usage) {
    // Start a fresh evidence window after an explicit correction.
    if (auto begun = database.execute("BEGIN"); begun.has_error()) return begun;
    auto statement = database.prepare("UPDATE stickers SET tags = ?2, usage = ?3, modified_by = 'MODEL', tags_by = 'MODEL', "
                                      "usage_inferred_count = usage_count WHERE id = ?1");
    if (statement.has_error()) {
        (void) database.execute("ROLLBACK");
        return lighter::outcome_error(std::move(statement).error());
    }
    statement->bind(1, id);
    statement->bind(2, tags);
    statement->bind(3, usage);
    if (auto ran = statement->run(); ran.has_error()) {
        (void) database.execute("ROLLBACK");
        return ran;
    }
    auto bound = database.prepare("INSERT INTO sticker_evidence_boundaries (sticker_id, evidence_id) "
                                  "VALUES (?1, coalesce((SELECT max(id) FROM sticker_evidence WHERE sticker_id = ?1), 0)) "
                                  "ON CONFLICT(sticker_id) DO UPDATE SET evidence_id = excluded.evidence_id");
    if (bound.has_error()) {
        (void) database.execute("ROLLBACK");
        return lighter::outcome_error(std::move(bound).error());
    }
    bound->bind(1, id);
    if (auto ran = bound->run(); ran.has_error()) {
        (void) database.execute("ROLLBACK");
        return ran;
    }
    return database.execute("COMMIT");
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

Result<std::vector<StickerEvidence>> Store::sticker_evidence(i64 id, usize limit, i64 after_id) {
    auto statement = database.prepare("SELECT id, sticker_id, chat_type, chat_id, snippet, own, time FROM (SELECT * FROM sticker_evidence "
                                      "WHERE sticker_id = ?1 AND id > ?3 ORDER BY time DESC, id DESC LIMIT ?2) ORDER BY time, id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, static_cast<i64>(limit));
    statement->bind(3, after_id);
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

Result<i64> Store::sticker_evidence_boundary(i64 id) {
    auto statement = database.prepare("SELECT evidence_id FROM sticker_evidence_boundaries WHERE sticker_id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    if (*row) return statement->column_int(0);

    // If missing from the boundaries table, check if the sticker is modified by USER or MODEL.
    // If so, conservatively establish boundary at existing max evidence id so pre-upgrade evidence never leaks.
    auto sticker = sticker_by_id(id);
    if (sticker.has_error()) return lighter::outcome_error(std::move(sticker).error());
    if (sticker->has_value() && (sticker->value().modified_by == "USER" || sticker->value().modified_by == "MODEL")) {
        auto fallback_stmt = database.prepare("SELECT coalesce(max(id), 0) FROM sticker_evidence WHERE sticker_id = ?1");
        if (fallback_stmt.has_error()) return lighter::outcome_error(std::move(fallback_stmt).error());
        fallback_stmt->bind(1, id);
        auto fallback_row = fallback_stmt->step();
        if (fallback_row.has_error()) return lighter::outcome_error(std::move(fallback_row).error());
        const i64 fallback_boundary = *fallback_row ? fallback_stmt->column_int(0) : 0;
        auto persist = database.prepare("INSERT OR REPLACE INTO sticker_evidence_boundaries (sticker_id, evidence_id) VALUES (?1, ?2)");
        if (persist.has_value()) {
            persist->bind(1, id);
            persist->bind(2, fallback_boundary);
            std::ignore = persist->run();
        }
        return fallback_boundary;
    }
    return i64{0};
}

Result<void> Store::set_sticker_usage(i64 id, std::optional<std::string_view> usage, std::optional<std::string_view> tags, i64 at_count) {
    auto found = sticker_by_id(id);
    if (found.has_error()) return lighter::outcome_error(std::move(found).error());
    if (!*found) return {};
    const auto &sticker = **found;
    if (sticker.status != "registered") return {};
    if (at_count <= sticker.usage_inferred_count) return {};
    const bool corrected = sticker.modified_by == "USER" || sticker.modified_by == "MODEL";
    if (corrected && at_count - sticker.usage_inferred_count < 24) return {};

    std::string new_usage = sticker.usage;
    std::string new_tags = sticker.tags;
    std::string new_tags_by = sticker.tags_by;

    if (corrected) {
        if (usage && !usage->empty()) {
            new_usage = merge_usage(sticker.usage, *usage);
        }
        if (tags && !tags->empty()) {
            new_tags = merge_tags(sticker.tags, *tags);
        }
    } else {
        if (usage) {
            new_usage = *usage;
        }
        if (tags) {
            new_tags = *tags;
            new_tags_by = "USAGE";
        }
    }

    auto statement = database.prepare("UPDATE stickers SET usage = ?2, usage_inferred_count = ?3, tags = ?4, tags_by = ?5 WHERE id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, new_usage);
    statement->bind(3, at_count);
    statement->bind(4, new_tags);
    statement->bind(5, new_tags_by);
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

Result<void> Store::sticker_used(i64 id, i64 time) {
    auto statement = database.prepare("UPDATE stickers SET used = used + 1, last_used = ?2 WHERE id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, time);
    return statement->run();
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
