#include "store.h"

#include <algorithm>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <lighter/types.hpp>

#include <lilia/error.h>
#include <lilia/store/detail.h>

namespace lilia::store {

Result<std::optional<LearnedSpan>> Store::learned_span(i64 group_id) {
    auto statement = database.prepare("SELECT first_time, last_time FROM learned_spans WHERE group_id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, group_id);
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    if (!*row) return std::optional<LearnedSpan>{};
    return std::optional<LearnedSpan>(LearnedSpan{.first_time = statement->column_int(0), .last_time = statement->column_int(1)});
}

Result<void> Store::extend_learned_span(i64 group_id, i64 first_time, i64 last_time) {
    auto statement = database.prepare("INSERT INTO learned_spans (group_id, first_time, last_time) VALUES (?1, ?2, ?3) "
                                      "ON CONFLICT (group_id) DO UPDATE SET first_time = min(first_time, excluded.first_time), "
                                      "last_time = max(last_time, excluded.last_time)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, group_id);
    statement->bind(2, first_time);
    statement->bind(3, last_time);
    return statement->run();
}

namespace {

constexpr std::string_view k_expression_columns =
    "id, chat_type, chat_id, situation, style, situations, count, first_seen, last_active, checked, modified_by";

Result<std::vector<Expression>> read_expressions(Statement &statement) {
    std::vector<Expression> rows;
    for (;;) {
        auto row = statement.step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        rows.push_back({
            .id = statement.column_int(0),
            .chat = {.type = statement.column_text(1), .id = statement.column_int(2)},
            .situation = statement.column_text(3),
            .style = statement.column_text(4),
            .situations = statement.column_text(5),
            .count = statement.column_int(6),
            .first_seen = statement.column_int(7),
            .last_active = statement.column_int(8),
            .checked = statement.column_int(9) != 0,
            .modified_by = statement.column_text(10),
        });
    }
    return rows;
}

} // namespace

Result<i64> Store::learn_expression(const ChatKey &chat, std::string_view situation, std::string_view style, i64 now) {
    auto statement =
        database.prepare("INSERT INTO expressions (chat_type, chat_id, situation, style, situations, count, first_seen, last_active) "
                         "VALUES (?1, ?2, ?3, ?4, ?3, 1, ?5, ?5) "
                         "ON CONFLICT (chat_type, chat_id, style) DO UPDATE SET situation = ?3, count = count + 1, last_active = ?5, "
                         "situations = CASE WHEN instr(char(10) || situations || char(10), char(10) || ?3 || char(10)) > 0 THEN situations "
                         "ELSE situations || char(10) || ?3 END "
                         "RETURNING id");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    statement->bind(3, situation);
    statement->bind(4, style);
    statement->bind(5, now);
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    const i64 id = *row ? statement->column_int(0) : 0;
    while (true) { // drain RETURNING so the statement completes
        auto more = statement->step();
        if (more.has_error() || !*more) break;
    }
    ++expression_version;
    return id;
}

Result<void> Store::touch_expressions(const std::vector<i64> &ids, i64 now) {
    for (const auto id : ids) {
        auto statement = database.prepare("UPDATE expressions SET last_active = ?2 WHERE id = ?1");
        if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
        statement->bind(1, id);
        statement->bind(2, now);
        if (auto ran = statement->run(); ran.has_error()) return ran;
    }
    return {};
}

Result<void> Store::set_expression_checked(i64 id, bool checked) {
    auto statement = database.prepare("UPDATE expressions SET checked = ?2, modified_by = 'USER' WHERE id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, i64{checked ? 1 : 0});
    auto ran = statement->run();
    if (ran.has_value()) ++expression_version;
    return ran;
}

Result<std::vector<std::string>> Store::expression_styles() {
    auto statement = database.prepare("SELECT style FROM expressions");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    std::vector<std::string> styles;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        styles.push_back(statement->column_text(0));
    }
    return styles;
}

Result<std::vector<Expression>> Store::expressions(usize limit) {
    auto statement =
        database.prepare(std::format("SELECT {} FROM expressions ORDER BY count DESC, last_active DESC LIMIT ?1", k_expression_columns));
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, detail::sql_limit(limit));
    return read_expressions(*statement);
}

Result<void> Store::add_expression_review(const ExpressionReview &review) {
    auto statement = database.prepare("INSERT INTO expression_reviews (time, chat_type, chat_id, situation, style, verdict, reason) "
                                      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, review.time);
    statement->bind(2, review.chat.type);
    statement->bind(3, review.chat.id);
    statement->bind(4, review.situation);
    statement->bind(5, review.style);
    statement->bind(6, review.verdict);
    statement->bind(7, review.reason);
    return statement->run();
}

namespace {

Result<std::vector<ExpressionReview>> read_reviews(Statement &statement) {
    std::vector<ExpressionReview> reviews;
    for (;;) {
        auto row = statement.step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        reviews.push_back({
            .id = statement.column_int(0),
            .time = statement.column_int(1),
            .chat = {.type = statement.column_text(2), .id = statement.column_int(3)},
            .situation = statement.column_text(4),
            .style = statement.column_text(5),
            .verdict = statement.column_text(6),
            .reason = statement.column_text(7),
        });
    }
    return reviews;
}

} // namespace

Result<std::vector<ExpressionReview>> Store::expression_reviews(std::string_view verdict, usize limit) {
    auto statement = database.prepare("SELECT id, time, chat_type, chat_id, situation, style, verdict, reason FROM expression_reviews "
                                      "WHERE ?1 = '' OR verdict = ?1 ORDER BY id DESC LIMIT ?2");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, verdict);
    statement->bind(2, detail::sql_limit(limit));
    return read_reviews(*statement);
}

Result<std::optional<ExpressionReview>> Store::expression_review(i64 id) {
    auto statement =
        database.prepare("SELECT id, time, chat_type, chat_id, situation, style, verdict, reason FROM expression_reviews WHERE id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    auto reviews = read_reviews(*statement);
    if (reviews.has_error()) return lighter::outcome_error(std::move(reviews).error());
    if (reviews->empty()) return std::optional<ExpressionReview>{};
    return std::optional<ExpressionReview>{std::move(reviews->front())};
}

namespace {

constexpr std::string_view k_jargon_columns =
    "id, content, meaning, is_jargon, count, last_inference_count, complete, created_by, first_seen, last_seen, scope";

Jargon read_jargon(const Statement &statement) {
    return {
        .id = statement.column_int(0),
        .content = statement.column_text(1),
        .meaning = statement.column_text(2),
        .is_jargon = statement.column_int(3),
        .count = statement.column_int(4),
        .last_inference_count = statement.column_int(5),
        .complete = statement.column_int(6) != 0,
        .created_by = statement.column_text(7),
        .first_seen = statement.column_int(8),
        .last_seen = statement.column_int(9),
        .scope = statement.column_text(10),
    };
}

} // namespace

Result<std::vector<Jargon>> Store::jargon_terms() {
    auto statement = database.prepare(std::format("SELECT {} FROM jargon ORDER BY count DESC, last_seen DESC", k_jargon_columns));
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    std::vector<Jargon> terms;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        terms.push_back(read_jargon(*statement));
    }
    return terms;
}

Result<ActiveJargonData> Store::active_jargon() {
    auto statement = database.prepare(
        std::format("SELECT {} FROM jargon WHERE is_jargon = 1 AND meaning != '' ORDER BY count DESC, last_seen DESC", k_jargon_columns));
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    ActiveJargonData data;
    std::unordered_map<i64, usize> index_by_id;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        auto term = read_jargon(*statement);
        index_by_id.emplace(term.id, data.terms.size());
        data.terms.push_back(std::move(term));
    }
    data.chats.resize(data.terms.size());
    if (data.terms.empty()) return data;
    auto chat_stmt = database.prepare("SELECT jc.jargon_id, jc.chat_type, jc.chat_id FROM jargon_chats jc "
                                      "JOIN jargon j ON j.id = jc.jargon_id WHERE j.is_jargon = 1 AND j.meaning != ''");
    if (chat_stmt.has_error()) return lighter::outcome_error(std::move(chat_stmt).error());
    for (;;) {
        auto row = chat_stmt->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        const i64 jargon_id = chat_stmt->column_int(0);
        if (const auto it = index_by_id.find(jargon_id); it != index_by_id.end()) {
            data.chats[it->second].push_back({.type = chat_stmt->column_text(1), .id = chat_stmt->column_int(2)});
        }
    }
    return data;
}

