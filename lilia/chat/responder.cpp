#include "responder.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <set>
#include <sstream>
#include <utility>
#include <variant>

#include <glaze/json.hpp>

#include <lighter/async/io/watcher.h>

#include <xmake/bin2obj/persona_md.hpp>
#include <xmake/version/lilia.hpp>

#include <lilia/async.h>
#include <lilia/chat/detail/responder.h>
#include <lilia/chat/gate.h>
#include <lilia/chat/trigger.h>
#include <lilia/log.h>
#include <lilia/text.h>

namespace lilia::chat {

using lighter::Task;
using namespace detail;

namespace {

/// After a reconnect: this many of each group's newest messages are read, and
/// whoever called her this recently is still answered.
constexpr usize k_catch_up_messages = 100;
constexpr i64 k_late_answer_seconds = 1800;

store::ChatKey chat_key(const onebot::MessageEvent &event) {
    if (event.is_group()) return {.type = "group", .id = *event.group_id};
    return {.type = "private", .id = event.user_id};
}

store::StoredMessage to_stored(const onebot::MessageEvent &event) {
    return {
        .chat = chat_key(event),
        .message_id = event.message_id,
        .sender_id = event.user_id,
        .sender_name = !event.sender.card.empty() ? event.sender.card : event.sender.nickname,
        .time = event.time,
        .segments_json = glz::write_json(event.message).value_or("[]"),
        .text = onebot::render_plain(event.message),
    };
}

Task<> debounce(Responder *r, const store::ChatKey &chat) {
    auto arrival = r->chats[chat].arrival;
    for (;;) {
        arrival->reset();
        const auto wait = debounce_wait(r->chats[chat].flow, r->config.chat, r->now());
        if (wait == 0) co_return;
        std::ignore = co_await with_timeout(arrival->wait(), std::chrono::seconds(wait));
    }
}

bool muted(Responder *r, const store::ChatKey &chat) { return r->chats[chat].muted_until > r->now(); }

/// What get_group_member_info says about her in one group.
struct MemberInfo {
    std::string card;
    i64 shut_up_timestamp = 0; ///< muted until then (unix seconds); 0: not muted
};

/// Her group card and whether she is muted in an allowed group, asked once
/// per connection.
Task<> learn_self(Responder *r, i64 group) {
    auto session = r->session;
    if (!session || !session->is_open()) co_return;
    auto data = co_await session->call("get_group_member_info",
                                       std::format(R"({{"group_id":{},"user_id":{},"no_cache":true}})", group, r->self.user_id));
    if (data.has_error()) {
        log::warn("get_group_member_info for group {} failed: {}", group, data.error().message());
        co_return;
    }
    MemberInfo info;
    if (glz::read<onebot::k_read_opts>(info, *data)) co_return;
    auto &state = r->chats[{.type = "group", .id = group}];
    state.self_card = info.card;
    state.muted_until = info.shut_up_timestamp > r->now() ? info.shut_up_timestamp : 0;
    log::info("group {}: her card is \"{}\"{}", group, info.card, state.muted_until ? ", muted" : "");
}

Task<> turn_worker(Responder *r, store::ChatKey chat) {
    // Leave the reader loop's call stack before doing any work.
    co_await lighter::yield();
    for (;;) {
        auto &state = r->chats[chat];
        if (muted(r, chat)) {
            // What came in while she could not speak is stale once she can.
            std::ignore = state.flow.consume();
            state.flow.addressed.reset();
            state.flow.named.reset();
        }
        if (state.flow.unseen.empty()) {
            state.busy = false;
            co_return;
        }
        if (r->realtime) co_await debounce(r, chat);
        co_await r->run_turn(chat);
    }
}

/// Stores a message of an allowed chat with its quote, indexes it and starts
/// its enrichment; `replies_to_self` tells whether it quotes her.
store::StoredMessage record_event(Responder *r, const onebot::MessageEvent &message, bool &replies_to_self) {
    auto stored = to_stored(message);
    // An @ without a name would read as a QQ number: hers shows as the
    // "@名字" the prompts describe, others' as the name stored for them.
    if (std::ranges::any_of(message.message, [](const onebot::Segment &segment) {
            return segment.type == "at" && onebot::data_string(segment, "name").value_or("").empty();
        })) {
        auto named = message;
        for (auto &segment : named.message) {
            const i64 user = segment.type == "at" ? onebot::data_integer(segment, "qq").value_or(0) : 0;
            if (user == 0 || !onebot::data_string(segment, "name").value_or("").empty()) continue;
            auto known = user == r->self.user_id ? Result<std::string>(r->self_name(stored.chat)) : r->store.sender_name(stored.chat, user);
            auto name = known.has_value() ? *std::move(known) : std::string();
            if (!name.empty()) segment.data["name"] = std::move(name);
        }
        stored = to_stored(named);
    }
    // A quote is part of what was said: "[回复 小明: …] 内容".
    std::string quote;
    replies_to_self = false;
    if (const auto target = onebot::reply_target(message.message)) {
        auto quoted = r->store.message(stored.chat, *target);
        const auto *found = quoted.has_value() && *quoted ? &**quoted : nullptr;
        replies_to_self = found && found->from_self;
        quote = quote_prefix(found, r->self_name(stored.chat));
        stored.text = quote + stored.text;
    }
    const bool allowed = chat_allowed(message, r->config.chat);
    if (auto added = r->store.add_message(stored); added.has_error()) {
        log::error("cannot store message: {}", added.error().message());
    } else if (allowed && r->memory) {
        r->spawn(r->memory->index(stored.chat));
    }
    // Without a session (replay) pictures with a local path still archive.
    if (allowed && r->archiver && archive::needs_enrichment(message.message, r->archiver->config.enabled)) {
        r->archiver->track(stored.chat, stored.message_id);
        r->spawn(r->archiver->archive(r->session, stored, message.message, quote));
    }
    // The queue carries the same row identity as the model's rendered log.
    if (auto row = r->store.message(stored.chat, stored.message_id); row.has_value() && *row) stored.row_id = (*row)->row_id;
    return stored;
}

/// What came in while she was away (a restart, a lost connection) since
/// `since` is stored as history; whoever called her in the last half hour is
/// answered late.
Task<> catch_up(Responder *r, i64 group, i64 since) {
    auto session = r->session;
    const store::ChatKey chat{.type = "group", .id = group};
    if (!session || !session->is_open()) co_return;
    const auto history = co_await onebot::group_history(session, group, k_catch_up_messages);
    usize added = 0;
    i64 first = 0;
    for (const auto &message : history) {
        if (message.time < since || message.user_id == r->self.user_id || !chat_stored(message, r->config.chat) ||
            !chat_allowed(message, r->config.chat))
            continue;
        if (auto known = r->store.message(chat, message.message_id); !known.has_value() || *known) continue;
        bool replies_to_self = false;
        auto stored = record_event(r, message, replies_to_self);
        if (first == 0) first = message.time;
        ++added;
        const auto reason = classify(message, r->self.user_id, replies_to_self, r->config.chat);
        auto &state = r->chats[chat];
        if (state.sender_names && !stored.sender_name.empty()) state.sender_names->insert(stored.sender_name);
        if ((reason == TriggerReason::MENTION || reason == TriggerReason::REPLY) && r->now() - message.time <= k_late_answer_seconds &&
            !muted(r, chat)) {
            state.flow.addressed = message.message_id;
            state.flow.arrive(std::move(stored), r->now());
            state.arrival->set();
        }
    }
    if (added == 0) co_return;
    log::info("{}: caught up on {} message(s) from while she was away", describe(chat), added);
    auto &state = r->chats[chat];
    state.presence_note = std::format("你刚上线：{} 以后有些消息是你不在线时发的，已经过去的事不用回；有人叫过你的话现在回，可以说刚看到。",
                                      format_local_clock(first, r->config.chat.utc_offset_minutes));
    if (!state.flow.unseen.empty() && !state.busy) {
        state.busy = true;
        r->spawn(turn_worker(r, chat));
    }
}

/// On every connection: her card and mute state in the group, then what she missed.
Task<> rejoin(Responder *r, i64 group) {
    if (std::ranges::contains(r->config.chat.ignore_groups, group)) co_return;
    // Read before anything new is stored. A chat she has never seen starts
    // from now, not from its history.
    auto newest = r->store.recent_messages({.type = "group", .id = group}, 1);
    co_await learn_self(r, group);
    if (newest.has_value() && !newest->empty()) co_await catch_up(r, group, newest->back().time);
}

/// Her reminders are looked at this often; a minute's precision is plenty.
constexpr auto k_reminder_check = std::chrono::seconds(15);

/// For the whole process: due reminders call her in their chat (after a
/// restart too, late; while disconnected they wait).
Task<> watch_reminders(Responder *r) {
    for (;;) {
        co_await lighter::sleep(k_reminder_check);
        if (!r->session || !r->session->is_open()) continue;
        for (const auto &chat : r->fire_reminders()) r->wake(chat);
    }
}

Task<> handle_admin(Responder *r, store::StoredMessage command, std::string arguments) {
    std::string reply;
    if (arguments == "status") {
        const i64 day = local_day_start(r->now(), r->config.chat.utc_offset_minutes);
        auto used = r->store.tokens_since(day, store::TokenScope::CHATS);
        auto background = r->store.tokens_since(r->now() - 86'400, store::TokenScope::BACKGROUND);
        reply = std::format("lilia {} ({}{})\n模型：{}\n今日聊天 token：{} / {}\n24 小时学习 token：{} / {}\n已允许群：{} 个",
                            xmake::version::version, xmake::version::commit.substr(0, 8), xmake::version::dirty ? "-dirty" : "",
                            r->config.model.model, used.has_value() ? *used : 0, r->config.chat.daily_token_budget,
                            background.has_value() ? *background : 0, r->config.learning.daily_token_budget, r->config.chat.groups.size());
    } else if (arguments == "reload") {
        auto reloaded = r->reload_persona();
        reply = reloaded.has_value() ? "人设已重新加载。" : "重新加载失败：" + reloaded.error().message();
    } else {
        reply = "用法：/lilia status | /lilia reload";
    }
    onebot::Message message;
    if (command.chat.type == "group") message.push_back(onebot::reply_segment(command.message_id));
    message.push_back(onebot::text_segment(std::move(reply)));
    co_await send_and_record(r, command.chat, std::move(message));
}

} // namespace

std::string_view default_persona() { return embedded(xmake::persona_md); }

Responder::Responder(const Config &config, store::Store &store, provider::Provider model, provider::Provider searcher,
                     std::filesystem::path persona_path, Spawn spawn)
    : now([] { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }),
      config(config), store(store), model(std::move(model)), searcher(std::move(searcher)), chat_breaker(1, [this] { return now(); }),
      persona_path(std::move(persona_path)), persona(default_persona()), spawn(std::move(spawn)) {}

void Responder::attach(std::shared_ptr<onebot::Session> live, onebot::LoginInfo login) {
    session = std::move(live);
    self = std::move(login);
    if (next_notice_id == 0) next_notice_id = -now() * 1000;
    for (const auto group : config.chat.groups) spawn(rejoin(this, group));
    if (!std::exchange(reminders_watched, true)) spawn(watch_reminders(this));
}

namespace {

constexpr usize k_row_overhead_bytes = 24;
constexpr usize k_record_image_bytes = 2'000;

usize row_size(const store::StoredMessage &message) { return message.text.size() + message.sender_name.size() + k_row_overhead_bytes; }

usize json_approx_bytes(const glz::generic &value) {
    if (value.is_string()) return value.get_string().size() + 2;
    if (value.is_array()) {
        usize sum = 2;
        for (const auto &item : value.get_array()) sum += json_approx_bytes(item) + 1;
        return sum;
    }
    if (value.is_object()) {
        usize sum = 2;
        for (const auto &[k, v] : value.get_object()) sum += k.size() + 4 + json_approx_bytes(v);
        return sum;
    }
    return 8;
}

struct RecordsWeight {
    usize bytes = 0;
    usize images = 0;
    usize effective_bytes() const noexcept { return bytes + images * k_record_image_bytes; }
};

RecordsWeight records_weight(const std::deque<TurnRecord> &records) {
    RecordsWeight w;
    for (const auto &record : records) {
        for (const auto &item : record.output) {
            if (const auto *msg = std::get_if<provider::AssistantMessageItem>(&item)) {
                for (const auto &part : msg->parts) w.bytes += part.text.size();
            } else if (const auto *call = std::get_if<provider::ToolCallItem>(&item)) {
                w.bytes += call->call.name.size() + call->call.id.size() + json_approx_bytes(call->call.input);
            }
            // Deliberately exclude ProviderOpaqueItem::payload so encrypted Gemini
            // thoughtSignature blobs do not trigger premature cache resets.
        }
        for (const auto &outcome : record.outcomes) {
            w.bytes += outcome.receipt.size() + outcome.payload.size();
        }
        for (const auto &part : record.extra) {
            if (const auto *text = std::get_if<provider::TextPart>(&part)) {
                w.bytes += text->text.size();
            } else if (std::holds_alternative<provider::ImagePart>(part)) {
                ++w.images;
            }
        }
    }
    return w;
}

/// Newest `max_messages` human rows within `max_bytes` (all rows cost bytes).
std::vector<store::StoredMessage> newest_window_rows(Responder *r, const store::ChatKey &chat, usize max_messages, usize max_bytes) {
    auto recent = r->store.recent_messages(chat, max_messages, true);
    if (!recent.has_value()) {
        log::error("cannot read chat log: {}", recent.error().message());
        return {};
    }
    usize bytes = 0;
    usize kept = 0;
    for (auto it = recent->rbegin(); it != recent->rend(); ++it, ++kept) {
        if (kept > 0 && bytes + row_size(*it) > max_bytes) break;
        bytes += row_size(*it);
    }
    recent->erase(recent->begin(), recent->end() - static_cast<isize>(kept));
    return *std::move(recent);
}

void apply_move_anchor(Responder::ChatState &state, const ChatConfig &settings, i64 anchor, u64 active_cycle) {
    if (active_cycle == 0) {
        // The model's rounds about lines no longer shown go with them; older
        // turns are removed with their complete call/result pairs.
        trim_records(state.records, anchor, k_kept_turns);
        auto weight = records_weight(state.records);
        const bool over_images = settings.context_images > 0 && weight.images > settings.context_images;
        if (weight.effective_bytes() > settings.context_bytes || over_images) {
            // Strip heavy extra image attachments first; if 1 retained turn still exceeds
            // the 1x budget, clear records so subsequent turns never enter a trim loop.
            for (auto &record : state.records) {
                if (std::ranges::any_of(record.extra, [](const auto &p) { return std::holds_alternative<provider::ImagePart>(p); })) {
                    record.extra.clear();
                }
            }
            weight = records_weight(state.records);
            if (weight.effective_bytes() > settings.context_bytes) state.records.clear();
        }
    } else {
        // Mid-turn: never drop the running turn's records (they carry tool results for the next round).
        std::erase_if(state.records, [&](const TurnRecord &record) { return record.cycle != active_cycle && record.after_row <= anchor; });
        std::set<u64> past_cycles;
        for (const auto &record : state.records) {
            if (record.cycle != active_cycle) past_cycles.insert(record.cycle);
        }
        while (past_cycles.size() > k_kept_turns) past_cycles.erase(past_cycles.begin());
        std::erase_if(state.records,
                      [&](const TurnRecord &record) { return record.cycle != active_cycle && !past_cycles.contains(record.cycle); });
    }
    state.log_anchor = anchor;
    state.pending_anchor.reset();
    state.window_earlier.reset();
    state.image_anchor_row.reset();
    state.frozen_rows.clear();
    std::erase_if(state.ambient_by_row, [&](const auto &entry) { return entry.first.first <= anchor; });
}

} // namespace

void Responder::ChatState::remember_ambient(i64 row_id, const std::string &sha1, bool ambient) {
    if (row_id <= 0 || sha1.empty()) return;
    constexpr usize k_ambient_row_cap = 512;
    if (!ambient_by_row.contains({row_id, sha1}) && ambient_by_row.size() >= k_ambient_row_cap) {
        ambient_by_row.erase(ambient_by_row.begin());
    }
    ambient_by_row.insert_or_assign({row_id, sha1}, ambient);
}

std::optional<bool> Responder::ChatState::ambient_of(i64 row_id, const std::string &sha1) const {
    if (row_id <= 0 || sha1.empty()) return std::nullopt;
    if (const auto it = ambient_by_row.find({row_id, sha1}); it != ambient_by_row.end()) return it->second;
    return std::nullopt;
}

usize Responder::ChatState::count_row_images(const store::StoredMessage &row, const LineEdges *edge,
                                             const std::map<i64, std::vector<store::MediaRecord>> &unfrozen_media,
                                             const std::set<i64> &quoted_rows, bool check_ambient_skip) const {
    if (const auto frozen = frozen_rows.find(row.row_id); frozen != frozen_rows.end()) {
        return frozen->second.media.size();
    }
    usize count = 0;
    if (edge && edge->quoted_row > 0) {
        if (const auto q = frozen_rows.find(edge->quoted_row); q != frozen_rows.end()) {
            count += q->second.omitted_media.size();
        }
    }
    const auto it = unfrozen_media.find(row.message_id);
    if (it == unfrozen_media.end()) return count;
    const bool image_only = check_ambient_skip && !quoted_rows.contains(row.row_id) && is_image_only_row(row, edge);
    for (const auto &record : it->second) {
        if (!is_shown_chat_media(record)) continue;
        if (image_only && record.kind == "image" && ambient_of(row.row_id, record.sha1).value_or(false)) continue;
        ++count;
    }
    return count;
}

namespace detail {

bool sync_window_images(Responder *r, const store::ChatKey &chat, std::vector<store::StoredMessage> &rows) {
    const auto &settings = r->config.chat;
    if (settings.context_images == 0 || rows.empty()) return false;
    auto &state = r->chats[chat];
    if (!state.image_anchor_row) return false;

    std::vector<i64> unfrozen_ids;
    for (const auto &row : rows) {
        if (row.row_id > *state.image_anchor_row && !state.frozen_rows.contains(row.row_id)) {
            unfrozen_ids.push_back(row.message_id);
        }
    }
    std::map<i64, std::vector<store::MediaRecord>> unfrozen_media;
    if (!unfrozen_ids.empty()) {
        if (auto res = r->store.messages_media(chat, unfrozen_ids); res.has_value()) unfrozen_media = *std::move(res);
    }
    std::set<i64> quoted_rows;
    for (const auto &row : rows) {
        if (const auto edge_it = state.edges.find(row.row_id); edge_it != state.edges.end() && edge_it->second.quoted_row > 0) {
            quoted_rows.insert(edge_it->second.quoted_row);
        }
    }
    const bool check_skip = r->decision && r->config.decision.enabled && r->config.decision.image_skip && chat.type == "group";
    usize shown = 0;
    for (const auto &row : rows) {
        if (row.row_id <= *state.image_anchor_row) continue;
        const auto edge_it = state.edges.find(row.row_id);
        const LineEdges *edge = edge_it != state.edges.end() ? &edge_it->second : nullptr;
        shown += state.count_row_images(row, edge, unfrozen_media, quoted_rows, check_skip);
    }
    if (shown <= 2 * settings.context_images) return false;

    usize msg_bytes = 0;
    for (const auto &row : rows) msg_bytes += row_size(row);
    const auto others = static_cast<usize>(std::ranges::count(rows, false, &store::StoredMessage::from_self));
    const bool past_sync_threshold = others * 10 >= 13 * settings.context_messages || msg_bytes * 10 >= 13 * settings.context_bytes;
    if (!past_sync_threshold) return false;

    const auto kept = newest_window_rows(r, chat, settings.context_messages, settings.context_bytes);
    if (kept.empty()) return false;
    const i64 next_anchor = kept.front().row_id - 1;
    if (state.log_anchor && next_anchor <= *state.log_anchor) return false;

    const bool summarizing = r->memory && r->memory->summarizer;
    if (summarizing) {
        if (!state.pending_anchor) {
            state.pending_anchor = next_anchor;
            r->spawn(r->memory->summarize_window(chat, *state.pending_anchor, 2 * settings.context_messages,
                                                 render_rounds(state.records, *state.pending_anchor)));
        }
        const auto through = r->store.last_summary_row(chat, store::k_window_summary);
        const bool written = through.has_value() && *through >= *state.pending_anchor;
        const usize image_grace = std::max<usize>(2 * settings.context_images + 1, 5 * settings.context_images / 2);
        if (!written && shown <= image_grace) return false;
        apply_move_anchor(state, settings, *state.pending_anchor, 0);
        const usize most_bytes = 5 * settings.context_bytes / 2;
        if (auto reloaded = r->store.messages_after(chat, *state.log_anchor, most_bytes / k_row_overhead_bytes + 1);
            reloaded.has_value() && !reloaded->empty()) {
            rows = *std::move(reloaded);
            return true;
        }
    } else {
        apply_move_anchor(state, settings, next_anchor, 0);
        rows = kept;
        return true;
    }
    return false;
}

Task<> wait_until_addressed(Responder::ChatState &state, std::chrono::seconds duration) {
    const auto deadline = std::chrono::steady_clock::now() + duration;
    auto arrival = state.arrival;
    while (!state.flow.addressed) {
        arrival->reset();
        if (state.flow.addressed) break;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining <= std::chrono::milliseconds::zero()) break;
        if (!(co_await with_timeout(arrival->wait(), remaining))) break;
    }
}

void force_trim_context(Responder *r, const store::ChatKey &chat, u64 cycle, std::vector<store::StoredMessage> &rows) {
    auto &state = r->chats[chat];
    const auto &settings = r->config.chat;

    const usize target_messages = std::max<usize>(1, settings.context_messages / 2);
    const usize target_bytes = std::max<usize>(1, settings.context_bytes / 2);
    auto kept = newest_window_rows(r, chat, target_messages, target_bytes);
    if (kept.empty() && !rows.empty()) kept.push_back(rows.back());
    if (!kept.empty()) {
        const i64 next_anchor = kept.front().row_id - 1;
        const bool anchor_moves = !state.log_anchor || next_anchor > *state.log_anchor;
        if (anchor_moves && r->memory && r->memory->summarizer) {
            r->spawn(
                r->memory->summarize_window(chat, next_anchor, 2 * settings.context_messages, render_rounds(state.records, next_anchor)));
        }
        state.log_anchor = next_anchor;
        rows = std::move(kept);
    }

    state.pending_anchor.reset();
    state.window_earlier.reset();
    state.frozen_rows.clear();
    if (!rows.empty()) {
        std::erase_if(state.edges, [&](const auto &entry) { return entry.first < rows.front().row_id; });
        std::erase_if(state.ambient_by_row, [&](const auto &entry) { return entry.first.first < rows.front().row_id; });
        state.image_anchor_row = rows.back().row_id;
    } else {
        state.ambient_by_row.clear();
        state.image_anchor_row.reset();
    }

    constexpr usize k_recovery_max_current_records = 2;
    constexpr usize k_recovery_outcome_bytes = 2'048;
    constexpr std::string_view k_truncated_suffix = "…";
    std::erase_if(state.records, [&](const TurnRecord &record) { return cycle == 0 || record.cycle != cycle; });
    while (state.records.size() > k_recovery_max_current_records) state.records.pop_front();
    for (auto &record : state.records) {
        record.extra.clear();
        for (auto &outcome : record.outcomes) {
            if (outcome.receipt.size() > k_recovery_outcome_bytes) {
                outcome.receipt =
                    bounded_utf8(outcome.receipt, k_recovery_outcome_bytes - k_truncated_suffix.size()) + std::string(k_truncated_suffix);
            }
            if (outcome.payload.size() > k_recovery_outcome_bytes) {
                outcome.payload =
                    bounded_utf8(outcome.payload, k_recovery_outcome_bytes - k_truncated_suffix.size()) + std::string(k_truncated_suffix);
                outcome.payload_truncated = true;
            }
        }
    }
}

} // namespace detail

std::vector<store::StoredMessage> Responder::log_window(const store::ChatKey &chat, u64 active_cycle) {
    auto &state = chats[chat];
    const auto &settings = config.chat;
    const auto newest = [&] { return newest_window_rows(this, chat, settings.context_messages, settings.context_bytes); };
    const bool summarizing = memory && memory->summarizer;
    if (state.log_anchor) {
        // While the lines the window would drop are being summarised, it keeps
        // showing them, up to this far: they are never neither shown nor summarised.
        const usize most = summarizing ? 5 * settings.context_messages / 2 : 2 * settings.context_messages;
        const usize most_bytes = summarizing ? 5 * settings.context_bytes / 2 : 2 * settings.context_bytes;
        // Each row costs at least the overhead; one extra detects byte overflow
        // without putting a raw-row cap on the number of human messages.
        if (auto window = store.messages_after(chat, *state.log_anchor, most_bytes / k_row_overhead_bytes + 1); window.has_value()) {
            // Finalize a pending anchor move (including one armed by synchronized image overflow)
            // as soon as its window summary has landed.
            if (summarizing && state.pending_anchor) {
                const auto through = store.last_summary_row(chat, store::k_window_summary);
                if (through.has_value() && *through >= *state.pending_anchor) {
                    apply_move_anchor(state, settings, *state.pending_anchor, active_cycle);
                    if (auto shown = store.messages_after(chat, *state.log_anchor, most_bytes / k_row_overhead_bytes + 1);
                        shown.has_value() && !shown->empty()) {
                        return *std::move(shown);
                    }
                }
            }
            usize msg_bytes = 0;
            for (const auto &message : *window) msg_bytes += row_size(message);
            const auto others = static_cast<usize>(std::ranges::count(*window, false, &store::StoredMessage::from_self));
            const auto rec = active_cycle == 0 ? records_weight(state.records) : RecordsWeight{};
            const usize total_bytes = msg_bytes + rec.effective_bytes();
            const bool msg_over_2x = others > 2 * settings.context_messages || msg_bytes > 2 * settings.context_bytes;
            const bool rec_over_2x = active_cycle == 0 && (total_bytes > 2 * settings.context_bytes ||
                                                           (settings.context_images > 0 && rec.images > 2 * settings.context_images));
            if (!msg_over_2x && !rec_over_2x) return *std::move(window);

            const auto can_shrink_records = [&] {
                if (state.records.empty()) return false;
                std::set<u64> cycles;
                for (const auto &record : state.records) cycles.insert(record.cycle);
                if (cycles.size() > k_kept_turns) return true;
                if (rec.effective_bytes() > settings.context_bytes) return true;
                return settings.context_images > 0 && rec.images > settings.context_images;
            };

            if (!msg_over_2x) {
                const auto kept = newest();
                const i64 next_anchor = kept.empty() ? *state.log_anchor : kept.front().row_id - 1;
                if (next_anchor <= *state.log_anchor) {
                    if (!can_shrink_records()) return *std::move(window);
                    apply_move_anchor(state, settings, *state.log_anchor, active_cycle);
                    return *std::move(window);
                }
            }

            if (summarizing) {
                if (!state.pending_anchor) {
                    const auto kept = newest();
                    if (kept.empty()) return *std::move(window);
                    state.pending_anchor = kept.front().row_id - 1;
                    if (*state.pending_anchor > *state.log_anchor) {
                        spawn(memory->summarize_window(chat, *state.pending_anchor, 2 * settings.context_messages,
                                                       render_rounds(state.records, *state.pending_anchor)));
                    }
                }
                const auto through = store.last_summary_row(chat, store::k_window_summary);
                const bool written =
                    *state.pending_anchor <= *state.log_anchor || (through.has_value() && *through >= *state.pending_anchor);
                const bool rec_over_grace = active_cycle == 0 && settings.context_images > 0 &&
                                            rec.images > std::max<usize>(2 * settings.context_images + 1, 5 * settings.context_images / 2);
                if (!written && others <= most && total_bytes <= most_bytes && !rec_over_grace) return *std::move(window);
                // Written (or too slow: the window cannot wait longer).
                apply_move_anchor(state, settings, *state.pending_anchor, active_cycle);
                if (auto shown = store.messages_after(chat, *state.log_anchor, most_bytes / k_row_overhead_bytes + 1);
                    shown.has_value() && !shown->empty()) {
                    return *std::move(shown);
                }
                return {};
            }
        }
    }
    auto recent = newest();
    if (recent.empty()) {
        state.log_anchor.reset();
        state.window_earlier.reset();
        state.image_anchor_row.reset();
        state.frozen_rows.clear();
        state.ambient_by_row.clear();
        return {};
    }
    const bool first = !state.log_anchor;
    // (The very first anchor has nothing to trim.)
    if (first) {
        state.log_anchor = recent.front().row_id - 1;
        state.window_earlier.reset();
        state.image_anchor_row.reset();
        state.frozen_rows.clear();
        // After a restart her rounds about the shown lines come back from
        // planner_turns, so she still knows why she said what she said.
        if (state.records.empty()) {
            if (auto turns = store.planner_turns(chat, recent.front().time); turns.has_value()) {
                state.records = restore_records(*turns, recent, *state.log_anchor);
                trim_records(state.records, *state.log_anchor, k_kept_turns);
                if (!state.records.empty()) state.cycles = std::max(state.cycles, state.records.back().cycle);
            }
        }
    } else {
        apply_move_anchor(state, settings, recent.front().row_id - 1, active_cycle);
    }
    // What it no longer shows is summarised for it (after a restart too: the
    // lines before the first anchor may never have been).
    if (memory) spawn(memory->summarize_window(chat, *state.log_anchor, 2 * settings.context_messages));
    return recent;
}

std::string Responder::self_name(const store::ChatKey &chat) const {
    const auto it = chats.find(chat);
    return it != chats.end() && !it->second.self_card.empty() ? it->second.self_card : self.nickname;
}

void Responder::detach() noexcept { session.reset(); }

Result<void> Responder::reload_persona() {
    const auto examples_path = persona_path.parent_path() / "voice_examples.md";
    if (std::ifstream examples(examples_path, std::ios::binary); examples) {
        std::ostringstream buffer;
        buffer << examples.rdbuf();
        auto text = buffer.str();
        std::erase(text, '\r'); // edited on Windows: the prompt's own lines end in \n
        voice_examples = std::string(trim(text));
        log::info("loaded voice examples from {} ({} bytes)", examples_path.string(), voice_examples.size());
    } else {
        voice_examples.clear();
    }
    std::ifstream file(persona_path, std::ios::binary);
    if (!file) {
        persona = std::string(default_persona());
        log::info("no persona file at {}; using the built-in persona", persona_path.string());
        return {};
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    auto text = buffer.str();
    std::erase(text, '\r'); // edited on Windows: keep prompt line endings uniform
    if (trim(text).empty()) {
        return lighter::outcome_error(Error::config(persona_path.string() + " is empty"));
    }
    persona = std::move(text);
    log::info("loaded persona from {} ({} bytes)", persona_path.string(), persona.size());
    return {};
}

std::optional<store::ChatKey> Responder::ingest(const onebot::MessageEvent &message) {
    if (message.user_id == self.user_id || !chat_stored(message, config.chat)) return std::nullopt;

    bool replies_to_self = false;
    auto stored = record_event(this, message, replies_to_self);
    const auto command_text = onebot::text_only(message.message);
    std::string_view arguments;
    const bool command = parse_admin_command(command_text, arguments);
    if (command && !std::ranges::contains(config.chat.admins, message.user_id)) {
        log::info("ignored /lilia command from non-admin {}", message.user_id);
        return std::nullopt;
    }
    if (!chat_allowed(message, config.chat)) return std::nullopt;
    auto &state = chats[stored.chat];
    if (state.sender_names && !stored.sender_name.empty()) state.sender_names->insert(stored.sender_name);
    if (message.is_group()) {
        if (message.group_name && !message.group_name->empty()) state.name = *message.group_name;
    } else {
        state.name = stored.sender_name;
    }

    if (command) {
        spawn(handle_admin(this, std::move(stored), std::string(arguments)));
        return std::nullopt;
    }

    if (state.muted_until > now()) {
        // Stored, but she cannot speak; what came in is stale once she can.
        std::ignore = state.flow.consume();
        state.flow.addressed.reset();
        state.flow.named.reset();
        return std::nullopt;
    }
    const auto reason = classify(message, self.user_id, replies_to_self, config.chat);
    if (reason != TriggerReason::NONE) {
        log::info("{} from {} in {}", to_string(reason), stored.sender_id, describe(stored.chat));
        // Her name alone may be talk about her; the model decides.
        (reason == TriggerReason::ALIAS ? state.flow.named : state.flow.addressed) = stored.message_id;
    }
    const auto chat = stored.chat;
    state.flow.arrive(std::move(stored), now());
    state.arrival->set();
    return chat;
}

void Responder::on_event(onebot::Event event) {
    if (const auto *meta = std::get_if<onebot::MetaEvent>(&event)) {
        if (meta->meta_event_type == "lifecycle") log::info("onebot lifecycle: {}", meta->sub_type);
        return;
    }
    if (const auto *notice = std::get_if<onebot::NoticeEvent>(&event)) {
        if (session) this->notice(*notice);
        return;
    }
    // Until get_login_info answers, lilia does not know its own id.
    const auto *message = std::get_if<onebot::MessageEvent>(&event);
    if (!message || !session) return;
    // Every group may teach her how people talk; only allowed chats go further.
    if (learner) learner->observe(*message, self.user_id);
    if (stickers) stickers->observe(*message, self.user_id);
    if (const auto chat = ingest(*message)) wake(*chat);
}

void Responder::wake(const store::ChatKey &chat) {
    auto &state = chats[chat];
    if (state.busy) return; // the running worker looks again after its turn
    state.busy = true;
    spawn(turn_worker(this, chat));
}

} // namespace lilia::chat
