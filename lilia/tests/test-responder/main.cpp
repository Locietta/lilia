#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <lighter/async/io/loop.h>
#include <lighter/async/runtime/task_group.h>

#include <lilia/chat/context.h>
#include <lilia/chat/detail/responder.h>
#include <lilia/chat/responder.h>
#include <lilia/chat/trigger.h>
#include <lilia/onebot/message.h>
#include <lilia/sticker/sticker.h>
#include <lilia/tests/support/fake_provider.h>
#include <lilia/tests/support/fake_ws_peer.h>

namespace {

using namespace lilia;
using lilia::test::require;
using lighter::Task;

constexpr i64 k_self = 10001;
constexpr i64 k_group = 555;
const store::ChatKey k_chat{.type = "group", .id = k_group};

std::string text_of(const provider::Item &item) {
    std::string out;
    for (const auto &part : item.parts) {
        if (const auto *text = std::get_if<provider::TextPart>(&part)) out += text->text;
        if (const auto *outcome = std::get_if<ToolOutcome>(&part)) out += outcome->receipt + "\n";
    }
    return out;
}

/// True when the planner's last call has its result and nobody else has
/// said anything since (only her own lines may follow it).
bool after_tool_result(const provider::History &history) {
    if (history.empty() || history.back().parts.empty() || !std::holds_alternative<ToolOutcome>(history.back().parts.front())) return false;
    for (const auto &part : history.back().parts) {
        const auto *text = std::get_if<provider::TextPart>(&part);
        if (!text) continue;
        for (usize start = 0; start < text->text.size();) {
            const auto end = text->text.find('\n', start);
            const auto line = std::string_view(text->text).substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (line.starts_with('#') && !line.contains("(她自己)") && !line.contains("起是新消息")) return false;
            if (end == std::string::npos) break;
            start = end + 1;
        }
    }
    return true;
}

/// "#n" of the first line of the planner's log containing `needle`.
std::string line_number(const provider::History &history, std::string_view needle) {
    for (const auto &item : history) {
        const auto text = text_of(item);
        for (usize start = 0; start < text.size();) {
            const auto end = text.find('\n', start);
            const auto line = std::string_view(text).substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (line.starts_with('#') && line.contains(needle)) return std::string(line.substr(0, line.find(' ')));
            if (end == std::string::npos) break;
            start = end + 1;
        }
    }
    return "#0";
}

bool contains_any(std::string_view text, std::initializer_list<std::string_view> needles) {
    return std::ranges::any_of(needles, [&](std::string_view needle) { return text.contains(needle); });
}

/// A unix time as the snapshot may show it: local "HH:MM", or the raw value.
bool shows_time(std::string_view text, i64 when) {
    return text.contains(chat::format_local_time(when, 480).substr(11)) || text.contains(std::to_string(when));
}

/// One completed planner round: the call, its receipt in `outcomes` (the
/// fields inspect_self reads).
chat::PlannerRecord recorded(std::string tool, std::string input, std::string call_id, std::string receipt, std::string analysis = {},
                             ToolOutcomeKind kind = ToolOutcomeKind::SUCCEEDED) {
    chat::PlannerRecord record{.after_row = 1, .cycle = 1};
    if (!analysis.empty()) record.output.push_back(test::text_answer(std::move(analysis)));
    record.output.push_back(test::tool_call(tool, input, call_id));
    record.outcomes.push_back({.call_id = call_id, .kind = kind, .receipt = std::move(receipt)});
    return record;
}

/// A Responder on fake models and a fake clock, sending into `sent`.
struct Harness {
    Config config;
    store::Store store;
    std::shared_ptr<test::FakeProvider::State> planner = std::make_shared<test::FakeProvider::State>();
    std::shared_ptr<test::FakeProvider::State> writer = std::make_shared<test::FakeProvider::State>();
    std::vector<std::string> sent;
    std::vector<onebot::Message> outgoing;
    i64 clock = 1'791'032'700;
    i64 next_sent = 900;
    std::unique_ptr<chat::Responder> responder;
    std::vector<std::unique_ptr<chat::Responder>> retired;

    explicit Harness(lighter::TaskGroup<> &tasks) : store(std::move(*store::Store::open_memory())) {
        config.chat.groups = {k_group};
        config.chat.typos.enabled = false;
        config.learning.enabled = false;
        config.model.web_search = false;
        config.model.planner_writes = false;
        restart(tasks);
    }

    /// A new Responder on the same store, as after a restart.
    void restart(lighter::TaskGroup<> &tasks) {
        // Kept: tasks it spawned may still refer to it.
        if (responder) retired.push_back(std::move(responder));
        responder = std::make_unique<chat::Responder>(config, store, test::fake_provider(planner), test::fake_provider(writer),
                                                      test::fake_provider(writer), "missing-persona.md",
                                                      [&tasks](Task<> task) { tasks.spawn(std::move(task)); });
        responder->realtime = false;
        // Replies split into bubbles at random; tests see the same split every run.
        responder->rng.seed(1);
        responder->self = {.user_id = k_self, .nickname = "lilia"};
        responder->now = [this] { return clock; };
        responder->next_notice_id = -1;
        responder->outbox = [this](const store::ChatKey &, onebot::Message message) -> Task<std::optional<i64>> {
            sent.push_back(onebot::render_plain(message));
            outgoing.push_back(std::move(message));
            co_return ++next_sent;
        };
    }

    std::optional<store::ChatKey> say(i64 id, i64 user, std::string name, onebot::Message message, i64 self_id = k_self) {
        clock += 5;
        return responder->ingest({
            .time = clock,
            .self_id = self_id,
            .message_type = "group",
            .message_id = id,
            .user_id = user,
            .group_id = k_group,
            .group_name = "测试群",
            .sender = {.user_id = user, .nickname = std::move(name)},
            .message = std::move(message),
        });
    }

    std::string stored_text(i64 id) {
        auto found = store.message(k_chat, id);
        return found.has_value() && *found ? (*found)->text : std::string("<missing>");
    }

    std::vector<std::string> notices() {
        std::vector<std::string> out;
        for (const auto &message : *store.recent_messages(k_chat, 50)) {
            if (chat::is_notice(message)) out.push_back(message.text);
        }
        return out;
    }
};

Task<> test_quotes_and_recalls() {
    lighter::TaskGroup tasks(lighter::EventLoop::current());
    Harness h(tasks);
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("今晚打吗")});
    std::ignore = h.say(2, 20002, "小红", {onebot::reply_segment(1), onebot::text_segment("打")});
    require(h.stored_text(2) == "[回复 小明: 今晚打吗] 打", "a quote is stored with what it quotes: " + h.stored_text(2));
    std::ignore = h.say(3, 20002, "小红", {onebot::reply_segment(77), onebot::text_segment("?")});
    require(h.stored_text(3) == "[回复] ?", "an unknown quote");

    // Called, then the message is taken back: it is no longer hers to answer.
    require(h.say(4, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 你几点睡")}).has_value(), "she is called");
    h.responder->recall(k_chat, 4);
    require(h.stored_text(4) == onebot::k_recalled_text, "the recall is stored");
    auto &flow = h.responder->chats[k_chat].flow;
    require(!flow.addressed && std::ranges::none_of(flow.unseen, [](const auto &m) { return m.message_id == 4; }),
            "nor does it call her any more");

    // The planner still tries to answer it; the receipt says why not.
    std::ignore = h.say(5, 20002, "小红", {onebot::text_segment("嗯")});
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"算了"})")};
        const auto target = line_number(history, onebot::k_recalled_text);
        return std::vector{test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","intent":"回一句"})")};
    };
    co_await h.responder->run_turn(k_chat);
    require(h.sent.empty() && h.writer->requests.empty(), "nothing was written for a recalled message");
    require(h.planner->requests.size() == 2 && text_of(h.planner->requests[1].back()).contains("撤回"), "the planner learns why");
    co_await tasks.join();
}

Task<> test_mutes_and_notices() {
    lighter::TaskGroup tasks(lighter::EventLoop::current());
    Harness h(tasks);
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("今晚打吗")});
    std::ignore = h.say(2, 20004, "管理", {onebot::text_segment("别刷了")});
    h.responder->notice({.time = h.clock,
                         .notice_type = "group_ban",
                         .sub_type = "ban",
                         .group_id = k_group,
                         .user_id = k_self,
                         .operator_id = 20004,
                         .duration = 600});
    require(!h.say(3, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 在吗")}).has_value(), "muted, she is not asked");
    require(h.responder->chats[k_chat].flow.unseen.empty() && !h.responder->chats[k_chat].flow.addressed, "nothing waits for later");
    co_await h.responder->run_turn(k_chat);
    require(h.planner->requests.empty(), "no model calls while muted");

    h.responder->notice({.notice_type = "group_ban", .sub_type = "lift_ban", .group_id = k_group, .user_id = k_self, .operator_id = 20004});
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        const auto target = line_number(history, "还在吗");
        return std::vector{test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","intent":"说在"})")};
    };
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("在的")};
    };
    require(h.say(4, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 还在吗")}).has_value(), "unmuted, she is asked");
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"在的"}, "and answers");

    glz::generic_i64 likes;
    require(!glz::read_json(likes, R"([{"emoji_id":"76","count":1}])"), "likes parse");
    h.responder->notice({.time = h.clock,
                         .notice_type = "group_msg_emoji_like",
                         .group_id = k_group,
                         .user_id = 20002,
                         .message_id = 1,
                         .likes = likes,
                         .is_add = true});
    h.responder->notice(
        {.time = h.clock, .notice_type = "notify", .sub_type = "poke", .group_id = k_group, .user_id = 20001, .target_id = 20004});
    h.responder->notice({.time = h.clock, .notice_type = "group_increase", .group_id = k_group, .user_id = 30003});
    h.responder->notice({.time = h.clock, .notice_type = "group_recall", .group_id = 999, .message_id = 1});
    // SnowLuma v2.2.1 to-notice.ts uses sub_type, with no is_add field.
    onebot::NoticeEvent removed;
    require(
        !glz::read<
            onebot::k_read_opts
        >(removed,
          R"({"notice_type":"group_msg_emoji_like","sub_type":"remove","group_id":7,"user_id":20002,"operator_id":20002,"message_id":1,"message_seq":42,"likes":[{"emoji_id":"76","count":0}]})"),
        "SnowLuma reaction removal");
    removed.group_id = k_group;
    removed.time = h.clock;
    const auto before_removal = h.notices();
    h.responder->notice(removed);
    require(h.notices() == before_removal, "removing a reaction does not log an added reaction");
    const auto lines = h.notices();
    require(lines == std::vector<std::string>{"管理把lilia禁言了10分钟", "管理解除了lilia的禁言", "20002给小明的「今晚打吗」贴了[赞]",
                                              "小明戳了戳管理", "30003加入了群聊"},
            "notice lines, in order");
    require(h.stored_text(1) == "今晚打吗", "notices of other groups are ignored");
    co_await tasks.join();
}

