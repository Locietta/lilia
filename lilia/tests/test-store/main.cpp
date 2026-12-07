#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <lighter/async/io/loop.h>

#include <lilia/calls.h>
#include <lilia/config.h>
#include <lilia/store/sqlite.h>
#include <lilia/store/store.h>
#include <lilia/tests/support/fake_provider.h>
#include <lilia/tests/support/require.h>

namespace {

using namespace lilia;
using lilia::test::require;

store::StoredMessage message(i64 id, i64 time, std::string text, bool from_self = false) {
    return {
        .chat = {.type = "group", .id = 42},
        .message_id = id,
        .sender_id = from_self ? 1 : 7,
        .sender_name = from_self ? "lilia" : "魔王",
        .time = time,
        .segments_json = "[]",
        .text = std::move(text),
        .from_self = from_self,
    };
}

void test_messages() {
    auto opened = store::Store::open_memory();
    require(opened.has_value(), opened ? std::string() : opened.error().message());
    auto &db = *opened;

    for (i64 i = 1; i <= 5; ++i) require(db.add_message(message(i, 100 + i, "m" + std::to_string(i))).has_value(), "insert");
    require(db.add_message(message(3, 999, "duplicate")).has_value(), "duplicates are ignored, not errors");
    require(db.add_message(message(-77, 200, "mine", true)).has_value(), "own message");
    store::StoredMessage other_chat = message(1, 300, "other");
    other_chat.chat.id = 43;
    require(db.add_message(other_chat).has_value(), "other chat");

    auto recent = db.recent_messages({.type = "group", .id = 42}, 3);
    require(recent.has_value() && recent->size() == 3, "limit applies");
    require((*recent)[0].text == "m4" && (*recent)[1].text == "m5" && (*recent)[2].text == "mine", "newest messages, oldest first");
    require((*recent)[2].from_self && (*recent)[2].message_id == -77, "own message fields round-trip");

    auto humans = db.recent_messages({.type = "group", .id = 42}, 3, true);
    require(humans.has_value() && humans->size() == 4 && humans->front().text == "m3" && humans->back().from_self,
            "human-counted window keeps three others plus her bubble");
    auto before = db.messages_before({.type = "group", .id = 42}, 1000, 3, true);
    require(before.has_value() && before->size() == 4 && before->front().text == "m3", "summary span counts the same human messages");

    auto leading_self = message(10, 400, "leading image", true);
    leading_self.chat.id = 44;
    require(db.add_message(leading_self).has_value(), "leading own message");
    auto human = message(11, 401, "human");
    human.chat.id = 44;
    require(db.add_message(human).has_value(), "human after own message");
    auto short_window = db.recent_messages(human.chat, 4, true);
    auto short_summary = db.messages_before(human.chat, 1000, 4, true);
    require(short_window && short_window->size() == 2 && short_window->front().from_self && short_summary && short_summary->size() == 2 &&
                short_summary->front().from_self,
            "a short human-counted window keeps leading own messages, including quoted media");

    auto all = db.recent_messages({.type = "group", .id = 42}, 100);
    require(all.has_value() && all->size() == 6, "duplicate was not inserted");
    require((*all)[2].text == "m3", "the original row is kept on conflict");

    auto between = db.messages_between({.type = "group", .id = 42}, (*all)[1].row_id, (*all)[3].row_id);
    require(between.has_value() && between->size() == 3 && (*between)[0].text == "m2" && (*between)[2].text == "m4",
            "messages_between is the inclusive row range, oldest first");

    auto own = db.message({.type = "group", .id = 42}, -77);
    require(own.has_value() && *own && (*own)->from_self && (*own)->row_id > 0, "one message by its QQ id, with its row");
    require(!*db.message({.type = "group", .id = 43}, -77), "per chat");
    require(*db.sender_name({.type = "group", .id = 42}, 7) == "魔王" && db.sender_name({.type = "group", .id = 42}, 8)->empty(),
            "the name on someone's newest message");
}

void test_llm_calls() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    require(db->add_llm_call({.model = "m", .purpose = "planner"}).has_value(), "record purpose");
    {
        auto query = db->database.prepare("SELECT purpose FROM llm_calls ORDER BY id LIMIT 1");
        require(query.has_value() && *query->step() && query->column_text(0) == "planner", "call purpose persists");
    }
    require(db->add_llm_call({.time = 10, .chat = {.type = "group", .id = 1}, .model = "m", .input_tokens = 100, .output_tokens = 20})
                .has_value(),
            "call 1");
    require(db->add_llm_call(
                  {.time = 20, .chat = {.type = "group", .id = 1}, .model = "m", .input_tokens = 7, .output_tokens = 3, .error = "boom"})
                .has_value(),
            "call 2");
    require(*db->tokens_since(0) == 130, "all tokens");
    require(*db->tokens_since(15) == 10, "tokens since a time");
    require(*db->tokens_since(30) == 0, "no calls");
    require(
        db->add_llm_call({.time = 40, .chat = {.type = "learn", .id = 9}, .model = "m", .input_tokens = 7, .output_tokens = 1}).has_value(),
        "a learning call");
    require(*db->tokens_since(0, store::TokenScope::CHATS) == 130 && *db->tokens_since(0, store::TokenScope::BACKGROUND) == 8 &&
                *db->tokens_since(0) == 138,
            "chats and background are counted apart");

