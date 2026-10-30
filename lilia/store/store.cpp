#include "store.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include <lighter/types.hpp>

#include <lilia/error.h>

namespace lilia::store {

namespace {

// 2: media table. 3: expressions table. 4: media.description. 5: memory_chunks.
// 6: person_facts. 7: chat_summaries. 8: stickers. 9: expressions per chat
// (rebuilt), expression_reviews, jargon. 12: embeddings in their own table
// (keyed by profile and text hash), memory_chunks.search_text. 13:
// stickers.modified_by. 14: sticker usage (stickers.usage and its counts,
// sticker_evidence). 15: planner_turns. 16: hindsight feedback (stickers.reward,
// addressee_labels, reply_effects, addressee_models, feedback_progress). 17:
// chat_summaries.kind (window summaries). 18: stickers.heat and heat_time
// (decayed popularity). 19: addressee_labels.addressee (her, other, group,
// self). 20: stickers.reward dropped (never written).
// 21: llm_calls.purpose.
constexpr int k_schema_version = 21;
/// Older databases are not migrated any more (the live one was at 19 when
/// the steps up to it went, 2026-10-19).
constexpr int k_oldest_schema_version = 19;

constexpr std::string_view k_schema = R"sql(
CREATE TABLE IF NOT EXISTS messages (
    id INTEGER PRIMARY KEY,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    message_id INTEGER NOT NULL,
    sender_id INTEGER NOT NULL,
    sender_name TEXT NOT NULL,
    time INTEGER NOT NULL,
    segments TEXT NOT NULL,
    text TEXT NOT NULL,
    from_self INTEGER NOT NULL DEFAULT 0,
    UNIQUE (chat_type, chat_id, message_id)
);
CREATE INDEX IF NOT EXISTS messages_by_chat_time ON messages (chat_type, chat_id, time, id);

CREATE TABLE IF NOT EXISTS llm_calls (
    id INTEGER PRIMARY KEY,
    time INTEGER NOT NULL,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    model TEXT NOT NULL,
    input_tokens INTEGER NOT NULL,
    output_tokens INTEGER NOT NULL,
    cache_read_tokens INTEGER NOT NULL,
    cache_write_tokens INTEGER NOT NULL,
    stop TEXT NOT NULL,
    request_id TEXT NOT NULL,
    error TEXT NOT NULL,
    purpose TEXT NOT NULL DEFAULT ''
);
CREATE INDEX IF NOT EXISTS llm_calls_by_time ON llm_calls (time);

CREATE TABLE IF NOT EXISTS media (
    id INTEGER PRIMARY KEY,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    message_id INTEGER NOT NULL,
    segment_index INTEGER NOT NULL,
    kind TEXT NOT NULL,
    status TEXT NOT NULL,
    sha1 TEXT NOT NULL,
    path TEXT NOT NULL,
    bytes INTEGER NOT NULL,
    name TEXT NOT NULL,
    source TEXT NOT NULL,
    error TEXT NOT NULL,
    time INTEGER NOT NULL,
    description TEXT NOT NULL DEFAULT '',
    UNIQUE (chat_type, chat_id, message_id, segment_index)
);
CREATE INDEX IF NOT EXISTS media_by_sha1 ON media (sha1);

CREATE TABLE IF NOT EXISTS expressions (
    id INTEGER PRIMARY KEY,
    chat_type TEXT NOT NULL DEFAULT '',
    chat_id INTEGER NOT NULL DEFAULT 0,
    situation TEXT NOT NULL,
    style TEXT NOT NULL,
    situations TEXT NOT NULL DEFAULT '',
    count INTEGER NOT NULL DEFAULT 1,
    first_seen INTEGER NOT NULL,
    last_active INTEGER NOT NULL,
    checked INTEGER NOT NULL DEFAULT 0,
    modified_by TEXT NOT NULL DEFAULT 'AI',
    UNIQUE (chat_type, chat_id, style)
);
CREATE INDEX IF NOT EXISTS expressions_by_chat ON expressions (chat_type, chat_id);

CREATE TABLE IF NOT EXISTS expression_reviews (
    id INTEGER PRIMARY KEY,
    time INTEGER NOT NULL,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    situation TEXT NOT NULL,
    style TEXT NOT NULL,
    verdict TEXT NOT NULL,
    reason TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS jargon (
    id INTEGER PRIMARY KEY,
    content TEXT NOT NULL UNIQUE,
    meaning TEXT NOT NULL DEFAULT '',
    is_jargon INTEGER NOT NULL DEFAULT -1,
    count INTEGER NOT NULL DEFAULT 0,
    last_inference_count INTEGER NOT NULL DEFAULT 0,
    complete INTEGER NOT NULL DEFAULT 0,
    created_by TEXT NOT NULL DEFAULT 'AI',
    first_seen INTEGER NOT NULL,
    last_seen INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS jargon_chats (
    jargon_id INTEGER NOT NULL,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    count INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (jargon_id, chat_type, chat_id)
);

CREATE TABLE IF NOT EXISTS jargon_evidence (
    id INTEGER PRIMARY KEY,
    jargon_id INTEGER NOT NULL,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    snippet TEXT NOT NULL,
    time INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS jargon_evidence_by_term ON jargon_evidence (jargon_id, time);

CREATE TABLE IF NOT EXISTS learned_spans (
    group_id INTEGER PRIMARY KEY,
    first_time INTEGER NOT NULL,
    last_time INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS frequent_terms (
    id INTEGER PRIMARY KEY,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    term TEXT NOT NULL,
    occurrence_count INTEGER NOT NULL DEFAULT 0,
    message_count INTEGER NOT NULL DEFAULT 0,
    rank INTEGER NOT NULL DEFAULT 0,
    frequency REAL NOT NULL DEFAULT 0,
    message_frequency REAL NOT NULL DEFAULT 0,
    created_at INTEGER NOT NULL,
    updated_at INTEGER NOT NULL,
    UNIQUE (chat_type, chat_id, term)
);

CREATE TABLE IF NOT EXISTS memory_chunks (
    id INTEGER PRIMARY KEY,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    first_row INTEGER NOT NULL,
    last_row INTEGER NOT NULL,
    start_time INTEGER NOT NULL,
    end_time INTEGER NOT NULL,
    text TEXT NOT NULL,
    search_text TEXT NOT NULL DEFAULT ''
);
CREATE INDEX IF NOT EXISTS memory_chunks_by_row ON memory_chunks (chat_type, chat_id, last_row);

CREATE TABLE IF NOT EXISTS person_facts (
    id INTEGER PRIMARY KEY,
    person_id INTEGER NOT NULL,
    fact TEXT NOT NULL,
    quote TEXT NOT NULL,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    message_id INTEGER NOT NULL,
    time INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS person_facts_by_person ON person_facts (person_id, time);

CREATE TABLE IF NOT EXISTS chat_summaries (
    id INTEGER PRIMARY KEY,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    first_row INTEGER NOT NULL,
    last_row INTEGER NOT NULL,
    start_time INTEGER NOT NULL,
    end_time INTEGER NOT NULL,
    summary TEXT NOT NULL,
    cues TEXT NOT NULL,
    kind TEXT NOT NULL DEFAULT 'rolling'
);
CREATE INDEX IF NOT EXISTS chat_summaries_by_chat ON chat_summaries (chat_type, chat_id, last_row);

CREATE TABLE IF NOT EXISTS stickers (
    id INTEGER PRIMARY KEY,
    sha1 TEXT NOT NULL UNIQUE,
    path TEXT NOT NULL,
    media_type TEXT NOT NULL,
    bytes INTEGER NOT NULL,
    description TEXT NOT NULL DEFAULT '',
    tags TEXT NOT NULL DEFAULT '',
    status TEXT NOT NULL,
    seen INTEGER NOT NULL DEFAULT 1,
    used INTEGER NOT NULL DEFAULT 0,
    first_seen INTEGER NOT NULL,
    last_seen INTEGER NOT NULL,
    last_used INTEGER NOT NULL DEFAULT 0,
    modified_by TEXT NOT NULL DEFAULT 'AI',
    usage TEXT NOT NULL DEFAULT '',
    usage_count INTEGER NOT NULL DEFAULT 0,
    usage_inferred_count INTEGER NOT NULL DEFAULT 0,
    tags_by TEXT NOT NULL DEFAULT 'VISION',
    heat REAL NOT NULL DEFAULT 0,
    heat_time INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS stickers_by_status ON stickers (status, seen);

CREATE TABLE IF NOT EXISTS sticker_evidence (
    id INTEGER PRIMARY KEY,
    sticker_id INTEGER NOT NULL,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    snippet TEXT NOT NULL,
    own INTEGER NOT NULL DEFAULT 0,
    time INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS sticker_evidence_by_sticker ON sticker_evidence (sticker_id, time);

CREATE TABLE IF NOT EXISTS planner_turns (
    id INTEGER PRIMARY KEY,
    time INTEGER NOT NULL,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    cycle INTEGER NOT NULL,
    round INTEGER NOT NULL,
    first_new_row INTEGER NOT NULL,
    shown_row INTEGER NOT NULL,
    tool TEXT NOT NULL,
    argument TEXT NOT NULL DEFAULT '',
    target_message_id INTEGER NOT NULL DEFAULT 0,
    to_her TEXT NOT NULL DEFAULT '',
    sent_message_ids TEXT NOT NULL DEFAULT '',
    analysis TEXT NOT NULL DEFAULT '',
    reason TEXT NOT NULL DEFAULT '',
    hint TEXT NOT NULL DEFAULT ''
);
CREATE INDEX IF NOT EXISTS planner_turns_by_chat ON planner_turns (chat_type, chat_id, time);

CREATE TABLE IF NOT EXISTS reminders (
    id INTEGER PRIMARY KEY,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    created INTEGER NOT NULL,
    due INTEGER NOT NULL,
    note TEXT NOT NULL,
    state TEXT NOT NULL DEFAULT 'pending'
);
CREATE INDEX IF NOT EXISTS reminders_by_due ON reminders (state, due);

CREATE TABLE IF NOT EXISTS addressee_labels (
    id INTEGER PRIMARY KEY,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    message_id INTEGER NOT NULL,
    row_id INTEGER NOT NULL,
    time INTEGER NOT NULL,
    feature_version INTEGER NOT NULL,
    features TEXT NOT NULL,
    label INTEGER NOT NULL,
    source TEXT NOT NULL,
    prior REAL NOT NULL DEFAULT -1,
    addressee TEXT NOT NULL DEFAULT '',
    UNIQUE (chat_type, chat_id, message_id)
);

CREATE TABLE IF NOT EXISTS reply_effects (
    id INTEGER PRIMARY KEY,
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    her_message_id INTEGER NOT NULL,
    target_message_id INTEGER NOT NULL,
    kind TEXT NOT NULL,
    sticker_id INTEGER NOT NULL DEFAULT 0,
    to_her TEXT NOT NULL DEFAULT '',
    for_her TEXT NOT NULL,
    answered_by_other TEXT NOT NULL,
    stance TEXT NOT NULL,
    contribution TEXT NOT NULL,
    reward REAL NOT NULL,
    time INTEGER NOT NULL,
    UNIQUE (chat_type, chat_id, her_message_id)
);

CREATE TABLE IF NOT EXISTS addressee_models (
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    feature_version INTEGER NOT NULL,
    weights TEXT NOT NULL,
    rows INTEGER NOT NULL,
    positives INTEGER NOT NULL,
    log_loss REAL NOT NULL,
    fitted_at INTEGER NOT NULL,
    PRIMARY KEY (chat_type, chat_id)
);

CREATE TABLE IF NOT EXISTS feedback_progress (
    chat_type TEXT NOT NULL,
    chat_id INTEGER NOT NULL,
    through_row INTEGER NOT NULL,
    PRIMARY KEY (chat_type, chat_id)
);

CREATE TABLE IF NOT EXISTS embeddings (
    profile TEXT NOT NULL,
    hash TEXT NOT NULL,
    vector BLOB NOT NULL,
    PRIMARY KEY (profile, hash)
) WITHOUT ROWID;
)sql";

Result<Store> initialize(Result<Database> opened, bool file_backed) {
    if (opened.has_error()) return lighter::outcome_error(std::move(opened).error());
    Store store{.database = std::move(*opened)};

    if (file_backed) {
        auto wal = store.database.execute("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;");
        if (wal.has_error()) return lighter::outcome_error(std::move(wal).error());
    }

    i64 current = 0;
    {
        auto version = store.database.prepare("PRAGMA user_version");
        if (version.has_error()) return lighter::outcome_error(std::move(version).error());
        auto row = version->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        current = *row ? version->column_int(0) : 0;
    }
    if (current > k_schema_version) {
        return lighter::outcome_error(Error::storage("database schema version " + std::to_string(current) + " is newer than this build"));
    }
    if (current > 0 && current < k_oldest_schema_version) {
        return lighter::outcome_error(Error::storage("database schema version " + std::to_string(current) +
                                                     " is too old: open it once with a lilia from before 2026-10-19 to migrate it"));
    }

    auto created = store.database.execute(k_schema);
    if (created.has_error()) return lighter::outcome_error(std::move(created).error());
    // Schema 20 drops stickers.reward (rewards come from reply_effects).
    bool stale = false;
    {
        // Closed before the ALTER TABLE, which an open statement would block.
        auto reward = store.database.prepare("SELECT COUNT(*) FROM pragma_table_info('stickers') WHERE name = 'reward'");
        if (reward.has_error()) return lighter::outcome_error(std::move(reward).error());
        auto row = reward->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        stale = *row && reward->column_int(0) > 0;
    }
    if (stale) {
        if (auto dropped = store.database.execute("ALTER TABLE stickers DROP COLUMN reward"); dropped.has_error()) {
            return lighter::outcome_error(std::move(dropped).error());
        }
    }
    bool has_purpose = false;
    {
        auto column = store.database.prepare("SELECT COUNT(*) FROM pragma_table_info('llm_calls') WHERE name = 'purpose'");
        if (column.has_error()) return lighter::outcome_error(std::move(column).error());
        auto row = column->step();
        if (row.has_error()) return lighter::outcome_error(std::move(row).error());
        has_purpose = *row && column->column_int(0) > 0;
    }
    if (!has_purpose) {
        auto added = store.database.execute("ALTER TABLE llm_calls ADD COLUMN purpose TEXT NOT NULL DEFAULT ''");
        if (added.has_error()) return lighter::outcome_error(std::move(added).error());
    }
    auto stamped = store.database.execute("PRAGMA user_version = " + std::to_string(k_schema_version));
    if (stamped.has_error()) return lighter::outcome_error(std::move(stamped).error());
    return store;
}

} // namespace

Result<Store> Store::open(const std::filesystem::path &path) { return initialize(Database::open(path), true); }

Result<Store> Store::open_memory() { return initialize(Database::open_memory(), false); }

Result<Store> Store::open_readonly(const std::filesystem::path &path) {
    auto database = Database::open_readonly(path);
    if (database.has_error()) return lighter::outcome_error(std::move(database).error());
    return Store{.database = *std::move(database)};
}

} // namespace lilia::store