/// The planner's analysis plus a call, as a model answer.
std::vector<provider::OutputItem> analysed(std::string analysis, provider::OutputItem call) {
    return {test::text_answer(std::move(analysis)), std::move(call)};
}

Task<> test_the_planner_decides() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.planner->answer = [](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return analysed("只是在说她，不用接", test::tool_call("stay_silent", R"({"reason":"只是在说她"})"));
    };
    // Named, or even @-ed: the planner looks at once, and its silence stands.
    require(h.say(1, 20001, "小明", {onebot::text_segment("莉莉娅好像又坏了")}).has_value(), "her name opens the gate");
    co_await h.responder->run_turn(k_chat);
    require(text_of(h.planner->requests[0].back()).contains("提到了她的名字"), "a fact, not an instruction");
    require(h.say(2, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 你坏了吗")}).has_value(), "an @");
    co_await h.responder->run_turn(k_chat);
    require(text_of(h.planner->requests[1].back()).contains("→她: ") && !text_of(h.planner->requests[1].back()).contains("是对她说的"),
            "the @ is pointed out on the line, not again in the facts");
    require(h.sent.empty() && h.writer->requests.empty(), "no reply is forced on the planner");
    co_await tasks.join();
}

Task<> test_planner_rests() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    // The planner model is down (its subscription window is used up, say).
    auto fallback = std::make_shared<test::FakeProvider::State>();
    fallback->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        return std::vector{
            test::tool_call("reply", R"({"target":")" + line_number(history, "小明(") + R"(","style":"short","intent":"在"})")};
    };
    h.responder->planner_fallbacks.push_back({.model = "fallback", .provider = test::fake_provider(fallback)});
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("在")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 在吗")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"在"}, "the fallback answered");
    require(h.planner->requests.size() == 2 && h.responder->planner_down_until > h.clock, "two failures in a row: it rests");
    std::ignore = h.say(2, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 好")});
    co_await h.responder->run_turn(k_chat);
    require(h.planner->requests.size() == 2 && fallback->requests.size() == 4, "while it rests, the fallback is asked directly");
    h.clock = h.responder->planner_down_until;
    std::ignore = h.say(3, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" ？")});
    co_await h.responder->run_turn(k_chat);
    require(h.planner->requests.size() == 3, "after the rest it is tried again");
    co_await tasks.join();
}

Task<> test_conversations_go_on() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return analysed("答完了，等他接话", test::tool_call("stay_silent", R"({"reason":"说完了"})"));
        const auto target = line_number(history, "小明(");
        return analysed("小明在问她内存，接着聊",
                        test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","intent":"答一句"})"));
    };
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("不好说")};
    };
    require(h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 内存会跌吗")}).has_value(), "asked");
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"不好说"}, "answered");

    // Seven minutes later, no @, no name: every batch reaches the planner, and
    // it sees what it thought and did before.
    h.clock += 420;
    require(h.say(2, 20001, "小明", {onebot::text_segment("那显卡呢")}).has_value(), "a plain follow-up gets a cycle");
    const auto before = h.planner->requests.size();
    co_await h.responder->run_turn(k_chat);
    const auto &request = h.planner->requests[before];
    std::string seen;
    for (const auto &item : request) seen += text_of(item) + "\n";
    require(seen.contains("小明在问她内存，接着聊") && seen.contains("答完了，等他接话") && seen.contains("她回复了 #"),
            "its earlier analyses and actions are in its history:\n" + seen);
    require(seen.contains("莉莉娅在这里的名字") || seen.contains("在这里的名字"), "the place leads the history");
    require(h.sent.size() == 2, "and it answers the follow-up");
    co_await tasks.join();
}

/// Every text of a request before its final part (the per-round tail): what
/// a later request should start with if the cache is to hold.
std::string stable_text(const provider::History &history) {
    std::string out;
    for (usize i = 0; i < history.size(); ++i) {
        const auto &parts = history[i].parts;
        const usize count = i + 1 == history.size() ? parts.size() - 1 : parts.size();
        for (usize k = 0; k < count; ++k) {
            if (const auto *text = std::get_if<provider::TextPart>(&parts[k])) out += text->text;
            if (const auto *outcome = std::get_if<ToolOutcome>(&parts[k])) out += outcome->receipt;
            if (const auto *call = std::get_if<provider::ToolCall>(&parts[k])) out += call->name;
        }
    }
    return out;
}

/// The cached text part of a writer request.
std::string cached_part(const provider::History &history) {
    for (const auto &item : history) {
        for (const auto &part : item.parts) {
            if (const auto *text = std::get_if<provider::TextPart>(&part); text && text->cache) return text->text;
        }
    }
    return {};
}

Task<> test_cacheable_prompts() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.responder->must_speak = true; // so a round is refused and retried
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        const bool refused = after_tool_result(history) && text_of(history.back()).contains("用 reply");
        if (after_tool_result(history) && !refused) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        if (!refused) return std::vector{test::tool_call("stay_silent", R"({"reason":"不想说"})")};
        return std::vector{
            test::tool_call("reply", R"({"target":")" + line_number(history, "新番") + R"(","style":"short","intent":"接一句"})")};
    };
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("确实")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("新番好看吗")});
    co_await h.responder->run_turn(k_chat);
    require(
        h.sent == std::vector<std::string>{"确实"}, "the refused silence became a reply; sent: " + [&] {
            std::string all;
            for (const auto &text : h.sent) all += "[" + text + "]";
            return all;
        }());
    std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("还行")});
    co_await h.responder->run_turn(k_chat);

    const auto &requests = h.planner->requests;
    require(requests.size() >= 4, "two turns of rounds");
    for (const auto &tools : h.planner->tools) {
        require(tools.size() == h.planner->tools.front().size(), "the same tools every round");
    }
    for (usize i = 1; i < requests.size(); ++i) {
        const auto earlier = stable_text(requests[i - 1]);
        require(stable_text(requests[i]).starts_with(earlier), "each request extends the one before: the cached prefix holds");
        require(!earlier.contains("现在是"), "the time is never in the stable part");
    }
    const auto writer_log = cached_part(h.writer->requests.front());
    require(writer_log == "小明: 新番好看吗", "the writer's log part is cached too: " + writer_log);
    co_await tasks.join();
}

Task<> test_the_planner_searches() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.model.web_search = true;
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        std::string seen;
        for (const auto &item : history) seen += text_of(item);
        if (seen.contains("她回复了")) return analysed("答完了", test::tool_call("stay_silent", R"({"reason":"说完了"})"));
        if (seen.contains("查到的：")) {
            const auto target = line_number(history, "西湖区");
            return analysed("查到了，告诉他",
                            test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","intent":"说有小雨"})"));
        }
        return analysed("她不知道，先查", test::tool_call("search_web", R"({"query":"杭州西湖区今天下雨吗"})"));
    };
    // One fake answers both the search call (offered only the hosted search
    // tool) and the writer.
    h.writer->answer = [](const auto &,
                          const std::vector<provider::ToolDefinition> &tools) -> std::optional<std::vector<provider::OutputItem>> {
        if (!tools.empty() && tools.front().kind == provider::ToolKind::WEB_SEARCH)
            return std::vector{test::text_answer("西湖区今天下午有小雨")};
        return std::vector{test::text_answer("下午有点小雨")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 西湖区今天下雨吗")});
    co_await h.responder->run_turn(k_chat);
    require(std::ranges::contains(h.planner->tools.front(), std::string("search_web"), &provider::ToolDefinition::name),
            "the planner can search the web");
    std::string second;
    for (const auto &item : h.planner->requests[1]) second += text_of(item);
    require(second.contains("查到的：西湖区今天下午有小雨"), "it sees what it found before deciding");
    require(h.sent == std::vector<std::string>{"下午有点小雨"}, "then replies");
    const auto &writer = h.writer->requests.back();
    require(text_of(writer.back()).contains("下面是刚查到的资料") && text_of(writer.back()).contains("西湖区今天下午有小雨"),
            "the writer knows what was found");
    co_await tasks.join();
}

/// A search engine answering from a script.
struct FakeEngine {
    std::optional<std::vector<search::Hit>> hits; ///< nullopt: fails
    std::shared_ptr<std::vector<std::string>> queries = std::make_shared<std::vector<std::string>>();

    Task<Result<std::vector<search::Hit>>> search(std::string query, usize) {
        queries->push_back(std::move(query));
        if (!hits) co_return lighter::outcome_error(Error::http_status(503, "", "down", ""));
        co_return *hits;
    }
};

Task<> test_the_planner_searches_engines() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.model.web_search = true;
    FakeEngine engine{
        .hits = std::vector<search::Hit>{
            {.title = "西湖区天气", .url = "https://weather.example.com/xh", .site = "天气网", .date = "2026-10-03", .text = "午后小雨"}}};
    const auto queries = engine.queries;
    search::Web web;
    web.engines.push_back({.kind = "deepseek", .engine = pro::make_proxy<search::EngineFacade, FakeEngine>(std::move(engine))});
    h.responder->web = &web;
    auto digester = std::make_shared<test::FakeProvider::State>();
    digester->answer = [](const provider::History &history, const auto &tools) -> std::optional<std::vector<provider::OutputItem>> {
        const auto asked = text_of(history.back());
        if (!tools.empty() || !asked.contains("午后小雨") || !asked.contains("天气网，2026-10-03")) return std::nullopt;
        return std::vector{test::text_answer("西湖区今天午后有小雨")};
    };
    h.responder->digester = test::fake_provider(digester);
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        std::string seen;
        for (const auto &item : history) seen += text_of(item);
        if (seen.contains("她回复了")) return analysed("答完了", test::tool_call("stay_silent", R"({"reason":"说完了"})"));
        if (seen.contains("查到的：")) {
            const auto target = line_number(history, "西湖区");
            return analysed("查到了", test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","intent":"说有小雨"})"));
        }
        return analysed("先查", test::tool_call("search_web", R"({"query":"杭州西湖区今天下雨吗"})"));
    };
    h.writer->answer = [](const auto &,
                          const std::vector<provider::ToolDefinition> &tools) -> std::optional<std::vector<provider::OutputItem>> {
        if (!tools.empty()) return std::nullopt; // the hosted search must not run
        return std::vector{test::text_answer("下午有点小雨")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 西湖区今天下雨吗")});
    co_await h.responder->run_turn(k_chat);
    require(*queries == std::vector<std::string>{"杭州西湖区今天下雨吗"}, "the engine gets the planner's query");
    require(digester->requests.size() == 1, "what it found is summed up once");
    std::string second;
    for (const auto &item : h.planner->requests[1]) second += text_of(item);
    require(second.contains("查到的：西湖区今天午后有小雨"), "the planner sees the summary");
    require(text_of(h.writer->requests.back().back()).contains("西湖区今天午后有小雨"), "and so does the writer");
    require(std::ranges::none_of(h.writer->tools, [](const auto &tools) { return !tools.empty(); }), "no hosted search");
    co_await tasks.join();
}

Task<> test_search_falls_back() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.model.web_search = true;
    search::Web web;
    web.engines.push_back({.kind = "deepseek", .engine = pro::make_proxy<search::EngineFacade, FakeEngine>(FakeEngine{})});
    h.responder->web = &web;
    std::vector<std::string> receipts;
    h.planner->answer = [&receipts](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) {
            receipts.push_back(text_of(history.back()));
            return analysed("算了", test::tool_call("stay_silent", R"({"reason":"查不到"})"));
        }
        return analysed("先查", test::tool_call("search_web", R"({"query":"今天的新闻"})"));
    };
    // The engine is down: the hosted search answers (the writer fake plays it).
    h.writer->answer = [](const auto &,
                          const std::vector<provider::ToolDefinition> &tools) -> std::optional<std::vector<provider::OutputItem>> {
        if (!tools.empty() && tools.front().kind == provider::ToolKind::WEB_SEARCH) return std::vector{test::text_answer("托管搜到的")};
        return std::nullopt;
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 今天有什么新闻")});
    co_await h.responder->run_turn(k_chat);
    require(receipts.size() == 1 && receipts.front().contains("查到的：托管搜到的"), "the engine failed: the hosted search answers");

    // With the hosted search off nothing is found.
    h.config.search.hosted_fallback = false;
    receipts.clear();
    std::ignore = h.say(2, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 再查查")});
    co_await h.responder->run_turn(k_chat);
    require(!receipts.empty() && receipts.back().contains("没查到"), "no engine, no hosted search: nothing found");
    co_await tasks.join();
}

Task<> test_pokes_and_repeats() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        std::string seen;
        for (const auto &item : history) seen += text_of(item);
        if (after_tool_result(history)) return analysed("好了", test::tool_call("stay_silent", R"({"reason":"好了"})"));
        if (seen.contains("有人戳了戳她")) {
            return analysed("小明戳她，戳回去", test::tool_call("poke", R"({"target":")" + line_number(history, "戳了戳") + R"("})"));
        }
        return analysed("在复读，不跟", test::tool_call("stay_silent", R"({"reason":"不跟"})"));
    };
    // People repeating: a fact for the planner, nothing is sent on its own.
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("6")});
    std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("6")});
    co_await h.responder->run_turn(k_chat);
    require(text_of(h.planner->requests.back().back()).contains("最后 2 个人在复读「6」") && h.sent.empty(),
            "a 复读 chain is pointed out; she only joins if the planner says so");

    // Poked: the planner looks at once and decides to poke back.
    h.responder->notice(
        {.time = h.clock, .notice_type = "notify", .sub_type = "poke", .group_id = k_group, .user_id = 20001, .target_id = k_self});
    auto &flow = h.responder->chats[k_chat].flow;
    require(flow.addressed && flow.unseen.size() == 1, "a poke on her makes the planner look");
    co_await h.responder->run_turn(k_chat);
    std::string last;
    for (const auto &item : h.planner->requests.back()) last += text_of(item);
    require(last.contains("没戳成"), "it tried to poke back (no live session here): " + last);
    co_await tasks.join();
}