    // Cache-weighted accounting: uncached input (1x) + output (1x) + cache_write (1x) + cache_read (0.1x, summed before /10).
    require(db->add_llm_call({.time = 50,
                              .chat = {.type = "group", .id = 1},
                              .model = "gemini-4-neon",
                              .input_tokens = 200,
                              .output_tokens = 50,
                              .cache_read_tokens = 1'005,
                              .cache_write_tokens = 0})
                .has_value(),
            "cached gemini call");
    require(db->add_llm_call({.time = 60,
                              .chat = {.type = "group", .id = 1},
                              .model = "claude-sonnet",
                              .input_tokens = 100,
                              .output_tokens = 40,
                              .cache_read_tokens = 95,
                              .cache_write_tokens = 300})
                .has_value(),
            "cached claude call");
    // Since t=50: (200+50+0) + (100+40+300) + (1005+95)/10 = 250 + 440 + 110 = 800.
    require(*db->tokens_since(50, store::TokenScope::CHATS) == 800,
            "tokens_since weights cache_read at 0.1x and includes cache_write at 1x");

    require(db->learn_expression({.type = "group", .id = 1}, "觉得离谱", "用\"笑死\"", 1).has_value(), "an expression");
    auto exprs = db->expressions(0);
    require(exprs.has_value() && exprs->size() == 1 && exprs->front().style == "用\"笑死\"", "stored expression");
}

void test_reminders() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    const store::ChatKey group{.type = "group", .id = 1};
    const store::ChatKey other{.type = "group", .id = 2};
    const auto later = *db->add_reminder({.chat = group, .created = 100, .due = 900, .note = "晚点"});
    const auto soon = *db->add_reminder({.chat = group, .created = 100, .due = 700, .note = "喊大家"});
    std::ignore = *db->add_reminder({.chat = other, .created = 100, .due = 800, .note = "别的群"});
    const auto pending = *db->pending_reminders(group);
    require(pending.size() == 2 && pending[0].id == soon && pending[0].note == "喊大家" && pending[0].due == 700 && pending[1].id == later,
            "a chat's pending reminders, soonest first");
    const auto due = *db->due_reminders(800);
    require(due.size() == 2 && due[0].id == soon && due[1].chat == other, "every chat's that are due");
    require(*db->end_reminder(group, soon, "fired") && !*db->end_reminder(group, soon, "cancelled"), "a reminder ends once");
    require(!*db->end_reminder(other, later, "cancelled"), "only in its own chat");
    require(db->due_reminders(800)->size() == 1 && db->pending_reminders(group)->size() == 1, "an ended one is no longer pending");
}