Result<std::vector<std::string>> Store::active_jargon_contents() {
    auto statement = database.prepare("SELECT content FROM jargon WHERE is_jargon != 0");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    std::vector<std::string> contents;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        contents.push_back(statement->column_text(0));
    }
    return contents;
}

Result<std::vector<Jargon>> Store::jargon_for_scope_classification(usize limit) {
    auto statement = database.prepare(std::format(
        "SELECT {} FROM jargon WHERE is_jargon = 1 AND meaning != '' AND scope = '' ORDER BY count DESC, last_seen DESC LIMIT ?1",
        k_jargon_columns));
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, detail::sql_limit(limit));
    std::vector<Jargon> terms;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        terms.push_back(read_jargon(*statement));
    }
    return terms;
}

Result<std::optional<Jargon>> Store::jargon_by_content(std::string_view content) {
    auto statement = database.prepare(std::format("SELECT {} FROM jargon WHERE content = ?1", k_jargon_columns));
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, content);
    auto row = statement->step();
    if (row.has_error()) return lighter::outcome_error(std::move(row).error());
    if (!*row) return std::optional<Jargon>{};
    return std::optional<Jargon>{read_jargon(*statement)};
}

Result<Jargon> Store::add_jargon_hit(std::string_view content, const ChatKey &chat, std::string_view snippet, i64 now, usize keep_evidence,
                                     bool *cross_group_check) {
    if (cross_group_check) *cross_group_check = false;
    const auto run = [this](std::string_view sql, const auto &bind) -> Result<void> {
        auto statement = database.prepare(sql);
        if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
        bind(*statement);
        return statement->run();
    };
    auto upserted = run("INSERT INTO jargon (content, count, first_seen, last_seen) VALUES (?1, 1, ?2, ?2) "
                        "ON CONFLICT (content) DO UPDATE SET count = count + 1, last_seen = ?2",
                        [&](Statement &s) {
                            s.bind(1, content);
                            s.bind(2, now);
                        });
    if (upserted.has_error()) return lighter::outcome_error(std::move(upserted).error());
    auto term = jargon_by_content(content);
    if (term.has_error()) return lighter::outcome_error(std::move(term).error());
    if (!*term) return lighter::outcome_error(Error::storage("jargon term vanished"));
    const i64 id = (*term)->id;
    bool chat_inserted = false;
    {
        auto exists = database.prepare("SELECT 1 FROM jargon_chats WHERE jargon_id = ?1 AND chat_type = ?2 AND chat_id = ?3");
        if (exists.has_error()) return lighter::outcome_error(std::move(exists).error());
        exists->bind(1, id);
        exists->bind(2, chat.type);
        exists->bind(3, chat.id);
        auto row = exists->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        chat_inserted = !*row;
    }
    auto counted = run("INSERT INTO jargon_chats (jargon_id, chat_type, chat_id, count) VALUES (?1, ?2, ?3, 1) "
                       "ON CONFLICT (jargon_id, chat_type, chat_id) DO UPDATE SET count = count + 1",
                       [&](Statement &s) {
                           s.bind(1, id);
                           s.bind(2, chat.type);
                           s.bind(3, chat.id);
                       });
    if (counted.has_error()) return lighter::outcome_error(std::move(counted).error());
    if (!snippet.empty() && keep_evidence > 0) {
        auto added = run("INSERT INTO jargon_evidence (jargon_id, chat_type, chat_id, snippet, time) VALUES (?1, ?2, ?3, ?4, ?5)",
                         [&](Statement &s) {
                             s.bind(1, id);
                             s.bind(2, chat.type);
                             s.bind(3, chat.id);
                             s.bind(4, snippet);
                             s.bind(5, now);
                         });
        if (added.has_error()) return lighter::outcome_error(std::move(added).error());
        auto trimmed = run("DELETE FROM jargon_evidence WHERE jargon_id = ?1 AND id NOT IN "
                           "(SELECT id FROM jargon_evidence WHERE jargon_id = ?1 ORDER BY time DESC, id DESC LIMIT ?2)",
                           [&](Statement &s) {
                               s.bind(1, id);
                               s.bind(2, static_cast<i64>(keep_evidence));
                           });
        if (trimmed.has_error()) return lighter::outcome_error(std::move(trimmed).error());
    }
    if ((*term)->created_by == "AI" && (*term)->is_jargon == 1 && (*term)->scope != "global" && chat.type == "group") {
        auto groups_stmt = database.prepare(
            "SELECT COUNT(*), SUM(CASE WHEN count >= 2 THEN 1 ELSE 0 END) FROM jargon_chats WHERE jargon_id = ?1 AND chat_type = 'group'");
        if (groups_stmt.has_error()) return lighter::outcome_error(std::move(groups_stmt).error());
        groups_stmt->bind(1, id);
        auto grow = groups_stmt->step();
        if (grow.has_error()) return lighter::outcome_error(std::move(grow).error());
        if (*grow) {
            const i64 distinct_groups = groups_stmt->column_int(0);
            const i64 multi_hit_groups = groups_stmt->column_int(1);
            const bool promote = ((*term)->scope.empty() && distinct_groups >= 2) || (multi_hit_groups >= 3);
            if (promote) {
                if (auto promoted = set_jargon_scope(id, "global"); promoted.has_value()) (*term)->scope = "global";
            } else if (chat_inserted && (*term)->scope == "group" && distinct_groups == 2 && cross_group_check) {
                *cross_group_check = true;
            }
        }
    }
    if ((*term)->is_jargon == 1) ++jargon_version;
    return **term;
}

