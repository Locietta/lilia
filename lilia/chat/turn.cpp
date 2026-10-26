#include <lilia/chat/detail/responder.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <optional>
#include <utility>
#include <variant>

#include <glaze/json.hpp>

#include <lighter/async/io/watcher.h>
#include <lighter/async/runtime/timeout.h>
#include <lighter/async/runtime/when.h>

#include <xmake/bin2obj/planner_group_md.hpp>
#include <xmake/bin2obj/planner_md.hpp>
#include <xmake/bin2obj/planner_private_md.hpp>
#include <xmake/bin2obj/reply_intent_md.hpp>
#include <xmake/bin2obj/reply_text_md.hpp>

#include <lilia/chat/delivery.h>
#include <lilia/chat/tools/registry.h>
#include <lilia/json.h>
#include <lilia/learn/frequency.h>
#include <lilia/log.h>

// A turn: the planner's rounds and what each tool call does.

namespace lilia::chat {

using lighter::Task;
using namespace detail;

namespace {

/// Her own facts: the closest this many to the last `k_self_context` lines
/// (plus the newest few).
constexpr usize k_self_facts = 6;
constexpr usize k_self_context = 4;

/// MaiBot's planner loop: rounds per turn (its 16 since 074a8f41).
constexpr usize k_max_rounds = 16;
/// When the planner writes her replies: learned expressions in its tail.
constexpr usize k_spoken_habits = 5;

/// The planner prompt's first line: it decides for her and the writer
/// writes, or it speaks as her (`model.planner_writes`).
constexpr std::string_view k_planner_role =
    "你在旁观一段 QQ 聊天，替{name}决定她接下来要不要说话、回应哪条消息、大概怎么说。你不是{name}本人，不要替她写台词。";
constexpr std::string_view k_speaker_role = "你在 QQ 聊天里就是{name}（下面说的「她」就是你）：每次决定她接下来要不要说话、回应哪条消息；"
                                            "要说话，就由你写出她要发的话。";
/// What the planner is told about the addressee hint, when hints are on.
constexpr std::string_view k_hint_rule =
    "- 「像是在对她说」的估计是根据这个群以往的情况算出来的，只是参考；和聊天内容不一致时，以聊天内容为准。\n";
/// A round's analysis as logged in planner_turns.
constexpr usize k_logged_analysis_bytes = 400;

/// At most `limit` bytes of `text`, cut at a code point boundary.
std::string first_bytes(std::string_view text, usize limit) {
    if (text.size() <= limit) return std::string(text);
    usize end = limit;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) --end;
    return std::string(text.substr(0, end));
}

std::string_view style_name(ReplyStyle style) {
    switch (style) {
        case ReplyStyle::SHORT: return "short";
        case ReplyStyle::NORMAL: return "normal";
        case ReplyStyle::LONG: return "long";
    }
    return "?";
}

/// Nothing to add, as a task (the other side of a when_all).
Task<std::string> no_text() { co_return std::string(); }
Task<std::vector<std::string>> no_lines() { co_return std::vector<std::string>(); }

/// "她记得的关于小明的事：…", or empty when she knows nothing of them.
Task<std::string> notes_about(Responder *r, store::ChatKey chat, i64 user, std::string name, std::string context) {
    const auto facts = co_await r->memory->person_notes(user, chat, std::move(context), r->config.memory.facts_per_person);
    co_return facts.empty() ? std::string() : std::format("她记得的关于{}的事：{}", name, facts);
}

/// Slang meanings for the terms others use in `log` (MaiBot's jargon
/// reference); empty when slang learning is off or nothing matches.
std::string jargon_notes(Responder *r, const store::ChatKey &chat, const std::vector<store::StoredMessage> &log) {
    if (!r->learner || !r->config.learning.jargon) return {};
    auto terms = r->store.jargon_terms();
    if (terms.has_error()) return {};
    auto frequent = r->store.frequent_terms(chat);
    if (!r->config.learning.jargon_groups.empty()) {
        std::erase_if(*terms, [&](const store::Jargon &term) {
            if (term.created_by == "MANUAL") return false;
            if (frequent.has_value()) {
                const auto norm_term = learn::normalize_match_text(term.content);
                if (std::ranges::any_of(*frequent,
                                        [&](const store::FrequentTerm &ft) { return learn::normalize_match_text(ft.term) == norm_term; })) {
                    return false;
                }
            }
            auto chats = r->store.jargon_chats(term.id);
            return chats.has_value() &&
                   std::ranges::none_of(*chats, [&](i64 id) { return learn::shares(r->config.learning.jargon_groups, chat.id, id); });
        });
    }
    return learn::jargon_reference(*terms, log, frequent.has_value() ? *frequent : std::vector<store::FrequentTerm>{},
                                   r->config.learning.jargon_matches);
}

/// The planner's analysis: the text it wrote before its tool calls.
std::string analysis_of(const std::vector<provider::OutputItem> &items) {
    std::string text;
    for (const auto &item : items) {
        if (const auto *message = std::get_if<provider::AssistantMessageItem>(&item)) {
            for (const auto &part : message->parts) text += part.text;
        }
    }
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

/// Recover a standalone textual call, never a tool name embedded in prose.
/// Accept a single argument (bare, quoted or named), or a JSON input object.
std::optional<provider::ToolCall> textual_call(std::string_view text, const std::vector<store::StoredMessage> &rows) {
    text = trim(text);
    if (text.starts_with("```")) {
        const auto newline = text.find('\n');
        if (newline == std::string_view::npos || !text.ends_with("```")) return std::nullopt;
        text = trim(text.substr(newline + 1, text.size() - newline - 4));
    }
    // Analysis may precede the call on its own line.
    if (!text.starts_with("reply(") && !text.starts_with("stay_silent(")) {
        const auto newline = text.rfind('\n');
        if (newline == std::string_view::npos) return std::nullopt;
        for (usize start = 0; start < newline;) {
            const auto end = text.find('\n', start);
            const auto line = trim(text.substr(start, end - start));
            if (line.starts_with("reply(") || line.starts_with("stay_silent(")) return std::nullopt;
            start = end + 1;
        }
        text = trim(text.substr(newline + 1));
    }
    const bool reply = text.starts_with("reply(");
    if ((!reply && !text.starts_with("stay_silent(")) || !text.ends_with(')')) return std::nullopt;
    const auto opening = text.find('(');
    auto argument = trim(text.substr(opening + 1, text.size() - opening - 2));
    const std::string key = reply ? "text" : "reason";
    glz::generic input = glz::generic::object_t{};
    if (argument.starts_with('{')) {
        if (glz::read<glz::opts_validate{}>(input, argument) || !input.is_object()) return std::nullopt;
    } else {
        if (argument.starts_with(key)) {
            const auto rest = trim(argument.substr(key.size()));
            if (rest.starts_with('=')) argument = trim(rest.substr(1));
        }
        std::string value;
        if (argument.starts_with('"')) {
            if (glz::read<glz::opts_validate{}>(value, argument)) return std::nullopt;
        } else if (argument.starts_with('\'')) {
            if (argument.size() < 2 || !argument.ends_with('\'')) return std::nullopt;
            const auto body = argument.substr(1, argument.size() - 2);
            for (usize i = 0; i < body.size(); ++i) {
                if (body[i] == '\'') return std::nullopt;
                if (body[i] == '\\') {
                    if (++i == body.size() || (body[i] != '\\' && body[i] != '\'')) return std::nullopt;
                }
                value += body[i];
            }
        } else {
            // A second call, a truncated call or code after a call is ambiguous.
            usize depth = 0;
            for (const char c : argument) {
                if (c == '(') ++depth;
                if (c == ')') {
                    if (depth == 0) return std::nullopt;
                    --depth;
                }
            }
            if (depth != 0) return std::nullopt;
            value = argument;
        }
        input[key] = std::move(value);
    }
    if (trim(string_field(input, key)).empty()) return std::nullopt;
    if (reply && !field(input, "target")) {
        // The shorthand has no target: answer the newest available human line.
        const auto target = std::find_if(rows.rbegin(), rows.rend(), [](const auto &row) {
            return !row.from_self && !is_notice(row) && row.text != onebot::k_recalled_text;
        });
        if (target == rows.rend()) return std::nullopt;
        input["target"] = std::format("#{}", target->row_id);
    }
    return provider::ToolCall{.name = reply ? "reply" : "stay_silent", .input = std::move(input)};
}

} // namespace

Task<> Responder::run_turn(store::ChatKey chat) {
    auto &state = chats[chat];
    auto fresh = std::exchange(state.flow.unseen, {});
    auto addressed = std::exchange(state.flow.addressed, std::nullopt);
    auto named = std::exchange(state.flow.named, std::nullopt);
    if (fresh.empty() || state.muted_until > now()) co_return;

    const auto &settings = config.chat;
    const i64 started = now();
    const auto opened = std::chrono::steady_clock::now();
    const i64 day = local_day_start(started, settings.utc_offset_minutes);
    // Learning and sticker tagging have their own budget; they never silence her.
    auto used = store.tokens_since(day, store::TokenScope::CHATS);
    if (used.has_error()) log::error("cannot read token usage: {}", used.error().message());
    if (used.has_value() && *used >= settings.daily_token_budget) {
        log::warn("daily token budget exhausted ({} >= {})", *used, settings.daily_token_budget);
        if ((addressed || named) && state.budget_notice_day != day) {
            state.budget_notice_day = day;
            onebot::Message notice{onebot::text_segment("今天的额度用完了，明天再找我吧")};
            co_await send_and_record(this, chat, std::move(notice));
        }
        co_return;
    }

    // Let image descriptions of the new messages land before deciding, so she
    // reacts to what a picture shows rather than to "[图片]".
    const auto settle_images = [this, &chat, &settings](const std::vector<store::StoredMessage> &messages) -> Task<> {
        if (!archiver || !realtime) co_return;
        std::vector<i64> ids;
        for (const auto &message : messages) ids.push_back(message.message_id);
        co_await archiver->wait_for(chat, std::move(ids), std::chrono::seconds(settings.image_wait_seconds));
    };
    co_await settle_images(fresh);

    auto rows = log_window(chat);
    if (rows.empty()) co_return;
    const ChatInfo info{.chat = chat, .chat_name = state.name, .name = settings.name, .self_name = self_name(chat)};
    const bool knows_people = memory && config.memory.facts;
    const bool has_stickers = stickers_ready(this);
    const auto rule = memory_rule(memory != nullptr, knows_people);
    const bool writes = config.model.planner_writes;
    // One pass fills the prompt, so the parts that carry placeholders of their
    // own are filled first.
    const auto role = fill_template(writes ? k_speaker_role : k_planner_role, {{"name", settings.name}});
    auto reply_rules = fill_template(embedded(writes ? xmake::reply_text_md : xmake::reply_intent_md), {{"voice", voice_rules()}});
    while (reply_rules.ends_with('\n')) reply_rules.pop_back();
    const auto prompt = situated(planner_prompt.empty() ? embedded(xmake::planner_md) : std::string_view(planner_prompt), chat,
                                 {{"name", settings.name},
                                  {"role", role},
                                  {"reply_rules", reply_rules},
                                  {"hint_rule", feedback && config.feedback.hint ? std::string_view(k_hint_rule) : std::string_view()},
                                  {"persona", persona},
                                  {"memory_rule", rule},
                                  {"search_rule", search_rule(config.model.web_search)},
                                  {"sticker_rule", sticker_rule(has_stickers)}},
                                 embedded(xmake::planner_group_md), embedded(xmake::planner_private_md));
    const PlannerToolSet offered{.memory = memory != nullptr,
                                 .people = knows_people,
                                 .web = config.model.web_search,
                                 .stickers = has_stickers,
                                 .poke = chat.type == "group",
                                 .expressions = config.learning.enabled,
                                 .react = chat.type == "group",
                                 .onebot = true,
                                 .facts = knows_people,
                                 .writes = writes};
    const auto tools = planner_tools(offered);
    const u64 cycle = ++state.cycles;

    // Notes for this turn: in the tail of every round, never in the history.
    PlannerTail notes{.presence = std::exchange(state.presence_note, {}), .utc_offset_minutes = settings.utc_offset_minutes};
    notes.jargon = jargon_notes(this, chat, rows);
    if (memory) {
        // A summary the chat brings back, and what she said about herself that
        // bears on the last few lines: two lookups, side by side.
        std::string context;
        for (auto it = rows.end() - static_cast<std::ptrdiff_t>(std::min<usize>(rows.size(), k_self_context)); it != rows.end(); ++it)
            context += it->text + "\n";
        auto self_notes = config.memory.facts ? memory->self_notes(self.user_id, chat, std::move(context), k_self_facts) : no_text();
        auto [recalled, own] = co_await lighter::when_all(memory->recall(chat, rows), std::move(self_notes));
        notes.recall = std::move(recalled);
        notes.self_notes = std::move(own);
    }
    if (writes) {
        // What the writer would get: expressions that fit the last lines, and
        // what she knows of whoever called her (others through look_up_person).
        const auto called = addressed ? addressed : named;
        const auto calling = called ? std::ranges::find(rows, *called, &store::StoredMessage::message_id) : rows.end();
        auto caller = no_text();
        if (knows_people && calling != rows.end() && !calling->from_self && !is_notice(*calling)) {
            std::string context;
            for (auto it = rows.end() - static_cast<std::ptrdiff_t>(std::min<usize>(rows.size(), k_self_context)); it != rows.end(); ++it)
                context += it->text + "\n";
            caller = notes_about(this, chat, calling->sender_id, display_name(*calling), std::move(context));
        }
        auto habits = config.learning.enabled ? spoken_habits(this, chat, rows, k_spoken_habits) : no_lines();
        auto [picked, known] = co_await lighter::when_all(std::move(habits), std::move(caller));
        notes.habits = std::move(picked);
        notes.known = std::move(known);
    }
    log::info("{} ready to plan in {} ms", describe(chat),
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - opened).count());
    // What the turn finds out reaches the writer as it is, not through the
    // planner's words.
    Findings found{.remembered = notes.recall,
                   .earlier = memory ? memory->earlier(chat, 1) : std::string(),
                   .self_notes = notes.self_notes,
                   .presence = notes.presence,
                   .jargon = notes.jargon};