void test_file_store() {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-store-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        auto db = store::Store::open(dir / "nested" / "lilia.db");
        require(db.has_value(), db ? std::string() : db.error().message());
        require(db->add_message(message(1, 1, "persisted")).has_value(), "insert");
    }
    {
        auto db = store::Store::open(dir / "nested" / "lilia.db");
        require(db.has_value(), "reopen");
        auto recent = db->recent_messages({.type = "group", .id = 42}, 10);
        require(recent.has_value() && recent->size() == 1 && (*recent)[0].text == "persisted", "data survives reopening");
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

/// Schema 19 to 21 databases become 22; anything older is refused.
void test_migration() {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-migrate-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto path = dir / "lilia.db";
    std::filesystem::create_directories(dir);
    const auto count = [](store::Database &database, std::string_view sql) {
        auto statement = database.prepare(sql);
        require(statement.has_value() && *statement->step(), "query");
        return statement->column_int(0);
    };
    {
        auto db = store::Store::open(path);
        require(db.has_value(), "create");
        require(count(db->database, "PRAGMA user_version") == 24 &&
                    count(db->database, "SELECT COUNT(*) FROM pragma_table_info('stickers') WHERE name = 'heat'") == 0 &&
                    count(db->database, "SELECT COUNT(*) FROM pragma_table_info('jargon') WHERE name = 'scope'") == 1,
                "a new database is schema 24 without heat columns and with jargon.scope");
        require(db->add_sticker({.sha1 = "s", .path = "stickers/s.gif", .media_type = "image/gif", .status = "registered"}).has_value(),
                "add a sticker");
    }
    {
        auto db = store::Store::open(path);
        require(db.has_value(), "prepare schema 22");
        require(db->database
                    .execute("ALTER TABLE stickers ADD COLUMN heat REAL NOT NULL DEFAULT 0; "
                             "ALTER TABLE stickers ADD COLUMN heat_time INTEGER NOT NULL DEFAULT 0; "
                             "ALTER TABLE jargon DROP COLUMN scope; "
                             "INSERT INTO jargon (id, content, meaning, is_jargon, count, created_by, first_seen, last_seen) VALUES "
                             "(1, 'MANUAL_TERM', '人工', 1, 1, 'MANUAL', 1, 1), "
                             "(2, 'MULTI_TERM', '多群', 1, 4, 'AI', 1, 1), "
                             "(3, 'SINGLE_TERM', '单群', 1, 4, 'AI', 1, 1); "
                             "INSERT INTO jargon_chats (jargon_id, chat_type, chat_id, count) VALUES "
                             "(2, 'group', 100, 2), (2, 'group', 200, 2), (3, 'group', 100, 4); "
                             "PRAGMA user_version = 22;")
                    .has_value(),
                "back to schema 22 with the legacy columns");
    }
    {
        auto db = store::Store::open(path);
        require(db.has_value(), db ? std::string() : db.error().message());
        require(count(db->database, "PRAGMA user_version") == 24 &&
                    count(db->database, "SELECT COUNT(*) FROM pragma_table_info('stickers') WHERE name IN ('heat', 'heat_time')") == 0 &&
                    count(db->database, "SELECT COUNT(*) FROM pragma_table_info('jargon') WHERE name = 'scope'") == 1 &&
                    *db->sticker_by_hash("s"),
                "schema 24 drops legacy heat columns, adds jargon.scope, and keeps rows");
        require((*db->jargon_by_content("MANUAL_TERM"))->scope == "global" && (*db->jargon_by_content("MULTI_TERM"))->scope == "global" &&
                    (*db->jargon_by_content("SINGLE_TERM"))->scope.empty(),
                "migration promotes MANUAL and multi-group terms to global and leaves single-group legacy terms unclassified");
        require(db->database.execute("PRAGMA user_version = 21").has_value(), "pretend schema 21");
    }
    auto old = store::Store::open(path);
    require(!old.has_value() && old.error().message().contains("too old"), "an older schema is refused");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
void set_env(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

void test_fact_mutation_scope() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open fact store");
    const store::ChatKey origin{.type = "group", .id = 1};
    const store::ChatKey other_group{.type = "group", .id = 2};
    const store::ChatKey private_chat{.type = "private", .id = 1};
    const store::ChatKey other_private{.type = "private", .id = 2};
    require(db->add_fact({.person_id = 7, .fact = "public", .quote = "source", .chat = origin, .message_id = 123}).has_value(),
            "add a public fact");
    require(db->add_fact({.person_id = 7, .fact = "private", .chat = private_chat}).has_value(), "add a private fact");
    auto records = *db->all_facts();
    const auto public_id = records.front().id;
    const auto private_id = records.back().id;
    const auto isolated = [&](const store::ChatKey &chat, i64 id) {
        require(!*db->update_fact(chat, id, "out of scope", 10) && !*db->forget_fact(chat, id), "no out-of-scope mutations");
    };
    isolated(private_chat, public_id);
    isolated(origin, private_id);
    isolated(other_group, private_id);
    isolated(other_private, private_id);
    isolated(other_group, 999);
    require(*db->update_fact(other_group, public_id, "changed publicly", 20), "another group can update a public fact");
    require(*db->update_fact(private_chat, private_id, "changed privately", 30), "the originating private chat can update its fact");
    records = *db->all_facts();
    require(records.front().fact == "changed publicly" && records.front().time == 20 && records.front().chat == origin &&
                records.front().quote == "source" && records.front().message_id == 123 && records.front().person_id == 7 &&
                records.back().fact == "changed privately" && records.back().chat == private_chat,
            "edits preserve each fact's provenance");
    require(*db->forget_fact(other_group, public_id) && *db->forget_fact(private_chat, private_id) && db->all_facts()->empty(),
            "groups can forget public facts and the private chat can forget its own facts");
}

void test_config() {
    require(
        parse_config(
            R"({"mcp":{"enabled":true,"servers":[{"name":"echo","command":"echo","env":{"TOKEN":"$TOKEN"},"allow":["echo"],"deny":[],"chats":[555]}]}})")
            .has_value(),
        "MCP config parses");
    require(parse_config(R"({"mcp":{"servers":[{"name":"Bad","command":"echo"}]}})").has_error(), "MCP bad name");
    require(parse_config(R"({"mcp":{"servers":[{"name":"echo","command":"echo"},{"name":"echo","command":"echo"}]}})").has_error(),
            "MCP duplicate name");
    require(parse_config(R"({"mcp":{"unknown":true}})").has_error(), "MCP unknown key");
    auto parsed = parse_config(R"jsonc({
        // comments are allowed
        "onebot": {"port": 3002, "access_token": "$LILIA_TEST_TOKEN"},
        "model": {"api_key": "$LILIA_TEST_KEY", "model": "deepseek-v4-pro"},
        "chat": {"groups": [123456789012], "aliases": ["莉莉娅"]}
    })jsonc");
    require(parsed.has_value(), parsed ? std::string() : parsed.error().message());
    require(parsed->onebot.port == 3002 && parsed->onebot.host == "127.0.0.1", "defaults merge with given fields");
    require(parsed->chat.groups.size() == 1 && parsed->chat.groups[0] == 123456789012, "large group ids are exact");
    require(parsed->model.base_url == "https://api.deepseek.com/anthropic", "default base url");
    require(parsed->model.max_tokens == 4096 && parsed->chat.debounce_quiet_seconds == 6 && parsed->chat.debounce_max_seconds == 15 &&
                parsed->chat.called_quiet_seconds == 3 && parsed->chat.called_max_seconds == 10 &&
                parsed->chat.active_window_seconds == 300 && parsed->chat.active_quiet_seconds == 4 &&
                parsed->chat.active_max_seconds == 12 && parsed->chat.image_wait_seconds == 5 && parsed->chat.context_images == 4 &&
                parsed->chat.normal_reply_chars == 100,
            "small group and model defaults parse");
    auto pacing = parse_config(R"({"chat":{"active_window_seconds":60,"active_quiet_seconds":1,"active_max_seconds":4}})");
    require(pacing && pacing->chat.active_window_seconds == 60 && pacing->chat.active_quiet_seconds == 1 &&
                pacing->chat.active_max_seconds == 4,
            "active pacing fields accept overrides");

    require(parse_config(R"({"model":{"planner_writes":false}})").has_error(), "removed model key is rejected");
    auto typo = parse_config(R"({"chat": {"grups": []}})");
    require(typo.has_error(), "unknown keys must be rejected");
    require(parse_config(R"({"stickers": {"max_registered": 200, "half_life_days": 14}})").has_error(),
            "the removed pool keys are rejected");

    require(parsed->model.provider == "anthropic" && parsed->model.chat_provider.empty(), "endpoints are Anthropic by default");
    auto opencode = parse_config(R"({"model": {"chat_base_url": "https://opencode.ai/inference/go", "chat_provider": "opencode",
                                     "fallbacks": [{"model": "deepseek-v4.1-flash", "base_url": "https://opencode.ai/inference/go",
                                                            "provider": "opencode"}]}})");
    require(opencode.has_value() && opencode->model.chat_provider == "opencode" && opencode->model.fallbacks[0].provider == "opencode",
            "an endpoint may be OpenCode");
    require(parse_config(R"({"model": {"provider": "openai"}})").has_error(), "an unknown provider is refused");
    require(parsed->search.engines.empty() && parsed->search.hosted_fallback, "by default only the hosted search");
    auto search = parse_config(R"({"model": {"helper_fallbacks": [{"model": "deepseek-flash"}]},
                                   "search": {"engines": [{"kind": "deepseek", "api_key": "$DEEPSEEK_API_KEY"}, {"kind": "exa"}],
                                              "results": 3, "hosted": {"base_url": "https://api.deepseek.com/anthropic"}}})");
    require(search.has_value() && search->search.engines.size() == 2 && search->search.results == 3 &&
                search->model.helper_fallbacks.size() == 1,
            "engines, hosted search and helper fallbacks parse");
    require(parse_config(R"({"search": {"engines": [{"kind": "bing"}]}})").has_error(), "an unknown engine is refused");
    require(parse_config(R"({"model": {"fallbacks": [{"model": "m", "provider": "x"}]}})").has_error(), "a fallback's too");

    auto memory_cfg = parse_config(R"({"memory": {"instruction_mode": "none", "api_key": "$LILIA_TEST_KEY"}})");
    require(memory_cfg.has_value() && memory_cfg->memory.instruction_mode == "none" && memory_cfg->memory.api_key == "$LILIA_TEST_KEY",
            "memory instruction_mode none and api_key parse");

    set_env("LILIA_TEST_KEY", "sk-test");
    auto resolved = resolve_secret("$LILIA_TEST_KEY", "model.api_key");
    require(resolved.has_value() && *resolved == "sk-test", "secret reference resolves");
    require(*resolve_secret("literal", "x") == "literal", "literal values pass through");
    auto missing = resolve_secret("$LILIA_TEST_UNSET_VARIABLE", "x");
    require(missing.has_error(), "an unset reference is an error");

    // Bounds & format validation on config fields.
    require(parse_config(R"({"onebot":{"port":0}})").has_error(), "onebot.port 0 rejected");
    require(parse_config(R"({"onebot":{"port":70000}})").has_error(), "onebot.port > 65535 rejected");
    require(parse_config(R"({"log_level":"verbose"})").has_error(), "unknown log_level rejected");
    require(parse_config(R"({"model":{"max_tokens":0}})").has_error(), "model.max_tokens 0 rejected");
    require(parse_config(R"({"model":{"base_url":"ftp://example.com"}})").has_error(), "non-http(s) base_url rejected");
    require(parse_config(R"({"chat":{"unaddressed_drop_probability":1.5}})").has_error(), "out-of-range drop probability rejected");

    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-config-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    const auto path = dir / "config.json";
    std::ofstream(path) << R"({"onebot": {"access_token": "$LILIA_TEST_TOKEN"}, "model": {"api_key": "$LILIA_TEST_KEY"},
                              "data_dir": "~/lilia-data"})";
    set_env("LILIA_TEST_TOKEN", "tok");
    auto loaded = load_config(path);
    require(loaded.has_value(), loaded ? std::string() : loaded.error().message());
    require(loaded->onebot.access_token == "tok" && loaded->model.api_key == "sk-test", "load_config resolves secrets");
    require(!loaded->data_dir.starts_with("~"), "data_dir expands ~");

    set_env("LILIA_TEST_EMBEDDING_MODEL", "embedding-test");
    set_env("LILIA_TEST_EMBEDDING_URL", "http://127.0.0.1:8090");
    set_env("LILIA_TEST_UNSET_VARIABLE", "");
    std::ofstream(path) << R"({"model":{"api_key":"$LILIA_TEST_KEY"},
        "memory":{"enabled":true,"api_key":"$LILIA_TEST_KEY",
                  "embedding_model":"$LILIA_TEST_EMBEDDING_MODEL","embedding_url":"$LILIA_TEST_EMBEDDING_URL"}})";
    loaded = load_config(path);
    require(loaded.has_value() && loaded->memory.api_key == "sk-test" && loaded->memory.embedding_model == "embedding-test" &&
                loaded->memory.embedding_url == "http://127.0.0.1:8090",
            "load_config resolves memory key, model and URL references");
    auto without_secrets = load_config(path, false);
    require(without_secrets.has_value() && without_secrets->memory.api_key.empty() && without_secrets->memory.embedding_model.empty() &&
                without_secrets->memory.embedding_url.empty(),
            "unresolved memory references are cleared when secret resolution is disabled");
    for (const std::string field : {"api_key", "embedding_model", "embedding_url"}) {
        for (const bool enabled : {false, true}) {
            std::ofstream(path) << "{\"model\":{\"api_key\":\"$LILIA_TEST_KEY\"},\"memory\":{\"enabled\":" << (enabled ? "true" : "false")
                                << ",\"" << field << "\":\"$LILIA_TEST_UNSET_VARIABLE\"}}";
            loaded = load_config(path);
            require(enabled ? loaded.has_error() && loaded.error().code == ErrorCode::AUTH_NOT_CONFIGURED : loaded.has_value(),
                    "missing memory environment references are required only when enabled");
        }
    }
    std::ofstream(path) << R"({"model":{"api_key":"$LILIA_TEST_KEY"},
        "memory":{"enabled":true,"embedding_model":"public-model","embedding_url":"http://127.0.0.1:8090"}})";