Task<> test_stickers() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-stickers-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "stickers");
    std::ofstream(dir / "stickers" / "a.png", std::ios::binary) << "PNG";
    h.config.stickers.enabled = true;
    sticker::Collector collector(h.config.stickers, dir, h.store, [&tasks](Task<> task) { tasks.spawn(std::move(task)); });
    h.responder->stickers = &collector;
    const auto add = [&](std::string sha1, std::string description, std::string tags) {
        const auto id = *h.store.add_sticker({.sha1 = sha1, .path = "stickers/a.png", .media_type = "image/png", .first_seen = 1});
        std::ignore = h.store.describe_sticker(id, description, tags, "registered");
        return id;
    };
    std::ignore = add("h1", "一只猫开心地转圈", "开心、好耶");
    const auto speechless = add("h2", "一只猫瞪大眼睛，配字\"啊？\"", "无语、震惊");

    // The planner looks for a sticker, sees the candidates and sends one.
    h.planner->answer = [speechless](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        const auto last = text_of(history.back());
        if (last.contains("她发了表情包")) return analysed("发完了", test::tool_call("stay_silent", R"({"reason":"发完了"})"));
        if (last.contains("找到这些")) {
            return analysed("这张瞪眼的合适", test::tool_call("send_sticker", std::format(R"({{"sticker":"s{}"}})", speechless)));
        }
        return analysed("有点无语，发个表情", test::tool_call("find_sticker", R"({"feeling":"无语"})"));
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("我把作业落在地铁上了")});
    co_await h.responder->run_turn(k_chat);
    const auto &requests = h.planner->requests;
    require(requests.size() == 3 && text_of(requests[1].back()).starts_with(std::format("找到这些：\ns{} 标签：无语、震惊", speechless)),
            "find_sticker shows the closest stickers first: " + text_of(requests[1].back()));
    require(h.outgoing.size() == 1 && h.outgoing[0].front().type == "image" &&
                h.stored_text(h.next_sent) == "[表情: 一只猫瞪大眼睛，配字\"啊？\"]",
            "the sticker goes out and is stored as what it shows");
    require(text_of(requests[0].front()).contains("先用 find_sticker"), "the planner is told how to use stickers");

    // 复读 of a sticker sends the same sticker again.
    onebot::Segment cat{.type = "image"};
    cat.data["url"] = "https://multimedia.nt.qq.com.cn/cat";
    cat.data["sub_type"] = i64{1};
    cat.data["summary"] = "[动画表情]";
    h.clock += 120;
    std::ignore = h.say(2, 20002, "小红", {cat});
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return analysed("好了", test::tool_call("stay_silent", R"({"reason":"好了"})"));
        return analysed("跟一张", test::tool_call("repeat", R"({"target":")" + line_number(history, "小红") + R"("})"));
    };
    co_await h.responder->run_turn(k_chat);
    require(h.outgoing.size() == 2 && h.outgoing[1].front().type == "image" &&
                onebot::data_string(h.outgoing[1].front(), "file") == "https://multimedia.nt.qq.com.cn/cat",
            "a sticker is repeated as the same sticker");
    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

/// A text 复读: the planner repeats one line of a two-person chain, it goes out
/// once as it is and is stored as hers, and the next round sees the receipt.
/// Both planner modes, and a text long enough to live on the heap (the
/// repeatable limit is 20 code points).
Task<> test_text_repeat() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    std::string needle;
    std::string target;
    h.planner->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"复读完了"})")};
        target = line_number(history, needle);
        return std::vector{test::tool_call("repeat", R"({"target":")" + target + R"("})")};
    };
    const auto require_one_repeat = [&](std::string_view text, usize calls_before) {
        require(h.sent == std::vector<std::string>{std::string(text)},
                "the repeat is sent once, exactly " + std::string(text) + "; sent " + std::to_string(h.sent.size()) + " message(s)");
        const auto stored = h.store.message(k_chat, h.next_sent);
        require(stored.has_value() && *stored && (*stored)->from_self && (*stored)->text == text,
                "the repeat is stored as her own line: " + h.stored_text(h.next_sent));
        require(h.planner->requests.size() == calls_before + 2 &&
                    text_of(h.planner->requests.back().back()).contains("她复读了 " + target + "。"),
                "the planner sees the repeat went out: " + text_of(h.planner->requests.back().back()));
        h.sent.clear();
    };

    // The default: the writer writes her replies, repeat is the planner's own.
    needle = "小明(";
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("+1")});
    std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("+1")});
    auto before = h.planner->requests.size();
    co_await h.responder->run_turn(k_chat);
    require_one_repeat("+1", before);

    // A longer line: its bytes are on the heap, not in std::string's buffer.
    const std::string long_text = "这是一条用来覆盖堆字符串的复读文本";
    needle = long_text;
    std::ignore = h.say(3, 20001, "小明", {onebot::text_segment(long_text)});
    std::ignore = h.say(4, 20002, "小红", {onebot::text_segment(long_text)});
    before = h.planner->requests.size();
    co_await h.responder->run_turn(k_chat);
    require_one_repeat(long_text, before);

    // The planner writes her replies: the repeat path is the same.
    h.config.model.planner_writes = true;
    h.restart(tasks);
    needle = "阿明(";
    std::ignore = h.say(5, 20003, "阿明", {onebot::text_segment("+1")});
    std::ignore = h.say(6, 20004, "阿红", {onebot::text_segment("+1")});
    before = h.planner->requests.size();
    co_await h.responder->run_turn(k_chat);
    require_one_repeat("+1", before);
    co_await tasks.join();
}

Task<> test_several_calls_a_round() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("在追")};
    };
    // A reply and the end of the turn in one answer: both run, in order.
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        const auto target = line_number(history, "新番");
        return std::vector{test::text_answer("小明在问她，答一句就够了"),
                           test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","intent":"说在追"})", "toolu_1"),
                           test::tool_call("stay_silent", R"({"reason":"说完了"})", "toolu_2")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 新番追了吗")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"在追"} && h.planner->requests.size() == 1, "one round: she replied, then stopped");
    const auto &record = h.responder->chats[k_chat].records.back();
    require(record.outcomes.size() == 2 && record.outcomes[0].receipt.starts_with("她回复了") && record.outcomes[1].receipt == "好。",
            "each call has its result");

    // Calls after a wait are not run: the planner looks again first.
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"算了"})")};
        const auto target = line_number(history, "那你");
        return std::vector{test::tool_call("wait", R"({"seconds":5})", "toolu_3"),
                           test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","intent":"再答"})", "toolu_4")};
    };
    std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("那你看第几集了")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent.size() == 1, "the reply after the wait was not sent");
    const auto &second = h.planner->requests.back();
    require(text_of(second.back()).contains("等了") && text_of(second.back()).contains("没有执行"), "the planner is told which ran");
    co_await tasks.join();
}

