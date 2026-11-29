#include "store.h"

#include <format>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sqlite3.h>

#include <lighter/types.hpp>

#include <lilia/error.h>

namespace lilia::store {

Result<i64> Store::add_planner_turn(const PlannerTurn &turn) {
    auto statement = database.prepare(
        "INSERT INTO planner_turns (time, chat_type, chat_id, cycle, round, first_new_row, shown_row, tool, argument, target_message_id, "
        "to_her, sent_message_ids, analysis, reason) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, turn.time);
    statement->bind(2, turn.chat.type);
    statement->bind(3, turn.chat.id);
    statement->bind(4, static_cast<i64>(turn.cycle));
    statement->bind(5, turn.round);
    statement->bind(6, turn.first_new_row);
    statement->bind(7, turn.shown_row);
    statement->bind(8, turn.tool);
    statement->bind(9, turn.argument);
    statement->bind(10, turn.target_message_id);
    statement->bind(11, turn.to_her);
    statement->bind(12, turn.sent_message_ids);
    statement->bind(13, turn.analysis);
    statement->bind(14, turn.reason);
    if (auto ran = statement->run(); ran.has_error()) return lighter::outcome_error(std::move(ran).error());
    return sqlite3_last_insert_rowid(database.value);
}

Result<void> Store::set_planner_turn_sent(i64 id, std::string_view message_ids) {
    auto statement = database.prepare("UPDATE planner_turns SET sent_message_ids = ?2 WHERE id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, message_ids);
    return statement->run();
}

Result<std::vector<PlannerTurn>> Store::planner_turns(const ChatKey &chat, i64 since) {
    auto statement = database.prepare("SELECT id, time, cycle, round, first_new_row, shown_row, tool, argument, target_message_id, to_her, "
                                      "sent_message_ids, analysis, reason FROM planner_turns WHERE chat_type = ?1 AND chat_id = ?2 "
                                      "AND time >= ?3 ORDER BY id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, since);
    std::vector<PlannerTurn> out;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        out.push_back({.id = statement->column_int(0),
                       .time = statement->column_int(1),
                       .chat = chat,
                       .cycle = static_cast<u64>(statement->column_int(2)),
                       .round = statement->column_int(3),
                       .first_new_row = statement->column_int(4),
                       .shown_row = statement->column_int(5),
                       .tool = statement->column_text(6),
                       .argument = statement->column_text(7),
                       .target_message_id = statement->column_int(8),
                       .to_her = statement->column_text(9),
                       .sent_message_ids = statement->column_text(10),
                       .analysis = statement->column_text(11),
                       .reason = statement->column_text(12)});
    }
    return out;
}

Result<i64> Store::prune_planner_turns(i64 before) {
    auto statement = database.prepare("DELETE FROM planner_turns WHERE time < ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, before);
    if (auto ran = statement->run(); ran.has_error()) return lighter::outcome_error(std::move(ran).error());
    return static_cast<i64>(sqlite3_changes(database.value));
}

Result<void> Store::add_llm_call(const LlmCall &call) {
    auto statement = database.prepare("INSERT INTO llm_calls (time, chat_type, chat_id, model, input_tokens, output_tokens, "
                                      "cache_read_tokens, cache_write_tokens, stop, request_id, error, purpose) "
                                      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, call.time);
    statement->bind(2, call.chat.type);
    statement->bind(3, call.chat.id);
    statement->bind(4, call.model);
    statement->bind(5, static_cast<i64>(call.input_tokens));
    statement->bind(6, static_cast<i64>(call.output_tokens));
    statement->bind(7, static_cast<i64>(call.cache_read_tokens));
    statement->bind(8, static_cast<i64>(call.cache_write_tokens));
    statement->bind(9, call.stop);
    statement->bind(10, call.request_id);
    statement->bind(11, call.error);
    statement->bind(12, call.purpose);
    return statement->run();
}

Result<u64> Store::tokens_since(i64 since, TokenScope scope) {
    const std::string_view filter = scope == TokenScope::CHATS      ? " AND chat_type IN ('group', 'private')" :
                                    scope == TokenScope::BACKGROUND ? " AND chat_type NOT IN ('group', 'private')" :
                                                                      "";
    auto statement = database.prepare(std::format("SELECT COALESCE(SUM(input_tokens + output_tokens + cache_write_tokens), 0) "
                                                  "+ COALESCE(SUM(cache_read_tokens), 0) / 10 FROM llm_calls WHERE time >= ?1{}",
                                                  filter));
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, since);
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    return static_cast<u64>(*row ? statement->column_int(0) : 0);
}

} // namespace lilia::store