#ifndef _WIN32
    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                                           std::filesystem::perms::group_read | std::filesystem::perms::others_read);
#endif
    loaded = load_config(path);
    require(loaded.has_value() && loaded->memory.api_key.empty() && loaded->memory.embedding_model == "public-model",
            "literal model and URL are public configuration; memory key is optional");
    std::ofstream(path) << R"({"model":{"api_key":"$LILIA_TEST_KEY"},"memory":{"enabled":true,"api_key":"embedding-literal"}})";
#ifndef _WIN32
    require(load_config(path).has_error(), "a world-readable literal memory key is refused");
    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
#endif
    loaded = load_config(path);
    require(loaded.has_value() && loaded->memory.api_key == "embedding-literal", "a private literal memory key is accepted");
    without_secrets = load_config(path, false);
    require(without_secrets.has_value() && without_secrets->memory.api_key.empty(), "memory key is cleared without secret resolution");

#ifndef _WIN32
    std::ofstream(path) << R"({"model": {"api_key": "sk-literal"}})";
    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                                           std::filesystem::perms::group_read | std::filesystem::perms::others_read);
    require(load_config(path).has_error(), "a world-readable literal secret is refused");
    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    require(load_config(path).has_value(), "a private literal secret is accepted");
#endif

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_jargon_store_and_versions() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open jargon store");
    const u64 expr_v0 = db->expression_version;
    const auto expr_id = *db->learn_expression({.type = "group", .id = 1}, "s", "用\"a\"", 10);
    require(db->expression_version > expr_v0, "learn_expression bumps expression_version");
    const u64 expr_v1 = db->expression_version;
    require(db->set_expression_checked(expr_id, true).has_value() && db->expression_version > expr_v1,
            "set_expression_checked bumps expression_version");

    // 1. Ordinary words purge evidence & mark complete; unconfirmed stale candidates prune cleanly.
    const u64 jv0 = db->jargon_version;
    auto ord = *db->add_jargon_hit("普通词", {.type = "group", .id = 1}, "snippet", 100, 5);
    require(db->jargon_version == jv0, "unconfirmed jargon hit does not churn active jargon_version");
    require(db->set_jargon_inference(ord.id, "", 0, 4, false).has_value(), "mark ordinary");
    require(db->jargon_version > jv0 && db->jargon_evidence(ord.id, 10)->empty() && (*db->jargon_by_content("普通词"))->complete,
            "ordinary verdict purges evidence, marks complete, and bumps jargon_version");

    std::ignore = *db->add_jargon_hit("STALE", {.type = "group", .id = 1}, "old", 100, 5);
    std::ignore = *db->add_jargon_hit("FRESH", {.type = "group", .id = 1}, "new", 500, 5);
    require(*db->prune_jargon_candidates(200) == 1 && !*db->jargon_by_content("STALE") && *db->jargon_by_content("FRESH"),
            "prune_jargon_candidates deletes stale low-count candidates only");

    // 2. Group-scoped term checks once on 2nd group, auto-promotes on 3rd multi-hit group.
    bool check = false;
    auto scoped = *db->add_jargon_hit("内部梗", {.type = "group", .id = 1}, "g1", 100, 5, &check);
    require(!check, "no check before confirmation");
    require(db->set_jargon_inference(scoped.id, "群内梗", 1, 4, false, "group").has_value(), "infer group scope");
    std::ignore = *db->add_jargon_hit("内部梗", {.type = "group", .id = 2}, "g2", 101, 5, &check);
    require(check, "reaching 2nd group triggers one cross-group check");
    std::ignore = *db->add_jargon_hit("内部梗", {.type = "group", .id = 2}, "g2-2", 102, 5, &check);
    require(!check, "repeat hit in 2nd group does not re-trigger cross-group check");
    // Bump group 1 to >= 2 hits too, then add 2 hits in group 3 -> promotes to global.
    std::ignore = *db->add_jargon_hit("内部梗", {.type = "group", .id = 1}, "g1-2", 103, 5, &check);
    std::ignore = *db->add_jargon_hit("内部梗", {.type = "group", .id = 3}, "g3-1", 104, 5, &check);
    auto promoted = *db->add_jargon_hit("内部梗", {.type = "group", .id = 3}, "g3-2", 105, 5, &check);
    require(promoted.scope == "global", "3+ multi-hit groups auto-promote to global");

    const auto active = *db->active_jargon();
    require(active.terms.size() == 1 && active.terms[0].content == "内部梗" && active.chats[0].size() == 3,
            "active_jargon returns confirmed terms and ChatKey lists in bulk");
}