    const auto row_of = [&rows](i64 message_id) -> i64 {
        const auto it = std::ranges::find(rows, message_id, &store::StoredMessage::message_id);
        return it == rows.end() ? 0 : it->row_id;
    };
    // Whom each line is said to, from its @s, quotes and her name; computed
    // once per row, so the rendered history stays a cacheable prefix.
    const auto edges_of = [&](const std::vector<store::StoredMessage> &lines) {
        const auto lookup = [&](i64 message_id) -> std::optional<store::StoredMessage> {
            if (const auto it = std::ranges::find(lines, message_id, &store::StoredMessage::message_id); it != lines.end()) return *it;
            auto stored = store.message(chat, message_id);
            return stored.has_value() && *stored ? std::optional<store::StoredMessage>(**stored) : std::nullopt;
        };
        const auto name_of = [&](i64 user) { return person(this, chat, user); };
        std::vector<LineEdges> out;
        for (const auto &line : lines) {
            auto it = state.edges.find(line.row_id);
            if (it == state.edges.end()) {
                it = state.edges.emplace(line.row_id, line_edges(line, self.user_id, info.self_name, settings.aliases, lookup, name_of))
                         .first;
            }
            out.push_back(it->second);
        }
        // Rows before the window are not shown again.
        if (!lines.empty()) std::erase_if(state.edges, [&](const auto &entry) { return entry.first < lines.front().row_id; });
        return out;
    };
    // Facts about the lines new to this round, not instructions: the planner decides.
    const auto facts = [&](const std::optional<i64> &called, i64 from_row, const std::vector<LineEdges> &edges) {
        std::vector<std::string> out;
        // The notice that called her: a poke, or a reminder of hers.
        if (const auto it = called ? std::ranges::find(rows, *called, &store::StoredMessage::message_id) : rows.end();
            it != rows.end() && is_notice(*it)) {
            out.push_back(it->sender_name == k_reminder_sender ? std::format("#{} 是她自己定的提醒，到时间了。", it->row_id) :
                                                                 std::format("#{} 有人戳了戳她。", it->row_id));
        }
        if (chat.type != "group") return out;
        const auto join = [](const std::vector<std::string> &items) {
            std::string joined;
            for (const auto &item : items) joined += (joined.empty() ? "" : "、") + item;
            return joined;
        };
        // Whom a line @s or quotes is on the line itself (→她, →小明); her
        // name in the text is not, and may be talk about her.
        std::vector<std::string> named;
        for (usize i = 0; from_row > 0 && i < rows.size() && i < edges.size(); ++i) {
            if (rows[i].row_id < from_row || rows[i].from_self || is_notice(rows[i])) continue;
            if (!edges[i].to_her && edges[i].names_her) named.push_back(std::format("#{}", rows[i].row_id));
        }
        if (!named.empty()) out.push_back(std::format("{} 提到了她的名字。", join(named)));
        // QQ's 复读: what people are doing, for the planner to join or not.
        if (const auto chain = repeat_chain(rows); chain && chain->people >= 2)
            out.push_back(std::format("最后 {} 个人在复读「{}」。", chain->people, chain->text));
        return out;
    };
    i64 first_new_row = 0;
    for (const auto &row : rows) {
        if (std::ranges::contains(fresh, row.message_id, &store::StoredMessage::message_id)) {
            first_new_row = row.row_id;
            break;
        }
    }
    i64 newest = fresh.back().message_id;