Result<std::vector<JargonEvidence>> Store::jargon_evidence(i64 jargon_id, usize limit) {
    auto statement = database.prepare("SELECT id, chat_type, chat_id, snippet, time FROM jargon_evidence WHERE jargon_id = ?1 "
                                      "ORDER BY time DESC, id DESC LIMIT ?2");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, jargon_id);
    statement->bind(2, detail::sql_limit(limit));
    std::vector<JargonEvidence> evidence;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        evidence.push_back({
            .id = statement->column_int(0),
            .chat = {.type = statement->column_text(1), .id = statement->column_int(2)},
            .snippet = statement->column_text(3),
            .time = statement->column_int(4),
        });
    }
    return evidence;
}

Result<std::vector<i64>> Store::jargon_chats(i64 jargon_id) {
    auto statement = database.prepare("SELECT chat_id FROM jargon_chats WHERE jargon_id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, jargon_id);
    std::vector<i64> chats;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        chats.push_back(statement->column_int(0));
    }
    return chats;
}

Result<std::vector<ChatKey>> Store::jargon_chat_keys(i64 jargon_id) {
    auto statement = database.prepare("SELECT chat_type, chat_id FROM jargon_chats WHERE jargon_id = ?1");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, jargon_id);
    std::vector<ChatKey> chats;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        chats.push_back({.type = statement->column_text(0), .id = statement->column_int(1)});
    }
    return chats;
}