void test_jargon_scope_if_unset() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open jargon scope store");
    const store::ChatKey g1{.type = "group", .id = 1};

    auto legacy = *db->add_jargon_hit("遗留词", g1, "g1", 100, 5);
    require(db->set_jargon_inference(legacy.id, "历史释义", 1, 4, false, "").has_value(), "infer without scope");
    require((*db->jargon_by_content("遗留词"))->scope.empty(), "scope starts unset");

    const u64 jv0 = db->jargon_version;
    auto first = db->set_jargon_scope_if_unset(legacy.id, "global");
    require(first.has_value() && *first && (*db->jargon_by_content("遗留词"))->scope == "global" && db->jargon_version == jv0 + 1,
            "set_jargon_scope_if_unset updates unset scope and bumps jargon_version");

    auto second = db->set_jargon_scope_if_unset(legacy.id, "group");
    require(second.has_value() && !*second && (*db->jargon_by_content("遗留词"))->scope == "global" && db->jargon_version == jv0 + 1,
            "set_jargon_scope_if_unset preserves existing global scope and returns false");

    auto local = *db->add_jargon_hit("群私梗", g1, "g1", 101, 5);
    require(db->set_jargon_inference(local.id, "本群外号", 1, 4, false, "group").has_value(), "infer group scope");
    auto conflict = db->set_jargon_scope_if_unset(local.id, "global");
    require(conflict.has_value() && !*conflict && (*db->jargon_by_content("群私梗"))->scope == "group",
            "set_jargon_scope_if_unset preserves existing group scope");

    require(db->set_jargon_manual("人工词", "人工释义", 102).has_value(), "manual jargon");
    const auto manual = *db->jargon_by_content("人工词");
    auto manual_res = db->set_jargon_scope_if_unset(manual->id, "group");
    require(manual_res.has_value() && !*manual_res && (*db->jargon_by_content("人工词"))->scope == "global",
            "set_jargon_scope_if_unset never modifies MANUAL jargon");
}