Task<> test_planner_mistakes() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("在追")};
    };
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        return std::vector{
            test::tool_call("reply", R"({"target":")" + line_number(history, "新番") + R"(","style":"short","intent":"说在追"})")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 新番追了吗")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"在追"}, "she has a line of her own");

    // A tool that does not exist, one that is off here, a wait without
    // seconds, her own line as a target: each gets a receipt, and the round
    // goes on.
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"算了"})")};
        return std::vector{test::tool_call("dance", "{}", "toolu_1"), test::tool_call("search_web", R"({"query":"新番"})", "toolu_2"),
                           test::tool_call("wait", R"({"reason":"等他说完"})", "toolu_3"),
                           test::tool_call("reply",
                                           R"({"target":")" + line_number(history, "(她自己)") + R"(","style":"short","intent":"再说"})",
                                           "toolu_4")};
    };
    std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("第几集了")});
    const auto before = h.planner->requests.size();
    co_await h.responder->run_turn(k_chat);
    require(h.planner->requests.size() == before + 2, "the turn went on to another round");
    const auto &records = h.responder->chats[k_chat].records;
    const auto &outcomes = records[records.size() - 2].outcomes;
    std::string receipts;
    for (const auto &outcome : outcomes) receipts += "[" + outcome.receipt + "]";
    require(outcomes.size() == 4 && outcomes[0].receipt == "没有 dance 这个工具。" && outcomes[1].receipt == "现在用不了 search_web。" &&
                outcomes[2].receipt.starts_with("没说等多少秒") && outcomes[3].receipt.ends_with(" 是她自己说的，选别人的一条。"),
            "each mistake has its receipt: " + receipts);
    require(h.sent.size() == 1 && h.writer->requests.size() == 1, "nothing more was sent");
    co_await tasks.join();
}

Task<> test_tool_limits() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.model.web_search = true;
    // The planner keeps searching, a round at a time, until it is told to stop.
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (text_of(history.back()).contains("这次已经用过")) return std::vector{test::tool_call("stay_silent", R"({"reason":"查不到"})")};
        return std::vector{test::tool_call("search_web", R"({"query":"今天的新闻"})")};
    };
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("没什么大新闻")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 今天有什么新闻")});
    co_await h.responder->run_turn(k_chat);
    const auto &requests = h.planner->requests;
    require(requests.size() == 4 && h.writer->requests.size() == 2, "two searches a turn, then a receipt and silence");
    require(text_of(requests[3].back()).contains("这次已经用过 2 次 search_web 了"), "the receipt counts the turn's searches");

    // The count is per turn.
    std::ignore = h.say(2, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 再查查")});
    co_await h.responder->run_turn(k_chat);
    require(requests.size() == 8 && h.writer->requests.size() == 4, "a new turn searches again");
    co_await tasks.join();
}

Task<> test_private_chats() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.chat.private_users = {20001};
    const store::ChatKey friend_chat{.type = "private", .id = 20001};
    const auto say = [&](i64 id, std::string text) {
        h.clock += 5;
        return h.responder->ingest({.time = h.clock,
                                    .self_id = k_self,
                                    .message_type = "private",
                                    .message_id = id,
                                    .user_id = 20001,
                                    .sender = {.user_id = 20001, .nickname = "小明"},
                                    .message = {onebot::text_segment(std::move(text))}});
    };
    // The planner waits; the friend writes again, which ends the wait.
    h.responder->realtime = true;
    h.responder->observer = [&](const store::ChatKey &, const chat::Plan &plan, const auto &) {
        if (plan.wait > 0) {
            tasks.spawn([](auto *say) -> Task<> {
                std::ignore = (*say)(2, "我是说今天");
                co_return;
            }(&say));
        }
    };
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (text_of(history.back()).contains("等了")) return std::vector{test::tool_call("stay_silent", R"({"reason":"等他说完"})")};
        return std::vector{test::tool_call("wait", R"({"seconds":60})")};
    };
    require(say(1, "你说").has_value(), "a private message is answered");
    const auto started = std::chrono::steady_clock::now();
    co_await h.responder->run_turn(friend_chat);
    require(std::chrono::steady_clock::now() - started < std::chrono::seconds(30), "the new message ended the wait");
    const auto &requests = h.planner->requests;
    require(requests.size() == 2 && text_of(requests[1].back()).contains("对方发来了新消息") &&
                text_of(requests[1].back()).contains("我是说今天"),
            "and the planner sees it");
    const auto system = text_of(requests[0].front());
    require(system.contains("这是私聊") && !system.contains("先弄清每条新消息是对谁说的"), "the private rules, not the group's: " + system);
    co_await tasks.join();
}

Task<> test_no_pokes_in_private() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.chat.private_users = {20001};
    const store::ChatKey friend_chat{.type = "private", .id = 20001};
    h.clock += 5;
    std::ignore = h.responder->ingest({.time = h.clock,
                                       .self_id = k_self,
                                       .message_type = "private",
                                       .message_id = 1,
                                       .user_id = 20001,
                                       .sender = {.user_id = 20001, .nickname = "小明"},
                                       .message = {onebot::text_segment("戳你一下")}});
    // poke is not offered in a private chat; a call anyway is not run.
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"好了"})")};
        return std::vector{test::tool_call("poke", R"({"target":")" + line_number(history, "戳你") + R"("})")};
    };
    co_await h.responder->run_turn(friend_chat);
    const auto &requests = h.planner->requests;
    require(!std::ranges::contains(h.planner->tools.front(), std::string("poke"), &provider::ToolDefinition::name), "no poke offered");
    require(requests.size() == 2 && text_of(requests[1].back()).contains("现在用不了 poke。") &&
                !text_of(requests[1].back()).contains("没戳成"),
            "the call gets a receipt and no poke is tried: " + text_of(requests[1].back()));
    co_await tasks.join();
}

Task<> test_history_survives_many_turns() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.planner->answer = [](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return analysed("只是闲聊，不用接", test::tool_call("stay_silent", R"({"reason":"闲聊"})"));
    };
    // A fresh database: row ids start at 1, so the window's anchor is 0.
    for (i64 id = 1; id <= 9; ++id) {
        std::ignore = h.say(id, 20001, "小明", {onebot::text_segment("第" + std::to_string(id) + "句")});
        co_await h.responder->run_turn(k_chat);
    }
    const auto &requests = h.planner->requests;
    require(requests.size() == 9, "a cycle per line");
    for (usize i = 1; i < requests.size(); ++i) {
        require(stable_text(requests[i]).starts_with(stable_text(requests[i - 1])),
                "nothing is folded while the window has not moved (turn " + std::to_string(i + 1) + ")");
    }
    // A keep-alive sends a prompt up to its breakpoint: what the next turn
    // starts with, without the tail.
    for (usize i = 0; i + 1 < requests.size(); ++i) {
        const auto warm = chat::detail::warm_prefix(requests[i]);
        require(warm && !text_of(warm->back()).contains("现在是"), "a planner prompt has a breakpoint right before its tail");
        std::string sent;
        for (const auto &item : *warm) sent += text_of(item);
        std::string next;
        for (const auto &item : requests[i + 1]) next += text_of(item);
        require(next.starts_with(sent), "and the next turn's prompt starts with what the keep-alive sends");
    }
    co_await tasks.join();
}

/// After a restart her rounds about the lines still shown come back.
Task<> test_rounds_survive_a_restart() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        std::string seen;
        for (const auto &item : history) seen += text_of(item);
        if (seen.contains("她回复了")) return analysed("说过了，等他考完", test::tool_call("stay_silent", R"({"reason":"等他回"})"));
        if (seen.contains("考试")) {
            const auto target = line_number(history, "考试");
            return analysed("小明明天考试，祝他顺利，考完再问",
                            test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","intent":"祝他顺利"})"));
        }
        return analysed("闲聊", test::tool_call("stay_silent", R"({"reason":"闲聊"})"));
    };
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("加油")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 我明天考试")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"加油"}, "she answers before the restart");

    h.restart(tasks);
    std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("今天好热")});
    co_await h.responder->run_turn(k_chat);
    std::string seen;
    for (const auto &item : h.planner->requests.back()) seen += text_of(item);
    require(seen.contains("小明明天考试，祝他顺利，考完再问") && seen.contains("重启前的记录") && seen.contains("等他考完"),
            "what she thought and did before the restart is in her history:\n" + seen);
    co_await tasks.join();
}
/// The window keeps the lines it would drop until their summary is stored.
Task<> test_window_waits_for_its_summary() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.chat.context_messages = 4;
    retrieval::Retriever retriever(h.config.memory, h.store);
    retriever.backend = [](std::vector<std::string>, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
        co_return lighter::outcome_error(Error::protocol("no embeddings here"));
    };
    memory::Memory memory(h.config.memory, "lilia", 480, h.store, retriever);
    auto summarizer = std::make_shared<test::FakeProvider::State>();
    bool fails = true;
    summarizer->answer = [&fails](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (fails) return std::nullopt;
        return std::vector{test::tool_call("record_summary", R"({"summary":"小明在数数","recall_cues":["数数"]})")};
    };
    memory.summarizer = test::fake_provider(summarizer);
    h.responder->memory = &memory;
    // Spawned work (indexing, summaries) runs when the test says so.
    std::vector<Task<>> spawned;
    h.responder->spawn = [&spawned](Task<> task) { spawned.push_back(std::move(task)); };
    const auto drain = [&]() -> Task<> {
        while (!spawned.empty()) {
            auto task = std::move(spawned.back());
            spawned.pop_back();
            co_await std::move(task);
        }
    };
    const auto rows = [&] {
        std::vector<i64> out;
        for (const auto &message : h.responder->log_window(k_chat)) out.push_back(message.row_id);
        return out;
    };
    i64 said = 0; // a fresh database: row ids are the message ids
    const auto say_up_to = [&](i64 last) {
        while (said < last) std::ignore = h.say(++said, 20001, "小明", {onebot::text_segment(std::to_string(said))});
    };
    say_up_to(8);
    require(rows() == std::vector<i64>({5, 6, 7, 8}), "the first window: the newest four");
    co_await drain();
    say_up_to(13);
    // Past twice the window: the lines up to #9 are to be summarised; the
    // summary fails, so they stay in view.
    require(rows().size() == 9, "nothing is dropped before its summary");
    co_await drain();
    say_up_to(14);
    require(rows().size() == 10 && h.responder->chats[k_chat].pending_anchor == 9, "still waiting, up to two and a half windows");
    say_up_to(15);
    require(rows() == std::vector<i64>({10, 11, 12, 13, 14, 15}), "past that, the window moves anyway, to where it meant to");

    fails = false;
    say_up_to(19);
    require(rows().size() == 10 && h.responder->chats[k_chat].pending_anchor == 15, "the next move waits for its summary too");
    co_await drain();
    require(rows() == std::vector<i64>({16, 17, 18, 19}), "stored: the window moves to the summarised row");
    require(*h.store.last_summary_row(k_chat, store::k_window_summary) == 15, "and the summary covers what it dropped");
    co_await drain();
    co_await tasks.join();
}