Result<void> Store::set_jargon_inference(i64 id, std::string_view meaning, i64 is_jargon, i64 at_count, bool complete,
                                         std::string_view scope) {
    const bool effectively_complete = complete || is_jargon == 0;
    auto statement = database.prepare("UPDATE jargon SET meaning = ?2, is_jargon = ?3, last_inference_count = ?4, complete = ?5, "
                                      "scope = CASE WHEN ?6 != '' THEN ?6 ELSE scope END "
                                      "WHERE id = ?1 AND created_by != 'MANUAL'");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, meaning);
    statement->bind(3, is_jargon);
    statement->bind(4, at_count);
    statement->bind(5, i64{effectively_complete ? 1 : 0});
    statement->bind(6, scope);
    if (auto ran = statement->run(); ran.has_error()) return ran;
    if (is_jargon == 0) {
        auto purge = database.prepare("DELETE FROM jargon_evidence WHERE jargon_id = ?1");
        if (purge.has_error()) return lighter::outcome_error(std::move(purge).error());
        purge->bind(1, id);
        if (auto ran = purge->run(); ran.has_error()) return ran;
    }
    ++jargon_version;
    return {};
}

Result<void> Store::set_jargon_scope(i64 id, std::string_view scope) {
    auto statement = database.prepare("UPDATE jargon SET scope = ?2 WHERE id = ?1 AND created_by != 'MANUAL'");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, scope);
    if (auto ran = statement->run(); ran.has_error()) return ran;
    ++jargon_version;
    return {};
}