void test_messages_media_batch() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open batch media store");
    const store::ChatKey group1{.type = "group", .id = 100};
    const store::ChatKey group2{.type = "group", .id = 200};
    require(
        db->add_media(
              {.chat = group1, .message_id = 10, .segment_index = 1, .kind = "image", .status = "stored", .sha1 = "s1b", .path = "b.png"})
            .has_value(),
        "add segment 1");
    require(
        db->add_media(
              {.chat = group1, .message_id = 10, .segment_index = 0, .kind = "image", .status = "stored", .sha1 = "s1a", .path = "a.png"})
            .has_value(),
        "add segment 0");
    require(
        db->add_media(
              {.chat = group1, .message_id = 20, .segment_index = 0, .kind = "sticker", .status = "stored", .sha1 = "s2", .path = "c.gif"})
            .has_value(),
        "add message 20 media");
    require(
        db->add_media(
              {.chat = group2, .message_id = 10, .segment_index = 0, .kind = "image", .status = "stored", .sha1 = "other", .path = "d.png"})
            .has_value(),
        "add other chat media");

    const std::vector<i64> empty_ids;
    const auto empty = db->messages_media(group1, empty_ids);
    require(empty.has_value() && empty->empty(), "empty id list returns empty map");

    const std::vector<i64> ids{20, 10, 10, 999};
    const auto grouped = db->messages_media(group1, ids);
    require(grouped.has_value() && grouped->size() == 2, "batch query returns only matching messages in target chat");
    require(grouped->at(10).size() == 2 && grouped->at(10)[0].segment_index == 0 && grouped->at(10)[0].sha1 == "s1a" &&
                grouped->at(10)[1].segment_index == 1 && grouped->at(10)[1].sha1 == "s1b",
            "segments are ordered by segment_index");
    require(grouped->at(20).size() == 1 && grouped->at(20)[0].sha1 == "s2", "message 20 media returned");
}

