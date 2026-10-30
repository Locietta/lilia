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
        "to_her, sent_message_ids, analysis, reason, hint) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15)");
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
    statement->bind(15, turn.hint);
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
                                      "sent_message_ids, analysis, reason, hint FROM planner_turns WHERE chat_type = ?1 AND chat_id = ?2 "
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
                       .reason = statement->column_text(12),
                       .hint = statement->column_text(13)});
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

Result<i64> Store::feedback_progress(const ChatKey &chat) {
    auto statement = database.prepare("SELECT through_row FROM feedback_progress WHERE chat_type = ?1 AND chat_id = ?2");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    return *row ? statement->column_int(0) : i64{0};
}

Result<void> Store::set_feedback_progress(const ChatKey &chat, i64 through_row) {
    auto statement = database.prepare("INSERT INTO feedback_progress (chat_type, chat_id, through_row) VALUES (?1, ?2, ?3) "
                                      "ON CONFLICT (chat_type, chat_id) DO UPDATE SET through_row = excluded.through_row");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, through_row);
    return statement->run();
}

Result<void> Store::add_addressee_label(const AddresseeLabel &label) {
    // A person's label replaces the judge's; the judge never replaces anything.
    auto statement = database.prepare(
        "INSERT INTO addressee_labels (chat_type, chat_id, message_id, row_id, time, feature_version, features, label, source, prior, "
        "addressee) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11) ON CONFLICT (chat_type, chat_id, message_id) DO UPDATE SET "
        "label = excluded.label, source = excluded.source, addressee = excluded.addressee WHERE excluded.source = 'manual'");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, label.chat.type);
    statement->bind(2, label.chat.id);
    statement->bind(3, label.message_id);
    statement->bind(4, label.row_id);
    statement->bind(5, label.time);
    statement->bind(6, label.feature_version);
    statement->bind(7, label.features);
    statement->bind(8, i64{label.label ? 1 : 0});
    statement->bind(9, label.source);
    statement->bind_double(10, label.prior);
    statement->bind(11, label.addressee);
    return statement->run();
}

Result<std::vector<AddresseeLabel>> Store::addressee_labels(i64 feature_version, std::string_view source) {
    auto statement =
        database.prepare("SELECT chat_type, chat_id, message_id, row_id, time, feature_version, features, label, source, prior, addressee "
                         "FROM addressee_labels WHERE (?1 = 0 OR feature_version = ?1) AND (?2 = '' OR source = ?2) ORDER BY time, id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, feature_version);
    statement->bind(2, source);
    std::vector<AddresseeLabel> out;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        out.push_back({.chat = {.type = statement->column_text(0), .id = statement->column_int(1)},
                       .message_id = statement->column_int(2),
                       .row_id = statement->column_int(3),
                       .time = statement->column_int(4),
                       .feature_version = statement->column_int(5),
                       .features = statement->column_text(6),
                       .label = statement->column_int(7) != 0,
                       .source = statement->column_text(8),
                       .prior = statement->column_double(9),
                       .addressee = statement->column_text(10)});
    }
    return out;
}

Result<void> Store::add_reply_effect(const ReplyEffect &effect) {
    auto statement = database.prepare(
        "INSERT OR REPLACE INTO reply_effects (chat_type, chat_id, her_message_id, target_message_id, kind, sticker_id, to_her, for_her, "
        "answered_by_other, stance, contribution, reward, time) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, effect.chat.type);
    statement->bind(2, effect.chat.id);
    statement->bind(3, effect.her_message_id);
    statement->bind(4, effect.target_message_id);
    statement->bind(5, effect.kind);
    statement->bind(6, effect.sticker_id);
    statement->bind(7, effect.to_her);
    statement->bind(8, effect.for_her);
    statement->bind(9, effect.answered_by_other);
    statement->bind(10, effect.stance);
    statement->bind(11, effect.contribution);
    statement->bind_double(12, effect.reward);
    statement->bind(13, effect.time);
    return statement->run();
}

Result<std::vector<ReplyEffect>> Store::reply_effects(const ChatKey &chat, i64 since) {
    auto statement = database.prepare("SELECT her_message_id, target_message_id, kind, sticker_id, to_her, for_her, answered_by_other, "
                                      "stance, contribution, reward, time FROM reply_effects WHERE chat_type = ?1 AND chat_id = ?2 AND "
                                      "time >= ?3 ORDER BY time, id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, since);
    std::vector<ReplyEffect> out;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        out.push_back({.chat = chat,
                       .her_message_id = statement->column_int(0),
                       .target_message_id = statement->column_int(1),
                       .kind = statement->column_text(2),
                       .sticker_id = statement->column_int(3),
                       .to_her = statement->column_text(4),
                       .for_her = statement->column_text(5),
                       .answered_by_other = statement->column_text(6),
                       .stance = statement->column_text(7),
                       .contribution = statement->column_text(8),
                       .reward = statement->column_double(9),
                       .time = statement->column_int(10)});
    }
    return out;
}

Result<void> Store::save_addressee_model(const AddresseeModel &model) {
    auto statement = database.prepare(
        "INSERT OR REPLACE INTO addressee_models (chat_type, chat_id, feature_version, weights, rows, positives, log_loss, fitted_at) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, model.chat.type);
    statement->bind(2, model.chat.id);
    statement->bind(3, model.feature_version);
    statement->bind(4, model.weights);
    statement->bind(5, model.rows);
    statement->bind(6, model.positives);
    statement->bind_double(7, model.log_loss);
    statement->bind(8, model.fitted_at);
    return statement->run();
}

Result<std::vector<AddresseeModel>> Store::addressee_models() {
    auto statement =
        database.prepare("SELECT chat_type, chat_id, feature_version, weights, rows, positives, log_loss, fitted_at FROM addressee_models");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    std::vector<AddresseeModel> out;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        out.push_back({.chat = {.type = statement->column_text(0), .id = statement->column_int(1)},
                       .feature_version = statement->column_int(2),
                       .weights = statement->column_text(3),
                       .rows = statement->column_int(4),
                       .positives = statement->column_int(5),
                       .log_loss = statement->column_double(6),
                       .fitted_at = statement->column_int(7)});
    }
    return out;
}

Result<std::map<i64, StickerReward>> Store::sticker_rewards() {
    // Derived each time: a message judged again replaces its effect.
    auto statement = database.prepare("SELECT sticker_id, COUNT(*), SUM(reward > 0) FROM reply_effects "
                                      "WHERE kind = 'sticker' AND sticker_id != 0 GROUP BY sticker_id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    std::map<i64, StickerReward> out;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        out[statement->column_int(0)] = {.judged = statement->column_int(1), .welcomed = statement->column_int(2)};
    }
    return out;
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
    auto statement =
        database.prepare(std::format("SELECT COALESCE(SUM(input_tokens + output_tokens), 0) FROM llm_calls WHERE time >= ?1{}", filter));
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, since);
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    return static_cast<u64>(*row ? statement->column_int(0) : 0);
}

} // namespace lilia::store