    // New lines during the turn simply join the history the next round shows.
    const auto refresh = [&]() -> Task<> {
        auto arrived = std::exchange(state.flow.unseen, {});
        addressed = std::exchange(state.flow.addressed, std::nullopt);
        named = std::exchange(state.flow.named, std::nullopt);
        co_await settle_images(arrived);
        if (auto latest = log_window(chat); !latest.empty()) {
            rows = std::move(latest);
            notes.jargon = jargon_notes(this, chat, rows);
            found.jargon = notes.jargon;
        }
        if (!arrived.empty()) newest = arrived.back().message_id;
    };
    const auto reply_to = [&](Plan plan) -> Task<Delivered> {
        const auto target = std::ranges::find(rows, plan.target, &store::StoredMessage::message_id);
        // She answers others, not herself: the planner picks again.
        if (target != rows.end() && target->from_self)
            co_return Delivered{.refused = std::format("#{} 是她自己说的，选别人的一条。", target->row_id)};
        if (target == rows.end()) {
            log::warn("planner target {} is not in the chat log", plan.target);
            co_return Delivered{};
        }
        // Taken back, maybe after the log was read: not something to answer.
        if (auto current = store.message(chat, plan.target);
            target->text == onebot::k_recalled_text || (current.has_value() && *current && (*current)->text == onebot::k_recalled_text)) {
            log::info("{}: {} was recalled; not answering it", describe(chat), plan.target);
            co_return Delivered{.refused = "那条消息已经被撤回了，没有回。"};
        }
        log::info("{} replies to {} ({}, to her {}, quote {}): {}", describe(chat), plan.target, style_name(plan.style),
                  plan.to_her.empty() ? "?" : plan.to_her, plan.quote, plan.text.empty() ? plan.intent : plan.text);
        co_return co_await deliver(this, chat, plan, rows, *target, info, now(), found);
    };