void test_hot_path_primitives() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open hot path store");

    // 1. messages_by_chat_id index exists on schema v24.
    {
        auto stmt = db->database.prepare("SELECT COUNT(*) FROM sqlite_master WHERE type = 'index' AND name = 'messages_by_chat_id'");
        require(stmt.has_value() && *stmt->step() && stmt->column_int(0) == 1, "messages_by_chat_id index exists");
    }

    // 2. has_stickers + sticker_version bump rules.
    require(!*db->has_stickers("registered") && !*db->has_stickers("pending"), "empty sticker pool");
    const u64 sv0 = db->sticker_version;
    const auto pending_id = *db->add_sticker({.sha1 = "p1", .path = "stickers/p1.png", .media_type = "image/png", .status = "pending"});
    require(db->sticker_version == sv0, "adding pending sticker does not churn sticker_version");
    require(!*db->has_stickers("registered") && *db->has_stickers("pending"), "has_stickers reflects pending status");

    const auto reg_id = *db->add_sticker({.sha1 = "r1", .path = "stickers/r1.png", .media_type = "image/png", .status = "registered"});
    require(db->sticker_version == sv0 + 1 && *db->has_stickers("registered"),
            "adding registered sticker bumps sticker_version and flips has_stickers");

    const u64 sv1 = db->sticker_version;
    require(db->sticker_seen(reg_id, 100).has_value() && db->sticker_version == sv1, "sticker_seen does not bump sticker_version");
    require(db->add_sticker_evidence(reg_id, {.type = "group", .id = 1}, "snip", false, 100, 10).has_value() && db->sticker_version == sv1,
            "add_sticker_evidence does not bump sticker_version");
    require(db->delete_sticker_evidence_of_group(1).has_value() && db->sticker_version == sv1,
            "delete_sticker_evidence_of_group does not bump sticker_version");

    require(db->describe_sticker(pending_id, "猫", "无语", "registered").has_value() && db->sticker_version == sv1 + 1,
            "describe_sticker bumps sticker_version");
    const u64 sv2 = db->sticker_version;
    require(db->set_sticker_usage(pending_id, "当无语时发", "无语", 3).has_value() && db->sticker_version == sv2 + 1,
            "set_sticker_usage bumps sticker_version");
    const u64 sv3 = db->sticker_version;
    require(db->sticker_used(pending_id, 200).has_value() && db->sticker_version == sv3 + 1, "sticker_used bumps sticker_version");

    // 3. Store::visible_fact_count matches public/private scoping directly in SQL.
    const store::ChatKey group_a{.type = "group", .id = 1};
    const store::ChatKey group_b{.type = "group", .id = 2};
    const store::ChatKey priv_a{.type = "private", .id = 10};
    const store::ChatKey priv_b{.type = "private", .id = 20};
    require(db->add_fact({.person_id = 7, .fact = "pub1", .chat = group_a, .time = 1}).has_value(), "pub1");
    require(db->add_fact({.person_id = 7, .fact = "pub2", .chat = group_b, .time = 2}).has_value(), "pub2");
    require(db->add_fact({.person_id = 7, .fact = "privA", .chat = priv_a, .time = 3}).has_value(), "privA");
    require(db->add_fact({.person_id = 7, .fact = "privB", .chat = priv_b, .time = 4}).has_value(), "privB");
    require(*db->visible_fact_count(7, group_a) == 2 && *db->visible_fact_count(7, priv_a) == 3 &&
                *db->visible_fact_count(7, priv_b) == 3 && *db->visible_fact_count(999, group_a) == 0,
            "visible_fact_count respects group/private scope");

    // 4. Store::data_version on :memory:, file-backed, and open_readonly across external writes.
    const i64 mem_dv = db->data_version();
    require(mem_dv >= 1 && db->data_version() == mem_dv, ":memory: data_version is positive and stable");

    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-dv-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto path = dir / "lilia.db";
    {
        auto reader = store::Store::open(path);
        require(reader.has_value(), "open file store");
        auto ro = store::Store::open_readonly(path);
        require(ro.has_value(), "open readonly store");
        auto external = store::Store::open(path);
        require(external.has_value(), "open second connection");

        const i64 reader_dv0 = reader->data_version();
        const i64 ro_dv0 = ro->data_version();
        require(reader_dv0 >= 1 && ro_dv0 >= 1, "initial file data_version >= 1");

        // Same-connection write does not increment reader's own data_version.
        require(reader->add_sticker({.sha1 = "s_in", .path = "s.png", .media_type = "image/png", .status = "registered"}).has_value(),
                "same connection write");
        require(reader->data_version() == reader_dv0, "same-connection write keeps data_version unchanged");
        require(ro->data_version() > ro_dv0, "open_readonly observes external commit via data_version");

        const i64 ro_dv1 = ro->data_version();
        require(external->add_sticker({.sha1 = "s_ext", .path = "s2.png", .media_type = "image/png", .status = "registered"}).has_value(),
                "external connection write");
        require(reader->data_version() > reader_dv0, "reader observes external commit via data_version");
        require(ro->data_version() > ro_dv1, "open_readonly observes second external commit");
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

struct StubCompletionProvider {
    provider::ProviderCallCompletion completion;
    std::vector<provider::OutputItem> items;

    lighter::Task<provider::ProviderCallCompletion, Error> complete(const provider::History &,
                                                                    const std::vector<provider::ToolDefinition> &,
                                                                    const provider::StreamCallbacks &callbacks,
                                                                    const provider::CallContext &) {
        for (const auto &item : items) {
            if (callbacks.on_item_completed) callbacks.on_item_completed(item);
        }
        co_return completion;
    }
};

lighter::Task<> test_call_recorded_context_exhausted() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open store for call_recorded");

    // 1. StopKind::CONTEXT_EXHAUSTED with no ToolCallItem -> ErrorCode::CONTEXT_EXHAUSTED, telemetry + error recorded.
    {
        auto p = pro::make_proxy<provider::ProviderFacade, StubCompletionProvider>(StubCompletionProvider{
            .completion = {.stop = provider::StopKind::CONTEXT_EXHAUSTED,
                           .stop_detail = "model_context_window_exceeded",
                           .usage = {.input_tokens = 900, .output_tokens = 12, .cache_read_tokens = 5000, .cache_write_tokens = 100},
                           .model = "claude-test",
                           .request_id = "req_ctx_1"},
            .items = {test::text_answer("partial text")},
        });
        store::LlmCall call{.time = 100, .chat = {.type = "group", .id = 1}, .model = "fallback", .purpose = "planner"};
        auto result = co_await call_recorded(p, {}, {}, std::chrono::seconds(5), *db, call);
        require(result.has_error() && result.error().code == ErrorCode::CONTEXT_EXHAUSTED,
                "StopKind::CONTEXT_EXHAUSTED without tool call returns ErrorCode::CONTEXT_EXHAUSTED");
        require(call.model == "claude-test" && call.input_tokens == 900 && call.output_tokens == 12 && call.cache_read_tokens == 5000 &&
                    call.cache_write_tokens == 100 && call.stop == "model_context_window_exceeded" && call.request_id == "req_ctx_1" &&
                    !call.error.empty(),
                "telemetry fields and error message are populated before recording");
        auto row = db->database.prepare(
            "SELECT model, input_tokens, output_tokens, cache_read_tokens, cache_write_tokens, stop, request_id, error "
            "FROM llm_calls ORDER BY id DESC LIMIT 1");
        require(row.has_value() && *row->step() && row->column_text(0) == "claude-test" && row->column_int(1) == 900 &&
                    row->column_int(2) == 12 && row->column_int(3) == 5000 && row->column_int(4) == 100 &&
                    row->column_text(5) == "model_context_window_exceeded" && row->column_text(6) == "req_ctx_1" &&
                    !row->column_text(7).empty(),
                "llm_calls persists usage, stop_detail, and error");
    }

    // 2. StopKind::CONTEXT_EXHAUSTED when a ToolCallItem WAS emitted -> succeeds normally.
    {
        auto p = pro::make_proxy<provider::ProviderFacade, StubCompletionProvider>(StubCompletionProvider{
            .completion = {.stop = provider::StopKind::CONTEXT_EXHAUSTED,
                           .stop_detail = "model_context_window_exceeded",
                           .usage = {.input_tokens = 100, .output_tokens = 20},
                           .model = "claude-test",
                           .request_id = "req_ctx_2"},
            .items = {test::tool_call("stay_silent", R"({"reason":"done"})")},
        });
        store::LlmCall call{.time = 101, .chat = {.type = "group", .id = 1}, .model = "fallback", .purpose = "planner"};
        auto result = co_await call_recorded(p, {}, {}, std::chrono::seconds(5), *db, call);
        require(result.has_value() && result->size() == 1 && call.error.empty(),
                "StopKind::CONTEXT_EXHAUSTED with a ToolCallItem succeeds");
    }
}

