#include "store.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <lighter/types.hpp>

#include <lilia/error.h>

namespace lilia::store {

Result<void> Store::add_chunk(const MemoryChunk &chunk) {
    auto statement = database.prepare("INSERT INTO memory_chunks (chat_type, chat_id, first_row, last_row, start_time, end_time, text, "
                                      "search_text) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chunk.chat.type);
    statement->bind(2, chunk.chat.id);
    statement->bind(3, chunk.first_row);
    statement->bind(4, chunk.last_row);
    statement->bind(5, chunk.start_time);
    statement->bind(6, chunk.end_time);
    statement->bind(7, chunk.text);
    statement->bind(8, chunk.search_text);
    return statement->run();
}

Result<i64> Store::last_chunk_row(const ChatKey &chat) {
    auto statement = database.prepare("SELECT COALESCE(MAX(last_row), 0) FROM memory_chunks WHERE chat_type = ?1 AND chat_id = ?2");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    return *row ? statement->column_int(0) : 0;
}

Result<std::vector<MemoryChunk>> Store::chunks(const ChatKey &chat) {
    auto statement = database.prepare("SELECT id, first_row, last_row, start_time, end_time, text, search_text FROM memory_chunks "
                                      "WHERE chat_type = ?1 AND chat_id = ?2 ORDER BY last_row");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    std::vector<MemoryChunk> chunks;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        chunks.push_back({
            .id = statement->column_int(0),
            .chat = chat,
            .first_row = statement->column_int(1),
            .last_row = statement->column_int(2),
            .start_time = statement->column_int(3),
            .end_time = statement->column_int(4),
            .text = statement->column_text(5),
            .search_text = statement->column_text(6),
        });
    }
    return chunks;
}

Result<std::vector<std::string>> Store::search_texts() {
    auto statement = database.prepare("SELECT search_text FROM memory_chunks ORDER BY id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    std::vector<std::string> texts;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        texts.push_back(statement->column_text(0));
    }
    return texts;
}

Result<void> Store::add_summary(const ChatSummary &summary) {
    auto statement = database.prepare("INSERT INTO chat_summaries (chat_type, chat_id, first_row, last_row, start_time, end_time, summary, "
                                      "cues, kind) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, summary.chat.type);
    statement->bind(2, summary.chat.id);
    statement->bind(3, summary.first_row);
    statement->bind(4, summary.last_row);
    statement->bind(5, summary.start_time);
    statement->bind(6, summary.end_time);
    statement->bind(7, summary.summary);
    statement->bind(8, summary.cues);
    statement->bind(9, summary.kind);
    return statement->run();
}

Result<i64> Store::last_summary_row(const ChatKey &chat, std::string_view kind) {
    auto statement =
        database.prepare("SELECT COALESCE(MAX(last_row), 0) FROM chat_summaries WHERE chat_type = ?1 AND chat_id = ?2 AND kind = ?3");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, std::string(kind));
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    return *row ? statement->column_int(0) : 0;
}

Result<std::vector<ChatSummary>> Store::summaries(const ChatKey &chat, usize limit, std::string_view kind) {
    auto statement = database.prepare("SELECT * FROM (SELECT id, first_row, last_row, start_time, end_time, summary, cues "
                                      "FROM chat_summaries WHERE chat_type = ?1 AND chat_id = ?2 AND kind = ?4 "
                                      "ORDER BY last_row DESC LIMIT ?3) ORDER BY last_row");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, limit == 0 ? i64{-1} : static_cast<i64>(limit));
    statement->bind(4, std::string(kind));
    std::vector<ChatSummary> summaries;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        summaries.push_back({
            .id = statement->column_int(0),
            .chat = chat,
            .first_row = statement->column_int(1),
            .last_row = statement->column_int(2),
            .start_time = statement->column_int(3),
            .end_time = statement->column_int(4),
            .summary = statement->column_text(5),
            .cues = statement->column_text(6),
            .kind = std::string(kind),
        });
    }
    return summaries;
}

Result<std::vector<ChatSummary>> Store::all_summaries() {
    auto statement = database.prepare("SELECT id, first_row, last_row, start_time, end_time, summary, cues, chat_type, chat_id, kind "
                                      "FROM chat_summaries ORDER BY id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    std::vector<ChatSummary> summaries;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        summaries.push_back({
            .id = statement->column_int(0),
            .chat = {.type = statement->column_text(7), .id = statement->column_int(8)},
            .first_row = statement->column_int(1),
            .last_row = statement->column_int(2),
            .start_time = statement->column_int(3),
            .end_time = statement->column_int(4),
            .summary = statement->column_text(5),
            .cues = statement->column_text(6),
            .kind = statement->column_text(9),
        });
    }
    return summaries;
}

Result<void> Store::add_fact(const PersonFact &fact) {
    auto statement = database.prepare("INSERT INTO person_facts (person_id, fact, quote, chat_type, chat_id, message_id, time) "
                                      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, fact.person_id);
    statement->bind(2, fact.fact);
    statement->bind(3, fact.quote);
    statement->bind(4, fact.chat.type);
    statement->bind(5, fact.chat.id);
    statement->bind(6, fact.message_id);
    statement->bind(7, fact.time);
    return statement->run();
}