    usize waits = 0;
    usize replies = 0;
    std::string analysis;
    // Replay only (`--continue-at`, blind comparisons): she must say something
    // this turn, so neither a tool that stops nor a round without calls ends
    // it before she has.
    const auto must_still_speak = [&] { return must_speak && replies == 0; };

    ToolContext ctx{
        .responder = this,
        .chat = chat,
        .info = info,
        .rows = rows,
        .found = found,
        .waits = waits,
        .replies = replies,
        .writes = writes,
        .reply_to = reply_to,
    };
    auto handlers = build_tool_handlers(ctx, offered);

    // MaiBot's planner loop: each round an analysis and tool calls, run in
    // order; the round, its results and the lines that came in meanwhile stay
    // in the chat's history for every later round and turn.
    i64 seen_row = 0;
    std::string ended = "planner call failed";
    bool over = false;
    for (usize round = 0; round < k_max_rounds && !over; ++round) {
        PlannerTail tail = notes;
        tail.first_new_row = round == 0 ? first_new_row : 0;
        if (round > 0) {
            for (const auto &row : rows) {
                if (row.row_id > seen_row && !row.from_self) {
                    tail.first_new_row = row.row_id;
                    break;
                }
            }
        }
        const auto edges = edges_of(rows);
        tail.facts = facts(addressed, tail.first_new_row, edges);
        if (auto pending = store.pending_reminders(chat); pending.has_value())
            tail.reminders = render_reminders(*pending, settings.utc_offset_minutes);
        tail.now = now();
        // The addressee prior: shown as a hint when on, always logged.
        const auto hint =
            feedback && chat.type == "group" ? feedback->hints(chat, rows, edges, tail.first_new_row) : feedback::Feedback::Hint{};
        tail.hint = hint.shown;
        const i64 shown = rows.back().row_id;
        const auto earlier = memory ? memory->earlier(chat) : std::string();
        const auto pictures = pictures_of(store, config.data_dir, rows, picture_cache);
        const auto rendered = render_session(prompt, info, rows, state.records, tail, edges, earlier, pictures);
        // Called, she will most likely answer the line that called her: its
        // expressions are picked while the planner decides, not after it (for
        // the writer; a planner that writes has them in its tail).
        const auto called = addressed ? addressed : named;
        const auto calling = called ? std::ranges::find(rows, *called, &store::StoredMessage::message_id) : rows.end();
        std::optional<std::vector<provider::OutputItem>> planned;
        if (!writes && calling != rows.end() && !calling->from_self && !is_notice(*calling)) {
            auto [decided, picked] = co_await lighter::when_all(call_planner(this, "planner", chat, rendered, tools),
                                                                select_habits(this, chat, rows, *calling, {}));
            planned = std::move(decided);
            found.habits_for = calling->message_id;
            found.habits = std::move(picked);
        } else {
            planned = co_await call_planner(this, "planner", chat, rendered, tools);
        }
        if (!planned) break;
        keep_warm(this, chat, rendered, tools);
        seen_row = shown;
        addressed.reset();
        named.reset();
        analysis = analysis_of(*planned);
        if (!analysis.empty()) log::info("{} planner: {}", describe(chat), analysis);
        if (writes &&
            std::ranges::none_of(*planned, [](const auto &item) { return std::holds_alternative<provider::ToolCallItem>(item); })) {
            if (auto call = textual_call(analysis, rows)) {
                call->id = std::format("textual_{}_{}", cycle, round);
                log::info("{} recovered textual {} call", describe(chat), call->name);
                planned->push_back(provider::ToolCallItem{.call = std::move(*call)});
            }
        }
        std::vector<const provider::ToolCall *> calls;
        for (const auto &item : *planned) {
            if (const auto *call = std::get_if<provider::ToolCallItem>(&item)) calls.push_back(&call->call);
        }

        // Every call goes on record (planner_turns): what the round saw and did.
        const auto log_turn = [&](std::string tool, std::string what, const Plan &plan) {
            auto logged = store.add_planner_turn({.time = now(),
                                                  .chat = chat,
                                                  .cycle = cycle,
                                                  .round = static_cast<i64>(round),
                                                  .first_new_row = tail.first_new_row,
                                                  .shown_row = shown,
                                                  .tool = std::move(tool),
                                                  .argument = std::move(what),
                                                  .target_message_id = plan.target,
                                                  .to_her = plan.to_her,
                                                  .analysis = first_bytes(analysis, k_logged_analysis_bytes),
                                                  .reason = plan.reason,
                                                  .hint = hint.logged});
            return logged.has_value() ? *logged : i64{0};
        };
        // The round stays in the history with a result for each call.
        PlannerRecord record{.after_row = shown, .cycle = cycle, .output = *planned};
        if (calls.empty()) {
            // No call: she says nothing (replay's must_speak asks again).
            std::ignore = log_turn({}, {}, {.reason = "no tool call"});
            state.records.push_back(std::move(record));
            if (must_still_speak()) {
                co_await refresh();
                continue;
            }
            ended = analysis.empty() ? std::string("no tool call") : analysis;
            break;
        }
        std::string skipped; // why the rest of the round's calls are not run
        for (const auto *call : calls) {
            if (!skipped.empty()) {
                record.outcomes.push_back({.call_id = call->id, .receipt = skipped});
                continue;
            }
            auto parsed = parse_call(*call, rows);
            auto what = string_field(call->input, "feeling");
            if (what.empty()) what = string_field(call->input, "query");
            if (what.empty()) what = string_field(call->input, "sticker");
            if (what.empty()) what = string_field(call->input, "text");
            if (what.empty()) what = string_field(call->input, "note");
            if (what.empty()) what = string_field(call->input, "reminder");
            if (what.empty()) what = string_field(call->input, "situation");
            if (what.empty()) what = string_field(call->input, "emoji");
            if (what.empty()) what = string_field(call->input, "action");
            const i64 turn_id = log_turn(call->name, std::move(what), parsed ? *parsed : Plan{.reason = parsed.error()});
            const auto step =
                co_await execute_tool_call(handlers, *call, std::move(parsed), turn_id, analysis, must_still_speak(), replies > 0);
            record.outcomes.push_back({.call_id = call->id, .receipt = step.receipt});
            if (step.next == Next::PAUSE) skipped = "没有执行：等完先看看情况，再决定要不要做。";
            if (step.next == Next::END) {
                skipped = "没有执行：这一轮已经结束了。";
                ended = step.ended;
                over = true;
            }
        }
        state.records.push_back(std::move(record));
        if (!over) co_await refresh();
    }

    // Replay's must_speak: a turn that ended without her saying anything
    // replies to the newest line.
    if (must_still_speak() && ended != "the reply failed") {
        log::info("{} turn ended ({}) without a reply; replying anyway", describe(chat), ended);
        if ((co_await reply_to({.reply = true, .target = newest})).sent) ++replies;
    }
    if (replies == 0) {
        log::info("{} stays silent: {}", describe(chat), ended);
        if (observer) observer(chat, {.reason = ended, .analysis = analysis}, {});
    } else {
        log::info("{} ends the turn after {} repl{}: {}", describe(chat), replies, replies == 1 ? "y" : "ies", ended);
        if (observer) observer(chat, {.follow_up = true, .reason = ended, .analysis = analysis}, {});
    }
}

} // namespace lilia::chat