Result<bool> Store::set_jargon_scope_if_unset(i64 id, std::string_view scope) {
    auto statement = database.prepare("UPDATE jargon SET scope = ?2 WHERE id = ?1 AND created_by != 'MANUAL' AND scope = ''");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, id);
    statement->bind(2, scope);
    if (auto ran = statement->run(); ran.has_error()) return lighter::outcome_error(std::move(ran).error());
    const bool updated = database.changes() > 0;
    if (updated) ++jargon_version;
    return updated;
}

Result<void> Store::set_jargon_manual(std::string_view content, std::string_view meaning, i64 now) {
    auto statement =
        database.prepare("INSERT INTO jargon (content, meaning, is_jargon, complete, created_by, first_seen, last_seen, scope) "
                         "VALUES (?1, ?2, 1, 1, 'MANUAL', ?3, ?3, 'global') "
                         "ON CONFLICT (content) DO UPDATE SET meaning = ?2, is_jargon = 1, complete = 1, created_by = 'MANUAL', "
                         "scope = 'global'");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, content);
    statement->bind(2, meaning);
    statement->bind(3, now);
    auto ran = statement->run();
    if (ran.has_value()) ++jargon_version;
    return ran;
}

Result<void> Store::delete_jargon(std::string_view content) {
    auto term = jargon_by_content(content);
    if (term.has_error()) return lighter::outcome_error(std::move(term).error());
    if (!*term) return {};
    for (const std::string_view sql : {"DELETE FROM jargon_evidence WHERE jargon_id = ?1", "DELETE FROM jargon_chats WHERE jargon_id = ?1",
                                       "DELETE FROM jargon WHERE id = ?1"}) {
        auto statement = database.prepare(sql);
        if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
        statement->bind(1, (*term)->id);
        if (auto ran = statement->run(); ran.has_error()) return ran;
    }
    ++jargon_version;
    return {};
}

Result<usize> Store::prune_jargon_candidates(i64 older_than) {
    if (auto begun = database.execute("BEGIN"); begun.has_error()) return lighter::outcome_error(std::move(begun).error());
    const auto fail = [&](Result<void> err) -> Result<usize> {
        (void) database.execute("ROLLBACK");
        return lighter::outcome_error(std::move(err).error());
    };
    for (const std::string_view sql :
         {"DELETE FROM jargon_evidence WHERE jargon_id IN "
          "(SELECT id FROM jargon WHERE is_jargon = -1 AND count < 4 AND last_seen < ?1 AND created_by = 'AI')",
          "DELETE FROM jargon_chats WHERE jargon_id IN "
          "(SELECT id FROM jargon WHERE is_jargon = -1 AND count < 4 AND last_seen < ?1 AND created_by = 'AI')"}) {
        auto statement = database.prepare(sql);
        if (statement.has_error()) return fail(lighter::outcome_error(std::move(statement).error()));
        statement->bind(1, older_than);
        if (auto ran = statement->run(); ran.has_error()) return fail(std::move(ran));
    }
    auto del = database.prepare("DELETE FROM jargon WHERE is_jargon = -1 AND count < 4 AND last_seen < ?1 AND created_by = 'AI'");
    if (del.has_error()) return fail(lighter::outcome_error(std::move(del).error()));
    del->bind(1, older_than);
    if (auto ran = del->run(); ran.has_error()) return fail(std::move(ran));
    const i64 removed = database.changes();
    if (auto committed = database.execute("COMMIT"); committed.has_error()) return lighter::outcome_error(std::move(committed).error());
    if (removed > 0) ++jargon_version;
    return static_cast<usize>(std::max<i64>(removed, 0));
}