/// The planner owns long-term memory: remember her own facts and a person's,
/// then correct and forget them by the ids the tail shows.
Task<> test_memory_tools() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.memory.enabled = true;
    h.config.memory.facts = true;
    h.config.model.planner_writes = true;
    h.responder->self = {.user_id = 30003, .nickname = "lilia"};

    retrieval::Retriever retriever(h.config.memory, h.store);
    retriever.backend = [](std::vector<std::string> texts, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
        std::vector<retrieval::Vector> out;
        out.reserve(texts.size());
        for (const auto &text : texts) {
            // The two "写代码" facts are alike; an unrelated fact is not.
            if (text.contains("写代码"))
                out.push_back(retrieval::Vector{1, 0, 0, 0});
            else if (text.contains("猫"))
                out.push_back(retrieval::Vector{0, 1, 0, 0});
            else if (text.contains("杭州"))
                out.push_back(retrieval::Vector{0, 0, 1, 0});
            else
                out.push_back(retrieval::Vector{0, 0, 0, 1});
        }
        co_return out;
    };
    memory::Memory memory(h.config.memory, "莉莉娅", 480, h.store, retriever);
    memory.now = [&h] { return h.clock; };
    h.responder->memory = &memory;

    const auto facts_of = [&h](i64 person) {
        auto facts = h.store.facts(person, 0);
        require(facts.has_value(), "read facts");
        return std::move(*facts);
    };

    // 1. remember target=self writes a fact about her; the planner then ends
    // the turn.
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"记完了"})", "call_silent_1")};
        return analysed("记下她自己的事",
                        test::tool_call("remember", R"({"target":"self","fact":"她喜欢深夜写代码"})", "call_remember_self"));
    };
    std::ignore = h.say(1, 10001, "小明", {onebot::at_segment(30003), onebot::text_segment(" 在吗")}, 30003);
    co_await h.responder->run_turn(k_chat);
    auto own = facts_of(30003);
    require(own.size() == 1 && own.front().fact.contains("深夜写代码"), "remember target=self stores her fact");
    const auto self_fact = own.front().id;
    require(h.store.add_fact({.person_id = 30003, .fact = "她养了一只猫", .quote = "q", .chat = k_chat, .time = h.clock}).has_value(),
            "an unrelated self fact to keep");

    // 2. remember target=10001 writes a fact about that real user.
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"记完了"})", "call_silent_2")};
        return analysed("再记下阿明的事",
                        test::tool_call("remember", R"({"target":"10001","fact":"10001住在杭州"})", "call_remember_user"));
    };
    std::ignore = h.say(2, 10001, "小明", {onebot::at_segment(30003), onebot::text_segment(" 我住杭州")}, 30003);
    co_await h.responder->run_turn(k_chat);
    auto person = facts_of(10001);
    require(person.size() == 1 && person.front().fact.contains("住在杭州"), "remember target=10001 stores a real user's fact");
    const auto person_fact = person.front().id;
    require(h.store.add_fact({.person_id = 10001, .fact = "喜欢爬山", .quote = "q", .chat = k_chat, .time = h.clock}).has_value(),
            "another fact about the same person to keep");

    // 3. Next turn: both facts are shown with their store ids, and the tail
    // says how an outdated one can be corrected.
    h.planner->answer = [](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"看看记忆"})", "call_silent_3")};
    };
    std::ignore = h.say(3, 10001, "小明", {onebot::at_segment(30003), onebot::text_segment(" 你还记得我吗")}, 30003);
    co_await h.responder->run_turn(k_chat);
    const auto shown = text_of(h.planner->requests.back().back());
    require(shown.contains(std::format("[f{}]", self_fact)), "self notes show the fact id: " + shown);
    require(shown.contains(std::format("[f{}]", person_fact)), "known facts show the fact id: " + shown);
    require(shown.contains("update_fact") && shown.contains("forget_fact"), "the tail says an outdated fact can be corrected: " + shown);

    // 4. update_fact changes what that record says.
    h.planner->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"改完了"})", "call_silent_4")};
        return analysed(
            "改掉旧说法",
            test::tool_call("update_fact", std::format(R"({{"fact_id":{},"fact":"她喜欢早起写代码"}})", self_fact), "call_update"));
    };
    std::ignore = h.say(4, 10001, "小明", {onebot::at_segment(30003), onebot::text_segment(" 你是不是改作息了")}, 30003);
    co_await h.responder->run_turn(k_chat);
    own = facts_of(30003);
    const auto rewritten = std::ranges::any_of(own, [](const store::PersonFact &fact) { return fact.fact.contains("早起写代码"); });
    const auto old_gone = std::ranges::none_of(own, [](const store::PersonFact &fact) { return fact.fact.contains("深夜"); });
    const auto cat_kept = std::ranges::any_of(own, [](const store::PersonFact &fact) { return fact.fact.contains("猫"); });
    require(own.size() == 2 && rewritten && old_gone && cat_kept, "update_fact rewrites only the record named by fact_id");

    // 5. forget_fact deletes the record named by fact_id.
    h.planner->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"忘完了"})", "call_silent_5")};
        return analysed("忘掉这条", test::tool_call("forget_fact", std::format(R"({{"fact_id":{}}})", person_fact), "call_forget"));
    };
    std::ignore = h.say(5, 10001, "小明", {onebot::at_segment(30003), onebot::text_segment(" 忘了刚才说的")}, 30003);
    co_await h.responder->run_turn(k_chat);
    const auto remaining = facts_of(10001);
    require(remaining.size() == 1 && remaining.front().fact.contains("爬山") && !remaining.front().fact.contains("杭州"),
            "forget_fact deletes only the record named by fact_id");
    co_await tasks.join();
}

Task<> test_expressions_picked_while_planning() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.learning.enabled = true;
    // Merged by style, so six styles.
    for (i64 i = 0; i < 6; ++i) std::ignore = h.store.learn_expression(k_chat, std::format("情景{}", i), std::format("说“草{}”", i), 1);
    auto selector = std::make_shared<test::FakeProvider::State>();
    selector->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("select_expressions", R"({"ids":[1]})")};
    };
    h.responder->selector = test::fake_provider(selector);
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        const auto newest = line_number(history, "离谱");
        const auto target = newest != "#0" ? newest : line_number(history, "你看这个");
        return std::vector{test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","intent":"接一句"})")};
    };
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("草")};
    };

    // Called: picked once, beside the planner (without its intent), and used.
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 你看这个")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"草"}, "she replies");
    require(selector->requests.size() == 1 && !text_of(selector->requests[0].back()).contains("她想表达的意思"),
            "the expressions were picked once, without the planner's intent");
    require(text_of(h.writer->requests.back().back()).contains("，可以说“草"), "and reach the writer");
    require(h.planner->requests.size() == 2, "the selector has its own client");

    // Not called: picked after the planner, with its intent.
    h.clock += 600;
    std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("真的离谱")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent.size() == 2 && selector->requests.size() == 2 &&
                text_of(selector->requests[1].back()).contains("她想表达的意思：接一句"),
            "a reply nobody asked for picks after the planner decides");
    co_await tasks.join();
}

Task<> test_reply_style_long_and_jargon() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.learning.enabled = true;
    h.config.learning.jargon = true;
    for (i64 i = 0; i < 6; ++i) std::ignore = h.store.learn_expression(k_chat, std::format("情景{}", i), std::format("说“草{}”", i), 1);
    std::ignore = h.store.set_jargon_manual("T0", "最强一档", h.clock);

    auto selector = std::make_shared<test::FakeProvider::State>();
    selector->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("select_expressions", R"({"ids":[1]})")};
    };
    h.responder->selector = test::fake_provider(selector);

    learn::Learner learner(h.config.learning, h.config.chat.name, h.config.chat.aliases, h.store, test::fake_provider(selector),
                           [&tasks](Task<> task) { tasks.spawn(std::move(task)); });
    h.responder->learner = &learner;

    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        const auto target = line_number(history, "详细讲讲");
        return std::vector{test::tool_call("reply", R"({"target":")" + target + R"(","style":"long","intent":"详细解释背景"})")};
    };
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("\n\n事情是这样的（这是背景说明），需要注意两点。\n\n第一点是……\n\n第二点是……。\n\n")};
    };

    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("T0 是什么意思，详细讲讲")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"事情是这样的（这是背景说明），需要注意两点。\n第一点是……\n第二点是……。"},
            "long reply keeps CJK asides in parenthetical explanation, trims blank lines, and keeps trailing punctuation");
    require(selector->requests.empty(), "select_habits was skipped for ReplyStyle::LONG");
    require(!h.writer->requests.empty() && text_of(h.writer->requests.back().back()).contains("群里常见黑话和梗：\n"),
            "jargon notes reached writer history");
    require(text_of(h.writer->requests.back().back()).contains("T0：最强一档"), "specific jargon term reached writer history");
    co_await tasks.join();
}

Task<> test_cross_group_frequent_terms() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const store::ChatKey other_chat{.type = "group", .id = 9999};
    h.config.learning.enabled = true;
    h.config.learning.jargon = true;
    h.config.learning.expression_groups = {{k_chat.id}};
    h.config.learning.jargon_groups = {{k_chat.id}};

    // Learn expressions in other_chat (not shared with k_chat by default)
    for (i64 i = 0; i < 6; ++i) {
        std::ignore = h.store.learn_expression(other_chat, std::format("情景{}", i), std::format("用“热词{}”", i), 1);
    }
    // But k_chat has "热词0" through "热词5" in frequent_terms
    std::vector<store::TermTally> tallies;
    for (i64 i = 0; i < 6; ++i) {
        tallies.push_back({.term = std::format("热词{}", i), .count = 10, .message_count = 10});
    }
    std::ignore = h.store.merge_frequent_terms(k_chat, tallies, h.clock, 100);

    // Also jargon in other_chat
    auto jargon = h.store.add_jargon_hit("T0", other_chat, "这个T0太强了", h.clock, 5);
    require(jargon.has_value(), "add jargon hit");
    std::ignore = h.store.set_jargon_inference(jargon->id, "最强一档", 1, 4, false);
    // And k_chat has lowercase "t0" in frequent_terms
    std::ignore = h.store.merge_frequent_terms(k_chat, {{.term = "t0", .count = 10, .message_count = 10}}, h.clock, 100);

    auto selector = std::make_shared<test::FakeProvider::State>();
    selector->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("select_expressions", R"({"ids":[1]})")};
    };
    h.responder->selector = test::fake_provider(selector);

    learn::Learner learner(h.config.learning, h.config.chat.name, h.config.chat.aliases, h.store, test::fake_provider(selector),
                           [&tasks](Task<> task) { tasks.spawn(std::move(task)); });
    h.responder->learner = &learner;

    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        const auto target = line_number(history, "你看这个");
        return std::vector{test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","intent":"接一句"})")};
    };
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("确实")};
    };

    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("T0 真的很强，你看这个")});
    co_await h.responder->run_turn(k_chat);
    require(!selector->requests.empty(), "expressions were selected because frequent_terms bridged the groups");
    require(text_of(selector->requests.front().back()).contains("用“热词"), "frequent terms allowed expressions from other group");
    require(!h.writer->requests.empty() && text_of(h.writer->requests.back().back()).contains("T0：最强一档"),
            "cross-group jargon with lowercase frequent term was retained");
    co_await tasks.join();
}

