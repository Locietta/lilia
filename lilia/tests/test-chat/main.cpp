#include <cstdio>
#include <deque>
#include <format>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <lighter/async/io/loop.h>

#include <lilia/chat/addressee.h>
#include <lilia/chat/context.h>
#include <lilia/chat/delivery.h>
#include <lilia/chat/flow.h>
#include <lilia/chat/session.h>
#include <lilia/chat/trigger.h>
#include <lilia/chat/typos.h>
#include <lilia/learn/segment.h>
#include <lilia/memory/memory.h>
#include <lilia/onebot/message.h>
#include <lilia/retrieval/retriever.h>
#include <lilia/tests/support/fake_ws_peer.h>

namespace {

using namespace lilia;
using lilia::test::require;

constexpr i64 k_self = 10001;
constexpr i64 k_group = 555;

onebot::MessageEvent group_message(onebot::Message message, i64 user = 20002) {
    return {
        .message_type = "group",
        .message_id = 1,
        .user_id = user,
        .group_id = k_group,
        .sender = {.user_id = user, .nickname = "魔王"},
        .message = std::move(message),
    };
}

void test_triggers() {
    ChatConfig config{.groups = {k_group}, .private_users = {30003}, .aliases = {"Lilia", "莉莉娅"}};

    using onebot::at_segment;
    using onebot::text_segment;
    using chat::TriggerReason;

    require(chat::classify(group_message({at_segment(k_self), text_segment(" hi")}), k_self, false, config) == TriggerReason::MENTION,
            "mention");
    require(chat::classify(group_message({text_segment("lilia 在吗")}), k_self, false, config) == TriggerReason::ALIAS,
            "ASCII aliases match case-insensitively");
    require(chat::classify(group_message({text_segment("问问莉莉娅")}), k_self, false, config) == TriggerReason::ALIAS, "CJK alias");
    require(chat::classify(group_message({text_segment("lilia在吗")}), k_self, false, config) == TriggerReason::ALIAS &&
                chat::classify(group_message({text_segment("是 lilia.")}), k_self, false, config) == TriggerReason::ALIAS,
            "an ASCII alias next to CJK or punctuation");
    require(chat::classify(group_message({text_segment("Ophilia 好强")}), k_self, false, config) == TriggerReason::NONE,
            "not inside a longer word");
    require(chat::classify(group_message({text_segment("看 https://github.com/Locietta/lilia 这个")}), k_self, false, config) ==
                TriggerReason::NONE,
            "not inside a link");
    require(chat::classify(group_message({text_segment("随便聊聊")}), k_self, true, config) == TriggerReason::REPLY, "reply to self");
    require(chat::classify(group_message({text_segment("随便聊聊")}), k_self, false, config) == TriggerReason::NONE, "plain chatter");
    require(chat::classify(group_message({at_segment(k_self)}, k_self), k_self, false, config) == TriggerReason::NONE,
            "own messages never trigger");

    auto other_group = group_message({at_segment(k_self)});
    other_group.group_id = 999;
    require(!chat::chat_allowed(other_group, config), "unlisted groups are not allowed");
    require(chat::classify(other_group, k_self, false, config) == TriggerReason::NONE, "unlisted groups never trigger");

    onebot::MessageEvent dm{.message_type = "private", .user_id = 30003, .message = {text_segment("hello")}};
    require(chat::classify(dm, k_self, false, config) == TriggerReason::PRIVATE, "allowed private chat");
    dm.user_id = 40004;
    require(chat::classify(dm, k_self, false, config) == TriggerReason::NONE, "unlisted private chat");

    config.ignore_groups = {12345};
    require(chat::chat_stored(group_message({text_segment("hi")}), config), "allowed group is stored");
    auto unallowed_msg = group_message({text_segment("hi")});
    unallowed_msg.group_id = 999;
    require(chat::chat_stored(unallowed_msg, config), "unallowed non-ignored group is stored");
    auto ignored_msg = group_message({text_segment("hi")});
    ignored_msg.group_id = 12345;
    require(!chat::chat_stored(ignored_msg, config), "ignored group is not stored");
    require(chat::chat_stored(dm, config), "private message is always stored");

    std::string_view arguments;
    require(chat::parse_admin_command("  /lilia status ", arguments) && arguments == "status", "admin command");
    require(chat::parse_admin_command("/lilia", arguments) && arguments.empty(), "bare admin command");
    require(!chat::parse_admin_command("/liliastatus", arguments), "prefix must be a whole word");
}

store::StoredMessage stored(i64 id, i64 time, std::string name, std::string text, bool self = false) {
    return {.chat = {.type = "group", .id = k_group},
            .message_id = id,
            .sender_id = self ? k_self : 20000 + id,
            .sender_name = std::move(name),
            .time = time,
            .text = std::move(text),
            .from_self = self};
}

std::string text_of(const provider::Item &item) {
    std::string out;
    for (const auto &part : item.parts) {
        if (const auto *text = std::get_if<provider::TextPart>(&part)) out += text->text;
    }
    return out;
}

std::string cached_text(const provider::History &history) {
    for (const auto &item : history) {
        for (const auto &part : item.parts) {
            if (const auto *text = std::get_if<provider::TextPart>(&part); text && text->cache) return text->text;
        }
    }
    return {};
}

chat::ChatInfo group_info() {
    return {.chat = {.type = "group", .id = k_group}, .chat_name = "测试群", .name = "莉莉娅", .self_name = "闭锁"};
}

provider::ToolCallItem tool_call(std::string name, std::string json) {
    provider::ToolCallItem item{.call = {.id = "toolu_1", .name = std::move(name)}};
    require(!glz::read_json(item.call.input, json), "test tool input must parse");
    return item;
}

/// A stored message as the planner's history shows it: row ids number the
/// lines; QQ's message ids differ from them.
store::StoredMessage row(i64 id, i64 time, std::string name, std::string text, bool self = false) {
    auto message = stored(id, time, std::move(name), std::move(text), self);
    message.message_id = id * 10;
    message.row_id = id;
    return message;
}

const provider::TextPart &text_part(const provider::Part &part) { return std::get<provider::TextPart>(part); }

void test_addressee() {
    using provider::OutputItem;
    const i64 t = 1'791'032'700;
    const auto line = [&](i64 id, i64 sender, std::string name, std::string text, std::string segments, bool self = false) {
        auto message = row(id, t + id, std::move(name), std::move(text), self);
        message.sender_id = self ? k_self : sender;
        message.segments_json = std::move(segments);
        return message;
    };
    std::vector<store::StoredMessage> rows{
        line(1, 20001, "小明", "打吗", R"([{"type":"text","data":{"text":"打吗"}}])"),
        line(2, 20002, "小红", "[回复 小明: 打吗] 打", R"([{"type":"reply","data":{"id":"10"}},{"type":"text","data":{"text":"打"}}])"),
        line(3, 20001, "小明", "@莉莉娅 你呢",
             R"([{"type":"at","data":{"qq":"10001","name":"莉莉娅"}},{"type":"text","data":{"text":" 你呢"}}])"),
        line(4, 0, "闭锁", "我也打", R"([{"type":"reply","data":{"id":"30"}},{"type":"text","data":{"text":"我也打"}}])", true),
        line(5, 20002, "小红", "@老王 你来吗", R"([{"type":"at","data":{"qq":"20003"}},{"type":"text","data":{"text":" 你来吗"}}])"),
        line(6, 20003, "老王", "@全体成员 开黑", R"([{"type":"at","data":{"qq":"all"}},{"type":"text","data":{"text":" 开黑"}}])"),
        line(7, 20001, "小明", "莉莉娅昨天说过 https://lilia.example",
             R"([{"type":"text","data":{"text":"莉莉娅昨天说过 https://lilia.example"}}])"),
        line(8, 20001, "小明", "[回复 闭锁: 我也打] 好", R"([{"type":"reply","data":{"id":"40"}},{"type":"text","data":{"text":"好"}}])"),
    };
    const auto lookup = [&](i64 id) -> std::optional<store::StoredMessage> {
        const auto it = std::ranges::find(rows, id, &store::StoredMessage::message_id);
        return it == rows.end() ? std::nullopt : std::optional<store::StoredMessage>(*it);
    };
    const auto name_of = [](i64 user) { return user == 20003 ? std::string("老王") : std::to_string(user); };
    std::vector<chat::LineEdges> edges;
    for (const auto &message : rows) edges.push_back(chat::line_edges(message, k_self, "闭锁", {"莉莉娅", "lilia"}, lookup, name_of));
    require(edges[0].to.empty() && !edges[0].to_her && chat::edge_label(edges[0]).empty(), "a plain line points at no one");
    require(edges[1].quoted_row == 1 && edges[1].to == std::vector<std::string>{"小明"} && chat::edge_label(edges[1]) == "→小明" &&
                chat::text_with_quote(rows[1], edges[1]) == "[回复 #1 小明: 打吗] 打",
            "a quote points at whoever said it, and shows its row");
    require(edges[2].to_her && chat::edge_label(edges[2]) == "→她", "an @ of her");
    require(edges[3].quoted_row == 3 && edges[3].to == std::vector<std::string>{"小明"} && !edges[3].to_her &&
                chat::text_with_quote(rows[3], edges[3]) == "[回复 #3 小明: @莉莉娅 你呢] 我也打",
            "her own quote is restored for the planner");
    require(edges[4].to == std::vector<std::string>{"老王"}, "an @ without a name is named");
    require(edges[5].to_all && chat::edge_label(edges[5]) == "→全体", "@全体成员");
    require(edges[6].names_her && !edges[6].to_her && edges[6].to.empty(), "her name in the text; an alias in a link does not count");
    require(edges[7].to_her && edges[7].quoted_row == 4, "a quote of her line is to her");

    const auto session = chat::session_line(rows[1], 480, &edges[1]);
    require(session.contains("小红(20002)→小明: [回复 #1 小明: 打吗] 打\n"), "the planner line: " + session);
    require(chat::session_line(rows[0], 480, &edges[0]) == chat::session_line(rows[0], 480), "a line without edges reads as before");

    const auto reply =
        chat::parse_plan({OutputItem(tool_call("reply", R"({"target":"#2","to_her":"no","style":"short","intent":"插一句"})"))}, rows);
    require(reply.reply && reply.to_her == "no", "the planner says whether the line was to her");
    require(chat::parse_plan({OutputItem(tool_call("reply", R"({"target":"#2","to_her":"group","style":"short","intent":"x"})"))}, rows)
                    .to_her == "group",
            "or to everyone");
    require(chat::parse_plan({OutputItem(tool_call("reply", R"({"target":"#2","to_her":"maybe","style":"short","intent":"x"})"))}, rows)
                .to_her.empty(),
            "an unknown reading is dropped");
    require(chat::parse_plan({OutputItem(tool_call("reply", R"({"target":"#2","style":"short","intent":"x","picture":" 一只猫 "})"))}, rows)
                        .picture == "一只猫" &&
                reply.picture.empty(),
            "what the picture shows, in the planner's words");
}
void test_planner() {
    using provider::OutputItem;
    const i64 t = 1'791'032'700;
    const auto info = group_info();
    std::vector<store::StoredMessage> rows{row(101, t - 300, "a", "早"), row(102, t - 180, "闭锁", "我在", true),
                                           row(103, t - 60, "c", "有人看新番吗")};

    // A first look: the place and the lines, then what is new, the time last.
    auto history = chat::render_session("PLANNER", info, rows, {},
                                        {.first_new_row = 103, .facts = {"#103 是叫她的（@ 了她或者回复了她的消息）。"}, .now = t});
    require(history.size() == 2 && text_of(history[0]) == "PLANNER", "the planner prompt, then one user message");
    const auto &parts = history[1].parts;
    require(parts.size() == 2 && text_part(parts[0]).cache && !text_part(parts[1]).cache, "the lines end a cached prefix");
    const auto log = text_part(parts[0]).text;
    require(log.starts_with("这是 QQ 群「测试群」") && log.contains("#103 [21:04] c(20103): 有人看新番吗\n") &&
                log.contains("#102 [21:02] 闭锁(她自己): 我在") && !log.contains("2026-10-03"),
            "lines are numbered by row; hers are marked; no time in the cached part: " + log);
    const auto tail = text_part(parts[1]).text;
    require(tail.starts_with("——以上是聊天记录") && tail.contains("\n#103 起是新消息") && tail.contains("#103 是叫她的") &&
                tail.ends_with("现在是 2026-10-03 21:05（UTC+8）。"),
            "the tail: " + tail);

    // A round stays: its analysis and call, then its result opens the next
    // user message, followed by the lines that came after it.
    std::deque<chat::PlannerRecord> records;
    records.push_back({.after_row = 103,
                       .cycle = 1,
                       .output = {OutputItem(provider::AssistantMessageItem{.parts = {{.text = "c 在问新番，她在追，可以接一句"}}}),
                                  OutputItem(tool_call("reply", R"({"target":"#103","style":"short","intent":"说在追"})"))},
                       .outcomes = {{.call_id = "toolu_1", .receipt = "她回复了 #103。"}}});
    rows.push_back(row(104, t, "闭锁", "在追", true));
    rows.push_back(row(105, t + 10, "c", "哪部"));
    history = chat::render_session("PLANNER", info, rows, records, {.now = t + 20});
    using provider::Role;
    require(history.size() == 5 && history[2].role == Role::ASSISTANT && history[3].role == Role::ASSISTANT,
            "system, the lines, the analysis, the call, then a user message");
    require(text_part(history[1].parts[0]).text == log, "the earlier lines are unchanged: the cached prefix holds");
    require(text_of(history[2]) == "c 在问新番，她在追，可以接一句", "the planner sees what it thought");
    const auto &next = history[4].parts;
    require(next.size() == 3 && std::holds_alternative<ToolOutcome>(next[0]) && std::get<ToolOutcome>(next[0]).receipt == "她回复了 #103。",
            "the result comes first, right after the call");
    require(text_part(next[1]).text.contains("#105 [21:05] c(20105): 哪部") && text_part(next[1]).cache, "then the lines after it");
    require(text_part(next[2]).text.starts_with("——以上是聊天记录") && text_part(next[2]).text.contains("现在是"),
            "and the tail, set apart from the lines");

    // What scrolled out of the window leads the log, inside the cached part.
    const auto summarised = chat::render_session("PLANNER", info, rows, {}, {.now = t + 20}, {}, "[10-03 19:00 至 20:10] a 说周六去成都\n");
    const auto head = text_part(summarised[1].parts[0]).text;
    require(head.contains("更早的聊天") && head.find("a 说周六去成都") < head.find("聊天记录（行首是消息编号）") &&
                text_part(summarised[1].parts[0]).cache,
            "earlier summaries come before the lines: " + head);

    // A row's pictures come right before its line; the stable part still ends in text.
    const chat::Pictures pictures{{105, {provider::ImagePart{.media_type = "image/png", .data = "UE5H"}}}};
    const auto shown = chat::render_session("PLANNER", info, rows, {}, {.now = t + 20}, {}, {}, pictures);
    const auto &shown_parts = shown.back().parts;
    const auto picture =
        std::ranges::find_if(shown_parts, [](const auto &part) { return std::holds_alternative<provider::ImagePart>(part); });
    require(picture != shown_parts.end() && picture + 1 != shown_parts.end() && text_part(*(picture + 1)).text.starts_with("#105 ") &&
                text_part(*(picture - 1)).text.ends_with("在追\n") && text_part(shown_parts[shown_parts.size() - 2]).cache,
            "the picture sits before its line, the cached part ends in text");

    // What she thought and did about the lines a trim drops goes to their summary.
    require(chat::render_rounds(records, 103) == "- 看到 #103 时：c 在问新番，她在追，可以接一句 → 她回复了 #103。\n" &&
                chat::render_rounds(records, 102).empty(),
            "her rounds about the dropped lines, for the summary");

    // After a restart her logged rounds about the shown lines come back.
    const std::vector<store::PlannerTurn> logged{
        {.cycle = 40, .round = 0, .shown_row = 101, .tool = "stay_silent", .analysis = "太早了", .reason = "闲聊"},
        {.cycle = 41, .round = 0, .shown_row = 103, .tool = "reply", .target_message_id = 1030, .analysis = "c 在问新番"},
        {.cycle = 41, .round = 0, .shown_row = 103, .tool = "find_sticker", .argument = "好耶", .analysis = "c 在问新番"},
        {.cycle = 41, .round = 1, .shown_row = 104, .tool = "stay_silent", .analysis = "说完了", .reason = "等他回"},
        {.cycle = 42, .round = 0, .shown_row = 105, .analysis = "不用接"},
        {.cycle = 43, .round = 0, .shown_row = 900, .tool = "reply", .analysis = "后来的事"},
    };
    const auto restored = chat::restore_records(logged, rows, 102);
    const auto restored_text = [&](usize i) {
        const auto *message = std::get_if<provider::AssistantMessageItem>(&restored[i].output.front());
        return message ? message->parts.front().text : std::string();
    };
    require(restored.size() == 3 && restored[0].after_row == 103 && restored[0].cycle == 1 && restored[1].cycle == 1 &&
                restored[2].cycle == 2,
            "rounds after the anchor and up to the newest line, one turn after another");
    require(restored_text(0) == "c 在问新番\n（重启前的记录。当时：reply #103、find_sticker（好耶））" &&
                restored_text(1) == "说完了\n（重启前的记录。当时：stay_silent（等他回））" && restored_text(2) == "不用接" &&
                restored[0].outcomes.empty(),
            "each its analysis with what it did, no calls: " + restored_text(0));

    // At a trim, rounds about lines no longer shown go; older turns keep their
    // calls and results but not their analyses.
    auto trimmed = records;
    chat::trim_records(trimmed, 103, 6);
    require(trimmed.empty(), "a round before the anchor goes");
    for (u64 cycle = 2; cycle <= 4; ++cycle) {
        auto later = records.front();
        later.after_row = 105;
        later.cycle = cycle;
        records.push_back(later);
    }
    chat::trim_records(records, 104, 2);
    require(records.size() == 3 && records[0].cycle == 2 && records[0].output.size() == 1 && records[2].output.size() == 2,
            "old analyses are folded, the newest turns keep theirs");

    // Targets are row numbers.
    const auto repeated = chat::parse_plan({OutputItem(tool_call("repeat", R"({"target":"#103"})"))}, rows);
    require(repeated.repeat && !repeated.reply && repeated.target == 1030, "repeat a message");
    const auto looked = chat::parse_plan({OutputItem(tool_call("look_up_person", R"({"target":"#103"})"))}, rows);
    require(!looked.reply && looked.target == 1030, "look up whoever wrote a message");
    const auto reply = chat::parse_plan(
        {OutputItem(tool_call("reply", R"({"target":"#105 c: 哪部","quote":true,"style":"normal","intent":"说是哪部"})"))}, rows);
    require(reply.reply && reply.target == 1050 && reply.quote && reply.style == chat::ReplyStyle::NORMAL && reply.intent == "说是哪部",
            "reply arguments are read; a target with trailing text still parses");
    const auto silent = chat::parse_plan({OutputItem(tool_call("stay_silent", R"({"reason":"和她无关"})"))}, rows);
    require(!silent.reply && silent.reason == "和她无关", "stay_silent carries its reason");
    require(!chat::parse_plan({OutputItem(tool_call("reply", R"({"target":"#3","style":"short","intent":"x"})"))}, rows).reply,
            "a number that is not shown is no target");
    require(!chat::parse_plan({OutputItem(provider::AssistantMessageItem{.parts = {{.text = "算了"}}})}, rows).reply,
            "an analysis without a call is silence");
    const auto waiting = chat::parse_plan({OutputItem(tool_call("wait", R"({"seconds":12,"reason":"他还在打字"})"))}, rows);
    require(!waiting.reply && waiting.wait == 12 && waiting.reason == "他还在打字", "wait carries seconds and reason");
    require(chat::parse_plan({OutputItem(tool_call("wait", R"({"seconds":"600"})"))}, rows).wait == 60 &&
                chat::parse_plan({OutputItem(tool_call("wait", R"({"seconds":"5秒"})"))}, rows).wait == 5,
            "waits are capped at a minute; a number leading a string counts");
    const auto unsaid = chat::parse_call(tool_call("wait", R"({"seconds":"一会儿"})").call, rows);
    require(!unsaid && unsaid.error().contains("没说等多少秒"), "a wait without seconds is sent back, not guessed");
    const auto unshown = chat::parse_call(tool_call("repeat", R"({"target":"#3"})").call, rows);
    require(!unshown && unshown.error() == "没找到这个编号的消息，没有发。", "so is a target that is not shown");
    const auto sticker = chat::parse_plan({OutputItem(tool_call("send_sticker", R"({"sticker":"s12"})"))}, rows);
    require(!sticker.reply && sticker.sticker == "s12", "a sticker by its number");

    // The tools never change between rounds; what is offered follows the chat.
    // inspect_self is a zero-argument tool offered before set_reminder.
    const auto names = [](const std::vector<provider::ToolDefinition> &tools) {
        std::vector<std::string> out;
        for (const auto &tool : tools) out.push_back(tool.name);
        return out;
    };
    const auto expect_self_before_reminder = [](std::vector<std::string> offered) {
        const auto self = std::ranges::find(offered, std::string("inspect_self"));
        const auto reminder = std::ranges::find(offered, std::string("set_reminder"));
        require(self != offered.end() && reminder != offered.end() && self < reminder, "inspect_self comes before set_reminder");
        std::erase(offered, std::string("inspect_self"));
        return offered;
    };
    require(expect_self_before_reminder(names(chat::planner_tools({}))) ==
                std::vector<std::string>{"reply", "repeat", "wait", "set_reminder", "cancel_reminder", "stay_silent"},
            "reply, repeat, wait, reminders, stay_silent, plus inspect_self");
    require(expect_self_before_reminder(
                names(chat::planner_tools({.memory = true, .people = true, .web = true, .stickers = true, .poke = true}))) ==
                std::vector<std::string>{"reply", "find_sticker", "send_sticker", "repeat", "wait", "poke", "search_history",
                                         "look_up_person", "search_web", "set_reminder", "cancel_reminder", "stay_silent"},
            "with stickers, pokes, memory, people and the web, plus inspect_self");
    const auto zero_tools = chat::planner_tools({});
    const auto self_it = std::ranges::find(zero_tools, std::string("inspect_self"), &provider::ToolDefinition::name);
    require(self_it != zero_tools.end() && self_it->input_schema.required.empty() && self_it->input_schema.properties.empty() &&
                !self_it->description.empty(),
            "inspect_self takes no arguments");
    const auto reply_schema = [](const chat::PlannerToolSet &set) { return chat::planner_tools(set).front().input_schema.required; };
    require(std::ranges::contains(reply_schema({.writes = true}), std::string("text")) &&
                !std::ranges::contains(reply_schema({.writes = true}), std::string("intent")) &&
                std::ranges::contains(reply_schema({}), std::string("intent")),
            "a planner that writes gives the text, else an intent");
    auto notice_line = stored(-5, t, std::string(chat::k_notice_sender), "小明戳了戳闭锁");
    notice_line.sender_id = 0;
    require(chat::is_notice(notice_line) && chat::render_line(notice_line, 480) == "[21:05] （群通知）小明戳了戳闭锁", "notice lines");
    auto reminder_line = stored(-6, t, std::string(chat::k_reminder_sender), "她 20:55 定的提醒到了：喊大家");
    reminder_line.sender_id = 0;
    require(chat::is_notice(reminder_line) && chat::render_line(reminder_line, 480) == "[21:05] （提醒）她 20:55 定的提醒到了：喊大家",
            "reminder lines are notices of their own kind");

    // Her text, and reminders.
    const auto written =
        chat::parse_plan({OutputItem(tool_call("reply", R"({"target":"#105","style":"short","to_her":"called","text":" 在的 "})"))}, rows);
    require(written.reply && written.text == "在的" && written.intent.empty(), "the text she says is read, trimmed");
    const auto reminder = chat::parse_call(tool_call("set_reminder", R"({"minutes":10,"note":"喊大家上线"})").call, rows);
    require(reminder && reminder->minutes == 10 && reminder->note == "喊大家上线", "a reminder in minutes, with what for");
    require(chat::parse_call(tool_call("set_reminder", R"({"minutes":"30分钟","note":"x"})").call, rows)->minutes == 30,
            "minutes leading a string count");
    const auto too_late = chat::parse_call(tool_call("set_reminder", R"({"minutes":2000,"note":"x"})").call, rows);
    const auto no_note = chat::parse_call(tool_call("set_reminder", R"({"minutes":5,"note":" "})").call, rows);
    require(!too_late && too_late.error().contains("1440") && !no_note && no_note.error().contains("note"),
            "past a day, or without a note, it is sent back");
    require(chat::parse_reminder("r12") == 12 && chat::parse_reminder(" 7 ") == 7 && !chat::parse_reminder("r") &&
                !chat::parse_reminder("r3x") && !chat::parse_reminder("0"),
            "reminder numbers");
    const std::vector<store::Reminder> pending{{.id = 3, .due = t + 300, .note = "喊大家"}};
    require(chat::render_reminders(pending, 480) == "r3 10-03 21:10「喊大家」\n", chat::render_reminders(pending, 480));

    // Quotes become part of the text.
    const auto quoted = stored(7, t, "小明", "[回复 小红: 早] 今晚打不打 apex 啊大家都来吗来的扣1");
    require(chat::quote_prefix(&quoted, "闭锁") == "[回复 小明: 今晚打不打 apex 啊大家都来吗来的扣…] ",
            chat::quote_prefix(&quoted, "闭锁"));
    require(chat::quote_prefix(nullptr, "闭锁") == "[回复] ", "an unknown quote");
    require(chat::without_quote(quoted.text) == "今晚打不打 apex 啊大家都来吗来的扣1" && chat::without_quote("[回复] ?") == "?" &&
                chat::without_quote("没引用") == "没引用",
            "what the sender wrote");
    const auto hers = stored(8, t, "lilia", "在的", true);
    require(chat::quote_prefix(&hers, "闭锁") == "[回复 闭锁: 在的] ", "her own line under her name here");

    // 复读 chains: the same short text from different people in a row.
    std::vector<store::StoredMessage> chain{stored(1, t, "a", "前面的"), stored(2, t, "b", "6"), stored(3, t, "c", "6")};
    require(chat::repeat_chain(chain) && chat::repeat_chain(chain)->people == 2 && chat::repeat_chain(chain)->text == "6",
            "two people repeating");
    chain.push_back(stored(4, t, "c", "6"));
    chain.back().sender_id = chain[2].sender_id; // c again
    require(chat::repeat_chain(chain)->people == 2, "people, not messages");
    chain.push_back(stored(5, t, "闭锁", "6", true));
    require(!chat::repeat_chain(chain), "her own line ends it");
    chain.push_back(stored(6, t, "d", "6"));
    require(!chat::repeat_chain(chain), "she already joined this chain");
    require(chat::repeatable("6") && chat::repeatable("我超 原") && !chat::repeatable("[图片]") && !chat::repeatable("@莉莉娅 在吗") &&
                !chat::repeatable(std::string(30, 'a')) && !chat::repeatable("/status"),
            "what can be repeated");
}

void test_writer() {
    const i64 t = 1'791'032'700;
    const auto history = chat::build_writer_history({
        .persona = "PERSONA",
        .rules = "RULES",
        .info = group_info(),
        .recent = {stored(201, t - 300, "闭锁", "早", true), stored(202, t - 240, "b", "第三集作画崩了"), stored(203, t - 200, "c", "确实"),
                   stored(204, t - 180, "闭锁", "崩成ppt了", true), stored(205, t - 60, "b", "莉莉娅你追吗")},
        .target = stored(205, t - 60, "b", "莉莉娅你追吗"),
        .plan = {.reply = true, .target = 205, .style = chat::ReplyStyle::SHORT, .intent = "说在追"},
        .now = t,
        .log_bytes = 10'000,
    });
    using provider::Role;
    require(history.size() == 7, "persona, rules, then user/assistant turns");
    require(history[0].role == Role::SYSTEM && text_of(history[0]) == "PERSONA", "persona is the system prompt");
    require(history[1].role == Role::SYSTEM && text_of(history[1]) == "RULES", "so are the rules, nothing that changes per reply");
    require(history[2].role == Role::USER && text_of(history[2]) == "（更早的聊天记录略）",
            "a log starting with her own line gets a user stub");
    require(history[3].role == Role::ASSISTANT && text_of(history[3]) == "早", "her lines are assistant turns without labels");
    require(history[4].role == Role::USER && text_of(history[4]) == "b: 第三集作画崩了\nc: 确实", "consecutive lines share a turn");
    require(history[5].role == Role::ASSISTANT && text_of(history[5]) == "崩成ppt了", "assistant turn");
    require(history[6].role == Role::USER && history[6].parts.size() == 2, "the last log turn and the note");
    const auto &last_line = std::get<provider::TextPart>(history[6].parts[0]);
    require(last_line.text == "b: 莉莉娅你追吗" && last_line.cache, "the log ends a cached prefix");
    const auto last = std::get<provider::TextPart>(history[6].parts[1]).text;
    require(last.starts_with("这是 QQ 群「测试群」") && last.contains("现在是 2026-10-03 21:05") && last.contains("一两个词") &&
                last.contains("【你要回应b的这条") && last.ends_with("现在，你说："),
            "where, when, the style and the note come last: " + last);
    require(last.find("说在追") != std::string::npos, "the intent reaches the writer");
    require(!last.contains("刚才更早的聊天"), "no window summary, no section for it");
    require(!last.contains("这条里的图"), "no picture, no section for it");
    const auto pictured = chat::build_writer_history({
        .persona = "PERSONA",
        .rules = "RULES",
        .info = group_info(),
        .recent = {stored(205, t - 60, "b", "[图片] 这个怎么样")},
        .target = stored(205, t - 60, "b", "[图片] 这个怎么样"),
        .plan = {.reply = true, .target = 205, .intent = "夸一句", .picture = "一只橘猫趴在键盘上"},
        .now = t,
        .pictures = {provider::ImagePart{.media_type = "image/png", .data = "UE5H"}},
    });
    const auto &tail_parts = pictured.back().parts;
    require(tail_parts.size() == 3 && std::holds_alternative<provider::ImagePart>(tail_parts[1]) &&
                std::get<provider::TextPart>(tail_parts[0]).cache &&
                std::get<provider::TextPart>(tail_parts[2]).text.contains("【这条里的图：一只橘猫趴在键盘上（图也附在上面）】"),
            "the writer gets the planner's description and the picture, after the cached log");
    const auto with_earlier = text_of(chat::build_writer_history({
                                                                     .persona = "PERSONA",
                                                                     .rules = "RULES",
                                                                     .info = group_info(),
                                                                     .recent = {stored(205, t - 60, "b", "莉莉娅你追吗")},
                                                                     .target = stored(205, t - 60, "b", "莉莉娅你追吗"),
                                                                     .plan = {.reply = true, .target = 205, .intent = "说在追"},
                                                                     .now = t,
                                                                     .earlier = "[10-03 20:00 至 20:30] 她说过她不追新番",
                                                                 })
                                          .back());
    require(with_earlier.contains("刚才更早的聊天") && with_earlier.contains("她说过她不追新番"),
            "the writer knows what just scrolled out, to stay consistent");
    require(last.find("旁观者") == std::string::npos, "no analysis, no section for it");

    auto asked = stored(205, t - 60, "b", "莉莉娅你追吗，第三集作画崩成这样");
    asked.row_id = 18'345;
    const auto analysed =
        text_of(chat::build_writer_history(
                    {
                        .persona = "PERSONA",
                        .rules = "RULES",
                        .info = group_info(),
                        .recent = {asked},
                        .target = asked,
                        .plan = {.reply = true, .target = 205, .intent = "接#18345 说在追", .analysis = "她应该接一句，因为#9 早就刷走了"},
                        .now = t,
                        .remembered = "[10-02 21:00 至 22:30 的聊天摘要] b 说周六去成都",
                        .known = {{.name = "b", .facts = "住在杭州"}, {.name = "c", .facts = "在学吉他"}},
                    })
                    .back());
    require(!analysed.contains("她应该") && !analysed.contains("刷走"), "the planner's analysis stays with the planner: " + analysed);
    require(analysed.contains("你想表达的意思：接「b: 莉莉娅你追吗，第三集作画…」说在追"),
            "row numbers in the intent become lines: " + analysed);
    require(analysed.contains("b 说周六去成都") && analysed.contains("关于b的事") && analysed.contains("住在杭州") &&
                analysed.contains("关于c的事") && analysed.contains("在学吉他"),
            "what the turn recalled and looked up reaches the writer as it is: " + analysed);

    const auto long_writer = chat::build_writer_history({
        .persona = "PERSONA",
        .rules = "RULES",
        .info = group_info(),
        .recent = {stored(205, t - 60, "b", "莉莉娅你知道吗")},
        .target = stored(205, t - 60, "b", "莉莉娅你知道吗"),
        .plan = {.reply = true, .target = 205, .style = chat::ReplyStyle::LONG, .intent = "详细解释一下"},
        .now = t,
        .reference = "2026年10月新番共有50部",
        .jargon = "1. xswl：笑死我了",
    });
    const auto long_note = text_of(long_writer.back());
    require(long_note.contains("可以用里面的具体数字和日期") && long_note.contains("2026年10月新番共有50部"),
            "long reply reference allows numbers and dates");
    require(long_note.contains("群里常见黑话和梗：\n1. xswl：笑死我了"), "jargon notes are rendered in writer history");
    require(long_note.contains("这次是在认真回答问题或解释事情"), "long style instruction is register-aware");

    const auto short_writer = chat::build_writer_history({
        .persona = "PERSONA",
        .rules = "RULES",
        .info = group_info(),
        .recent = {stored(205, t - 60, "b", "莉莉娅你知道吗")},
        .target = stored(205, t - 60, "b", "莉莉娅你知道吗"),
        .plan = {.reply = true, .target = 205, .style = chat::ReplyStyle::SHORT, .intent = "说知道"},
        .now = t,
        .reference = "2026年10月新番共有50部",
    });
    const auto short_note = text_of(short_writer.back());
    require(short_note.contains("不报数字、日期和来源") && short_note.contains("2026年10月新番共有50部"),
            "short reply reference discourages numbers and dates");
}

/// A snapshot only reaches the writer when the planner asked for one, and it
/// goes in the per-call note, never in the cached log prefix.
void test_self_state_writer_note() {
    const i64 t = 1'791'032'700;
    const std::string marker = "SELF_STATE_SNAPSHOT_MARKER";
    const auto input = [&] {
        return chat::WriterInput{
            .persona = "PERSONA",
            .rules = "RULES",
            .info = group_info(),
            .recent = {stored(205, t - 60, "b", "莉莉娅你追吗")},
            .target = stored(205, t - 60, "b", "莉莉娅你追吗"),
            .plan = {.reply = true, .target = 205, .style = chat::ReplyStyle::SHORT, .intent = "说在追"},
            .now = t,
        };
    };
    const auto without = chat::build_writer_history(input());
    require(!text_of(without.back()).contains(marker) && !cached_text(without).contains(marker), "no query, no snapshot note");

    auto asked = input();
    asked.self_state = marker;
    const auto with = chat::build_writer_history(asked);
    const auto note = text_of(with.back());
    require(note.contains(marker), "the writer gets the queried snapshot: " + note);
    require(!cached_text(with).contains(marker), "the snapshot is per reply, not in the cached prefix");
}

/// The shared place tells both the planner and the writer who runs the
/// persona: this account's group card/nickname. It must stay derived from
/// ChatInfo, not from the persona text. Generic "bot" talk is not a summon.
void test_bot_reference() {
    using chat::TriggerReason;
    using onebot::at_segment;
    using onebot::text_segment;

    const auto info = group_info();
    const auto place = chat::chat_place(info);
    require(place.contains("测试群") && place.contains("莉莉娅") && place.contains("闭锁"),
            "the place has the group, the persona and the account name: " + place);
    const bool names_bot = place.contains("bot") || place.contains("机器人") || place.contains("群AI");
    const bool names_account = place.contains("QQ") || place.contains("账号") || place.contains("扮演") || place.contains("运行");
    require(names_bot && names_account, "the place says the chat bot is this account: " + place);

    auto other_info = info;
    other_info.chat_name = "隔壁群";
    other_info.name = "小蓝";
    other_info.self_name = "小蓝bot";
    const auto other_place = chat::chat_place(other_info);
    require(other_place.contains("隔壁群") && other_place.contains("小蓝") && other_place.contains("小蓝bot") &&
                !other_place.contains("莉莉娅") && !other_place.contains("闭锁"),
            "the place is dynamic, not a fixed persona: " + other_place);

    // The planner's cached log opens with the same place.
    const i64 t = 1'791'032'700;
    const auto planner = chat::render_session("PLANNER", info, {row(1, t - 60, "阿明", "莉莉娅在吗")}, {}, {.now = t});
    require(planner.size() == 2 && text_part(planner[1].parts[0]).text.starts_with(place),
            "the planner history opens with the shared place: " + text_part(planner[1].parts[0]).text);

    // A custom persona does not replace the running identity: the writer still
    // gets the place from ChatInfo, with the dynamic names.
    const auto target = row(2, t - 30, "阿明", "小蓝在吗");
    const auto writer = chat::build_writer_history({
        .persona = "CUSTOM_PERSONA",
        .rules = "RULES",
        .info = other_info,
        .recent = {target},
        .target = target,
        .plan = {.reply = true, .target = target.message_id, .style = chat::ReplyStyle::SHORT, .intent = "在的"},
        .now = t,
    });
    const auto *writer_note = std::get_if<provider::TextPart>(&writer.back().parts.back());
    require(text_of(writer[0]) == "CUSTOM_PERSONA" && writer_note != nullptr && writer_note->text.starts_with(other_place) &&
                writer_note->text.contains("小蓝bot"),
            "the writer note keeps the running identity under a custom persona: " +
                (writer_note == nullptr ? std::string("no note") : writer_note->text));

    // A generic bot/robot/AI word is not a quick summon; her actual alias still is.
    ChatConfig config{.groups = {k_group}};
    const auto silent = [&](std::string text) {
        return chat::classify(group_message({text_segment(std::move(text))}), k_self, false, config) == TriggerReason::NONE;
    };
    require(silent("这个 bot 怎么不理人") && silent("机器人又在装死") && silent("群AI 出来说话") && silent("AI 技术讨论"),
            "generic bot/robot/AI words are not aliases");
    require(chat::classify(group_message({text_segment("莉莉娅在吗")}), k_self, false, config) == TriggerReason::ALIAS,
            "her configured name still triggers");
    require(chat::classify(group_message({at_segment(20005), text_segment(" 这个机器人怎么不回")}), k_self, false, config) ==
                TriggerReason::NONE,
            "an @ of someone else with bot words is not a summon");

    // Bot words near someone else's @ or quote do not move the addressee to her.
    std::vector<store::StoredMessage> rows{row(1, t, "小bot", "你猜"), row(2, t + 5, "阿明", "@小bot 这个机器人怎么不回"),
                                           row(3, t + 10, "阿明", "[回复 小bot: 你猜] 所以你是机器人吗")};
    const auto lookup = [&](i64 id) -> std::optional<store::StoredMessage> {
        const auto it = std::ranges::find(rows, id, &store::StoredMessage::message_id);
        return it == rows.end() ? std::nullopt : std::optional<store::StoredMessage>(*it);
    };
    const auto name_of = [](i64) { return std::string("小bot"); };
    rows[0].sender_id = 20005;
    rows[1].segments_json = R"([{"type":"at","data":{"qq":"20005","name":"小bot"}},{"type":"text","data":{"text":" 这个机器人怎么不回"}}])";
    rows[2].segments_json = R"([{"type":"reply","data":{"id":"10"}},{"type":"text","data":{"text":" 所以你是机器人吗"}}])";
    const auto at_other = chat::line_edges(rows[1], k_self, "闭锁", config.aliases, lookup, name_of);
    const auto quote_other = chat::line_edges(rows[2], k_self, "闭锁", config.aliases, lookup, name_of);
    require(at_other.to == std::vector<std::string>{"小bot"} && !at_other.to_her && !at_other.names_her &&
                chat::edge_label(at_other) == "→小bot",
            "an @ of someone else stays theirs");
    require(quote_other.quoted_row == 1 && quote_other.to == std::vector<std::string>{"小bot"} && !quote_other.to_her &&
                !quote_other.names_her,
            "a quote of someone else stays theirs");
}

std::vector<std::string> texts(const std::vector<chat::Segment> &segments) {
    std::vector<std::string> out;
    for (const auto &segment : segments) out.push_back(segment.text);
    return out;
}

/// Expected pieces come from MaiBot's _split_into_sentence_segments with
/// merging switched off.
void test_bubbles() {
    using chat::Segment;
    require(chat::split_pieces("好耶。\n我也在追") == std::vector<Segment>({{"好耶", "。"}, {"我也在追", ""}}),
            "marks split and are dropped");
    require(texts(chat::split_pieces("骂的又不是你，圈内撕版权和抢饭碗呗，个人小项目拿它当草稿参考又没啥")) ==
                std::vector<std::string>({"骂的又不是你", "圈内撕版权和抢饭碗呗", "个人小项目拿它当草稿参考又没啥"}),
            "commas split");
    require(texts(chat::split_pieces("独立游戏小成本用 AI 出图挺好的，真不用太在意那些骂声")) ==
                std::vector<std::string>({"独立游戏小成本用 AI 出图挺好的", "真不用太在意那些骂声"}),
            "a space next to a Latin word does not split (MaiBot splits here)");
    require(texts(chat::split_pieces("工具就是工具 拿来提高效率没问题")) ==
                std::vector<std::string>({"工具就是工具", "拿来提高效率没问题"}),
            "a space between Chinese clauses splits");
    require(chat::split_pieces("他说：\"别急，等会儿\"然后就走了").size() == 1, "not inside quotes");
    require(texts(chat::split_pieces("时间是10:30, 别迟到")) == std::vector<std::string>({"时间是10:30", "别迟到"}), "colons");
    require(texts(chat::split_pieces("记得带：充电器，伞")) == std::vector<std::string>({"记得带：充电器", "伞"}),
            "not right after a colon");
    require(chat::split_pieces("use godot for a small demo").size() == 1, "English stays whole");
    require(texts(chat::split_pieces("这个 - 那个 好吧")) == std::vector<std::string>({"这个 - 那个", "好吧"}), "not beside a dash");
    require(chat::split_pieces("“一，二”三，四").size() == 1, "a curly quote never closes (as in MaiBot)");
    require(chat::split_pieces("  \n ").empty() && chat::split_pieces("好").size() == 1, "blank text; short text stays whole");

    // Merging only joins neighbours back together, with a space for the mark.
    bool merged_some = false;
    for (unsigned seed = 0; seed < 50; ++seed) {
        std::mt19937 rng(seed);
        const auto merged = chat::split_segments("骂的又不是你，圈内撕版权和抢饭碗呗，个人小项目拿它当草稿参考又没啥", rng);
        std::string joined;
        for (const auto &segment : merged) joined += segment.text + (segment.separator.empty() ? "" : " ");
        require(joined == "骂的又不是你 圈内撕版权和抢饭碗呗 个人小项目拿它当草稿参考又没啥" && !merged.empty() && merged.size() <= 3,
                "merging keeps the text: " + joined);
        merged_some = merged_some || merged.size() < 3;
    }
    require(merged_some, "pieces do merge sometimes");

    const std::vector<Segment> six{{"一", "，"}, {"二", "，"}, {"三", "，"}, {"四", "，"}, {"五", "，"}, {"六", ""}};
    require(texts(chat::pack_segments(six, 3)) == std::vector<std::string>({"一 二", "三 四", "五 六"}), "packed evenly, spaces between");
    auto corrected = six;
    corrected[5].quote_previous = true;
    const auto packed = chat::pack_segments(corrected, 3);
    require(texts(packed) == std::vector<std::string>({"一 二", "三 四 五", "六"}) && packed[2].quote_previous,
            "a correction keeps its own message");
    require(chat::tighten_spacing("啥情况 PK 输了？用 C++ 写") == "啥情况PK输了？用C++写" &&
                chat::tighten_spacing("use godot 吧") == "use godot吧" && chat::tighten_spacing("还没玩 最近在追番") == "还没玩 最近在追番",
            "no spaces around English words; spaces between Chinese clauses stay");
    require(chat::pack_segments(six, 8).size() == 6, "few enough: unchanged");
    require(chat::whole_message(" 第一段很长，很长很长很长很长很长很长很长。\n\n第二段 \n") ==
                std::vector<std::string>({"第一段很长，很长很长很长很长很长很长很长。\n第二段"}),
            "a long reply stays one message with its lines");
    require(chat::whole_message(" \n ").empty(), "nothing to send");
    require(chat::first_lines("一\n\n 二 \n三", 2) == "一\n二", "first lines, blanks skipped");

    require(chat::fit_length("短的就不动", 30) == "短的就不动", "short text is untouched");
    require(chat::fit_length("这集作画不错，打戏很顶。剧情也推进了！下周还看", 20) == "这集作画不错，打戏很顶。剧情也推进了！",
            "whole sentences that fit are kept");
    require(chat::fit_length("这集作画不错，打戏很顶，剧情也推进了，下周还看", 12) == "这集作画不错，打戏很顶，剧情也推进了，下周还看",
            "a sentence is never cut, even past the limit");
    require(chat::fit_length("小成本用 AI 出图挺好的", 10) == "小成本用 AI 出图挺好的", "not even at a space");
    require(chat::fit_length("真的吗？？那我也去", 3) == "真的吗？？", "a run of marks stays with its sentence");
    require(chat::fit_length("第一行\n第二行很长很长很长", 6) == "第一行", "newlines are breaks too");
    require(chat::fit_length("刚手滑了。其实我想说的是，想法挺好，做起来难", 15) == "刚手滑了。", "a cut ends on a whole sentence");
    require(chat::strip_asides("好耶（笑）真不错(指C++)和(C++)") == "好耶真不错和(C++)", "CJK asides are removed, code stays");
    require(chat::strip_asides("没写完（笑") == "没写完（笑", "an unclosed bracket stays");
    require(chat::strip_asides("其实——也还行") == "其实，也还行", "a dash becomes a comma");

    std::vector<char32_t> removed;
    require(chat::strip_emoji("真的要截图给你看吗😂", {}, removed) == "真的要截图给你看吗" && removed == std::vector<char32_t>({U'😂'}),
            "emoji are removed and reported");
    removed.clear();
    require(chat::strip_emoji("好耶 😂 真的 ❤️", {}, removed) == "好耶 真的" && removed.size() == 2, "gaps and selectors tidied");
    removed.clear();
    require(chat::strip_emoji("这也太🐔了", chat::emoji_in({"用\"太🐔了\""}), removed) == "这也太🐔了" && removed.empty(),
            "emoji people use (learned) stay");
    require(chat::typing_delay("在", 1.0) == std::chrono::milliseconds(1200), "a lone character: 1.2s");
    require(chat::typing_delay("好耶ok", 1.0) == std::chrono::milliseconds(900), "0.3s per Han character, 0.15s per other");
    require(chat::typing_delay("好耶ok", 2.0) == std::chrono::milliseconds(450), "faster typing");
    require(chat::typing_delay("在", 0.0) == std::chrono::milliseconds(0), "speed 0 sends immediately");
}

/// Expected candidates come from MaiBot's ChineseTypoGenerator.
void test_typos() {
    require(chat::reading_of(U'做') == "zuo4" && chat::readings_of("银行") == std::vector<std::string>({"yin2", "hang2"}),
            "readings, in context for dictionary words");
    require(chat::similar_chars(U'做', "zuo4", "", 9) == std::vector<char32_t>({U'作', U'坐', U'座'}),
            "frequent homophones, likeliest first");
    require(chat::similar_chars(U'在', "zai4", "", 9).empty(), "much rarer homophones are never used");
    require(chat::similar_chars(U'在', "zai4", "zai3", 9).empty() && !chat::similar_chars(U'做', "zuo4", "zuo3", 9).empty(),
            "another tone adds candidates");
    require(chat::word_homophones("事实", 9) == std::vector<std::string>({"适时"}) && chat::word_homophones("时候", 9).empty(),
            "homophone words from the dictionary");
    require(std::abs(chat::char_frequency(U'做') - 60.577678) < 1e-5, "character frequency from jieba's dictionary");

    lilia::TypoConfig always{.error_rate = 1.0, .tone_error_rate = 0.0, .word_replace_rate = 0.0};
    int changed = 0;
    for (unsigned seed = 0; seed < 40; ++seed) {
        std::mt19937 rng(seed);
        const auto typoed = chat::make_typos("我来做饭", always, rng);
        const auto before = learn::utf8_chars("我来做饭");
        const auto after = learn::utf8_chars(typoed.text);
        require(after.size() == before.size(), "one character for one: " + typoed.text);
        for (usize i = 0; i < before.size(); ++i) {
            if (after[i].cp == before[i].cp) continue;
            const auto allowed = chat::similar_chars(before[i].cp, chat::reading_of(before[i].cp), "", 9);
            require(std::ranges::contains(allowed, after[i].cp), "only homophone candidates replace characters: " + typoed.text);
        }
        if (typoed.text != "我来做饭") ++changed;
        require(typoed.correction.empty() || typoed.text != "我来做饭", "a correction only for a typo");
    }
    require(changed > 0, "typos happen at error rate 1");
    lilia::TypoConfig never{.error_rate = 0.0, .word_replace_rate = 0.0};
    std::mt19937 rng(1);
    require(chat::add_typos({{"我来做饭", "，"}}, never, rng) == std::vector<chat::Segment>({{"我来做饭", "，"}}), "no typos at rate 0");
    lilia::TypoConfig off{.enabled = false, .error_rate = 1.0};
    require(chat::add_typos({{"我来做饭", ""}}, off, rng).front().text == "我来做饭", "disabled");
    bool quoted = false;
    for (unsigned seed = 0; seed < 200 && !quoted; ++seed) {
        std::mt19937 r(seed);
        const auto out = chat::add_typos({{"我来做饭", ""}}, always, r);
        if (out.size() == 2) quoted = out[1].quote_previous && out[1].text.size() == std::string("做").size();
    }
    require(quoted, "a correction follows its typo, quoting it");
}
void test_clean_reply() {
    const chat::ChatInfo info{.self_name = "lilia"};
    const std::vector<std::string> aliases{"莉莉娅"};
    require(chat::clean_reply("  好的呀\n", info, aliases, 100) == "好的呀", "trim");
    require(chat::clean_reply("[21:05] lilia(你): 在的", info, aliases, 100) == "在的", "copied log prefix is stripped");
    require(chat::clean_reply("[21:05] lilia(她自己): 在的", info, aliases, 100) == "在的", "with the planner's label too");
    require(chat::clean_reply("莉莉娅：嗯嗯", info, aliases, 100) == "嗯嗯", "full-width colon label is stripped");
    require(chat::clean_reply("lilia 很开心", info, aliases, 100) == "lilia 很开心", "a name without a colon is content");
    require(chat::clean_reply("@阿紫 芒果\n昨天说的", info, aliases, 100) == "芒果\n昨天说的", "a typed leading mention is dropped");
    require(chat::clean_reply("邮箱是 a@b.c", info, aliases, 100) == "邮箱是 a@b.c", "an @ inside the text stays");
    require(chat::strip_markdown("## 结论\n**26.3** 是最新版，a**b") == "结论\n26.3 是最新版，ab", "headings and bold are stripped");
    require(chat::strip_markdown("#话题 不是标题") == "#话题 不是标题", "a hash without a space is content");
    const std::vector<store::StoredMessage> recent{stored(1, 0, "Locietta", "@莉莉娅 玩游戏吗？"), stored(2, 0, "闭锁", "啥", true)};
    require(chat::strip_transcript("Locietta: 啥游戏", recent) == "啥游戏", "another speaker's label is stripped");
    require(chat::strip_transcript("Locietta: @莉莉娅 玩游戏吗？\n10001:", recent).empty(), "an echoed transcript is dropped");
    require(chat::strip_transcript("@莉莉娅 玩游戏吗？\n12:30 开始", recent) == "@莉莉娅 玩游戏吗？\n12:30 开始",
            "unlabelled lines and short numbers are content");
    const auto bounded = chat::clean_reply(std::string(30, 'a') + "你好你好", info, aliases, 20);
    require(bounded.size() <= 20 && bounded.ends_with("……"), "long replies are bounded with an ellipsis");

    const chat::ReplyLimits roomy{.max_bytes = 1000, .max_code_points = 100};
    const auto repairs = [&](std::string_view raw, const chat::ReplyLimits &limits = {.max_bytes = 1000, .max_code_points = 100}) {
        return chat::repair_reply(raw, recent, info, aliases, limits).repairs;
    };
    using Kinds = std::vector<std::string_view>;
    const auto clean = chat::repair_reply("  在的\n", recent, info, aliases, roomy);
    require(clean.text == "在的" && clean.repairs.empty(), "trimming alone is no repair");
    require(repairs("Locietta: 啥游戏") == Kinds{"transcript"}, "repair: transcript");
    require(repairs("[21:05] lilia(她自己): 在的") == Kinds{"label"}, "repair: label");
    require(repairs("@阿紫 芒果") == Kinds{"mention"}, "repair: mention");
    require(repairs("**在的**") == Kinds{"markdown"}, "repair: markdown");
    require(repairs("在的（笑）") == Kinds{"aside"}, "repair: aside");
    require(repairs("在的（笑）", {.max_bytes = 1000, .max_code_points = 100, .keep_asides = false}) == Kinds{"aside"},
            "repair: aside when keep_asides = false");
    const auto kept_aside = chat::repair_reply("认真解释（这是背景）很清楚", recent, info, aliases,
                                               {.max_bytes = 1000, .max_code_points = 100, .keep_asides = true});
    require(kept_aside.text == "认真解释（这是背景）很清楚" && kept_aside.repairs.empty(), "CJK asides are kept when keep_asides = true");
    require(repairs(std::string(30, 'a'), {.max_bytes = 20, .max_code_points = 100}) == Kinds{"bytes"}, "repair: bytes");
    require(repairs("这集作画不错。剧情也推进了！", {.max_bytes = 1000, .max_code_points = 8}) == Kinds{"length"}, "repair: length");
    require(repairs("好耶😂") == Kinds{"emoji"}, "repair: emoji");
    require(repairs("lilia: **好耶**😂") == Kinds({"label", "markdown", "emoji"}), "repairs are listed in order");
    const auto echoed = chat::repair_reply("Locietta: @莉莉娅 玩游戏吗？", recent, info, aliases, roomy);
    require(echoed.text.empty() && echoed.repairs == Kinds{"transcript"}, "an echo leaves nothing to send");
}

/// Facts shown to the planner carry their store id, so the planner can name
/// one when an update or a forget is needed.
lighter::Task<> test_memory_id_labels() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    const MemoryConfig config{};
    retrieval::Retriever retriever(config, *db);
    retriever.backend = [](std::vector<std::string> texts, std::string) -> lighter::Task<Result<std::vector<retrieval::Vector>>> {
        std::vector<retrieval::Vector> out;
        out.reserve(texts.size());
        for (usize i = 0; i < texts.size(); ++i) out.push_back(retrieval::Vector{1, 0, 0, 0});
        co_return out;
    };
    memory::Memory memory(config, "莉莉娅", 480, *db, retriever);
    const store::ChatKey group = group_info().chat;
    const i64 t = 1'791'032'700;
    require(db->add_fact({.person_id = k_self, .fact = "她喜欢写代码", .quote = "q", .chat = group, .time = t}).has_value(),
            "her own fact");
    require(db->add_fact({.person_id = 20001, .fact = "对芒果过敏", .quote = "q", .chat = group, .time = t}).has_value(),
            "a person's fact");
    const auto own = db->facts(k_self, 0);
    const auto people = db->facts(20001, 0);
    require(own.has_value() && own->size() == 1 && people.has_value() && people->size() == 1, "read facts back");
    const auto self_fact = own->front().id;
    const auto person_fact = people->front().id;

    const auto notes = co_await memory.self_notes(k_self, group, "写代码", 6);
    const auto known = co_await memory.person_notes(20001, group, "芒果", 6);
    require(notes.contains(std::format("[f{}]", self_fact)), "self notes carry the fact id: " + notes);
    require(known.contains(std::format("[f{}]", person_fact)), "known facts carry the fact id: " + known);

    const chat::PlannerTail tail{.self_notes = notes, .known = "她记得的关于小明的事：" + known, .now = t};
    const auto history = chat::render_session("PLANNER", group_info(), {}, {}, tail);
    const auto rendered = text_of(history.back());
    require(rendered.contains(std::format("[f{}]", self_fact)) && rendered.contains(std::format("[f{}]", person_fact)),
            "the planner sees the ids it can update or forget: " + rendered);
    require(rendered.contains("update_fact") && rendered.contains("forget_fact"),
            "the tail says an outdated self fact can be corrected: " + rendered);
}

} // namespace

int main() {
    try {
        test_triggers();
        test_planner();
        test_addressee();
        test_writer();
        test_self_state_writer_note();
        test_bot_reference();
        test_bubbles();
        test_typos();
        test_clean_reply();
        {
            lighter::EventLoop loop;
            auto task = test_memory_id_labels();
            loop.schedule(task);
            loop.run();
            std::ignore = task.value();
        }
        return 0;
    } catch (const std::exception &e) {
        std::fputs(e.what(), stderr);
        std::fputc('\n', stderr);
        return 1;
    }
}
