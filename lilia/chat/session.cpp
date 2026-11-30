#include "session.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <optional>
#include <set>
#include <variant>

#include <lilia/json.h>
#include <lilia/log.h>
#include <lilia/text.h>

namespace lilia::chat {

namespace {

std::string render_tail(const TurnTail &tail, const ChatInfo &info) {
    // Without it, notes right after her own last line read as part of it
    // ("#42 末尾混入了系统的记忆摘要", replays of 2026-10-12).
    std::string text = "——以上是聊天记录；下面是给你的参考，不是群里的消息——\n";
    usize previous_size = 0;
    const auto section_size = [&] {
        const auto size = text.size() - previous_size;
        previous_size = text.size();
        return size;
    };
    const auto boundary = section_size();
    if (tail.first_new_row > 0) text += std::format("#{} 起是新消息。\n", tail.first_new_row);
    const auto first_new_row = section_size();
    for (const auto &fact : tail.facts) text += fact + "\n";
    const auto facts = section_size();
    if (!tail.presence.empty()) text += tail.presence + "\n";
    const auto presence = section_size();
    if (!tail.rhythm.empty()) {
        text += tail.rhythm;
        if (!text.ends_with('\n')) text += '\n';
    }
    const auto rhythm = section_size();
    if (!tail.reminders.empty())
        text += "\n你定好的提醒（到时间会叫你；不需要了可以用 call_tool 的 cancel_reminder 取消）：\n" + tail.reminders;
    const auto reminders = section_size();
    if (!tail.people_brief.empty()) {
        text += "\n" + tail.people_brief;
        if (!text.ends_with('\n')) text += '\n';
    }
    const auto people_brief = section_size();
    if (!tail.caller_hint.empty()) text += "\n" + tail.caller_hint + "\n";
    const auto caller_hint = section_size();
    if (!tail.self_brief.empty()) {
        text += "\n" + tail.self_brief;
        if (!text.ends_with('\n')) text += '\n';
    }
    const auto self_brief = section_size();
    if (!tail.self_hint.empty()) text += "\n" + tail.self_hint + "\n";
    const auto self_hint = section_size();
    if (!tail.jargon.empty()) text += "\n" + tail.jargon + "\n";
    const auto jargon = section_size();
    if (!tail.recall_hint.empty()) text += "\n" + tail.recall_hint + "\n";
    const auto recall = section_size();
    if (!tail.expressions.empty()) text += "\n" + tail.expressions + "\n";
    const auto expressions = section_size();
    if (!tail.stickers.empty()) text += "\n" + tail.stickers + "\n";
    const auto stickers = section_size();
    if (!text.empty() && !text.ends_with('\n')) text += '\n';
    text += clock_line(tail.now, tail.utc_offset_minutes);
    const auto clock = section_size();
    log::info("{}:{} tail bytes: boundary={} first-new-row={} facts={} presence={} rhythm={} reminders={} people_brief={} "
              "caller_hint={} self_brief={} self_hint={} jargon={} recall={} expressions={} stickers={} clock={} total={}",
              info.chat.type, info.chat.id, boundary, first_new_row, facts, presence, rhythm, reminders, people_brief, caller_hint,
              self_brief, self_hint, jargon, recall, expressions, stickers, clock, text.size());
    return text;
}

} // namespace

std::string session_line(const store::StoredMessage &message, i32 utc_offset_minutes, const LineEdges *edges) {
    if (!edges || is_notice(message)) return std::format("#{} {}\n", message.row_id, render_line(message, utc_offset_minutes));
    // "[21:05] 小明(20001): " with the addressee after the speaker.
    auto bare = message;
    bare.text.clear();
    auto speaker = render_line(bare, utc_offset_minutes);
    if (speaker.ends_with(": ")) speaker.resize(speaker.size() - 2);
    return std::format("#{} {}{}: {}\n", message.row_id, speaker, edge_label(*edges), text_with_quote(message, *edges));
}

provider::History render_session(std::string_view prompt, const ChatInfo &info, const std::vector<store::StoredMessage> &rows,
                                 const std::deque<TurnRecord> &records, const TurnTail &tail, const std::vector<LineEdges> &edges,
                                 std::string_view earlier, const Pictures &pictures) {
    const auto line = [&](usize index) {
        return session_line(rows[index], tail.utc_offset_minutes, index < edges.size() ? &edges[index] : nullptr);
    };
    provider::History history;
    provider::append_system(history, std::string(prompt));

    provider::Item user{.role = provider::Role::USER};
    std::string lines = chat_place(info) + "\n\n";
    if (!earlier.empty())
        lines += std::format("更早的聊天（已经不在下面的记录里，这是最近几段的摘要；再早的要用 call_tool 调 search_history 查）：\n{}\n",
                             earlier);
    lines += "聊天记录（行首是消息编号）：\n";
    const auto flush_lines = [&] {
        if (lines.empty()) return;
        user.parts.push_back(provider::TextPart{.text = std::exchange(lines, {})});
    };
    const auto flush_user = [&] {
        flush_lines();
        if (!user.parts.empty()) history.push_back(std::exchange(user, provider::Item{.role = provider::Role::USER}));
    };

    usize next = 0;
    // A row's pictures come right before its line, so the part that ends the
    // cached prefix is always text.
    bool previous_self = false;
    const auto add_row = [&] {
        if (const auto found = pictures.find(rows[next].row_id); found != pictures.end()) {
            previous_self = false;
            flush_lines();
            for (usize i = 0; i < found->second.parts.size(); ++i) {
                if (i < found->second.notes.size() && !found->second.notes[i].empty())
                    user.parts.push_back(provider::TextPart{.text = found->second.notes[i]});
                user.parts.push_back(found->second.parts[i]);
            }
        }
        if (previous_self && rows[next].from_self && !lines.empty() && lines.back() == '\n') {
            lines.pop_back();
            // Keep each bubble's id and quote/addressee metadata addressable.
            const auto *edge = next < edges.size() ? &edges[next] : nullptr;
            lines += std::format(" #{}{} {}\n", rows[next].row_id, edge ? edge_label(*edge) : std::string(),
                                 edge ? text_with_quote(rows[next], *edge) : rows[next].text);
        } else {
            lines += line(next);
        }
        previous_self = rows[next++].from_self;
    };
    for (const auto &record : records) {
        while (next < rows.size() && rows[next].row_id <= record.after_row) add_row();
        flush_user();
        previous_self = false;
        for (const auto &item : record.output) provider::append_output_item(history, item);
        // The results first: Anthropic wants them right after the calls.
        for (const auto &outcome : record.outcomes) user.parts.push_back(outcome);
        for (const auto &part : record.extra) user.parts.push_back(part);
    }
    while (next < rows.size()) add_row();
    flush_lines();
    // Everything so far is the stable part; the tail changes every round.
    for (auto it = user.parts.rbegin(); it != user.parts.rend(); ++it) {
        if (auto *text = std::get_if<provider::TextPart>(&*it)) {
            if (!trim(text->text).empty()) {
                text->cache = true;
                break;
            }
        } else if (auto *outcome = std::get_if<ToolOutcome>(&*it)) {
            outcome->cache = true;
            break;
        }
    }
    user.parts.push_back(provider::TextPart{.text = render_tail(tail, info)});
    history.push_back(std::move(user));
    return history;
}

void trim_records(std::deque<TurnRecord> &records, i64 anchor_row, usize keep_cycles) {
    std::erase_if(records, [&](const TurnRecord &record) { return record.after_row <= anchor_row; });
    std::set<u64> cycles;
    for (const auto &record : records) cycles.insert(record.cycle);
    while (cycles.size() > keep_cycles) cycles.erase(cycles.begin());
    std::erase_if(records, [&](const TurnRecord &record) { return !cycles.contains(record.cycle); });
}

std::string render_rounds(const std::deque<TurnRecord> &records, i64 through_row) {
    constexpr usize k_analysis_bytes = 300;
    constexpr usize k_result_bytes = 120;
    std::string out;
    for (const auto &record : records) {
        if (record.after_row > through_row) continue;
        std::string analysis;
        for (const auto &item : record.output) {
            if (const auto *message = std::get_if<provider::AssistantMessageItem>(&item)) {
                for (const auto &part : message->parts) analysis += part.text;
            }
        }
        std::string results;
        for (const auto &outcome : record.outcomes) {
            results += (results.empty() ? "" : "；") + bounded_utf8(trim(outcome.receipt), k_result_bytes);
        }
        if (trim(analysis).empty() && results.empty()) continue;
        out += std::format("- 看到 #{} 时：{}{}{}\n", record.after_row, bounded_utf8(trim(analysis), k_analysis_bytes),
                           results.empty() ? "" : " → ", results);
    }
    return out;
}

std::deque<TurnRecord> restore_records(const std::vector<store::PlannerTurn> &turns, const std::vector<store::StoredMessage> &rows,
                                       i64 anchor_row) {
    std::deque<TurnRecord> records;
    std::string calls;
    std::string analysis;
    const auto close = [&] {
        if (records.empty()) return;
        std::string text = analysis;
        if (!calls.empty()) text += std::format("{}（重启前的记录。当时：{}）", text.empty() ? "" : "\n", calls);
        if (!text.empty()) records.back().output.push_back(provider::AssistantMessageItem{.parts = {{.text = std::move(text)}}});
        if (records.back().output.empty()) records.pop_back();
        calls.clear();
        analysis.clear();
    };
    u64 last_cycle = 0;
    i64 last_round = -1;
    u64 cycle = 0;
    for (const auto &turn : turns) {
        if (turn.tool == "gate_silent" || turn.tool == "gate_react" || turn.tool == "gate_repeat") continue;
        if (turn.shown_row <= anchor_row || rows.empty() || turn.shown_row > rows.back().row_id) continue;
        if (records.empty() || turn.cycle != last_cycle || turn.round != last_round) {
            close();
            if (records.empty() || turn.cycle != last_cycle) ++cycle;
            records.push_back({.after_row = turn.shown_row, .cycle = cycle});
            analysis = turn.analysis;
            last_cycle = turn.cycle;
            last_round = turn.round;
        }
        if (turn.tool.empty()) continue;
        std::string call = turn.tool;
        if (const auto target = std::ranges::find(rows, turn.target_message_id, &store::StoredMessage::message_id);
            turn.target_message_id != 0 && target != rows.end()) {
            call += std::format(" #{}", target->row_id);
        }
        if (!turn.argument.empty()) call += std::format("（{}）", turn.argument);
        if (turn.tool == "stay_silent" && !turn.reason.empty()) call += std::format("（{}）", turn.reason);
        calls += (calls.empty() ? "" : "、") + call;
    }
    close();
    return records;
}

std::string render_reminders(const std::vector<store::Reminder> &reminders, i32 utc_offset_minutes) {
    std::string out;
    for (const auto &reminder : reminders) {
        out += std::format("r{} {}「{}」\n", reminder.id, format_local_time(reminder.due, utc_offset_minutes).substr(5), reminder.note);
    }
    return out;
}

} // namespace lilia::chat