Task<> test_the_planner_writes() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.model.planner_writes = true;
    // First a text with nothing left after repair, then one without text,
    // then one to send.
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        const auto last = text_of(history.back());
        if (last.contains("她回复了")) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        const auto target = line_number(history, "在吗");
        if (last.contains("text 是空的"))
            return std::vector{
                test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","to_her":"called","text":"在的"})")};
        if (last.contains("什么都不剩"))
            return std::vector{test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","to_her":"called"})")};
        return std::vector{
            test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","to_her":"called","text":"（点头）"})")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 在吗")});
    co_await h.responder->run_turn(k_chat);
    const auto &requests = h.planner->requests;
    require(h.sent == std::vector<std::string>{"在的"} && h.writer->requests.empty(), "what the planner wrote goes out; no writer call");
    require(requests.size() == 4, "a text with nothing left and a missing one are sent back: " + std::to_string(requests.size()));
    const auto system = text_of(requests.front().front());
    require(system.contains("就是莉莉娅") && system.contains("- text：") && system.contains("贴吧的回复风格") &&
                !system.contains("不要替她写台词") && !system.contains("intent"),
            "it speaks as her, with the writer's voice");
    const auto &tools = h.planner->tools.front();
    require(std::ranges::contains(tools.front().input_schema.required, std::string("text")), "reply asks for the text");
    co_await tasks.join();
}

Task<> test_reminders() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        const auto last = text_of(history.back());
        if (last.contains("提醒到了") && !last.contains("她回复了")) {
            return std::vector{test::tool_call("reply", R"({"target":")" + line_number(history, "提醒到了") +
                                                            R"(","style":"short","to_her":"called","intent":"喊人"})")};
        }
        if (last.contains("定好了：r1"))
            return std::vector{test::tool_call("set_reminder", R"({"minutes":30,"note":"不用了的"})"),
                               test::tool_call("cancel_reminder", R"({"reminder":"r2"})"),
                               test::tool_call("stay_silent", R"({"reason":"等十分钟"})")};
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"好了"})")};
        return std::vector{test::tool_call("set_reminder", R"({"minutes":10,"note":"喊小明上线"})")};
    };
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("小明上线了")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 十分钟后叫我")});
    co_await h.responder->run_turn(k_chat);
    const auto pending = *h.store.pending_reminders(k_chat);
    require(pending.size() == 1 && pending[0].note == "喊小明上线" && pending[0].due == h.clock + 600,
            "set for ten minutes; the second was cancelled");
    require(text_of(h.planner->requests[1].back()).contains("r1 ") && text_of(h.planner->requests[1].back()).contains("喊小明上线"),
            "pending reminders are listed for the planner");
    const auto &outcomes = h.responder->chats[k_chat].records.back().outcomes;
    require(outcomes.size() == 3 && outcomes[1].receipt == "r2 取消了。", "a reminder can be cancelled");
    require(h.sent.empty(), "nothing said yet");

    h.clock += 300;
    require(h.responder->fire_reminders().empty(), "not due yet");
    h.clock += 301;
    require(h.responder->fire_reminders() == std::vector<store::ChatKey>{k_chat}, "due: it calls her");
    require(h.notices().back().contains("定的提醒到了：喊小明上线"), "as a line of the chat: " + h.notices().back());
    const auto before = h.planner->requests.size();
    co_await h.responder->run_turn(k_chat);
    require(h.planner->requests.size() > before, "a turn");
    const auto tail = text_of(h.planner->requests[before].back());
    require(tail.contains("（提醒）") && tail.contains("是她自己定的提醒，到时间了"), "the planner sees why it was woken: " + tail);
    require(h.sent == std::vector<std::string>{"小明上线了"}, "and acts on it");
    require(h.store.pending_reminders(k_chat)->empty() && h.responder->fire_reminders().empty(), "a reminder fires once");
    co_await tasks.join();
}