void test_gardening_regressions() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");

    // 1. bind_blob with default-constructed empty string_view binds X'' (non-NULL), not NULL.
    auto create = db->database.execute("CREATE TABLE blob_test (data BLOB NOT NULL)");
    require(create.has_value(), "create blob_test");
    auto ins = db->database.prepare("INSERT INTO blob_test (data) VALUES (?1)");
    require(ins.has_value(), "prepare blob_test");
    const std::string_view empty_default;
    ins->bind_blob(1, empty_default);
    require(ins->step().has_value(), "empty bind_blob satisfies NOT NULL");
    auto sel = db->database.prepare("SELECT typeof(data), length(data) FROM blob_test");
    require(sel.has_value() && *sel->step() && sel->column_text(0) == "blob" && sel->column_int(1) == 0,
            "empty bind_blob stored as 0-byte blob");

    // 2. recent_messages / messages_before with limit=0 and count_others=true return empty cleanly.
    const store::ChatKey chat{.type = "group", .id = 909};
    require(db->add_message({.chat = chat, .message_id = 1, .sender_id = 10, .time = 100, .text = "hi"}).has_value(), "seed msg");
    auto zero_recent = db->recent_messages(chat, 0, true);
    require(zero_recent.has_value() && zero_recent->empty(), "recent_messages(limit=0, count_others=true) returns empty");
    auto zero_before = db->messages_before(chat, 999, 0, true);
    require(zero_before.has_value() && zero_before->empty(), "messages_before(limit=0, count_others=true) returns empty");

    // 3. jargon_contents_version increments on new -1 candidate while jargon_version stays unchanged.
    const u64 v_jargon_before = db->jargon_version;
    const u64 v_contents_before = db->jargon_contents_version;
    auto hit = db->add_jargon_hit("新词条", chat, "上下文", 100, 10);
    require(hit.has_value(), "add_jargon_hit");
    require(db->jargon_version == v_jargon_before && db->jargon_contents_version == v_contents_before + 1,
            "new unconfirmed candidate bumps jargon_contents_version without churning jargon_version");
}

} // namespace

int main() {
    try {
        test_messages();
        test_llm_calls();
        test_reminders();
        test_file_store();
        test_migration();
        test_fact_mutation_scope();
        test_config();
        test_jargon_store_and_versions();
        test_jargon_scope_if_unset();
        test_messages_media_batch();
        test_hot_path_primitives();
        test_gardening_regressions();
        lighter::EventLoop loop;
        auto ctx_task = test_call_recorded_context_exhausted();
        loop.schedule(ctx_task);
        loop.run();
        std::ignore = ctx_task.value();
        return 0;
    } catch (const std::exception &e) {
        std::fputs(e.what(), stderr);
        std::fputc('\n', stderr);
        return 1;
    }
}