Result<bool> Store::update_fact(const ChatKey &chat, i64 id, std::string_view fact, i64 time) {
    auto statement = database.prepare("UPDATE person_facts SET fact = ?1, time = ?2 WHERE id = ?3 AND "
                                      "((?4 != 'private' AND chat_type != 'private') OR "
                                      "(?4 = 'private' AND chat_type = 'private' AND chat_id = ?5))");
    if (statement.has_error()) return lighter::outcome_error(statement.error());
    statement->bind(1, fact);
    statement->bind(2, time);
    statement->bind(3, id);
    statement->bind(4, chat.type);
    statement->bind(5, chat.id);
    if (auto ran = statement->run(); ran.has_error()) return lighter::outcome_error(ran.error());
    return database.changes() != 0;
}

Result<bool> Store::forget_fact(const ChatKey &chat, i64 id) {
    auto statement = database.prepare("DELETE FROM person_facts WHERE id = ?1 AND "
                                      "((?2 != 'private' AND chat_type != 'private') OR "
                                      "(?2 = 'private' AND chat_type = 'private' AND chat_id = ?3))");
    if (statement.has_error()) return lighter::outcome_error(statement.error());
    statement->bind(1, id);
    statement->bind(2, chat.type);
    statement->bind(3, chat.id);
    if (auto ran = statement->run(); ran.has_error()) return lighter::outcome_error(ran.error());
    return database.changes() != 0;
}

Result<void> Store::delete_fact(i64 id) {
    auto statement = database.prepare("DELETE FROM person_facts WHERE id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    return statement->run();
}

namespace {

Result<std::vector<PersonFact>> read_facts(Statement &statement) {
    std::vector<PersonFact> facts;
    for (;;) {
        auto row = statement.step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        facts.push_back({
            .id = statement.column_int(0),
            .person_id = statement.column_int(7),
            .fact = statement.column_text(1),
            .quote = statement.column_text(2),
            .chat = {.type = statement.column_text(3), .id = statement.column_int(4)},
            .message_id = statement.column_int(5),
            .time = statement.column_int(6),
        });
    }
    return facts;
}

} // namespace

Result<usize> Store::visible_fact_count(i64 person_id, const ChatKey &chat) {
    auto statement =
        database.prepare(chat.type == "private" ? "SELECT COUNT(*) FROM person_facts WHERE person_id = ?1 "
                                                  "AND (chat_type != 'private' OR (chat_type = 'private' AND chat_id = ?2))" :
                                                  "SELECT COUNT(*) FROM person_facts WHERE person_id = ?1 AND chat_type != 'private'");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, person_id);
    if (chat.type == "private") statement->bind(2, chat.id);
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    return static_cast<usize>(*row ? statement->column_int(0) : 0);
}

Result<std::vector<PersonFact>> Store::facts(i64 person_id, usize limit) {
    auto statement = database.prepare("SELECT id, fact, quote, chat_type, chat_id, message_id, time, person_id FROM person_facts "
                                      "WHERE person_id = ?1 ORDER BY time DESC, id DESC LIMIT ?2");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, person_id);
    statement->bind(2, limit == 0 ? i64{-1} : static_cast<i64>(limit));
    return read_facts(*statement);
}

Result<std::vector<PersonFact>> Store::all_facts() {
    auto statement =
        database.prepare("SELECT id, fact, quote, chat_type, chat_id, message_id, time, person_id FROM person_facts ORDER BY id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    return read_facts(*statement);
}

Result<std::vector<std::pair<std::string, std::string>>> Store::embeddings(std::string_view profile,
                                                                           const std::vector<std::string> &hashes) {
    auto statement = database.prepare("SELECT vector FROM embeddings WHERE profile = ?1 AND hash = ?2");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    std::vector<std::pair<std::string, std::string>> found;
    for (const auto &hash : hashes) {
        statement->reset();
        statement->bind(1, profile);
        statement->bind(2, hash);
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (*row) found.emplace_back(hash, statement->column_blob(0));
    }
    return found;
}

Result<void> Store::add_embeddings(std::string_view profile, const std::vector<std::pair<std::string, std::string>> &rows) {
    if (auto begun = database.execute("BEGIN"); begun.has_error()) return begun;
    auto statement = database.prepare("INSERT OR REPLACE INTO embeddings (profile, hash, vector) VALUES (?1, ?2, ?3)");
    if (statement.has_error()) {
        (void) database.execute("ROLLBACK");
        return lighter::outcome_error(std::move(statement).error());
    }
    for (const auto &[hash, vector] : rows) {
        statement->reset();
        statement->bind(1, profile);
        statement->bind(2, hash);
        statement->bind_blob(3, vector);
        if (auto ran = statement->run(); ran.has_error()) {
            (void) database.execute("ROLLBACK");
            return ran;
        }
    }
    return database.execute("COMMIT");
}

Result<i64> Store::delete_embeddings_except(std::string_view profile) {
    auto statement = database.prepare("DELETE FROM embeddings WHERE profile != ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, profile);
    if (auto ran = statement->run(); ran.has_error()) return lighter::outcome_error(std::move(ran).error());
    return database.changes();
}

} // namespace lilia::store