/// The snapshot itself: readable status, real receipts, no message text, and
/// every changing part reflected.
Task<> test_self_state_snapshot() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    auto &state = h.responder->chats[k_chat];
    const i64 incoming_time = h.clock - 600;
    const i64 sent_time = h.clock - 60;
    std::ignore = h.store.add_message({.chat = k_chat,
                                       .message_id = 501,
                                       .sender_id = 20001,
                                       .sender_name = "小明",
                                       .time = incoming_time,
                                       .segments_json = "[]",
                                       .text = "INCOMING_BODY_MUST_NOT_LEAK"});
    std::ignore = h.store.add_message({.chat = k_chat,
                                       .message_id = 502,
                                       .sender_id = k_self,
                                       .sender_name = "lilia",
                                       .time = sent_time,
                                       .segments_json = "[]",
                                       .text = "SENT_BODY_MUST_NOT_LEAK",
                                       .from_self = true});

    // Four completed behaviors. The outcomes are the receipts the tools gave;
    // kinds stay at the default SUCCEEDED even where sending failed, so a
    // snapshot that trusted `kind` would get the last one wrong.
    state.records.push_back(recorded("stay_silent", R"({"reason":"不想插话"})", "call_silent", "好。", "先看看"));
    state.records.push_back(recorded("wait", R"({"seconds":3,"reason":"等他说完"})", "call_wait", "等了 3 秒。"));
    state.records.push_back(recorded("reply", R"({"target":"#1","style":"short","intent":"回一句"})", "call_failed", "没发出去。"));
    state.records.push_back(
        recorded("reply", R"({"target":"#2","style":"short","intent":"回一句"})", "call_sent", "她回复了 #2，说的话在上面的聊天记录里。"));
    const store::StoredMessage unseen{.chat = k_chat, .message_id = 503, .sender_id = 20002, .text = "UNSEEN_BODY"};
    state.flow.unseen = {unseen, unseen};
    // The records are this turn's past; the snapshot may exclude the cycle
    // still in flight.
    state.cycles = 2;

    const i64 due = h.clock + 5400;
    const auto reminder = h.store.add_reminder({.chat = k_chat, .created = h.clock, .due = due, .note = "REMINDER_NOTE_A"});
    require(reminder.has_value(), "the test reminder is stored");

    const auto snapshot = chat::detail::self_state(h.responder.get(), k_chat, "刚睡醒");
    require(snapshot.size() <= 4096, "the snapshot is bounded: " + std::to_string(snapshot.size()) + " bytes");
    require(snapshot.contains("刚睡醒"), "presence is part of it: " + snapshot);
    require(snapshot.contains("stay_silent") && snapshot.contains("不想插话") && snapshot.contains("好。"),
            "a silent turn keeps its reason and receipt: " + snapshot);
    require(snapshot.contains("等了 3 秒。"), "a wait receipt is shown as it was: " + snapshot);
    require(snapshot.contains("没发出去。") && snapshot.contains("她回复了 #2"),
            "a failed send and a sent reply stay distinguishable: " + snapshot);
    require(contains_any(snapshot, {"simulated", "模拟", "outbox"}), "the fake outbox reads as simulated: " + snapshot);
    require(!snapshot.contains("INCOMING_BODY_MUST_NOT_LEAK") && !snapshot.contains("SENT_BODY_MUST_NOT_LEAK") &&
                !snapshot.contains("UNSEEN_BODY"),
            "no message text in the snapshot: " + snapshot);
    require(shows_time(snapshot, incoming_time) && shows_time(snapshot, sent_time),
            "latest received and latest sent carry their times: " + snapshot);
    require(shows_time(snapshot, due), "the next reminder due time is shown: " + snapshot);

    state.flow.unseen.clear();
    const auto without_unseen = chat::detail::self_state(h.responder.get(), k_chat, "刚睡醒");
    require(without_unseen != snapshot, "unseen messages change the snapshot");

    require(h.store.end_reminder(k_chat, *reminder, "cancelled").has_value(), "the test reminder ends");
    const auto without_reminder = chat::detail::self_state(h.responder.get(), k_chat, "刚睡醒");
    require(without_reminder != without_unseen, "pending reminders change the snapshot");

    // Without an outbox and session there is no transport to claim.
    auto outbox = std::move(h.responder->outbox);
    h.responder->outbox = {};
    const auto no_transport = chat::detail::self_state(h.responder.get(), k_chat, "刚睡醒");
    require(no_transport != without_reminder, "transport is reflected");
    require(contains_any(no_transport, {"unknown", "未知"}), "no outbox, no session: transport is unknown: " + no_transport);
    h.responder->outbox = std::move(outbox);
    co_return;
}

/// Missing data is unknown; a restored analysis is not a success receipt; the
/// behavior list and the whole text stay bounded.
Task<> test_self_state_unknowns_and_limits() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const store::ChatKey fresh{.type = "group", .id = 8801};
    auto &fresh_state = h.responder->chats[fresh];
    const auto empty = chat::detail::self_state(h.responder.get(), fresh, "");
    require(contains_any(empty, {"unknown", "未知"}), "no messages or records: unknown: " + empty);

    // After a restart only the logged analysis and call summary survive; no
    // receipt. The snapshot must not turn that into "she replied".
    chat::PlannerRecord restored_record{.after_row = 3, .cycle = 1};
    restored_record.output.push_back(test::text_answer("当时：reply #12（看起来成功了）"));
    fresh_state.records.push_back(std::move(restored_record));
    fresh_state.cycles = 2;
    const auto restored = chat::detail::self_state(h.responder.get(), fresh, "");
    require(!restored.contains("她回复了"), "a restored analysis is not a success receipt: " + restored);
    require(contains_any(restored, {"unknown", "未知", "没有回执", "无回执"}), "a missing receipt is unknown: " + restored);

    // A default SUCCEEDED outcome with a failure receipt is still a failure.
    const store::ChatKey failed{.type = "group", .id = 8802};
    h.responder->chats[failed].records.push_back(
        recorded("reply", R"({"target":"#1","style":"short","intent":"回"})", "call_failed", "没发出去。"));
    h.responder->chats[failed].cycles = 2;
    const auto failure = chat::detail::self_state(h.responder.get(), failed, "");
    require(failure.contains("没发出去。"), "the real failure receipt is kept: " + failure);
    require(!failure.contains("她回复了") && !failure.contains("SUCCEEDED"), "the default outcome kind is not read as success: " + failure);

    // At most the six newest completed behaviors.
    const store::ChatKey many{.type = "group", .id = 8803};
    auto &many_state = h.responder->chats[many];
    for (int i = 1; i <= 7; ++i)
        many_state.records.push_back(
            recorded("stay_silent", std::format(R"({{"reason":"OLD_REASON_{}"}})", i), std::format("call_{}", i), "好。"));
    many_state.cycles = 2;
    const auto capped = chat::detail::self_state(h.responder.get(), many, "");
    require(capped.contains("OLD_REASON_7") && capped.contains("OLD_REASON_2") && !capped.contains("OLD_REASON_1"),
            "the six newest behaviors, not the oldest: " + capped);

    // Long reasons and receipts are cut; the whole snapshot is bounded.
    const store::ChatKey long_chat{.type = "group", .id = 8804};
    const std::string long_reason = std::string(400, 'r') + "REASON_TAIL";
    const std::string long_receipt = std::string(4000, 'c') + "RECEIPT_TAIL";
    h.responder->chats[long_chat].records.push_back(
        recorded("stay_silent", std::format(R"({{"reason":"{}"}})", long_reason), "call_long", long_receipt));
    h.responder->chats[long_chat].cycles = 2;
    const auto bounded = chat::detail::self_state(h.responder.get(), long_chat, "");
    require(bounded.size() <= 4096, "a huge receipt stays bounded: " + std::to_string(bounded.size()) + " bytes");
    require(!bounded.contains(std::string(300, 'r')) && !bounded.contains(std::string(300, 'c')) && !bounded.contains("RECEIPT_TAIL"),
            "long fields are cut: " + bounded);
    co_return;
}

/// Another chat's messages, actions and reminders never appear.
Task<> test_self_state_is_per_chat() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const store::ChatKey other{.type = "group", .id = 777};
    h.responder->chats[k_chat].records.push_back(recorded("stay_silent", R"({"reason":"ONLY_A_BEHAVIOR"})", "call_a", "好。"));
    h.responder->chats[other].records.push_back(recorded("stay_silent", R"({"reason":"ONLY_B_BEHAVIOR"})", "call_b", "好。"));
    h.responder->chats[k_chat].cycles = 2;
    h.responder->chats[other].cycles = 2;
    std::ignore = h.store.add_message({.chat = other,
                                       .message_id = 601,
                                       .sender_id = 20002,
                                       .sender_name = "小红",
                                       .time = h.clock,
                                       .segments_json = "[]",
                                       .text = "OTHER_CHAT_BODY"});
    const i64 due_a = h.clock + 900;
    const i64 due_b = h.clock + 7200;
    require(h.store.add_reminder({.chat = k_chat, .created = h.clock, .due = due_a, .note = "A_REMINDER"}).has_value(), "A's reminder");
    require(h.store.add_reminder({.chat = other, .created = h.clock, .due = due_b, .note = "B_REMINDER"}).has_value(), "B's reminder");

    const auto a = chat::detail::self_state(h.responder.get(), k_chat, "");
    const auto b = chat::detail::self_state(h.responder.get(), other, "");
    require(a.contains("ONLY_A_BEHAVIOR") && !a.contains("ONLY_B_BEHAVIOR") && !a.contains("OTHER_CHAT_BODY"),
            "A only sees its own actions: " + a);
    require(b.contains("ONLY_B_BEHAVIOR") && !b.contains("ONLY_A_BEHAVIOR"), "B only sees its own actions: " + b);
    require(shows_time(a, due_a) && !shows_time(a, due_b), "A only sees its own reminder: " + a);
    require(shows_time(b, due_b) && !shows_time(b, due_a), "B only sees its own reminder: " + b);
    co_return;
}

/// The real tool: its receipt goes back to the planner, and only a queried
/// turn passes the snapshot to the writer.
Task<> test_inspect_self_reaches_the_writer() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    chat::detail::Findings findings;
    findings.self_state = "probe";
    require(findings.self_state == "probe", "Findings carries the snapshot");

    const std::string marker = "PREVIOUS_STAY_SILENT_REASON";
    h.planner->answer = [&](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", std::format(R"({{"reason":"{}"}})", marker))};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("先说一句")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent.empty(), "the first turn only chose silence");

    std::string receipt;
    bool replied = false;
    h.planner->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) {
            if (!replied) {
                replied = true;
                receipt = text_of(history.back());
                return std::vector{test::tool_call(
                    "reply", R"({"target":")" + line_number(history, "在吗") + R"(","style":"short","intent":"说在"})", "toolu_reply")};
            }
            return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        }
        return std::vector{test::tool_call("inspect_self", "{}", "toolu_self")};
    };
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("在的")};
    };
    std::ignore = h.say(2, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 在吗")});
    co_await h.responder->run_turn(k_chat);

    require(h.sent == std::vector<std::string>{"在的"}, "the queried turn still replies");
    require(std::ranges::contains(h.planner->tools.front(), std::string("inspect_self"), &provider::ToolDefinition::name),
            "inspect_self is offered to the planner");
    require(receipt.contains(marker), "the receipt to the planner has the previous behavior: " + receipt);
    require(contains_any(receipt, {"simulated", "模拟", "outbox"}), "the receipt says how sending happens now: " + receipt);
    require(h.writer->requests.size() == 1, "one writer call");
    const auto writer_note = text_of(h.writer->requests.front().back());
    require(writer_note.contains(marker), "the writer gets the same non-empty self_state: " + writer_note);
    require(h.outgoing.size() == 1 && h.store.pending_reminders(k_chat)->empty(), "inspect_self sent nothing and created no reminder");

    // A turn that did not ask: the writer gets no snapshot.
    h.planner->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        return std::vector{test::tool_call(
            "reply", R"({"target":")" + line_number(history, "再问") + R"(","style":"short","intent":"说在"})", "toolu_reply")};
    };
    h.writer->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer("嗯")};
    };
    std::ignore = h.say(3, 20002, "小红", {onebot::text_segment("再问一句")});
    co_await h.responder->run_turn(k_chat);
    require(h.writer->requests.size() == 2, "the second reply goes through the writer");
    const auto plain_note = text_of(h.writer->requests.back().back());
    require(!plain_note.contains(marker), "without a query the writer gets no self_state: " + plain_note);

    // The planner-writes pipeline: the receipt alone is enough for the reply.
    h.config.model.planner_writes = true;
    h.restart(tasks);
    std::string writes_receipt;
    h.planner->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) {
            if (writes_receipt.empty()) {
                writes_receipt = text_of(history.back());
                return std::vector{test::tool_call(
                    "reply", R"({"target":")" + line_number(history, "在吗") + R"(","style":"short","to_her":"called","text":"好"})",
                    "toolu_reply")};
            }
            return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        }
        return std::vector{test::tool_call("inspect_self", "{}", "toolu_self")};
    };
    const auto writer_calls = h.writer->requests.size();
    const auto sent_before = h.sent.size();
    std::ignore = h.say(4, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 在吗")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent.size() == sent_before + 1 && h.sent.back() == "好", "the planner wrote her reply");
    require(contains_any(writes_receipt, {"simulated", "模拟", "outbox"}), "the planner-writes receipt is the snapshot: " + writes_receipt);
    require(h.writer->requests.size() == writer_calls, "planner_writes: the writer is not called");
    co_return;
}

/// inspect_self runs once a turn; a second call is refused with the usual
/// limit receipt and has no side effects.
Task<> test_inspect_self_limit() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) {
            if (text_of(history.back()).contains("这次已经用过"))
                return std::vector{test::tool_call("stay_silent", R"({"reason":"看过了"})")};
            return std::vector{test::tool_call("inspect_self", "{}")};
        }
        return std::vector{test::tool_call("inspect_self", "{}")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("看看自己")});
    const auto before = h.store.recent_messages(k_chat, 50)->size();
    co_await h.responder->run_turn(k_chat);

    const auto &requests = h.planner->requests;
    require(requests.size() == 3, "inspect_self, the refused second call, then silence: " + std::to_string(requests.size()));
    require(contains_any(text_of(requests[1].back()), {"simulated", "模拟", "outbox"}), "the first call returned a snapshot");
    const auto refused = text_of(requests[2].back());
    require(refused.contains("这次已经用过 1 次 inspect_self 了"), "the second call is refused: " + refused);
    require(!contains_any(refused, {"simulated", "模拟", "outbox"}), "the refused call did not run: " + refused);
    require(h.sent.empty() && h.outgoing.empty(), "inspect_self sends nothing");
    require(h.store.pending_reminders(k_chat)->empty(), "inspect_self creates no reminder");
    require(h.store.recent_messages(k_chat, 50)->size() == before, "inspect_self stores no message");
    co_return;
}

Task<> test_unallowed_and_ignored_group_persistence() {
    lighter::TaskGroup tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.chat.groups = {k_group};
    h.config.chat.ignore_groups = {99999};

    constexpr i64 unallowed_group = 88888;
    constexpr i64 ignored_group = 99999;
    const store::ChatKey unallowed_chat{.type = "group", .id = unallowed_group};
    const store::ChatKey ignored_chat{.type = "group", .id = ignored_group};

    // 1. Message from unallowed group:
    onebot::MessageEvent msg_unallowed{
        .time = h.clock + 5,
        .self_id = k_self,
        .message_type = "group",
        .message_id = 501,
        .user_id = 20001,
        .group_id = unallowed_group,
        .group_name = "未允许群",
        .sender = {.user_id = 20001, .nickname = "群友"},
        .message = {onebot::text_segment("未允许群消息")},
    };
    auto ret1 = h.responder->ingest(msg_unallowed);
    require(!ret1.has_value(), "unallowed group does not wake turn");
    auto stored1 = h.store.message(unallowed_chat, 501);
    require(stored1.has_value() && *stored1, "unallowed group message IS stored in messages");
    require((*stored1)->text == "未允许群消息", "stored message text matches");

    // 2. Message from ignored group:
    onebot::MessageEvent msg_ignored{
        .time = h.clock + 10,
        .self_id = k_self,
        .message_type = "group",
        .message_id = 502,
        .user_id = 20001,
        .group_id = ignored_group,
        .group_name = "忽略群",
        .sender = {.user_id = 20001, .nickname = "群友"},
        .message = {onebot::text_segment("忽略群消息")},
    };
    auto ret2 = h.responder->ingest(msg_ignored);
    require(!ret2.has_value(), "ignored group does not wake turn");
    require(!chat::chat_allowed(msg_ignored, h.config.chat), "ignored group is not allowed");
    auto stored2 = h.store.message(ignored_chat, 502);
    require(stored2.has_value() && !*stored2, "ignored group message is NOT stored in messages");
    co_return;
}