Result<void> Store::merge_frequent_terms(const ChatKey &chat, const std::vector<TermTally> &tallies, i64 now, usize max_terms) {
    if (tallies.empty()) return {};
    // MaiBot's order, also for which terms survive the cap.
    constexpr std::string_view k_order = "occurrence_count DESC, message_count DESC, length(term) DESC, term";
    const auto run = [this, &chat](std::string_view sql, const auto &bind) -> Result<void> {
        auto statement = database.prepare(sql);
        if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
        statement->bind(1, chat.type);
        statement->bind(2, chat.id);
        bind(*statement);
        return statement->run();
    };
    if (auto begun = database.execute("BEGIN"); begun.has_error()) return begun;
    const auto merged = [&]() -> Result<void> {
        for (const auto &tally : tallies) {
            if (tally.term.empty()) continue;
            auto added =
                run("INSERT INTO frequent_terms (chat_type, chat_id, term, occurrence_count, message_count, created_at, updated_at) "
                    "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?6) ON CONFLICT (chat_type, chat_id, term) DO UPDATE SET "
                    "occurrence_count = occurrence_count + excluded.occurrence_count, "
                    "message_count = message_count + excluded.message_count, updated_at = excluded.updated_at",
                    [&](Statement &s) {
                        s.bind(3, tally.term);
                        s.bind(4, tally.count);
                        s.bind(5, tally.message_count);
                        s.bind(6, now);
                    });
            if (added.has_error()) return added;
        }
        auto capped = run(std::format("DELETE FROM frequent_terms WHERE chat_type = ?1 AND chat_id = ?2 AND id NOT IN "
                                      "(SELECT id FROM frequent_terms WHERE chat_type = ?1 AND chat_id = ?2 ORDER BY {} LIMIT ?3)",
                                      k_order),
                          [&](Statement &s) { s.bind(3, static_cast<i64>(max_terms)); });
        if (capped.has_error()) return capped;
        return run(
            std::format("UPDATE frequent_terms SET rank = ranked.rank, "
                        "frequency = CASE WHEN ranked.occurrences > 0 THEN CAST(frequent_terms.occurrence_count AS REAL) / "
                        "ranked.occurrences ELSE 0 END, "
                        "message_frequency = CASE WHEN ranked.messages > 0 THEN CAST(frequent_terms.message_count AS REAL) / "
                        "ranked.messages ELSE 0 END "
                        "FROM (SELECT id, ROW_NUMBER() OVER (ORDER BY {}) AS rank, SUM(occurrence_count) OVER () AS occurrences, "
                        "SUM(message_count) OVER () AS messages FROM frequent_terms WHERE chat_type = ?1 AND chat_id = ?2) AS ranked "
                        "WHERE frequent_terms.id = ranked.id",
                        k_order),
            [](Statement &) {});
    }();
    if (merged.has_error()) {
        (void) database.execute("ROLLBACK");
        return merged;
    }
    return database.execute("COMMIT");
}

Result<std::vector<FrequentTerm>> Store::frequent_terms(const ChatKey &chat) {
    auto statement = database.prepare("SELECT term, occurrence_count, message_count, rank, frequency, message_frequency, created_at, "
                                      "updated_at FROM frequent_terms WHERE chat_type = ?1 AND chat_id = ?2 ORDER BY rank");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, chat.type);
    statement->bind(2, chat.id);
    std::vector<FrequentTerm> terms;
    for (;;) {
        auto row = statement->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        if (!*row) break;
        terms.push_back({
            .term = statement->column_text(0),
            .occurrence_count = statement->column_int(1),
            .message_count = statement->column_int(2),
            .rank = statement->column_int(3),
            .frequency = statement->column_double(4),
            .message_frequency = statement->column_double(5),
            .created_at = statement->column_int(6),
            .updated_at = statement->column_int(7),
        });
    }
    return terms;
}

Result<void> Store::delete_expressions(const std::vector<i64> &ids) {
    for (const auto id : ids) {
        auto statement = database.prepare("DELETE FROM expressions WHERE id = ?1");
        if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
        statement->bind(1, id);
        if (auto ran = statement->run(); ran.has_error()) return ran;
    }
    if (!ids.empty()) ++expression_version;
    return {};
}

Result<void> Store::prune_expressions(usize keep) {
    auto statement = database.prepare(
        "DELETE FROM expressions WHERE id NOT IN (SELECT id FROM expressions ORDER BY count DESC, last_active DESC LIMIT ?1)");
    if (statement.has_error()) return lighter::outcome_error(std::move(statement).error());
    statement->bind(1, static_cast<i64>(keep));
    auto ran = statement->run();
    if (ran.has_value() && database.changes() > 0) ++expression_version;
    return ran;
}

} // namespace lilia::store