Task<> test_extended_tools() {
    lighter::TaskGroup tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.learning.enabled = true;
    h.config.model.planner_writes = true;
    h.restart(tasks);

    // Seed 5 expressions into store so expression_candidates has >= k_min_candidates (5)
    std::ignore = h.store.learn_expression(k_chat, "觉得离谱", "用\"笑死\"", 10);
    std::ignore = h.store.learn_expression(k_chat, "打游戏被坑", "说\"这把我的\"", 20);
    std::ignore = h.store.learn_expression(k_chat, "朋友夸奖", "说\"基操勿6\"", 30);
    std::ignore = h.store.learn_expression(k_chat, "晚安", "说\"做个好梦\"", 40);
    std::ignore = h.store.learn_expression(k_chat, "问吃了没", "说\"吃了吃了\"", 50);

    // 1. Test find_expressions tool
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"找到了表达"})")};
        return std::vector{test::tool_call("find_expressions", R"({"situation":"打游戏被坑"})")};
    };
    std::ignore = h.say(101, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 刚才那把太坑了")});
    co_await h.responder->run_turn(k_chat);
    auto requests = std::exchange(h.planner->requests, {});
    require(requests.size() == 2, "find_expressions ran and planner was recalled");
    auto receipt_text = text_of(requests[1].back());
    require(receipt_text.contains("可以借鉴这些说话方式") && receipt_text.contains("这把我的"),
            "find_expressions returned habit candidates: " + receipt_text);

    // 2. Test reply with at = true
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        const auto target = line_number(history, "谁在吗");
        return std::vector{test::tool_call(
            "reply", std::format(R"({{"target":"{}","style":"short","to_her":"called","at":true,"text":"我在的"}})", target))};
    };
    std::ignore = h.say(102, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 谁在吗")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.planner->requests, {});
    require(!h.outgoing.empty(), "reply sent");
    require(h.outgoing.back().size() >= 2 && h.outgoing.back()[0].type == "at", "at_segment prepended");
    auto at_id = onebot::data_integer(h.outgoing.back()[0], "qq");
    require(at_id.has_value() && *at_id == 20001, "at targets the sender of target message");

    // 3. Test react tool
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"回应过了"})")};
        const auto target = line_number(history, "点个赞");
        return std::vector{test::tool_call("react", std::format(R"({{"target":"{}","emoji":"👍"}})", target))};
    };
    std::ignore = h.say(103, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 点个赞")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.planner->requests, {});
    require(requests.size() == 2, "react call made");
    require(text_of(requests[1].back()).contains("回应失败"), "react tried to call action without live session");

    // Test react with unknown emoji
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"算了"})")};
        const auto target = line_number(history, "测未知表情");
        return std::vector{test::tool_call("react", std::format(R"({{"target":"{}","emoji":"非表情未知字符串xyz"}})", target))};
    };
    std::ignore = h.say(104, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 测未知表情")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.planner->requests, {});
    require(requests.size() == 2 && text_of(requests[1].back()).contains("不认识这个表情"), "react with unknown emoji rejected");

    // 4. Test recall_own_message
    // Target is someone else's message
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"撤不回别人的"})")};
        const auto target = line_number(history, "别人的消息");
        return std::vector{test::tool_call("recall_own_message", std::format(R"({{"target":"{}"}})", target))};
    };
    std::ignore = h.say(105, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 别人的消息")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.planner->requests, {});
    require(requests.size() == 2 && text_of(requests[1].back()).contains("只能撤回她自己发的消息"), "cannot recall someone else's message");

    // Target is her own message (from step 2)
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"撤回完了"})")};
        const auto target = line_number(history, "我在的");
        return std::vector{test::tool_call("recall_own_message", std::format(R"({{"target":"{}"}})", target))};
    };
    std::ignore = h.say(1051, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 测撤回自己")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.planner->requests, {});
    require(requests.size() == 2 && text_of(requests[1].back()).contains("撤回失败"),
            "tries to recall own message: " + text_of(requests[1].back()));

    // 5. Test search_onebot_actions
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"查完了"})")};
        return std::vector{test::tool_call("search_onebot_actions", R"({"query":"群成员"})")};
    };
    std::ignore = h.say(106, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 查查群成员接口")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.planner->requests, {});
    require(requests.size() == 2, "search_onebot_actions executed");
    auto catalog_receipt = text_of(requests[1].back());
    require(catalog_receipt.contains("get_group_member_info") && catalog_receipt.contains("get_group_member_list"),
            "search_onebot_actions returned matching actions");

    // 6. Test query_onebot_action with invalid action
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"动作不对"})")};
        return std::vector{test::tool_call("query_onebot_action", R"({"action":"delete_msg","params":"{}"})")};
    };
    std::ignore = h.say(107, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 调用危险动作")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.planner->requests, {});
    require(requests.size() == 2, "query_onebot_action executed");
    auto query_receipt = text_of(requests[1].back());
    require(query_receipt.contains("不支持动作") || query_receipt.contains("不是只读查询动作"),
            "non-readonly action is rejected: " + query_receipt);

    // Test query_onebot_action without live session
    h.planner->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"没连上"})")};
        return std::vector{test::tool_call("query_onebot_action", R"({"action":"get_group_info","params":"{}"})")};
    };
    std::ignore = h.say(108, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 查询群信息")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.planner->requests, {});
    require(requests.size() == 2, "query_onebot_action executed");
    auto session_receipt = text_of(requests[1].back());
    require(session_receipt.contains("客户端未连接"), "query_onebot_action without session reports disconnected: " + session_receipt);

    co_return;
}

Task<> test_textual_tool_fallback() {
    struct Case {
        std::string text;
        std::string tool;
        std::string argument;
        bool writes = true;
        bool structured = false;
    };
    const std::vector<Case> cases{
        {.text = "stay_silent(还没想好)", .tool = "stay_silent", .argument = "还没想好"},
        {.text = "先听听大家的意见。\nstay_silent(reason=\"再等等\")", .tool = "stay_silent", .argument = "再等等"},
        {.text = "reply(你好)", .tool = "reply", .argument = "你好"},
        {.text = "reply(text='你好')", .tool = "reply", .argument = "你好"},
        {.text = "reply(\"a \\\"quote\\\" (ok)\")", .tool = "reply", .argument = "a \"quote\" (ok)"},
        {.text = "reply(\"\\u4f60\\u597d\")", .tool = "reply", .argument = "你好"},
        {.text = "```python\nreply(你好)\n```", .tool = "reply", .argument = "你好"},
        {.text = "reply({\"text\":\"你好\",\"target\":\"#1\",\"style\":\"short\"})", .tool = "reply", .argument = "你好"},
        {.text = "reply(hello (again))", .tool = "reply", .argument = "hello (again)"},
        {.text = "Explain reply(hello)"},
        {.text = "`reply(hello)`"},
        {.text = "reply(hello) trailing prose"},
        {.text = "reply(hello"},
        {.text = "reply()"},
        {.text = "reply({broken})"},
        {.text = "reply({\"text\":\"hello\"}, {\"text\":\"extra\"})"},
        {.text = "reply(\"hello\", \"extra\")"},
        {.text = "reply('hello', 'extra')"},
        {.text = "reply(hello)\nstay_silent(done)"},
        {.text = "Some analysis\nreply(hello)\nstay_silent(done)"},
        {.text = "reply(hello); stay_silent(done)"},
        {.text = "reply(你好)", .writes = false},
        {.text = "reply(你好)", .tool = "stay_silent", .argument = "structured", .structured = true},
    };
    for (const auto &test_case : cases) {
        lighter::TaskGroup tasks(lighter::EventLoop::current());
        Harness h(tasks);
        h.config.model.planner_writes = test_case.writes;
        std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("在吗")});
        h.planner->answer = [&test_case](const provider::History &history,
                                         const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"done"})")};
            std::vector<provider::OutputItem> items{test::text_answer(test_case.text)};
            if (test_case.structured) items.push_back(test::tool_call("stay_silent", R"({"reason":"structured"})"));
            return items;
        };
        co_await h.responder->run_turn(k_chat);
        const auto turns = h.store.planner_turns(k_chat, 0);
        require(turns.has_value() && !turns->empty() && turns->front().tool == test_case.tool,
                "textual call logged correctly: " + test_case.text);
        if (test_case.tool == "reply") {
            require(!h.sent.empty() && turns->front().argument == test_case.argument, "textual reply delivered: " + test_case.text);
            require(h.planner->requests.size() == 2, "textual reply has a tool result in subsequent history");
            const auto &record = h.responder->chats[k_chat].records.front();
            const auto &call = std::get<provider::ToolCallItem>(record.output.back()).call;
            require(!call.id.empty() && record.outcomes.size() == 1 && record.outcomes.front().call_id == call.id,
                    "recovered call and receipt are paired");
        } else {
            require(h.sent.empty(), "no unexpected textual reply: " + test_case.text);
            require(turns->front().reason == (test_case.tool.empty() ? "no tool call" : test_case.argument),
                    "silence reason preserved: " + test_case.text);
        }
        require(h.writer->requests.empty(), "textual fallback never calls the writer");
        co_await tasks.join();
    }
}

} // namespace

int main() {
    try {
        for (auto *test : {&test_textual_tool_fallback,
                           &test_quotes_and_recalls,
                           &test_mutes_and_notices,
                           &test_the_planner_decides,
                           &test_cacheable_prompts,
                           &test_planner_rests,
                           &test_conversations_go_on,
                           &test_history_survives_many_turns,
                           &test_the_planner_searches,
                           &test_the_planner_searches_engines,
                           &test_search_falls_back,
                           &test_pokes_and_repeats,
                           &test_stickers,
                           &test_text_repeat,
                           &test_several_calls_a_round,
                           &test_planner_mistakes,
                           &test_tool_limits,
                           &test_private_chats,
                           &test_no_pokes_in_private,
                           &test_window_waits_for_its_summary,
                           &test_memory_tools,
                           &test_rounds_survive_a_restart,
                           &test_expressions_picked_while_planning,
                           &test_reply_style_long_and_jargon,
                           &test_cross_group_frequent_terms,
                           &test_the_planner_writes,
                           &test_reminders,
                           &test_self_state_snapshot,
                           &test_self_state_unknowns_and_limits,
                           &test_self_state_is_per_chat,
                           &test_inspect_self_reaches_the_writer,
                           &test_inspect_self_limit,
                           &test_unallowed_and_ignored_group_persistence,
                           &test_extended_tools}) {
            lighter::EventLoop loop;
            auto task = test();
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
