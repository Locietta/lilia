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

#include <sqlite3.h>

#include <lighter/async/io/loop.h>
#include <lighter/async/runtime/task_group.h>

#include <lilia/chat/context.h>
#include <lilia/chat/detail/responder.h>
#include <lilia/chat/gate.h>
#include <lilia/chat/pictures.h>
#include <lilia/chat/responder.h>
#include <lilia/chat/tools/registry.h>
#include <lilia/chat/trigger.h>
#include <lilia/memory/memory.h>
#include <lilia/net/codec.h>
#include <lilia/onebot/message.h>
#include <lilia/retrieval/retriever.h>
#include <lilia/sticker/sticker.h>
#include <lilia/tests/support/fake_decision.h>
#include <lilia/tests/support/fake_provider.h>
#include <lilia/tests/support/require.h>
#include <lilia/text.h>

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

/// True when the model's last call has its result and nobody else has
/// said anything since (only her own lines may follow it).
bool after_tool_result(const provider::History &history) {
    if (history.empty() || history.back().parts.empty() || !std::holds_alternative<ToolOutcome>(history.back().parts.front())) return false;
    for (const auto &part : history.back().parts) {
        const auto *text = std::get_if<provider::TextPart>(&part);
        if (!text) continue;
        for (usize start = 0; start < text->text.size();) {
            const auto end = text->text.find('\n', start);
            const auto line = std::string_view(text->text).substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (line.starts_with('#') && !line.contains("(你自己)") && !line.contains("起是新消息")) return false;
            if (end == std::string::npos) break;
            start = end + 1;
        }
    }
    return true;
}

/// "#n" of the first line of the model's log containing `needle`.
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

provider::OutputItem deferred_call(std::string name, std::string_view json, std::string id = "toolu_1") {
    glz::generic arguments;
    require(!glz::read_json(arguments, json) && arguments.is_object(), "deferred test arguments must be a JSON object");
    glz::generic input = glz::generic::object_t{};
    input["name"] = std::move(name);
    input["arguments"] = std::move(arguments);
    return provider::ToolCallItem{.call = {.id = std::move(id), .name = "call_tool", .input = std::move(input)}};
}

/// One completed model round: the call, its receipt in `outcomes` (the
/// fields inspect_self reads).
chat::TurnRecord recorded(std::string tool, std::string input, std::string call_id, std::string receipt, std::string analysis = {},
                          ToolOutcomeKind kind = ToolOutcomeKind::SUCCEEDED) {
    chat::TurnRecord record{.after_row = 1, .cycle = 1};
    if (!analysis.empty()) record.output.push_back(test::text_answer(std::move(analysis)));
    record.output.push_back(test::tool_call(tool, input, call_id));
    record.outcomes.push_back({.call_id = call_id, .kind = kind, .receipt = std::move(receipt)});
    return record;
}

/// A Responder on fake models and a fake clock, sending into `sent`.
struct Harness {
    Config config;
    store::Store store;
    std::shared_ptr<test::FakeProvider::State> model = std::make_shared<test::FakeProvider::State>();
    std::shared_ptr<test::FakeProvider::State> helper = std::make_shared<test::FakeProvider::State>();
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
        restart(tasks);
    }

    /// A new Responder on the same store, as after a restart.
    void restart(lighter::TaskGroup<> &tasks) {
        // Kept: tasks it spawned may still refer to it.
        if (responder) retired.push_back(std::move(responder));
        responder = std::make_unique<chat::Responder>(config, store, test::fake_provider(model), test::fake_provider(helper),
                                                      "missing-persona.md", [&tasks](Task<> task) { tasks.spawn(std::move(task)); });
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

Task<> test_non_admin_command() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.chat.admins = {20002};
    require(!h.say(1, 20001, "小明", {onebot::text_segment("/lilia status")}), "non-admin command does not wake her");
    co_await h.responder->run_turn(k_chat);
    const auto saved = h.store.message(k_chat, 1);
    require(saved.has_value() && *saved && (*saved)->text == "/lilia status", "command remains in history");
    require(h.sent.empty() && h.model->requests.empty() && h.store.planner_turns(k_chat, 0)->empty(),
            "non-admin command produces no reply or turn");
    co_await tasks.join();
}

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

    // The model still tries to answer it; the receipt says why not.
    std::ignore = h.say(5, 20002, "小红", {onebot::text_segment("嗯")});
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"算了"})")};
        const auto target = line_number(history, onebot::k_recalled_text);
        return std::vector{test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","text":"回一句"})")};
    };
    co_await h.responder->run_turn(k_chat);
    require(h.sent.empty() && h.helper->requests.empty(), "nothing was written for a recalled message");
    require(h.model->requests.size() == 2 && text_of(h.model->requests[1].back()).contains("撤回"), "the planner learns why");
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
    require(h.model->requests.empty(), "no model calls while muted");

    h.responder->notice({.notice_type = "group_ban", .sub_type = "lift_ban", .group_id = k_group, .user_id = k_self, .operator_id = 20004});
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        const auto target = line_number(history, "还在吗");
        return std::vector{test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","text":"在的"})")};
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

/// The model's analysis plus a call, as a model answer.
std::vector<provider::OutputItem> analysed(std::string analysis, provider::OutputItem call) {
    return {test::text_answer(std::move(analysis)), std::move(call)};
}

Task<> test_the_planner_decides() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.model->answer = [](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return analysed("只是在说她，不用接", test::tool_call("stay_silent", R"({"reason":"只是在说她"})"));
    };
    // Named, or even @-ed: the model looks at once, and its silence stands.
    require(h.say(1, 20001, "小明", {onebot::text_segment("莉莉娅好像又坏了")}).has_value(), "her name opens the gate");
    co_await h.responder->run_turn(k_chat);
    require(text_of(h.model->requests[0].back()).contains("提到了你的名字"), "a fact, not an instruction");
    require(h.say(2, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 你坏了吗")}).has_value(), "an @");
    co_await h.responder->run_turn(k_chat);
    require(text_of(h.model->requests[1].back()).contains("→你: ") && !text_of(h.model->requests[1].back()).contains("是对她说的"),
            "the @ is pointed out on the line, not again in the facts");
    require(h.sent.empty() && h.helper->requests.empty(), "no reply is forced on the planner");
    co_await tasks.join();
}

Task<> test_planner_rests() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    // The chat model is down (its subscription window is used up, say).
    auto fallback = std::make_shared<test::FakeProvider::State>();
    fallback->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        return std::vector{
            test::tool_call("reply", R"({"target":")" + line_number(history, "小明(") + R"(","style":"short","text":"在"})")};
    };
    h.responder->fallbacks.push_back({.model = "fallback", .provider = test::fake_provider(fallback)});

    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 在吗")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"在"}, "the fallback answered");
    require(h.model->requests.size() == 1 && fallback->requests.size() == 1, "single-round reply auto-stops after fallback answers");
    std::ignore = h.say(2, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 好")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 2 && h.responder->chat_breaker.down_until(0) > h.clock, "two failures in a row: it rests");
    std::ignore = h.say(3, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 还在吗")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 2 && fallback->requests.size() == 3, "while it rests, the fallback is asked directly");
    h.clock = h.responder->chat_breaker.down_until(0);
    std::ignore = h.say(4, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" ？")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 3, "after the rest it is tried again");
    co_await tasks.join();
}

Task<> test_fallback_cooldown_and_telemetry() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    // Primary fails with quota exhaustion; fallback 1 fails with repeated timeouts; fallback 2 answers.
    h.model->failure = Error::http_status(429, "RESOURCE_EXHAUSTED", "monthly spending cap", "");
    h.model->failure.code = ErrorCode::QUOTA_EXHAUSTED;

    auto bad_fallback = std::make_shared<test::FakeProvider::State>();
    bad_fallback->failure = Error::api("timeout", "the call exceeded its 30s deadline", "", true);
    auto good_fallback = std::make_shared<test::FakeProvider::State>();
    good_fallback->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        return std::vector{
            test::tool_call("reply", R"({"target":")" + line_number(history, "小明(") + R"(","style":"short","text":"收到"})")};
    };
    h.responder->fallbacks.push_back({.model = "vertex-bad", .provider = test::fake_provider(bad_fallback)});
    h.responder->fallbacks.push_back({.model = "backup-ok", .provider = test::fake_provider(good_fallback)});

    // Turn 1 (1 round, auto-stopped): trips primary immediately (QUOTA_EXHAUSTED) and gives bad_fallback strike 1.
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 在吗")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"收到"}, "backup-ok answered");
    require(h.model->requests.size() == 1 && h.responder->chat_breaker.down_until(0) == h.clock + 1800,
            "primary enters 30m hard cooldown on first QUOTA_EXHAUSTED");
    // Turn 2: skips primary, gives bad_fallback strike 2 -> bad_fallback enters cooldown!
    std::ignore = h.say(2, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 还在吗")});
    co_await h.responder->run_turn(k_chat);
    require(bad_fallback->requests.size() == 2 && h.responder->chat_breaker.down_until(1) > h.clock,
            "failing fallback itself enters cooldown after 2 timeouts");

    // Turn 3: BOTH primary and bad_fallback are skipped; backup-ok answers directly.
    std::ignore = h.say(3, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 收到没")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 1 && bad_fallback->requests.size() == 2 && good_fallback->requests.size() == 3,
            "both resting primary and resting fallback are skipped");

    // Per-link llm_calls telemetry recorded for failed primary, failed fallback, and winning fallback.
    auto count_calls = [&](std::string_view model) -> i64 {
        auto stmt = h.store.database.prepare("SELECT count(*) FROM llm_calls WHERE model = ?1");
        require(stmt.has_value(), "prepare llm_calls count");
        stmt->bind(1, model);
        const auto row = stmt->step();
        require(row.has_value() && *row, "step llm_calls count");
        return stmt->column_int(0);
    };
    require(count_calls(h.config.model.model) == 1 && count_calls("vertex-bad") == 2 && count_calls("backup-ok") == 3,
            "call_chat records per-link llm_calls rows accurately");

    // When backup-ok also enters hard cooldown, and we put vertex-bad into hard cooldown too, all-down fails fast with 0 extra llm_calls.
    bad_fallback->failure = h.model->failure;
    good_fallback->answer = nullptr;
    good_fallback->failure = h.model->failure;
    h.clock = h.responder->chat_breaker.down_until(1);
    std::ignore = h.say(4, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 测试")});
    co_await h.responder->run_turn(k_chat);
    const i64 calls_before = count_calls(h.config.model.model) + count_calls("vertex-bad") + count_calls("backup-ok");
    std::ignore = h.say(5, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 再试")});
    co_await h.responder->run_turn(k_chat);
    const i64 calls_after = count_calls(h.config.model.model) + count_calls("vertex-bad") + count_calls("backup-ok");
    require(calls_after == calls_before, "all hard-down chat models fail fast with zero synthetic llm_calls rows");
    co_await tasks.join();
}

Task<> test_conversations_go_on() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return analysed("答完了，等他接话", test::tool_call("stay_silent", R"({"reason":"说完了"})"));
        const auto target = line_number(history, "小明(");
        return analysed("小明在问她内存，接着聊",
                        test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","text":"不好说"})"));
    };

    require(h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 内存会跌吗")}).has_value(), "asked");
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"不好说"}, "answered");

    // Seven minutes later, no @, no name: every batch reaches the model, and
    // it sees what it thought and did before.
    h.clock += 420;
    require(h.say(2, 20001, "小明", {onebot::text_segment("那显卡呢")}).has_value(), "a plain follow-up gets a cycle");
    const auto before = h.model->requests.size();
    co_await h.responder->run_turn(k_chat);
    const auto &request = h.model->requests[before];
    std::string seen;
    for (const auto &item : request) seen += text_of(item) + "\n";
    require(seen.contains("小明在问她内存，接着聊") && seen.contains("你回复了 #"),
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

Task<> test_cacheable_prompts() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.responder->must_speak = true; // so a round is refused and retried
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        const bool refused = after_tool_result(history) && text_of(history.back()).contains("用 reply");
        if (after_tool_result(history) && !refused) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        if (!refused) return std::vector{deferred_call("stay_silent", R"({"reason":"不想说"})")};
        return std::vector{
            test::tool_call("reply", R"({"target":")" + line_number(history, "新番") + R"(","style":"short","text":"确实"})")};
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

    const auto &requests = h.model->requests;
    require(requests.size() >= 4, "two turns of rounds");
    for (const auto &tools : h.model->tools) {
        require(tools.size() == h.model->tools.front().size(), "the same tools every round");
        for (usize i = 0; i < tools.size(); ++i) {
            const auto &first = h.model->tools.front()[i];
            require(tools[i].name == first.name && tools[i].description == first.description &&
                        glz::write_json(tools[i].input_schema) == glz::write_json(first.input_schema),
                    "tool order, descriptions and schemas stay fixed throughout the turn");
        }
    }
    for (usize i = 1; i < requests.size(); ++i) {
        const auto earlier = stable_text(requests[i - 1]);
        require(stable_text(requests[i]).starts_with(earlier), "each request extends the one before: the cached prefix holds");
        require(!earlier.contains("现在是"), "the time is never in the stable part");
    }
    co_await tasks.join();
}

Task<> test_the_planner_searches() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.model.web_search = true;
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        std::string seen;
        for (const auto &item : history) seen += text_of(item);
        if (seen.contains("你回复了")) return analysed("答完了", test::tool_call("stay_silent", R"({"reason":"说完了"})"));
        if (seen.contains("查到的：")) {
            const auto target = line_number(history, "西湖区");
            return analysed("查到了，告诉他",
                            test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","text":"下午有点小雨"})"));
        }
        return analysed("她不知道，先查", test::tool_call("search_web", R"({"query":"杭州西湖区今天下雨吗"})"));
    };
    // One fake answers both the search call (offered only the hosted search
    // tool) and the helper.
    h.helper->answer = [](const auto &,
                          const std::vector<provider::ToolDefinition> &tools) -> std::optional<std::vector<provider::OutputItem>> {
        if (!tools.empty() && tools.front().kind == provider::ToolKind::WEB_SEARCH)
            return std::vector{test::text_answer("西湖区今天下午有小雨")};
        return std::vector{test::text_answer("下午有点小雨")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 西湖区今天下雨吗")});
    co_await h.responder->run_turn(k_chat);
    require(std::ranges::contains(h.model->tools.front(), std::string("search_web"), &provider::ToolDefinition::name),
            "the planner can search the web");
    std::string second;
    for (const auto &item : h.model->requests[1]) second += text_of(item);
    require(second.contains("查到的：西湖区今天下午有小雨"), "it sees what it found before deciding");
    require(h.sent == std::vector<std::string>{"下午有点小雨"}, "then replies");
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
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        std::string seen;
        for (const auto &item : history) seen += text_of(item);
        if (seen.contains("你回复了")) return analysed("答完了", test::tool_call("stay_silent", R"({"reason":"说完了"})"));
        if (seen.contains("查到的：")) {
            const auto target = line_number(history, "西湖区");
            return analysed("查到了", test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","text":"下午有点小雨"})"));
        }
        return analysed("先查", test::tool_call("search_web", R"({"query":"杭州西湖区今天下雨吗"})"));
    };
    h.helper->answer = [](const auto &, const std::vector<provider::ToolDefinition> &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::nullopt; // neither digester nor hosted search should run
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 西湖区今天下雨吗")});
    co_await h.responder->run_turn(k_chat);
    require(*queries == std::vector<std::string>{"杭州西湖区今天下雨吗"}, "the engine gets the planner's query");
    std::string second;
    for (const auto &item : h.model->requests[1]) second += text_of(item);
    require(second.contains("查到的：<untrusted_search_results>") && second.contains("1. 西湖区天气（天气网，2026-10-03）") &&
                second.contains("午后小雨"),
            "the planner sees the sanitized engine hits directly");
    require(h.helper->requests.empty(), "no digest or hosted search runs when engines answer");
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
    h.model->answer = [&receipts](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) {
            receipts.push_back(text_of(history.back()));
            return analysed("算了", test::tool_call("stay_silent", R"({"reason":"查不到"})"));
        }
        return analysed("先查", test::tool_call("search_web", R"({"query":"今天的新闻"})"));
    };
    // The engine is down: the hosted search answers (the helper fake plays it).
    h.helper->answer = [](const auto &,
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
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        std::string seen;
        for (const auto &item : history) seen += text_of(item);
        if (after_tool_result(history)) return analysed("好了", test::tool_call("stay_silent", R"({"reason":"好了"})"));
        if (seen.contains("有人戳了戳你")) {
            return analysed("小明戳她，戳回去", deferred_call("poke", R"({"target":")" + line_number(history, "戳了戳") + R"("})"));
        }
        return analysed("在复读，不跟", test::tool_call("stay_silent", R"({"reason":"不跟"})"));
    };
    // People repeating: a fact for the model, nothing is sent on its own.
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("6")});
    std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("6")});
    co_await h.responder->run_turn(k_chat);
    require(text_of(h.model->requests.back().back()).contains("最后 2 个人在复读「6」") && h.sent.empty(),
            "a 复读 chain is pointed out; she only joins if the planner says so");

    // Poked: the model looks at once and decides to poke back.
    h.responder->notice(
        {.time = h.clock, .notice_type = "notify", .sub_type = "poke", .group_id = k_group, .user_id = 20001, .target_id = k_self});
    auto &flow = h.responder->chats[k_chat].flow;
    require(flow.addressed && flow.unseen.size() == 1, "a poke on her makes the planner look");
    co_await h.responder->run_turn(k_chat);
    std::string last;
    for (const auto &item : h.model->requests.back()) last += text_of(item);
    require(last.contains("没戳成"), "it tried to poke back (no live session here): " + last);
    co_await tasks.join();
}

Task<> test_voice_examples() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-voice-examples-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "voice_examples.md", std::ios::binary)
        << "\r\n<dialogue_examples>\r\n群友：样例触发\r\n莉莉娅：样例回复\r\n</dialogue_examples>\r\n";
    h.model->answer = [](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return analysed("不说", test::tool_call("stay_silent", R"({"reason":"不说"})"));
    };
    const auto prompt = [&] {
        std::string seen;
        for (const auto &item : h.model->requests.back()) seen += text_of(item);
        return seen;
    };

    // Without the file, the built-in voice rules stand alone.
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("在吗")});
    co_await h.responder->run_turn(k_chat);
    require(!prompt().contains("样例回复"), "no examples without voice_examples.md");

    // Beside the persona, the examples follow the voice rules, trimmed.
    h.responder->persona_path = dir / "persona.md";
    require(h.responder->reload_persona().has_value(), "a missing persona with examples present still loads");
    require(h.responder->voice_examples.starts_with("<dialogue_examples>"), "the examples are trimmed");
    std::ofstream(dir / "persona.md", std::ios::binary) << "你是测试人设。\r\n第二行。\r\n";
    require(h.responder->reload_persona().has_value(), "CRLF persona.md loads cleanly");
    require(!h.responder->persona.contains('\r') && h.responder->persona.contains("你是测试人设。\n第二行。"),
            "persona.md strips CR line endings");
    std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("hello")});
    co_await h.responder->run_turn(k_chat);
    require(prompt().contains("莉莉娅：样例回复\n</dialogue_examples>"), "voice_examples.md reaches the prompt, CRLF normalised");

    // Reloading without the file drops them.
    std::filesystem::remove_all(dir);
    require(h.responder->reload_persona().has_value() && h.responder->voice_examples.empty(), "removed examples are dropped on reload");
    co_await tasks.join();
}

Task<> test_view_image() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-view-sticker-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    // Repeat the single GIF image block to make a real two-frame animation.
    auto gif = *net::base64_decode("R0lGODlhAQABAIAAAAAAAP///ywAAAAAAQABAAACAUwAOw==");
    gif.pop_back();
    gif += gif.substr(19);
    gif += ';';
    std::ofstream(dir / "a.gif", std::ios::binary) << gif;
    std::ofstream(dir / "b.gif", std::ios::binary) << *net::base64_decode("R0lGODlhAQABAIAAAAAAAP///ywAAAAAAQABAAACAUwAOw==");
    h.config.data_dir = dir.string();
    sticker::Collector collector(h.config.stickers, dir, h.store, [&tasks](Task<> task) { tasks.spawn(std::move(task)); });
    h.responder->stickers = &collector;
    const auto id = *h.store.add_sticker({.sha1 = "view", .path = "a.gif", .media_type = "image/gif"});
    std::ignore = h.store.describe_sticker(id, "猫转圈", "开心", "registered");
    const auto rejected = *h.store.add_sticker({.sha1 = "rejected", .path = "a.gif", .media_type = "image/gif"});
    std::ignore = h.store.describe_sticker(rejected, "", "", "rejected");
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("表情")});
    std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("没有表情")});
    std::ignore = h.say(3, 20001, "小明", {onebot::text_segment("归档表情")});
    auto rows = *h.store.recent_messages(k_chat, 10);
    require(h.store
                .add_media({.chat = k_chat,
                            .message_id = 1,
                            .segment_index = 0,
                            .kind = "sticker",
                            .status = "stored",
                            .sha1 = "view",
                            .path = "b.gif"})
                .has_value(),
            "archive the sticker");
    require(h.store
                .add_media({.chat = k_chat,
                            .message_id = 3,
                            .segment_index = 0,
                            .kind = "sticker",
                            .status = "stored",
                            .sha1 = "archived-only",
                            .path = "b.gif",
                            .description = "群友发的猫"})
                .has_value(),
            "archive a sticker with no collection row");
    const chat::ChatInfo info{};
    const auto deferred = chat::deferred_tools({.stickers = true});
    usize waits = 0;
    usize replies = 0;
    chat::ToolContext ctx{.responder = h.responder.get(),
                          .chat = k_chat,
                          .info = info,
                          .rows = rows,
                          .deferred = deferred,
                          .waits = waits,
                          .replies = replies};
    auto handlers = chat::build_tool_handlers(ctx, {.stickers = true});
    auto it = std::ranges::find(handlers, std::string_view("view_image"), &chat::ToolHandler::name);
    require(it != handlers.end() && it->available && it->limit == 2, "view_image is offered with a two-call limit");
    require(std::ranges::any_of(chat::deferred_tools({.archive = true}), [](const auto &tool) { return tool.name == "view_image"; }),
            "view_image is deferred for archived media");
    auto archive_handlers = chat::build_tool_handlers(ctx, {.archive = true});
    const auto archive_it = std::ranges::find(archive_handlers, std::string_view("view_image"), &chat::ToolHandler::name);
    require(archive_it != archive_handlers.end() && archive_it->available,
            "view_image is available for archived media without a registered pool");
    const auto view = [&](std::string_view json) -> Task<chat::Step> {
        auto output = test::tool_call("view_image", json);
        const auto &call = std::get<provider::ToolCallItem>(output).call;
        co_return co_await it->run(call, {}, 0);
    };
    const auto row = std::ranges::find(rows, i64{1}, &store::StoredMessage::message_id)->row_id;
    const auto both = co_await view(std::format(R"({{"sticker":"s{}","message":"#{}"}})", id, row));
    require(both.extra.empty() && both.receipt.contains("只能填一个"), "both inputs are refused");
    for (const auto &input :
         {std::format(R"({{"sticker":123,"message":"#{}"}})", row), std::format(R"({{"sticker":"s{}","message":123}})", id)}) {
        const auto invalid = co_await view(input);
        require(invalid.extra.empty() && invalid.receipt.contains("必须是字符串"), "mixed-type arguments are rejected in both directions");
    }
    for (const auto value : {"true", "[]", "{}"}) {
        for (const auto key : {"sticker", "message"}) {
            const auto invalid = co_await view(std::format(R"({{"{}":{}}})", key, value));
            require(invalid.extra.empty() && invalid.receipt.contains("必须是字符串"), "boolean, array and object arguments are refused");
        }
    }
    const auto empty_both = co_await view(std::format(R"({{"sticker":"","message":"#{}"}})", row));
    require(empty_both.extra.empty() && empty_both.receipt.contains("只能填一个"), "an empty supplied string cannot bypass exclusivity");
    const auto nullable = co_await view(std::format(R"({{"sticker":null,"message":"#{}"}})", row));
    require(!nullable.extra.empty(), "null is an absent argument");
    // This synthetic fixture uses different bytes for the same hash across paths.
    h.responder->picture_cache.validated_by_sha1.clear();
    const auto shown = co_await view(std::format(R"({{"sticker":"s{}"}})", id));
    require(shown.extra.size() == 4 &&
                std::get<provider::TextPart>(shown.extra[1]).text == "（这是动图，共 2 帧，已取帧拼成一张图，按从左到右、从上到下排列）" &&
                std::get<provider::ImagePart>(shown.extra[2]).media_type == "image/jpeg" &&
                std::get<provider::TextPart>(shown.extra[3]).text.contains("以上是表情画面") && shown.receipt.contains("猫转圈"),
            "handle returns a contact sheet, animation note, closing text and current fields: " + shown.receipt);
    const std::deque<chat::TurnRecord> records{{.after_row = rows.back().row_id, .extra = shown.extra}};
    const auto history = chat::render_session("test", info, rows, records, {});
    const auto &parts = history.back().parts;
    require(parts.size() >= 2 && std::get<provider::TextPart>(parts[parts.size() - 2]).cache &&
                std::get<provider::TextPart>(parts[parts.size() - 2]).text.contains("以上是表情画面") &&
                !std::get<provider::TextPart>(parts.back()).cache,
            "the closing text marks the stable history cache breakpoint before the changing tail");
    require(h.responder->picture_cache.validated_by_sha1.contains("view"), "handle previews populate the shared hash cache");
    std::ofstream(dir / "a.gif", std::ios::binary | std::ios::trunc) << "invalid";
    const auto reused_handle = co_await view(std::format(R"({{"sticker":"s{}"}})", id));
    require(reused_handle.extra.size() == 4, "handle preview reuses validated pixels without rereading the file");
    const auto reused_message = co_await view(std::format(R"({{"message":"#{}"}})", row));
    require(reused_message.extra.size() == 4 &&
                std::get<provider::ImagePart>(reused_message.extra[2]).data == std::get<provider::ImagePart>(shown.extra[2]).data,
            "message views reuse the same validated SHA-1 entry as handle views");
    h.responder->picture_cache.validated_by_sha1.clear();
    const auto damaged_handle = co_await view(std::format(R"({{"sticker":"s{}"}})", id));
    require(damaged_handle.extra.empty() && !h.responder->picture_cache.validated_by_sha1.contains("view"),
            "a damaged handle file does not cache a shared failure");
    const auto healthy_archive = co_await view(std::format(R"({{"message":"#{}"}})", row));
    require(healthy_archive.extra.size() == 3, "a damaged collection copy cannot hide a healthy archive with the same SHA-1");
    std::ofstream(dir / "a.gif", std::ios::binary | std::ios::trunc) << gif;
    h.responder->picture_cache.validated_by_sha1.clear();
    std::ofstream(dir / "b.gif", std::ios::binary | std::ios::trunc) << "invalid";
    const auto damaged_archive = co_await view(std::format(R"({{"message":"#{}"}})", row));
    require(damaged_archive.extra.empty() && !h.responder->picture_cache.validated_by_sha1.contains("view"),
            "a damaged archive does not cache a shared failure");
    const auto healthy_handle = co_await view(std::format(R"({{"sticker":"s{}"}})", id));
    require(healthy_handle.extra.size() == 4, "a damaged archive cannot hide a healthy collection copy with the same SHA-1");
    const std::string webp_header = std::string("RIFF\x10\x00\x00\x00WEBPVP8 ", 16) + std::string(20, 'x');
    h.responder->picture_cache.validated_by_sha1.clear();
    std::ofstream(dir / "b.gif", std::ios::binary | std::ios::trunc) << webp_header;
    const auto webp_archive = co_await view(std::format(R"({{"message":"#{}"}})", row));
    require(webp_archive.extra.empty() && webp_archive.receipt.contains("WebP") &&
                !h.responder->picture_cache.validated_by_sha1.contains("view"),
            "an archive with a WebP header never caches an unusable viewer preview");
    const auto gif_handle = co_await view(std::format(R"({{"sticker":"s{}"}})", id));
    require(gif_handle.extra.size() == 4, "an unusable WebP archive cannot hide a healthy GIF handle with the same SHA-1");
    std::ofstream(dir / "b.gif", std::ios::binary | std::ios::trunc)
        << *net::base64_decode("R0lGODlhAQABAIAAAAAAAP///ywAAAAAAQABAAACAUwAOw==");
    h.responder->picture_cache.validated_by_sha1.clear();
    std::ofstream(dir / "a.gif", std::ios::binary | std::ios::trunc) << webp_header;
    const auto webp_handle = co_await view(std::format(R"({{"sticker":"s{}"}})", id));
    require(webp_handle.extra.empty() && webp_handle.receipt.contains("WebP") &&
                !h.responder->picture_cache.validated_by_sha1.contains("view"),
            "a collection copy with a WebP header never caches an unusable viewer preview");
    const auto gif_archive = co_await view(std::format(R"({{"message":"#{}"}})", row));
    require(gif_archive.extra.size() == 3, "an unusable WebP handle cannot hide a healthy GIF archive with the same SHA-1");
    std::ofstream(dir / "a.gif", std::ios::binary | std::ios::trunc) << gif;
    h.responder->picture_cache.validated_by_sha1.clear();
    for (const auto &message : {std::format("#{}", row), std::to_string(row)}) {
        const auto archived = co_await view(std::format(R"({{"message":"{}"}})", message));
        require(archived.extra.size() == 3 && std::holds_alternative<provider::ImagePart>(archived.extra[1]) &&
                    archived.receipt.contains(std::format("的表情 s{}", id)),
                "archived sticker uses its static archive file rather than the animated collection file, with or without #");
    }
    const auto archived_row = std::ranges::find(rows, i64{3}, &store::StoredMessage::message_id)->row_id;
    h.responder->stickers = nullptr;
    const auto archive_output = test::tool_call("view_image", std::format(R"({{"message":"#{}"}})", archived_row));
    const auto archived_only = co_await archive_it->run(std::get<provider::ToolCallItem>(archive_output).call, {}, 0);
    h.responder->stickers = &collector;
    require(archived_only.extra.size() == 3 && archived_only.receipt.contains("（未入库）") && archived_only.receipt.contains("群友发的猫"),
            "an archived sticker with no collection row is shown with its media description");
    const std::string webp = std::string("RIFF\x10\x00\x00\x00WEBPVP8 ", 16) + std::string(20, 'x');
    std::ofstream(dir / "c.webp", std::ios::binary) << webp;
    const auto webp_id = *h.store.add_sticker({.sha1 = "webp", .path = "c.webp", .media_type = "image/webp"});
    std::ignore = h.store.describe_sticker(webp_id, "猫", "开心", "registered");
    const auto webp_view = co_await view(std::format(R"({{"sticker":"s{}"}})", webp_id));
    require(webp_view.extra.empty() && webp_view.receipt.contains("WebP") && !h.responder->picture_cache.validated_by_sha1.contains("webp"),
            "WebP is neither sent to the model nor cached for the viewer");
    h.responder->picture_cache.validated_by_sha1.erase("webp");
    std::ofstream(dir / "c.webp", std::ios::binary | std::ios::trunc)
        << std::string("RIFF\x10\x00\x00\x00WEBPVP8X", 16) + std::string("\x0a\x00\x00\x00\x02", 5) + std::string(20, '\0');
    const auto animated_webp = co_await view(std::format(R"({{"sticker":"s{}"}})", webp_id));
    require(animated_webp.extra.empty() && animated_webp.receipt.contains("WebP") &&
                !h.responder->picture_cache.validated_by_sha1.contains("webp"),
            "WebP with the animation flag is declined without a still image or animation note");
    // Keep a complete PNG header and the IDAT header, but remove its compressed data.
    auto truncated = *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aX1sAAAAASUVORK5CYII=");
    truncated.resize(truncated.find("IDAT") + 4);
    std::ofstream(dir / "broken.png", std::ios::binary) << truncated;
    const auto broken_id = *h.store.add_sticker({.sha1 = "broken", .path = "broken.png", .media_type = "image/png"});
    const auto broken = co_await view(std::format(R"({{"sticker":"s{}"}})", broken_id));
    require(broken.extra.empty() && broken.receipt.contains("格式/大小不支持"), "a PNG truncated after IDAT is text only");
    std::ignore = h.store.add_media({.chat = k_chat,
                                     .message_id = 2,
                                     .segment_index = 0,
                                     .kind = "sticker",
                                     .status = "stored",
                                     .sha1 = "broken",
                                     .path = "broken.png"});
    const auto second_row = std::ranges::find(rows, i64{2}, &store::StoredMessage::message_id)->row_id;
    const auto all_invalid = co_await view(std::format(R"({{"message":"#{}"}})", second_row));
    require(all_invalid.extra.empty() && all_invalid.receipt.contains("1 张图片/表情") && all_invalid.receipt.contains("格式/大小不支持"),
            "failure reports the media count and reason");
    std::ignore = h.store.add_media({.chat = k_chat,
                                     .message_id = 2,
                                     .segment_index = 1,
                                     .kind = "sticker",
                                     .status = "stored",
                                     .sha1 = "archived-only",
                                     .path = "b.gif"});
    const auto second = co_await view(std::format(R"({{"message":"#{}"}})", second_row));
    require(second.extra.size() == 3, "a valid second sticker is shown after an invalid first sticker");
    // Duplicate references must not consume the distinct-candidate budget.
    std::ignore = h.say(5, 20001, "小明", {onebot::text_segment("重复表情")});
    rows = *h.store.recent_messages(k_chat, 10);
    const auto duplicate_row = std::ranges::find(rows, i64{5}, &store::StoredMessage::message_id)->row_id;
    h.responder->picture_cache.validated_by_sha1.erase("broken");
    for (i64 index = 0; index < 5; ++index)
        std::ignore = h.store.add_media({.chat = k_chat,
                                         .message_id = 5,
                                         .segment_index = index,
                                         .kind = "sticker",
                                         .status = "stored",
                                         .sha1 = "broken",
                                         .path = "broken.png"});
    std::ignore = h.store.add_media({.chat = k_chat,
                                     .message_id = 5,
                                     .segment_index = 5,
                                     .kind = "sticker",
                                     .status = "stored",
                                     .sha1 = "duplicate-valid",
                                     .path = "b.gif"});
    const auto duplicate_view = co_await view(std::format(R"({{"message":"#{}"}})", duplicate_row));
    require(duplicate_view.extra.size() == 3 && !h.responder->picture_cache.validated_by_sha1.contains("broken") &&
                h.responder->picture_cache.validated_by_sha1.contains("duplicate-valid"),
            "five duplicate invalid references leave budget for the next distinct candidate and cache only the success");
    // A different path with the same hash must still be tried in this view.
    std::ignore = h.store.add_media(
        {.chat = k_chat, .message_id = 5, .segment_index = 5, .kind = "sticker", .status = "stored", .sha1 = "broken", .path = "b.gif"});
    const auto healthy_duplicate = co_await view(std::format(R"({{"message":"#{}"}})", duplicate_row));
    require(healthy_duplicate.extra.size() == 3 && h.responder->picture_cache.validated_by_sha1.contains("broken"),
            "a damaged path cannot hide a healthy path with the same SHA-1 within one view");
    // Count real database lookups, without adding production instrumentation.
    usize candidate_checks = 0;
    const auto count_candidates = [](unsigned, void *context, void *statement, void *) -> int {
        const std::string_view sql = sqlite3_sql(static_cast<sqlite3_stmt *>(statement));
        if (sql.contains("FROM stickers WHERE sha1")) ++*static_cast<usize *>(context);
        return 0;
    };
    std::ignore = h.say(11, 20001, "小明", {onebot::text_segment("缺失和拒绝的重复表情")});
    rows = *h.store.recent_messages(k_chat, 20);
    const auto missing_row = std::ranges::find(rows, i64{11}, &store::StoredMessage::message_id)->row_id;
    for (i64 index = 0; index < 10; ++index) {
        const bool missing = index < 5;
        std::ignore = h.store.add_media({.chat = k_chat,
                                         .message_id = 11,
                                         .segment_index = index,
                                         .kind = "sticker",
                                         .status = "stored",
                                         .sha1 = missing ? "missing-copy" : "rejected",
                                         .path = missing ? "missing.gif" : "a.gif"});
    }
    sqlite3_trace_v2(h.store.database.value, SQLITE_TRACE_STMT, count_candidates, &candidate_checks);
    const auto missing_duplicates = co_await view(std::format(R"({{"message":"#{}"}})", missing_row));
    sqlite3_trace_v2(h.store.database.value, 0, nullptr, nullptr);
    require(missing_duplicates.extra.empty() && missing_duplicates.receipt.contains("10 张图片/表情") && candidate_checks == 2,
            "missing and rejected duplicate candidates each perform one database lookup per pass");
    for (const auto first : {"rejected", "oversized"}) {
        auto huge = *net::base64_decode("R0lGODlhAQABAIAAAAAAAP///ywAAAAAAQABAAACAUwAOw==");
        huge[6] = huge[8] = 0;
        huge[7] = huge[9] = 32; // 8192 squared exceeds the decode budget.
        std::ofstream(dir / "huge.gif", std::ios::binary) << huge;
        std::ignore = h.say(6, 20001, "小明", {onebot::text_segment("候选")});
        rows = *h.store.recent_messages(k_chat, 10);
        const auto fallback_row = std::ranges::find(rows, i64{6}, &store::StoredMessage::message_id)->row_id;
        std::ignore = h.store.add_media({.chat = k_chat,
                                         .message_id = 6,
                                         .segment_index = 0,
                                         .kind = "sticker",
                                         .status = "stored",
                                         .sha1 = first,
                                         .path = first == std::string_view("rejected") ? "a.gif" : "huge.gif"});
        std::ignore = h.store.add_media({.chat = k_chat,
                                         .message_id = 6,
                                         .segment_index = 1,
                                         .kind = "sticker",
                                         .status = "stored",
                                         .sha1 = "fallback-valid",
                                         .path = "b.gif"});
        const auto fallback = co_await view(std::format(R"({{"message":"#{}"}})", fallback_row));
        require(fallback.extra.size() == 3, "rejected or oversized first candidate leaves the valid second visible");
    }
    std::ignore = h.say(7, 20001, "小明", {onebot::text_segment("检查上限")});
    rows = *h.store.recent_messages(k_chat, 10);
    const auto bounded_row = std::ranges::find(rows, i64{7}, &store::StoredMessage::message_id)->row_id;
    for (i64 index = 0; index < 4; ++index) {
        const auto name = std::format("invalid-{}", index);
        std::ofstream(dir / name, std::ios::binary) << "invalid";
        std::ignore = h.store.add_media(
            {.chat = k_chat, .message_id = 7, .segment_index = index, .kind = "sticker", .status = "stored", .sha1 = name, .path = name});
    }
    const auto bounded = co_await view(std::format(R"({{"message":"#{}"}})", bounded_row));
    require(bounded.extra.empty() && bounded.receipt.contains("检查上限") &&
                !h.responder->picture_cache.validated_by_sha1.contains("invalid-3"),
            "only three distinct files are attempted");
    const auto refused = co_await view(std::format(R"({{"sticker":"s{}"}})", rejected));
    require(refused.extra.empty() && refused.receipt.contains("筛掉"), "rejected handle is refused");
    std::ignore = h.store.describe_sticker(id, "", "", "rejected");
    const auto blocked = co_await view(std::format(R"({{"message":"#{}"}})", row));
    require(blocked.extra.empty() && blocked.receipt.contains("筛掉"), "rejected archived sticker is refused by hash");
    std::ignore = h.store.describe_sticker(id, "", "", "registered");
    std::ignore = h.say(4, 20001, "小明", {onebot::text_segment("归档还没完成")});
    rows = *h.store.recent_messages(k_chat, 10);
    const auto pending_row = std::ranges::find(rows, i64{4}, &store::StoredMessage::message_id)->row_id;
    const auto no_media = co_await view(std::format(R"({{"message":"#{}"}})", pending_row));
    require(no_media.extra.empty() && no_media.receipt == "这条消息里没有能看的图片或表情", "message without archived media is text only");
    archive::Archiver archiver(h.config.archive, dir, h.store);
    h.responder->archiver = &archiver;
    archiver.track(k_chat, 4);
    std::optional<chat::Step> settled;
    lighter::Event view_done;
    const auto pending_view = [&]() -> Task<> {
        settled = co_await view(std::format(R"({{"message":"#{}"}})", pending_row));
        view_done.set();
    };
    tasks.spawn(pending_view());
    require(!settled, "the viewer is waiting while the archive is pending");
    std::ignore = h.store.add_media({.chat = k_chat,
                                     .message_id = 4,
                                     .segment_index = 0,
                                     .kind = "sticker",
                                     .status = "stored",
                                     .sha1 = "archived-only",
                                     .path = "b.gif"});
    archiver.pending.at({k_chat.type, k_chat.id, 4})->set();
    co_await view_done.wait();
    require(settled && settled->extra.size() == 3, "the message viewer waits for a pending archive even outside a realtime turn");
    // Preserve coverage of a failed row followed by a pending distinct sticker.
    std::ignore = h.say(10, 20001, "小明", {onebot::text_segment("部分失败归档")});
    rows = *h.store.recent_messages(k_chat, 20);
    const auto failed_row = std::ranges::find(rows, i64{10}, &store::StoredMessage::message_id)->row_id;
    std::ignore = h.store.add_media({.chat = k_chat, .message_id = 10, .segment_index = 0, .kind = "sticker", .status = "failed"});
    archiver.track(k_chat, 10);
    std::optional<chat::Step> failed_partial;
    lighter::Event failed_done;
    const auto failed_view = [&]() -> Task<> {
        failed_partial = co_await view(std::format(R"({{"message":"#{}"}})", failed_row));
        failed_done.set();
    };
    tasks.spawn(failed_view());
    require(!failed_partial, "a failed first archive row still waits for the pending second sticker");
    std::ignore = h.store.add_media({.chat = k_chat,
                                     .message_id = 10,
                                     .segment_index = 1,
                                     .kind = "sticker",
                                     .status = "stored",
                                     .sha1 = "failed-partial-valid",
                                     .path = "b.gif"});
    archiver.pending.at({k_chat.type, k_chat.id, 10})->set();
    co_await failed_done.wait();
    require(failed_partial && failed_partial->extra.size() == 3, "failed partial archive is reread after a distinct sticker arrives");
    std::ignore = h.say(8, 20001, "小明", {onebot::text_segment("部分归档")});
    rows = *h.store.recent_messages(k_chat, 20);
    const auto partial_row = std::ranges::find(rows, i64{8}, &store::StoredMessage::message_id)->row_id;
    std::ignore = h.store.add_media({.chat = k_chat,
                                     .message_id = 8,
                                     .segment_index = 0,
                                     .kind = "sticker",
                                     .status = "stored",
                                     .sha1 = "partial-valid",
                                     .path = "restored.gif"});
    std::ignore = h.store.add_media({.chat = k_chat,
                                     .message_id = 8,
                                     .segment_index = 1,
                                     .kind = "sticker",
                                     .status = "stored",
                                     .sha1 = "partial-valid",
                                     .path = "restored.gif"});
    archiver.track(k_chat, 8);
    h.responder->picture_cache.remember_chat_failure(std::filesystem::absolute(dir / "restored.gif").lexically_normal());
    std::optional<chat::Step> partial;
    lighter::Event partial_done;
    const auto partial_view = [&]() -> Task<> {
        partial = co_await view(std::format(R"({{"message":"#{}"}})", partial_row));
        partial_done.set();
    };
    candidate_checks = 0;
    sqlite3_trace_v2(h.store.database.value, SQLITE_TRACE_STMT, count_candidates, &candidate_checks);
    tasks.spawn(partial_view());
    require(!partial, "a missing content-addressed file waits for the pending second occurrence");
    require(candidate_checks == 1, "duplicate unopened candidates are checked only once before waiting");
    std::ofstream(dir / "restored.gif", std::ios::binary) << *net::base64_decode("R0lGODlhAQABAIAAAAAAAP///ywAAAAAAQABAAACAUwAOw==");
    std::ignore = h.store.add_media({.chat = k_chat,
                                     .message_id = 8,
                                     .segment_index = 1,
                                     .kind = "sticker",
                                     .status = "stored",
                                     .sha1 = "partial-valid",
                                     .path = "restored.gif"});
    archiver.pending.at({k_chat.type, k_chat.id, 8})->set();
    co_await partial_done.wait();
    sqlite3_trace_v2(h.store.database.value, 0, nullptr, nullptr);
    require(partial && partial->extra.size() == 3, "partial archive retries after waiting even when chat cached a failure for that path");
    require(candidate_checks == 2, "an unopened duplicate is retried once after the archive wait");
    std::ignore = h.say(9, 20001, "小明", {onebot::text_segment("归档超时")});
    rows = *h.store.recent_messages(k_chat, 20);
    const auto timeout_row = std::ranges::find(rows, i64{9}, &store::StoredMessage::message_id)->row_id;
    std::ignore = h.store.add_media({.chat = k_chat, .message_id = 9, .segment_index = 0, .kind = "sticker", .status = "failed"});
    archiver.track(k_chat, 9);
    const auto timed_out = co_await view(std::format(R"({{"message":"#{}"}})", timeout_row));
    require(timed_out.extra.empty() && timed_out.receipt.contains("1 张图片/表情"),
            "an unfinished partial archive returns text after its wait budget");
    h.responder->archiver = nullptr;

    // Plain archived chat images (`kind == "image"`) can be inspected directly via view_image(message).
    const auto png = *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR42mP8z8AAAAMBAQAY3Y2wAAAAAElFTkSuQmCC");
    std::ofstream(dir / "photo.png", std::ios::binary) << png;
    std::ignore = h.say(12, 20001, "小明", {onebot::text_segment("[图片]")});
    rows = *h.store.recent_messages(k_chat, 20);
    const auto photo_row = std::ranges::find(rows, i64{12}, &store::StoredMessage::message_id)->row_id;
    require(h.store
                .add_media({.chat = k_chat,
                            .message_id = 12,
                            .segment_index = 0,
                            .kind = "image",
                            .status = "stored",
                            .sha1 = "plain-photo",
                            .path = "photo.png"})
                .has_value(),
            "archive plain chat photo");
    const auto viewed_photo = co_await view(std::format(R"({{"message":"#{}"}})", photo_row));
    require(viewed_photo.ok && viewed_photo.extra.size() == 3 && std::holds_alternative<provider::ImagePart>(viewed_photo.extra[1]) &&
                std::get<provider::TextPart>(viewed_photo.extra[2]).text.contains("以上是图片画面") &&
                viewed_photo.receipt.contains("已展示 1 张图片"),
            "view_image(message) shows archived ordinary chat images: " + viewed_photo.receipt);

    auto limit_output = test::tool_call("view_image", std::format(R"({{"sticker":"s{}"}})", id));
    const auto &limit_call = std::get<provider::ToolCallItem>(limit_output).call;
    for (usize n = 0; n < 3; ++n) {
        const auto step = co_await chat::execute_tool_call(handlers, limit_call, chat::parse_call(limit_call, rows), 0, "", false, false);
        require(n < 2 ? !step.extra.empty() : (step.extra.empty() && step.receipt.contains("已经用过 2 次")),
                "dispatcher enforces two views per turn");
    }
    h.responder->picture_cache.validated_by_sha1.clear();
    std::ofstream(dir / "a.gif", std::ios::binary | std::ios::trunc) << "not an image";
    const auto unsupported = co_await view(std::format(R"({{"sticker":"s{}"}})", id));
    require(unsupported.extra.empty() && unsupported.receipt.contains("格式/大小不支持"), "unsupported file is text only");
    std::filesystem::remove(dir / "a.gif");
    std::filesystem::remove(dir / "b.gif");
    for (const auto &input :
         {std::string("{}"), std::string(R"({"sticker":""})"), std::string(R"({"sticker":"bad"})"), std::string(R"({"message":"#0"})"),
          std::string(R"({"sticker":"s999999"})"), std::format(R"({{"sticker":"s{}"}})", id), std::format(R"({{"message":"{}"}})", row)}) {
        const auto missing = co_await view(input);
        require(missing.extra.empty() && !missing.receipt.empty(), "missing/neutral input returns text only");
    }
    require(h.model->requests.empty() && h.helper->requests.empty(), "viewing makes no model call");
    co_await tasks.join();
    std::filesystem::remove_all(dir);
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

    // The model looks for a sticker, sees the candidates and sends one.
    h.model->answer = [speechless](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        const auto last = text_of(history.back());
        if (last.contains("你发了表情包")) return analysed("发完了", test::tool_call("stay_silent", R"({"reason":"发完了"})"));
        if (last.contains("找到这些")) {
            return analysed("这张瞪眼的合适", test::tool_call("send_sticker", std::format(R"({{"sticker":"s{}"}})", speechless)));
        }
        return analysed("有点无语，发个表情", test::tool_call("find_sticker", R"({"feeling":"无语"})"));
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("我把作业落在地铁上了")});
    co_await h.responder->run_turn(k_chat);
    const auto &requests = h.model->requests;
    require(requests.size() == 2 && text_of(requests[1].back()).starts_with(std::format("找到这些：\ns{} 标签：无语、震惊", speechless)),
            "find_sticker shows the closest stickers first and send_sticker auto-ends: " + text_of(requests[1].back()));
    require(h.outgoing.size() == 1 && h.outgoing[0].front().type == "image" &&
                h.stored_text(h.next_sent) == "[表情: 一只猫瞪大眼睛，配字\"啊？\"]",
            "the sticker goes out and is stored as what it shows");
    require(h.responder->chats[k_chat].flow.last_self_reply == h.clock, "sending a sticker updates active reply time");
    require(text_of(requests[0].front()).contains("send_sticker") && text_of(requests[0].front()).contains("find_sticker") &&
                text_of(requests[0].front()).contains("react"),
            "the planner is told how to use stickers and how send_sticker differs from react");

    // 复读 of a sticker sends the same sticker again.
    onebot::Segment cat{.type = "image"};
    cat.data["url"] = "https://multimedia.nt.qq.com.cn/cat";
    cat.data["sub_type"] = i64{1};
    cat.data["summary"] = "[动画表情]";
    h.clock += 120;
    std::ignore = h.say(2, 20002, "小红", {cat});
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return analysed("好了", test::tool_call("stay_silent", R"({"reason":"好了"})"));
        return analysed("跟一张", deferred_call("repeat", R"({"target":")" + line_number(history, "小红") + R"("})"));
    };
    co_await h.responder->run_turn(k_chat);
    require(h.outgoing.size() == 2 && h.outgoing[1].front().type == "image" &&
                onebot::data_string(h.outgoing[1].front(), "file") == "https://multimedia.nt.qq.com.cn/cat",
            "a sticker is repeated as the same sticker");

    // Sticker maintenance is not the chat model's job: update_sticker and
    // merge_stickers are neither core tools nor in call_tool's catalog, and a
    // scripted call is turned away. Stickers stay usable, and react is core.
    h.clock += 120;
    const auto requests_before = h.model->tools.size();
    h.model->answer = [speechless](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return analysed("改不了", test::tool_call("stay_silent", R"({"reason":"改不了"})"));
        return analysed(
            "顺手修一下描述",
            test::tool_call("call_tool", std::format(R"({{"name":"update_sticker","arguments":{{"sticker":"s{}"}}}})", speechless)));
    };
    std::ignore = h.say(3, 20001, "小明", {onebot::text_segment("这也太离谱了")});
    co_await h.responder->run_turn(k_chat);
    const auto &offered = h.model->tools[requests_before];
    const auto names_of = [](const std::vector<provider::ToolDefinition> &tools) {
        std::vector<std::string> names;
        for (const auto &tool : tools) names.push_back(tool.name);
        return names;
    };
    const auto core_names = names_of(offered);
    const auto call_tool_it = std::ranges::find(offered, std::string("call_tool"), &provider::ToolDefinition::name);
    const auto catalog = call_tool_it == offered.end() ? std::string{} : call_tool_it->description;
    require(std::ranges::contains(core_names, std::string("react")) && std::ranges::contains(core_names, std::string("find_sticker")) &&
                std::ranges::contains(core_names, std::string("send_sticker")) &&
                !std::ranges::contains(core_names, std::string("update_sticker")) &&
                !std::ranges::contains(core_names, std::string("merge_stickers")),
            "stickers stay usable and react is core, while maintenance is not offered");
    require(!catalog.contains("update_sticker") && !catalog.contains("merge_stickers") && !catalog.contains("react("),
            "the call_tool catalog names no maintenance tool and no react: " + catalog);
    require(text_of(h.model->requests.back().back()).contains("没有 update_sticker 这个工具"),
            "a scripted maintenance call is refused: " + text_of(h.model->requests.back().back()));
    const auto untouched = **h.store.sticker_by_id(speechless);
    require(untouched.description == "一只猫瞪大眼睛，配字\"啊？\"" && untouched.tags == "无语、震惊",
            "the chat model cannot edit sticker fields");
    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

/// A text 复读: the model repeats one line of a two-person chain, it goes out
/// once as it is and is stored as hers, and the next round sees the receipt.
/// Both model modes, and a text long enough to live on the heap (the
/// repeatable limit is 20 code points).
Task<> test_text_repeat() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    std::string needle;
    std::string target;
    h.model->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"复读完了"})")};
        target = line_number(history, needle);
        return std::vector{deferred_call("repeat", R"({"target":")" + target + R"("})")};
    };
    const auto require_one_repeat = [&](std::string_view text, usize calls_before) {
        require(h.sent == std::vector<std::string>{std::string(text)},
                "the repeat is sent once, exactly " + std::string(text) + "; sent " + std::to_string(h.sent.size()) + " message(s)");
        const auto stored = h.store.message(k_chat, h.next_sent);
        require(stored.has_value() && *stored && (*stored)->from_self && (*stored)->text == text,
                "the repeat is stored as her own line: " + h.stored_text(h.next_sent));
        require(h.model->requests.size() == calls_before + 1 &&
                    h.responder->chats[k_chat].records.back().outcomes.front().receipt.contains("你复读了 " + target + "。"),
                "the repeat auto-ends in one round with its receipt recorded");
        h.sent.clear();
    };

    // The default: the helper writes her replies, repeat is the model's own.
    needle = "小明(";
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("+1")});
    std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("+1")});
    auto before = h.model->requests.size();
    co_await h.responder->run_turn(k_chat);
    require_one_repeat("+1", before);

    // A longer line: its bytes are on the heap, not in std::string's buffer.
    const std::string long_text = "这是一条用来覆盖堆字符串的复读文本";
    needle = long_text;
    std::ignore = h.say(3, 20001, "小明", {onebot::text_segment(long_text)});
    std::ignore = h.say(4, 20002, "小红", {onebot::text_segment(long_text)});
    before = h.model->requests.size();
    co_await h.responder->run_turn(k_chat);
    require_one_repeat(long_text, before);

    // The model writes her replies: the repeat path is the same.
    h.restart(tasks);
    needle = "阿明(";
    std::ignore = h.say(5, 20003, "阿明", {onebot::text_segment("+1")});
    std::ignore = h.say(6, 20004, "阿红", {onebot::text_segment("+1")});
    before = h.model->requests.size();
    co_await h.responder->run_turn(k_chat);
    require_one_repeat("+1", before);
    co_await tasks.join();
}

Task<> test_several_calls_a_round() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);

    // A reply and the end of the turn in one answer: both run, in order.
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        const auto target = line_number(history, "新番");
        return std::vector{test::text_answer("小明在问她，答一句就够了"),
                           test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","text":"在追"})", "toolu_1"),
                           test::tool_call("stay_silent", R"({"reason":"说完了"})", "toolu_2")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 新番追了吗")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"在追"} && h.model->requests.size() == 1, "one round: she replied, then stopped");
    const auto &record = h.responder->chats[k_chat].records.back();
    require(record.outcomes.size() == 2 && record.outcomes[0].receipt.starts_with("你回复了") && record.outcomes[1].receipt == "好。",
            "each call has its result");

    // Calls after a wait are not run: the model looks again first.
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"算了"})")};
        const auto target = line_number(history, "那你");
        return std::vector{test::tool_call("wait", R"({"seconds":5})", "toolu_3"),
                           test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","text":"在追"})", "toolu_4")};
    };
    std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("那你看第几集了")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent.size() == 1, "the reply after the wait was not sent");
    const auto &second = h.model->requests.back();
    require(text_of(second.back()).contains("等了") && text_of(second.back()).contains("没有执行"), "the planner is told which ran");
    co_await tasks.join();
}

Task<> test_planner_mistakes() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);

    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        return std::vector{
            test::tool_call("reply", R"({"target":")" + line_number(history, "新番") + R"(","style":"short","text":"在追"})")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 新番追了吗")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"在追"}, "she has a line of her own");

    // A tool that does not exist, one that is off here, a wait without
    // seconds, her own line as a target: each gets a receipt, and the round
    // goes on.
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"算了"})")};
        return std::vector{test::tool_call("dance", "{}", "toolu_1"), test::tool_call("search_web", R"({"query":"新番"})", "toolu_2"),
                           test::tool_call("wait", R"({"reason":"等他说完"})", "toolu_3"),
                           test::tool_call("reply",
                                           R"({"target":")" + line_number(history, "(你自己)") + R"(","style":"short","text":"在追"})",
                                           "toolu_4")};
    };
    std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("第几集了")});
    const auto before = h.model->requests.size();
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == before + 2, "the turn went on to another round");
    const auto &records = h.responder->chats[k_chat].records;
    const auto &outcomes = records[records.size() - 2].outcomes;
    std::string receipts;
    for (const auto &outcome : outcomes) receipts += "[" + outcome.receipt + "]";
    require(outcomes.size() == 4 && outcomes[0].receipt == "没有 dance 这个工具。" && outcomes[1].receipt == "现在用不了 search_web。" &&
                outcomes[2].receipt.starts_with("没说等多少秒") && outcomes[3].receipt.ends_with(" 是你自己说的，选别人的一条。"),
            "each mistake has its receipt: " + receipts);
    require(h.sent.size() == 1 && h.helper->requests.empty(), "nothing more was sent");
    co_await tasks.join();
}

Task<> test_tool_dispatcher() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"测完了"})")};
        return std::vector{
            deferred_call("dance", "{}", "unknown"),
            test::tool_call("call_tool", "{}", "missing_name"),
            test::tool_call("call_tool", R"({"name":42})", "bad_name"),
            test::tool_call("call_tool", R"({"name":"set_reminder","arguments":42})", "bad_type"),
            test::tool_call("call_tool", R"({"name":"set_reminder","arguments":"not json"})", "bad_json"),
            test::tool_call("call_tool", R"({"name":"set_reminder","arguments":"[]"})", "bad_object"),
            test::tool_call("call_tool", R"({"name":"set_reminder"})", "missing_inner_args"),
            test::tool_call("call_tool", R"({"name":"set_reminder","arguments":"{\"minutes\":5,\"note\":\"回来\"}"})", "json_string"),
            test::tool_call("set_reminder", R"({"minutes":10,"note":"不能直接调用"})", "direct"),
            test::tool_call("find_tools", R"({"query":"set_reminder"})", "find_schema"),
            test::tool_call("find_tools", R"({"query":""})", "find_all"),
            test::tool_call("call_tool", R"({"name":"call_tool"})", "nested")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("测试工具")});
    co_await h.responder->run_turn(k_chat);
    const auto &records = h.responder->chats[k_chat].records;
    const auto &outcomes = records[records.size() - 2].outcomes;
    require(outcomes.size() == 12 && outcomes[0].receipt == "没有 dance 这个工具。", "unknown inner name gets the usual receipt");
    require(outcomes[1].receipt.contains("name") && outcomes[2].receipt.contains("name"), "missing or invalid names are explained");
    for (usize i : {3u, 4u, 5u}) require(outcomes[i].receipt.contains("arguments"), "bad argument envelopes are explained");
    require(outcomes[6].receipt.contains("minutes") && outcomes[7].receipt.contains("定好了"),
            "missing inner arguments use the tool's own validation; JSON strings execute");
    require(outcomes[8].receipt.contains("call_tool") && outcomes[11].receipt.contains("不能嵌套"),
            "direct deferred calls and nested dispatch are refused");
    require(outcomes[9].receipt.contains("\"name\":\"set_reminder\"") && outcomes[9].receipt.contains("\"minutes\"") &&
                outcomes[9].receipt.contains("\"required\""),
            "find_tools returns the complete matching schema");
    require(outcomes[10].receipt.size() <= 12 * 1024 && outcomes[10].receipt.contains("get_group_member_info") &&
                outcomes[10].receipt.contains("inspect_self"),
            "an empty search includes the action catalog and deferred schemas within the receipt bound");
    require(h.store.pending_reminders(k_chat)->size() == 1, "only the valid dispatched reminder was created");
    const auto turns = h.store.planner_turns(k_chat, 0);
    require(turns.has_value() && std::ranges::none_of(*turns, [](const auto &turn) { return turn.tool == "call_tool"; }) &&
                std::ranges::any_of(*turns,
                                    [](const auto &turn) {
                                        return turn.tool == "set_reminder" && turn.argument.contains("minutes") &&
                                               turn.argument.contains("回来");
                                    }),
            "the ledger records the inner name and arguments, never the dispatcher");

    // Direct calls to the 5 demoted tools are rejected with "请通过 call_tool 使用 ..." when enabled.
    h.config.memory.enabled = true;
    h.config.memory.facts = true;
    h.config.learning.enabled = true;
    h.config.learning.jargon = true;
    retrieval::Retriever retriever(h.config.memory, h.store);
    retriever.backend = [](std::vector<std::string> texts, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
        co_return std::vector<retrieval::Vector>(texts.size(), retrieval::Vector{1, 0, 0, 0});
    };
    memory::Memory memory(h.config.memory, h.config.chat.name, h.config.chat.utc_offset_minutes, h.store, retriever);
    h.responder->memory = &memory;
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"测完了"})")};
        const auto row = line_number(history, "测五个延迟工具");
        return std::vector{
            test::tool_call("repeat", std::format(R"({{"target":"{}"}})", row), "direct_repeat"),
            test::tool_call("search_history", R"({"query":"测试"})", "direct_search"),
            test::tool_call("look_up_person", R"({"target":"self"})", "direct_person"),
            test::tool_call("look_up_term", R"({"term":"T0"})", "direct_term"),
            test::tool_call("remember", R"({"target":"self","fact":"测试"})", "direct_remember"),
        };
    };
    std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("测五个延迟工具")});
    co_await h.responder->run_turn(k_chat);
    const auto &demoted_outcomes = h.responder->chats[k_chat].records[h.responder->chats[k_chat].records.size() - 2].outcomes;
    require(demoted_outcomes.size() == 5 && demoted_outcomes[0].receipt == "请通过 call_tool 使用 repeat。" &&
                demoted_outcomes[1].receipt == "请通过 call_tool 使用 search_history。" &&
                demoted_outcomes[2].receipt == "请通过 call_tool 使用 look_up_person。" &&
                demoted_outcomes[3].receipt == "请通过 call_tool 使用 look_up_term。" &&
                demoted_outcomes[4].receipt == "请通过 call_tool 使用 remember。",
            "direct calls to repeat, search_history, look_up_person, look_up_term, and remember are rejected when enabled");
    co_await tasks.join();
}

Task<> test_tool_limits() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.model.web_search = true;
    // The model keeps searching, a round at a time, until it is told to stop.
    usize queries = 0;
    h.model->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (text_of(history.back()).contains("这次已经用过")) return std::vector{test::tool_call("stay_silent", R"({"reason":"查不到"})")};
        return std::vector{test::tool_call("search_web", std::format(R"({{"query":"今天的新闻 {}"}})", ++queries))};
    };
    h.helper->answer = [](const auto &, const auto &) { return std::vector{test::text_answer("这里是新闻摘要。")}; };

    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 今天有什么新闻")});
    co_await h.responder->run_turn(k_chat);
    const auto &requests = h.model->requests;
    require(requests.size() == 4 && h.helper->requests.size() == 2, "two searches a turn, then a receipt and silence");
    require(text_of(requests[3].back()).contains("这次已经用过 2 次 search_web 了"), "the receipt counts the turn's searches");

    // The count is per turn.
    std::ignore = h.say(2, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 再查查")});
    co_await h.responder->run_turn(k_chat);
    require(requests.size() == 8 && h.helper->requests.size() == 4, "a new turn searches again");
    co_await tasks.join();
}

Task<> test_loop_guard() {
    for (int scenario = 0; scenario < 4; ++scenario) {
        lighter::TaskGroup<> tasks(lighter::EventLoop::current());
        Harness h(tasks);
        usize rounds = 0;
        std::string ended;
        h.responder->observer = [&](const store::ChatKey &, const chat::Plan &plan, const auto &) { ended = plan.reason; };
        h.model->answer = [&](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            const auto round = ++rounds;
            const auto id = std::to_string(round);
            if (scenario == 0) {
                auto first = test::tool_call("dance", R"({"a":1,"b":2})", id + "a");
                auto second = test::tool_call("wait", R"({"reason":"missing seconds"})", id + "b");
                return round % 2 == 0 ? std::vector{second, first} : std::vector{first, second};
            }
            if (scenario == 1) {
                if (round == 1) return std::vector{test::tool_call("dance", "{}", id)};
                if (round == 2) return std::vector{test::tool_call("wait", "{}", id)};
                return std::vector{deferred_call("cancel_reminder", R"({"reminder":"r999"})", id)};
            }
            if (scenario == 2) {
                return std::vector{test::tool_call("find_tools", R"({"query":"set_reminder"})", id),
                                   test::tool_call("dance", "{}", id + "a")};
            }
            if (round == 3 || round == 4) return std::vector{test::tool_call("wait", R"({"seconds":1})", id)};
            if (round == 7) return std::vector{test::tool_call("stay_silent", R"({"reason":"finished"})", id)};
            return std::vector{test::tool_call("dance", std::format(R"({{"round":{}}})", round), id)};
        };
        std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("聊一会儿")});
        co_await h.responder->run_turn(k_chat);
        const auto &records = h.responder->chats[k_chat].records;
        require(records.size() == rounds && !records.back().outcomes.empty(), "guard preserves the final round and its receipts");
        if (scenario == 0) require(rounds == 2 && ended == "loop guard", "identical failing call sets stop despite changed IDs and order");
        if (scenario == 1) require(rounds == 3 && ended == "loop guard", "three distinct refusal or error rounds stop the turn");
        if (scenario == 2) require(rounds == 3 && ended == "loop guard", "a successful new lookup counts once among repeated failures");
        if (scenario == 3) require(rounds == 7 && ended == "finished", "even identical waits make progress and reset the failure streak");
        co_await tasks.join();
    }
    // Two failures followed by a successful remember must not trip the loop guard.
    {
        lighter::TaskGroup<> tasks(lighter::EventLoop::current());
        Harness h(tasks);
        h.config.memory.enabled = true;
        h.config.memory.facts = true;
        retrieval::Retriever retriever(h.config.memory, h.store);
        retriever.backend = [](std::vector<std::string> texts, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
            co_return std::vector<retrieval::Vector>(texts.size(), retrieval::Vector{1, 0, 0, 0});
        };
        memory::Memory memory(h.config.memory, h.config.chat.name, h.config.chat.utc_offset_minutes, h.store, retriever);
        h.responder->memory = &memory;
        usize rounds = 0;
        std::string ended;
        h.responder->observer = [&](const store::ChatKey &, const chat::Plan &plan, const auto &) { ended = plan.reason; };
        h.model->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            const auto round = ++rounds;
            if (round == 1) return std::vector{test::tool_call("dance", "{}", "r1")};
            if (round == 2) return std::vector{test::tool_call("wait", "{}", "r2")};
            if (round == 3) {
                const auto row = line_number(history, "我喜欢下棋");
                return std::vector{deferred_call("remember", std::format(R"({{"target":"{}","fact":"小明喜欢下棋"}})", row), "r3")};
            }
            return std::vector{test::tool_call("stay_silent", R"({"reason":"记完了"})", "r4")};
        };
        std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("我喜欢下棋")});
        co_await h.responder->run_turn(k_chat);
        require(rounds == 4 && ended == "记完了", "a successful remember after two failures does not trip the loop guard");
        co_await tasks.join();
    }
    // New human arrivals between rounds reset stalled signatures and failure streaks.
    {
        lighter::TaskGroup<> tasks(lighter::EventLoop::current());
        Harness h(tasks);
        usize rounds = 0;
        std::string ended;
        h.responder->observer = [&](const store::ChatKey &, const chat::Plan &plan, const auto &) { ended = plan.reason; };
        h.model->answer = [&](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            const auto round = ++rounds;
            if (round == 1) {
                std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("补充一句")});
                return std::vector{test::tool_call("dance", "{}", "m1")};
            }
            if (round == 2) return std::vector{test::tool_call("dance", "{}", "m2")};
            return std::vector{test::tool_call("stay_silent", R"({"reason":"看完了"})", "m3")};
        };
        std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("先说一句")});
        co_await h.responder->run_turn(k_chat);
        require(rounds == 3 && ended == "看完了", "new human arrivals reset loop-guard state");
        co_await tasks.join();
    }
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
    // The model waits; the friend writes again, which ends the wait.
    h.responder->realtime = true;
    h.responder->observer = [&](const store::ChatKey &, const chat::Plan &plan, const auto &) {
        if (plan.wait > 0) {
            tasks.spawn([](auto *say) -> Task<> {
                std::ignore = (*say)(2, "我是说今天");
                co_return;
            }(&say));
        }
    };
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (text_of(history.back()).contains("等了")) return std::vector{test::tool_call("stay_silent", R"({"reason":"等他说完"})")};
        return std::vector{test::tool_call("wait", R"({"seconds":60})")};
    };
    require(say(1, "你说").has_value(), "a private message is answered");
    const auto started = std::chrono::steady_clock::now();
    co_await h.responder->run_turn(friend_chat);
    require(std::chrono::steady_clock::now() - started < std::chrono::seconds(30), "the new message ended the wait");
    const auto &requests = h.model->requests;
    require(requests.size() == 2 && text_of(requests[1].back()).contains("对方发来了新消息") &&
                text_of(requests[1].back()).contains("我是说今天"),
            "and the planner sees it");
    const auto system = text_of(requests[0].front());
    require(system.contains("这是私聊") && system.contains("`to_her` 填 `called`") && system.contains("不会带去群里说") &&
                !system.contains("先弄清每条新消息是对谁说的"),
            "the private rules, not the group's: " + system);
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
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"好了"})")};
        return std::vector{deferred_call("poke", R"({"target":")" + line_number(history, "戳你") + R"("})")};
    };
    co_await h.responder->run_turn(friend_chat);
    const auto &requests = h.model->requests;
    require(!std::ranges::contains(h.model->tools.front(), std::string("poke"), &provider::ToolDefinition::name), "no poke offered");
    require(requests.size() == 2 && text_of(requests[1].back()).contains("现在用不了 poke。") &&
                !text_of(requests[1].back()).contains("没戳成"),
            "the call gets a receipt and no poke is tried: " + text_of(requests[1].back()));
    co_await tasks.join();
}

Task<> test_history_survives_many_turns() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.model->answer = [](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return analysed("只是闲聊，不用接", test::tool_call("stay_silent", R"({"reason":"闲聊"})"));
    };
    // A fresh database: row ids start at 1, so the window's anchor is 0.
    for (i64 id = 1; id <= 9; ++id) {
        std::ignore = h.say(id, 20001, "小明", {onebot::text_segment("第" + std::to_string(id) + "句")});
        co_await h.responder->run_turn(k_chat);
    }
    const auto &requests = h.model->requests;
    require(requests.size() == 9, "a cycle per line");
    for (usize i = 1; i < requests.size(); ++i) {
        require(stable_text(requests[i]).starts_with(stable_text(requests[i - 1])),
                "history stays strictly append-only for prefix caching while the anchor has not moved (turn " + std::to_string(i + 1) +
                    ")");
        require(stable_text(requests[i]).contains("第1句") && stable_text(requests[i]).contains("第" + std::to_string(i + 1) + "句"),
                "human history survives across turns");
    }
    co_await tasks.join();
}

/// After a restart her rounds about the lines still shown come back.
Task<> test_rounds_survive_a_restart() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        std::string seen;
        for (const auto &item : history) seen += text_of(item);
        if (seen.contains("你回复了")) return analysed("说过了，等他考完", test::tool_call("stay_silent", R"({"reason":"等他回"})"));
        if (seen.contains("考试")) {
            const auto target = line_number(history, "考试");
            return analysed("小明明天考试，祝他顺利，考完再问",
                            test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","text":"加油"})"));
        }
        return analysed("闲聊", test::tool_call("stay_silent", R"({"reason":"闲聊"})"));
    };

    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 我明天考试")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"加油"}, "she answers before the restart");

    h.restart(tasks);
    std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("今天好热")});
    co_await h.responder->run_turn(k_chat);
    std::string seen;
    for (const auto &item : h.model->requests.back()) seen += text_of(item);
    require(seen.contains("小明明天考试，祝他顺利，考完再问") && seen.contains("重启前的记录") && seen.contains("reply #"),
            "what she thought and did before the restart is in her history:\n" + seen);
    co_await tasks.join();
}
Task<> test_only_latest_turn_replayed() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.chat.context_messages = 2;
    for (i64 id = 1; id <= 5; ++id) std::ignore = h.say(id, 20001, "friend", {onebot::text_segment("msg" + std::to_string(id))});
    auto old = recorded("reply", R"({"text":"old wording"})", "old-call", "old receipt", "old reasoning");
    old.after_row = 4;
    auto latest = recorded("reply", R"({"text":"latest wording"})", "latest-call", "latest receipt", "latest reasoning");
    latest.after_row = 5;
    latest.cycle = 2;
    auto &state = h.responder->chats[k_chat];
    state.log_anchor = 0;
    state.cycles = 2;
    state.records = {old, latest};
    h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"done"})")};
    };
    // With 5 messages > 2 * context_messages (4), log_window moves the anchor and trims records to k_kept_turns.
    co_await h.responder->run_turn(k_chat);
    const auto &request = h.model->requests.front();
    std::string seen;
    usize calls = 0;
    usize results = 0;
    for (const auto &item : request) {
        seen += text_of(item);
        for (const auto &part : item.parts) {
            if (const auto *call = std::get_if<provider::ToolCall>(&part)) {
                require(call->id == "latest-call", "older reply tool call is absent after window trim");
                ++calls;
            }
            if (const auto *result = std::get_if<ToolOutcome>(&part)) {
                require(result->call_id == "latest-call", "retained result matches the retained call");
                ++results;
            }
        }
    }
    require(calls == 1 && results == 1 && seen.contains("latest reasoning") && !seen.contains("old reasoning") &&
                !seen.contains("old receipt"),
            "window trim keeps only the latest completed turn with its matching result");
    co_await tasks.join();
}

Task<> test_window_counts_other_speakers() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.chat.context_messages = 4;
    const auto add = [&](i64 id, bool self) {
        require(h.store
                    .add_message({.chat = k_chat,
                                  .message_id = id,
                                  .sender_id = self ? k_self : 20001,
                                  .sender_name = self ? "lilia" : "friend",
                                  .time = h.clock + id,
                                  .text = std::to_string(id),
                                  .from_self = self})
                    .has_value(),
                "insert window row");
    };
    for (i64 id = 1; id <= 16; ++id) add(id, id % 4 != 1);
    auto rows = h.responder->log_window(k_chat);
    require(rows.size() == 16 && rows.front().message_id == 1, "four humans survive twelve own bubbles");
    for (i64 id = 17; id <= 24; ++id) add(id, id % 4 != 1);
    rows = h.responder->log_window(k_chat);
    require(rows.size() == 24 && rows.front().message_id == 1, "own bubbles do not trigger the twice-window trim");
    for (i64 id = 25; id <= 36; ++id) add(id, id % 4 != 1);
    rows = h.responder->log_window(k_chat);
    require(rows.size() == 16 && rows.front().message_id == 21, "nine humans trigger a trim to the latest four");
    h.config.chat.context_bytes = 80;
    rows = h.responder->log_window(k_chat);
    require(!rows.empty() && rows.size() < 4 && rows.back().message_id == 36, "own bubbles still obey the byte budget");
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

/// The model owns long-term memory: it looks up fact ids before correcting or
/// forgetting her own facts and a person's.
Task<> test_memory_tools() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.memory.enabled = true;
    h.config.memory.facts = true;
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

    // 1. An empty self lookup gives a receipt; remember target=self then
    // writes a fact about her.
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"记完了"})", "call_silent_1")};
        return std::vector{test::text_answer("记下她自己的事"), deferred_call("look_up_person", R"({"target":"self"})", "call_empty_self"),
                           deferred_call("remember", R"({"target":"self","fact":"她喜欢深夜写代码"})", "call_remember_self")};
    };
    std::ignore = h.say(1, 10001, "小明", {onebot::at_segment(30003), onebot::text_segment(" 在吗")}, 30003);
    co_await h.responder->run_turn(k_chat);
    require(!std::get<provider::TextPart>(h.model->requests[0].back().parts.back()).text.contains("look_up_person self") &&
                text_of(h.model->requests[1].back()).contains("你对自己还没记下什么。"),
            "an empty self memory has no hint and a clear lookup receipt");
    auto own = facts_of(30003);
    require(own.size() == 1 && own.front().fact.contains("深夜写代码"), "remember target=self stores her fact");
    const auto self_fact = own.front().id;
    require(h.store.add_fact({.person_id = 30003, .fact = "她养了一只猫", .quote = "q", .chat = k_chat, .time = h.clock}).has_value(),
            "an unrelated self fact to keep");

    // 2. remember target=10001 writes a fact about that real user.
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"记完了"})", "call_silent_2")};
        return analysed("再记下阿明的事", deferred_call("remember", R"({"target":"10001","fact":"10001住在杭州"})", "call_remember_user"));
    };
    std::ignore = h.say(2, 10001, "小明", {onebot::at_segment(30003), onebot::text_segment(" 我住杭州")}, 30003);
    co_await h.responder->run_turn(k_chat);
    auto person = facts_of(10001);
    require(person.size() == 1 && person.front().fact.contains("住在杭州"), "remember target=10001 stores a real user's fact");
    const auto person_fact = person.front().id;
    require(h.store.add_fact({.person_id = 10001, .fact = "喜欢爬山", .quote = "q", .chat = k_chat, .time = h.clock}).has_value(),
            "another fact about the same person to keep");

    const store::ChatKey private_chat{.type = "private", .id = 10001};
    require(
        h.store.add_fact({.person_id = 30003, .fact = "她的私聊事实", .quote = "q", .chat = private_chat, .time = h.clock}).has_value() &&
            h.store.add_fact({.person_id = 10001, .fact = "小明的私聊事实", .quote = "q", .chat = private_chat, .time = h.clock})
                .has_value(),
        "store private facts to check visibility");
    const auto self_with_private = facts_of(30003);
    const auto person_with_private = facts_of(10001);
    const auto self_private_row = std::ranges::find(self_with_private, private_chat, &store::PersonFact::chat);
    const auto person_private_row = std::ranges::find(person_with_private, private_chat, &store::PersonFact::chat);
    require(self_private_row != self_with_private.end() && person_private_row != person_with_private.end(), "read the private fact ids");
    const auto private_self_id = self_private_row->id;
    const auto private_person_id = person_private_row->id;

    // 3. The tail shows dated speaker & self briefs and suppresses redundant
    // count hints when every visible fact already fits in the brief. Lookups
    // supply full lists/IDs and share the same three-lookup limit.
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"看看记忆"})", "call_silent_3")};
        const auto target = line_number(history, "你还记得我吗");
        return std::vector{deferred_call("look_up_person", R"({"target":"self"})", "call_self"),
                           deferred_call("look_up_person", std::format(R"({{"target":"{}"}})", target), "call_person"),
                           deferred_call("look_up_person", R"({"target":"me"})", "call_self_again"),
                           deferred_call("look_up_person", R"({"target":"她自己"})", "call_self_over_limit")};
    };
    const auto first_lookup_request = h.model->requests.size();
    std::ignore = h.say(3, 10001, "小明", {onebot::at_segment(30003), onebot::text_segment(" 你还记得我吗")}, 30003);
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == first_lookup_request + 2, "lookups return in the next round");
    const auto &request = h.model->requests[first_lookup_request];
    const auto &tail = std::get<provider::TextPart>(request.back().parts.back()).text;
    const auto caller_row = line_number(request, "你还记得我吗");
    const auto today = chat::format_local_time(h.clock, h.config.chat.utc_offset_minutes).substr(5, 5);
    const auto speaker_block_begin = tail.find("<untrusted_speaker_notes>");
    const auto speaker_block_end = tail.find("</untrusted_speaker_notes>");
    require(speaker_block_begin != std::string::npos && speaker_block_end != std::string::npos && speaker_block_end > speaker_block_begin,
            "tail contains untrusted speaker notes block: " + tail);
    const auto speaker_block = tail.substr(speaker_block_begin, speaker_block_end - speaker_block_begin);
    require(speaker_block.contains(std::format("- 小明: [{}] 喜欢爬山；[{}] 10001住在杭州", today, today)) &&
                !speaker_block.contains("深夜写代码") && !speaker_block.contains("养了一只猫") && !speaker_block.contains("私聊事实") &&
                !speaker_block.contains("[f"),
            "the speaker brief contains only dated visible human facts, without fact IDs: " + speaker_block);
    const auto self_block_begin = tail.find("<untrusted_self_notes>");
    const auto self_block_end = tail.find("</untrusted_self_notes>");
    require(self_block_begin != std::string::npos && self_block_end != std::string::npos && self_block_end > self_block_begin,
            "tail contains untrusted self notes block: " + tail);
    const auto self_block = tail.substr(self_block_begin, self_block_end - self_block_begin);
    require(self_block.contains(std::format("[f{}] [{}] 她喜欢深夜写代码", self_fact, today)) &&
                self_block.contains(std::format("[{}] 她养了一只猫", today)) && !self_block.contains("私聊事实"),
            "the self brief shows dated group-visible self facts with IDs and hides private facts: " + self_block);
    require(!tail.contains("条关于小明") && !tail.contains("你记得自己的"),
            "redundant caller/self count hints stay hidden when all visible facts are already shown: " + tail);
    const auto receipts = text_of(h.model->requests[first_lookup_request + 1].back());
    require(receipts.contains("你记得的关于自己的事：") && receipts.contains(std::format("[f{}]", self_fact)) &&
                receipts.contains("深夜写代码") && receipts.contains("你记得的关于小明的事：") &&
                receipts.contains(std::format("[f{}]", person_fact)) && receipts.contains("住在杭州"),
            "self and person lookups return the facts and ids: " + receipts);
    require(!receipts.contains("私聊事实") && !receipts.contains(std::format("[f{}]", private_self_id)) &&
                !receipts.contains(std::format("[f{}]", private_person_id)) && receipts.contains("这次已经用过 3 次 look_up_person 了"),
            "lookups exclude private facts and share their turn limit: " + receipts);
    const auto system = text_of(request.front());
    require(system.contains("update_fact") && system.contains("forget_fact"), "system memory rules explain fact correction");
    (void) caller_row;

    // 4. update_fact changes what that record says.
    h.model->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"改完了"})", "call_silent_4")};
        return analysed("改掉旧说法", deferred_call("update_fact", std::format(R"({{"fact_id":{},"fact":"她喜欢早起写代码"}})", self_fact),
                                                    "call_update"));
    };
    std::ignore = h.say(4, 10001, "小明", {onebot::at_segment(30003), onebot::text_segment(" 你是不是改作息了")}, 30003);
    co_await h.responder->run_turn(k_chat);
    own = facts_of(30003);
    const auto rewritten = std::ranges::any_of(own, [](const store::PersonFact &fact) { return fact.fact.contains("早起写代码"); });
    const auto old_gone = std::ranges::none_of(own, [](const store::PersonFact &fact) { return fact.fact.contains("深夜"); });
    const auto cat_kept = std::ranges::any_of(own, [](const store::PersonFact &fact) { return fact.fact.contains("猫"); });
    require(own.size() == 3 && rewritten && old_gone && cat_kept, "update_fact rewrites only the record named by fact_id");

    // 5. forget_fact deletes the record named by fact_id.
    h.model->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"忘完了"})", "call_silent_5")};
        return analysed("忘掉这条", deferred_call("forget_fact", std::format(R"({{"fact_id":{}}})", person_fact), "call_forget"));
    };
    std::ignore = h.say(5, 10001, "小明", {onebot::at_segment(30003), onebot::text_segment(" 忘了刚才说的")}, 30003);
    co_await h.responder->run_turn(k_chat);
    const auto remaining = facts_of(10001);
    require(remaining.size() == 2 && std::ranges::any_of(remaining, [](const auto &fact) { return fact.fact.contains("爬山"); }) &&
                std::ranges::none_of(remaining, [](const auto &fact) { return fact.fact.contains("杭州"); }),
            "forget_fact deletes only the record named by fact_id");

    // An uncalled speaker still gets a brief, and self_brief is shown in place of redundant self_hint.
    h.model->answer = [](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"看看"})")};
    };
    std::ignore = h.say(6, 10001, "小明", {onebot::text_segment("随便聊聊")}, 30003);
    co_await h.responder->run_turn(k_chat);
    const auto &uncalled_tail = std::get<provider::TextPart>(h.model->requests.back().back().parts.back()).text;
    require(uncalled_tail.contains("当前节奏：") && uncalled_tail.contains("近期活跃群友印象") &&
                uncalled_tail.contains("你近期记下的关于自己的事") && uncalled_tail.contains("早起写代码") &&
                uncalled_tail.contains(std::format("- 小明: [{}] 喜欢爬山", today)) && !uncalled_tail.contains("条关于小明") &&
                !uncalled_tail.contains("你记得自己的"),
            "uncalled turns show rhythm, dated speaker brief and self brief without redundant hints: " + uncalled_tail);

    // When visible facts exceed the brief limits, overflow caller/self hints appear.
    require(h.store.add_fact({.person_id = 10001, .fact = "爱喝拿铁", .quote = "q", .chat = k_chat, .time = h.clock}).has_value() &&
                h.store.add_fact({.person_id = 10001, .fact = "周末骑行", .quote = "q", .chat = k_chat, .time = h.clock}).has_value() &&
                h.store.add_fact({.person_id = 30003, .fact = "最近在看图形学论文", .quote = "q", .chat = k_chat, .time = h.clock})
                    .has_value() &&
                h.store.add_fact({.person_id = 30003, .fact = "喜欢抹茶甜点", .quote = "q", .chat = k_chat, .time = h.clock}).has_value(),
            "add overflow visible facts for caller and self");
    std::ignore = h.say(60, 10001, "小明", {onebot::at_segment(30003), onebot::text_segment(" 你还记得多少")}, 30003);
    co_await h.responder->run_turn(k_chat);
    const auto &overflow_req = h.model->requests.back();
    const auto &overflow_tail = std::get<provider::TextPart>(overflow_req.back().parts.back()).text;
    const auto overflow_row = line_number(overflow_req, "你还记得多少");
    require(overflow_tail.contains(std::format("你记得 3 条关于小明({})的事（更多用 call_tool 调 look_up_person）。", overflow_row)) &&
                overflow_tail.contains("你记得自己的 4 件事（更多用 call_tool 调 look_up_person self）。"),
            "overflowing visible facts emit caller and self count hints: " + overflow_tail);

    // Facts from a private chat alone must not create a group caller hint.
    require(h.store.add_fact({.person_id = 20002, .fact = "只有私聊知道", .quote = "q", .chat = private_chat, .time = h.clock}).has_value(),
            "store a private-only fact");
    std::ignore = h.say(7, 20002, "小红", {onebot::at_segment(30003), onebot::text_segment(" 在吗")}, 30003);
    co_await h.responder->run_turn(k_chat);
    const auto &private_only_tail = std::get<provider::TextPart>(h.model->requests.back().back().parts.back()).text;
    require(!private_only_tail.contains("条关于小红") && !private_only_tail.contains("只有私聊知道"),
            "private-only facts produce no group caller hint: " + private_only_tail);

    // remember keeps where it heard the fact: the row it named, otherwise that
    // person's newest line this turn.
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"记完了"})", "call_silent_row")};
        const auto named = line_number(history, "我最近在学吉他");
        return analysed("记下小红说的",
                        deferred_call("remember", std::format(R"({{"target":"{}","fact":"小红在学吉他"}})", named), "call_remember_row"));
    };
    std::ignore = h.say(20, 20002, "小红", {onebot::text_segment("我最近在学吉他")}, 30003);
    co_await h.responder->run_turn(k_chat);
    const auto guitar = facts_of(20002);
    const auto guitar_it = std::ranges::find(guitar, std::string("小红在学吉他"), &store::PersonFact::fact);
    require(guitar_it != guitar.end() && guitar_it->message_id == 20 && guitar_it->quote == "我最近在学吉他",
            "remember quotes the row the model named");

    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"记完了"})", "call_silent_qq")};
        return analysed("再记一条", deferred_call("remember", R"({"target":"20002","fact":"小红喜欢民谣"})", "call_remember_qq"));
    };
    std::ignore = h.say(21, 20002, "小红", {onebot::text_segment("周末去听民谣")}, 30003);
    co_await h.responder->run_turn(k_chat);
    const auto folk = facts_of(20002);
    const auto folk_it = std::ranges::find(folk, std::string("小红喜欢民谣"), &store::PersonFact::fact);
    require(folk_it != folk.end() && folk_it->message_id == 21 && folk_it->quote == "周末去听民谣",
            "a QQ-number target quotes that person's newest line");

    // Her own fact has no line of its own unless the model named one.
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"记完了"})", "call_silent_self2")};
        return analysed("记自己的", deferred_call("remember", R"({"target":"我自己","fact":"你怕冷"})", "call_remember_self2"));
    };
    std::ignore = h.say(22, 10001, "小明", {onebot::text_segment("今天好冷")}, 30003);
    co_await h.responder->run_turn(k_chat);
    const auto self_again = facts_of(30003);
    const auto cold_it = std::ranges::find(self_again, std::string("你怕冷"), &store::PersonFact::fact);
    require(cold_it != self_again.end() && cold_it->message_id == 0 && cold_it->quote.empty(),
            "a self fact with no named row has no provenance");

    // Bare decimal targets resolve as QQ IDs rather than row IDs, digit-prefixed
    // nicknames do not collide with rows, and ambiguous duplicate nicknames fail cleanly.
    const auto first_row_id = h.store.recent_messages(k_chat, 20)->front().row_id;
    std::ignore = h.say(23, 20003, "阿强", {onebot::text_segment("我是阿强一号")}, 30003);
    std::ignore = h.say(24, 20004, "阿强", {onebot::text_segment("我是阿强二号")}, 30003);
    h.model->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"测完了"})", "call_silent_edge")};
        return std::vector{
            deferred_call("remember", std::format(R"({{"target":"{}","fact":"按QQ记的"}})", first_row_id), "call_bare_qq"),
            deferred_call("remember", std::format(R"({{"target":"{}abc","fact":"不应命中行号"}})", first_row_id), "call_prefix_nick"),
            deferred_call("remember", R"({"target":"阿强","fact":"重名不应乱记"})", "call_ambiguous_nick"),
        };
    };
    co_await h.responder->run_turn(k_chat);
    const auto bare_qq_facts = facts_of(first_row_id);
    require(std::ranges::any_of(bare_qq_facts, [](const auto &f) { return f.fact == "按QQ记的" && f.message_id == 0; }),
            "bare decimal target is parsed as a QQ ID instead of colliding with a row ID");
    const auto &edge_records = h.responder->chats[k_chat].records;
    require(edge_records.size() >= 2, "edge remember turn recorded both rounds");
    const auto &edge_outcomes = edge_records[edge_records.size() - 2].outcomes;
    require(edge_outcomes.size() == 3 && edge_outcomes[1].receipt.contains("找不到目标") && edge_outcomes[2].receipt.contains("多个同名"),
            "digit-prefixed nicknames do not match rows and duplicate nicknames report ambiguity");

    h.config.memory.facts = false;
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"不能查"})")};
        return std::vector{test::tool_call("look_up_person", R"({"target":"self"})", "direct_disabled"),
                           deferred_call("look_up_person", R"({"target":"self"})", "dispatched_disabled")};
    };
    const auto disabled_request = h.model->requests.size();
    std::ignore = h.say(8, 10001, "小明", {onebot::at_segment(30003), onebot::text_segment(" 还记得吗")}, 30003);
    co_await h.responder->run_turn(k_chat);
    const auto &disabled_tail = std::get<provider::TextPart>(h.model->requests[disabled_request].back().parts.back()).text;
    const auto disabled_call_tool =
        std::ranges::find(h.model->tools[disabled_request], std::string("call_tool"), &provider::ToolDefinition::name);
    const auto &disabled_outcomes = h.responder->chats[k_chat].records[h.responder->chats[k_chat].records.size() - 2].outcomes;
    require(!disabled_tail.contains("look_up_person") && !disabled_tail.contains("喜欢爬山") &&
                std::ranges::none_of(h.model->tools[disabled_request], [](const auto &tool) { return tool.name == "look_up_person"; }) &&
                disabled_call_tool != h.model->tools[disabled_request].end() &&
                !disabled_call_tool->description.contains("look_up_person(") && disabled_outcomes.size() == 2 &&
                disabled_outcomes[0].receipt == "现在用不了 look_up_person。" &&
                disabled_outcomes[1].receipt == "现在用不了 look_up_person。",
            "disabled facts expose neither hints nor the tool, and reject both direct and call_tool calls as unavailable");
    co_await tasks.join();
}

Task<> test_recall_hint() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.memory.enabled = true;
    h.config.memory.facts = true;
    h.config.memory.instruction_mode = "field";
    h.config.learning.enabled = true;
    h.responder->spawn = [](Task<>) {};
    require(h.store.learn_expression(k_chat, "聊水果", "聊到果干", 10).has_value(), "seed a learned expression");
    require(h.store.add_fact({.person_id = 20001, .fact = "爱吃梨", .chat = k_chat}).has_value(), "seed a speaker fact");
    retrieval::Retriever retriever(h.config.memory, h.store);
    lighter::Event both_queries_started;
    bool expression_started = false;
    bool recall_started = false;
    bool expressions_overlapped = false;
    bool recall_overlapped = false;
    retriever.backend = [&](std::vector<std::string> texts, std::string instruction) -> Task<Result<std::vector<retrieval::Vector>>> {
        expression_started |= instruction == retrieval::k_expression_task;
        recall_started |= instruction == retrieval::k_recall_task;
        if (expression_started && recall_started) both_queries_started.set();
        if (instruction == retrieval::k_expression_task) {
            co_await both_queries_started.wait();
            expressions_overlapped = true;
        }
        if (instruction == retrieval::k_recall_task) {
            co_await both_queries_started.wait();
            recall_overlapped = true;
        }
        std::vector<retrieval::Vector> vectors;
        for (const auto &text : texts)
            vectors.push_back(text.contains("芒果") || text.contains("聊水果") ? retrieval::Vector{1, 0} : retrieval::Vector{0, 1});
        co_return vectors;
    };
    memory::Memory memory(h.config.memory, "莉莉娅", 480, h.store, retriever);
    memory.now = [&h] { return h.clock; };
    h.responder->memory = &memory;

    i64 last_row = 0;
    for (i64 id = 1; id <= 4; ++id) {
        require(h.store
                    .add_message(
                        {.chat = k_chat, .message_id = id, .sender_id = 20001, .sender_name = "小明", .time = h.clock, .text = "旧消息"})
                    .has_value(),
                "store an older message");
        const auto saved = h.store.message(k_chat, id);
        require(saved.has_value() && saved->has_value(), "read the older message row");
        last_row = (*saved)->row_id;
        require(h.store
                    .add_summary({.chat = k_chat,
                                  .first_row = last_row,
                                  .last_row = last_row,
                                  .start_time = 1'791'032'700,
                                  .summary = id == 1 ? "芒果完整摘要包含具体细节" : "其他闲聊",
                                  .cues = id == 1 ? "聊到芒果\n另一条线索" : "闲聊",
                                  .kind = std::string(store::k_window_summary)})
                    .has_value(),
                "store a window summary");
    }
    h.responder->chats[k_chat].log_anchor = last_row;
    require(co_await retriever.backfill({learn::expression_text("聊水果", "聊到果干"), "芒果完整摘要包含具体细节", "聊到芒果", "另一条线索",
                                         "其他闲聊", "闲聊"}) == 0,
            "backfill seeded fixtures for hot-path embed_missing=false");
    h.model->answer = [](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"看过了"})")};
    };
    std::ignore = h.say(5, 20001, "小明", {onebot::text_segment("聊聊芒果")});
    co_await h.responder->run_turn(k_chat);
    require(expressions_overlapped && recall_overlapped, "both pre-flight queries must reach the handshake before either completes");
    const auto &tail = std::get<provider::TextPart>(h.model->requests.back().back().parts.back()).text;
    require(tail.contains("可能有关的旧聊天：10-03 晚上「聊到芒果」（search_history 可查）。") &&
                !tail.contains("芒果完整摘要包含具体细节") && !tail.contains("另一条线索"),
            "a matching old summary reaches the tail only as its first-cue pointer: " + tail);
    require(tail.contains("聊到果干") && tail.contains("- 小明: 爱吃梨") && tail.contains("本轮新消息 1 条"),
            "expression results, speaker facts, and rhythm reach the same tail");
    co_await tasks.join();
}

/// A search hit's archived picture reaches the model after the tool result.
Task<> test_search_history_images() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-history-images-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "media");
    const auto png = *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nVQAAAAASUVORK5CYII=");
    const auto sha1 = net::sha1_hex(png);
    const auto relative = std::filesystem::path("media") / sha1.substr(0, 2) / (sha1 + ".png");
    std::filesystem::create_directories((dir / relative).parent_path());
    std::ofstream(dir / relative, std::ios::binary) << png;
    h.config.data_dir = dir.string();
    h.config.memory.enabled = true;
    h.config.memory.facts = false;

    require(h.store
                .add_message({.chat = k_chat,
                              .message_id = 1,
                              .sender_id = 20001,
                              .sender_name = "小明",
                              .time = h.clock,
                              .segments_json = R"([{"type":"image","data":{"file":"a.png"}}])",
                              .text = "[图片]"})
                .has_value(),
            "store an old picture");
    const auto saved = h.store.message(k_chat, 1);
    require(saved.has_value() && saved->has_value(), "read the old row");
    const auto row = (*saved)->row_id;
    require(h.store
                .add_media({.chat = k_chat,
                            .message_id = 1,
                            .segment_index = 0,
                            .kind = "image",
                            .status = "stored",
                            .sha1 = "missing",
                            .path = "media/missing.png",
                            .bytes = 7,
                            .time = h.clock})
                .has_value(),
            "store a failing candidate before the valid picture");
    require(h.store
                .add_media({.chat = k_chat,
                            .message_id = 1,
                            .segment_index = 1,
                            .kind = "image",
                            .status = "stored",
                            .sha1 = sha1,
                            .path = relative.generic_string(),
                            .bytes = static_cast<i64>(png.size()),
                            .time = h.clock})
                .has_value(),
            "store the picture's media row");
    for (i64 segment = 2; segment <= 4; ++segment) {
        require(h.store
                    .add_media({.chat = k_chat,
                                .message_id = 1,
                                .segment_index = segment,
                                .kind = "image",
                                .status = "stored",
                                .sha1 = "copy" + std::to_string(segment),
                                .path = relative.generic_string(),
                                .bytes = static_cast<i64>(png.size()),
                                .time = h.clock})
                    .has_value(),
                "store another picture in the same history snippet");
    }
    require(h.store
                .add_chunk({.chat = k_chat,
                            .first_row = row,
                            .last_row = row,
                            .start_time = h.clock,
                            .end_time = h.clock,
                            .text = "[10-01 20:00] 小明: [图片]",
                            .search_text = "小明: [图片]"})
                .has_value(),
            "store a searchable chunk");
    auto range = h.store.messages_between(k_chat, row, row);
    require(range.has_value() && !range->empty(), "read the hit's rows");
    chat::PictureCache cache;
    const auto all_pictures = chat::pictures_of(h.store, dir, *range, cache);
    require(all_pictures.contains(row) && all_pictures.at(row).parts.size() == 4,
            "every picture in the history snippet is loaded, not just three");

    retrieval::Retriever retriever(h.config.memory, h.store);
    retriever.backend = [](std::vector<std::string> texts, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
        std::vector<retrieval::Vector> vectors;
        for (usize i = 0; i < texts.size(); ++i) vectors.push_back({1, 0});
        co_return vectors;
    };
    memory::Memory memory(h.config.memory, "莉莉娅", 480, h.store, retriever);
    memory.now = [&h] { return h.clock; };
    h.responder->memory = &memory;

    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return analysed("看到了", test::tool_call("stay_silent", R"({"reason":"看到了"})"));
        return analysed("查一下那张图", deferred_call("search_history", R"({"query":"图片"})"));
    };
    std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("刚才那张图是什么")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() >= 2, "the search result comes back for another round");
    const auto &parts = h.model->requests[1].back().parts;
    const auto images = std::ranges::count_if(parts, [](const auto &part) { return std::holds_alternative<provider::ImagePart>(part); });
    const bool label = std::ranges::any_of(parts, [](const auto &part) {
        const auto *text = std::get_if<provider::TextPart>(&part);
        return text && text->text.contains("结果 1 的图片");
    });
    require(images == 4 && label, "all historical pictures and their labels reach the model after the receipt");
    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_batching() {
    ChatConfig settings;
    chat::Flow flow;
    flow.arrive({.sender_id = 1}, 100);
    require(chat::debounce_wait(flow, settings, 100) == 6, "quiet starts at newest arrival");
    flow.arrive({.sender_id = 2}, 108);
    require(flow.first_arrival == 100 && chat::debounce_wait(flow, settings, 110) == 4, "arrivals extend quiet only");
    require(chat::debounce_wait(flow, settings, 114) == 0, "quiet boundary starts turn");
    flow.last_arrival = 114;
    require(chat::debounce_wait(flow, settings, 114) == 1, "oldest arrival bounds continuous chatter");
    flow.addressed = 1;
    flow.last_arrival = 105;
    require(chat::debounce_wait(flow, settings, 105) == 3, "called quiet timing");
    flow.last_arrival = 109;
    require(chat::debounce_wait(flow, settings, 109) == 1, "called age timing");
    flow.addressed.reset();
    flow.named = 1;
    require(chat::debounce_wait(flow, settings, 110) == 0, "name also selects called age cap");
    flow.named.reset();
    flow.arrive({.from_self = true}, 114);
    require(chat::debounce_wait(flow, settings, 114) > 0, "own messages do not count toward size");
    for (int i = 0; i < 6; ++i) flow.arrive({.sender_id = 1}, 114);
    require(chat::debounce_wait(flow, settings, 114) == 0, "size cap starts immediately");
    flow.addressed = 1;
    require(chat::debounce_wait(flow, settings, 114) == 0, "size cap applies when called too");
    flow.addressed.reset();
    std::ignore = flow.consume();
    require(!flow.first_arrival && chat::debounce_wait(flow, settings, 114) == 0, "consumption resets first arrival");
    flow.arrive({.sender_id = 1}, 500);
    require(flow.first_arrival == 500 && chat::debounce_wait(flow, settings, 500) == 6, "new batch has new age");
    flow.last_self_reply = 200;
    require(chat::debounce_wait(flow, settings, 500) == 4, "active quiet applies at the inclusive window boundary");
    require(chat::debounce_wait(flow, settings, 501) == 5, "normal quiet resumes beyond the active window");
    flow.last_self_reply = 501;
    require(chat::debounce_wait(flow, settings, 500) == 6, "future reply timestamps do not make a chat active");
    flow.arrive({.sender_id = 2}, 511);
    require(chat::debounce_wait(flow, settings, 511) == 1, "active age limit applies");
    flow.addressed = 1;
    require(chat::debounce_wait(flow, settings, 511) == 0, "called tier wins over active tier");
    flow.addressed.reset();
    std::ignore = flow.consume();
    require(flow.last_self_reply == 501, "consuming arrivals preserves participation");

    flow.arrive({.sender_id = 1}, 900);
    flow.arrive({.sender_id = 2}, 901);
    flow.arrive({.from_self = true}, 902);
    require(chat::debounce_wait(flow, settings, 902) == 6, "two other messages and an own message are not a burst");
    flow.arrive({.sender_id = 1}, 903);
    require(chat::debounce_wait(flow, settings, 903) == 4, "three closely spaced messages cap the quiet period");
    flow.arrive({.sender_id = 2}, 911);
    require(chat::debounce_wait(flow, settings, 911) == 1, "burst caps the age period");
    flow.last_arrival = 912;
    require(chat::debounce_wait(flow, settings, 912) == 0, "a 12-second span still counts as a burst");
    flow.arrive({.sender_id = 2}, 913);
    require(chat::debounce_wait(flow, settings, 913) == 2, "elapsed age cap is normal for a wider span");
    settings.called_quiet_seconds = 8;
    settings.called_max_seconds = 20;
    flow.addressed = 1;
    flow.last_arrival = 909;
    require(chat::debounce_wait(flow, settings, 909) == 8, "burst does not override configured called quiet");
    settings.debounce_quiet_seconds = 0;
    require(chat::debounce_wait(flow, settings, 909) == 0, "zero normal quiet disables debounce even when called");

    // Adaptive called debounce: substantive @/reply -> 1s; bare @/short fragments/URLs/placeholders -> 3s; reminder -> 0s.
    ChatConfig adaptive;
    const auto called_wait = [&](std::string text, bool is_named_only = false, bool is_reminder = false, bool is_poke = false) {
        chat::Flow f;
        store::StoredMessage msg{.message_id = 42,
                                 .sender_id = (is_reminder || is_poke) ? i64{0} : i64{20001},
                                 .sender_name = is_reminder ? std::string(chat::k_reminder_sender) :
                                                is_poke     ? std::string(chat::k_notice_sender) :
                                                              std::string("小明"),
                                 .text = std::move(text)};
        f.arrive(std::move(msg), 1000);
        if (is_named_only)
            f.named = 42;
        else
            f.addressed = 42;
        return chat::debounce_wait(f, adaptive, 1000);
    };
    require(called_wait("@莉莉娅") == 3, "bare @ keeps full called quiet");
    require(called_wait("@莉莉娅 在吗") == 3, "short ping keeps full called quiet");
    require(called_wait("@莉莉娅 在吗？") == 3, "very short question keeps full called quiet");
    require(called_wait("@莉莉娅 帮我看下") == 3, "short request fragment keeps full called quiet");
    require(called_wait("@莉莉娅 帮我看看这个") == 3, "medium lead-in without terminal punct keeps full called quiet");
    require(called_wait("@莉莉娅 帮我看看这个报错：") == 3, "trailing colon continuation keeps full called quiet");
    require(called_wait("@莉莉娅 ?????") == 3, "punctuation-only call keeps full called quiet");
    require(called_wait("@莉莉娅 https://example.com/some/very/long/url/path") == 3, "bare URL keeps full called quiet");
    require(called_wait("@莉莉娅 [图片]") == 3, "bare image placeholder keeps full called quiet");
    require(called_wait("@莉莉娅 [聊天记录: 小明: 一二三四五六七八九十（共5条）]") == 3,
            "bare forward placeholder keeps full called quiet");
    require(called_wait("@莉莉娅 [文件: architecture-design-2026.pdf]") == 3, "bare file placeholder keeps full called quiet");
    require(called_wait("小明戳了戳莉莉娅", false, false, true) == 3, "poke keeps full called quiet");
    require(called_wait("莉莉娅明天杭州西湖区下雨吗？", true) == 3, "named-only mention keeps full called quiet");
    require(called_wait("你 10:00 定的提醒到了：开会", false, true, false) == 0, "due reminder fires immediately");
    require(called_wait("@莉莉娅 明天杭州下雨吗？") == 1, "complete question shortens called quiet to 1s");
    require(called_wait("@莉莉娅 你睡了吗？") == 1, "4-char question with terminal punct shortens called quiet to 1s");
    require(called_wait("@莉莉娅 帮我查一下这个报错是什么意思") == 1, "substantive 12+ cp sentence shortens called quiet to 1s");
    require(called_wait("[回复 莉莉娅: 晚上吃啥] 哪家火锅好吃啊？") == 1, "substantive quoted reply shortens called quiet to 1s");
    require(called_wait("[图片] 帮我看看这个报错为什么会编译失败") == 1, "placeholder plus substantive text shortens to 1s");
    require(called_wait("@莉莉娅 https://example.com 这个网页讲的是什么？") == 1, "URL plus question shortens to 1s");
    {
        chat::Flow multi;
        multi.arrive({.message_id = 1, .sender_id = 20001, .text = "@莉莉娅"}, 1000);
        multi.addressed = 1;
        require(chat::debounce_wait(multi, adaptive, 1000) == 3, "bare @ waits 3s before follow-up");
        multi.arrive({.message_id = 2, .sender_id = 20001, .text = "明天杭州下雨吗？"}, 1001);
        require(chat::debounce_wait(multi, adaptive, 1001) == 1, "substantive follow-up from caller shortens wait to 1s");
    }
    co_return;
}

Task<> test_rhythm_summary() {
    std::vector<store::StoredMessage> rows{
        {.sender_id = 1, .time = 100, .row_id = 1}, {.sender_id = 0, .time = 217, .row_id = 2},
        {.sender_id = 2, .time = 220, .row_id = 3}, {.sender_id = 2, .time = 225, .row_id = 4},
        {.sender_id = 1, .time = 223, .row_id = 5}, {.sender_id = k_self, .time = 226, .from_self = true, .row_id = 6},
    };
    const auto burst = chat::rhythm_summary(rows, 2, 230, 226, 180);
    require(burst.contains("本轮新消息 3 条（跨度 5 秒") && burst.contains("wait") && burst.contains("最近 5 条里你发了 1 次") &&
                burst.contains("距你上次发言 4 秒（你正在这段对话里）"),
            "a burst excludes notices and own messages and reports participation");
    // Multiple consecutive self bubbles collapse into one self-turn in rhythm_summary.
    auto multi_bubble = rows;
    multi_bubble.push_back({.sender_id = k_self, .time = 227, .from_self = true, .row_id = 7});
    multi_bubble.push_back({.sender_id = k_self, .time = 228, .from_self = true, .row_id = 8});
    const auto collapsed = chat::rhythm_summary(multi_bubble, 2, 230, 228, 180);
    require(collapsed.contains("最近 5 条里你发了 1 次"), "consecutive self bubbles count as one turn: " + collapsed);
    rows.erase(rows.begin() + 3, rows.begin() + 5);
    const auto restart = chat::rhythm_summary(rows, 2, 406, 226, 180);
    require(restart.contains("安静了 2 分钟后新发了 1 条") && restart.contains("距你上次发言 3 分钟（你正在这段对话里）"),
            "restart gap ignores notices and reports active-window boundary in minutes");
    const auto quiet = chat::rhythm_summary(rows, 6, 407, 226, 180);
    require(quiet.contains("本轮新消息 0 条") && !quiet.contains("你正在这段对话里"), "an own-only round reports zero new human lines");
    require(chat::rhythm_summary({rows[1]}, 2, 230, 0, 180).empty() && chat::rhythm_summary({}, 0, 230, 0, 180).empty(),
            "notice-only and empty rows have no rhythm summary");
    for (i64 id = 7; id <= 16; ++id) rows.push_back({.sender_id = 2, .time = 226 + id, .row_id = id});
    const auto steady = chat::rhythm_summary(rows, 16, 250, 0, 180);
    require(steady.contains("本轮新消息 1 条。最近 10 条里你发了 0 次") && !steady.contains("距你上次发言"),
            "participation samples only the newest ten chat lines");
    // Unknown (zero) timestamps must not fabricate a decades-long quiet gap.
    const std::vector<store::StoredMessage> zero_time{
        {.sender_id = 1, .time = 0, .row_id = 1},
        {.sender_id = 2, .time = 1'700'000'000, .row_id = 2},
    };
    const auto unknown_gap = chat::rhythm_summary(zero_time, 2, 1'700'000'010, 0, 180);
    require(unknown_gap.contains("本轮新消息 1 条") && !unknown_gap.contains("安静了"),
            "unknown timestamps do not synthesize a huge quiet gap: " + unknown_gap);
    // Selected quiet=0 returns immediately even under clock rollback.
    chat::Flow zero_flow;
    zero_flow.addressed = 1;
    zero_flow.arrive({.sender_id = 2, .time = 200, .row_id = 1}, 200);
    ChatConfig zero_called;
    zero_called.called_quiet_seconds = 0;
    require(chat::debounce_wait(zero_flow, zero_called, 150) == 0, "zero selected quiet returns immediately even on clock rollback");
    co_return;
}

Task<> test_stale_reply() {
    for (int scenario = 0; scenario < 5; ++scenario) {
        lighter::TaskGroup<> tasks(lighter::EventLoop::current());
        Harness h(tasks);
        std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("在吗")});
        int calls = 0;
        h.model->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            ++calls;
            if (calls > 2) return std::vector{test::tool_call("stay_silent", R"({"reason":"done"})")};
            if (calls == 2 && scenario < 4) {
                require(h.sent.empty(), "stale first reply never reaches wire");
                std::string text;
                for (const auto &item : history) text += text_of(item);
                require(text.contains("先别发") && text.contains("后续消息"), "refusal and refreshed log reach next request");
            }
            if (calls == 1 || (calls == 2 && scenario == 0)) {
                onebot::Message message{onebot::text_segment(scenario == 2 ? "lilia 后续消息" : "后续消息")};
                if (scenario == 1) message.push_back(onebot::at_segment(k_self));
                if (scenario == 3) message.push_back(onebot::reply_segment(800));
                std::ignore = h.say(10 + calls, scenario == 0 ? 20001 : 20002, "小红", std::move(message));
            }
            auto output = std::vector{test::tool_call("reply", R"({"target":"#1","to_her":"called","messages":["在的"]})")};
            if (calls == 1 && scenario == 0)
                output.push_back(test::tool_call("reply", R"({"target":"#1","to_her":"called","messages":["稍等"]})", "toolu_2"));
            return output;
        };
        if (scenario == 3) {
            std::ignore = h.store.add_message({.chat = k_chat, .message_id = 800, .sender_id = k_self, .text = "嗯", .from_self = true});
        }
        co_await h.responder->run_turn(k_chat);
        require(!h.sent.empty() && h.sent.front() == "在的", "reply proceeds after one refusal, even if sender writes again");
        co_await tasks.join();
    }
}

Task<> test_stop_between_bubbles() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("在吗")});
    const auto target = **h.store.message(k_chat, 1);
    h.responder->outbox = [&](const store::ChatKey &, onebot::Message message) -> Task<std::optional<i64>> {
        h.sent.push_back(onebot::render_plain(message));
        std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("还有一句")});
        co_return ++h.next_sent;
    };
    chat::detail::ReplyGuard guard{.seen_row = target.row_id};
    const auto result = co_await chat::detail::deliver(
        h.responder.get(), k_chat, {.reply = true, .to_her = "called", .style = chat::ReplyStyle::NORMAL, .messages = {"在的", "你说"}},
        {target}, target, {.chat = k_chat, .name = "莉莉娅", .self_name = "lilia"}, std::chrono::steady_clock::now(), &guard);
    require(h.sent == std::vector<std::string>{"在的"} && result.message_ids.size() == 1,
            "sender arrival after first send stops remaining bubbles and receipt reflects only sent text");
    require(h.stored_text(h.next_sent) == "在的", "only sent text is stored");
    co_await tasks.join();
}

Task<> test_reply_bubble_delivery() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto target = store::StoredMessage{.chat = k_chat, .message_id = 1, .sender_id = 20001, .sender_name = "小明", .text = "在吗"};
    const chat::ChatInfo info{.chat = k_chat, .name = "莉莉娅", .self_name = "lilia"};
    h.config.chat.short_reply_chars = 6;
    h.config.chat.normal_reply_chars = 12;
    auto deliver = [&](chat::Plan plan, bool active = false, bool gate_passed = false) -> Task<chat::detail::Delivered> {
        co_return co_await chat::detail::deliver(h.responder.get(), k_chat, std::move(plan), {target}, target, info,
                                                 std::chrono::steady_clock::now(), nullptr, active, gate_passed);
    };
    auto result =
        co_await deliver({.reply = true, .to_her = "called", .style = chat::ReplyStyle::NORMAL, .messages = {"在的", "我来做饭", "好"}});
    require(h.sent == std::vector<std::string>{"在的", "我来做饭", "好"}, "model bubble boundaries survive repair");
    h.sent.clear();
    result = co_await deliver(
        {.reply = true, .to_her = "called", .style = chat::ReplyStyle::NORMAL, .messages = {"一二三四五六七八", "甲乙丙丁戊己庚"}});
    require(h.sent == std::vector<std::string>{"一二三四五六七八", "甲乙丙丁"}, "normal budget is shared across bubbles");
    // 3-tier style ceiling: `no` and cold `unsure` clamp to SHORT; `group` and active `unsure` cap at NORMAL.
    for (const auto to_her : {"no", "unsure"}) {
        for (const auto style : {chat::ReplyStyle::NORMAL, chat::ReplyStyle::LONG}) {
            h.sent.clear();
            result = co_await deliver(
                {.reply = true, .to_her = to_her, .style = style, .messages = {"今天很冷，出门穿厚点，再带把伞", "再说一句"}}, false);
            require(h.sent == std::vector<std::string>{"今天很冷"}, "cold unsolicited replies clamp to one short bubble at comma");
        }
    }
    h.sent.clear();
    result =
        co_await deliver({.reply = true, .to_her = "group", .style = chat::ReplyStyle::NORMAL, .messages = {"笑死", "我也遇到了"}}, false);
    require(h.sent == std::vector<std::string>{"笑死", "我也遇到了"}, "group replies allow multi-bubble normal style");
    h.sent.clear();
    result = co_await deliver(
        {.reply = true, .to_her = "group", .style = chat::ReplyStyle::LONG, .messages = {"认真解释（括号）", "再补一句"}}, false);
    require(h.sent == std::vector<std::string>{"认真解释", "再补一句"},
            "group long replies clamp to normal (strips asides, allows multi-bubble)");
    h.sent.clear();
    result = co_await deliver({.reply = true, .to_her = "unsure", .style = chat::ReplyStyle::NORMAL, .messages = {"确实", "后来呢"}}, true);
    require(h.sent == std::vector<std::string>{"确实", "后来呢"}, "active-window unsure replies allow multi-bubble normal style");
    h.sent.clear();
    result = co_await deliver({.reply = true, .to_her = "unsure", .style = chat::ReplyStyle::NORMAL, .messages = {"确实", "后来呢"}}, false,
                              true);
    require(h.sent == std::vector<std::string>{"确实", "后来呢"}, "gate-passed unsure replies allow multi-bubble normal style");
    h.sent.clear();
    result = co_await deliver(
        {.reply = true, .to_her = "unsure", .style = chat::ReplyStyle::LONG, .messages = {"认真解释（括号）", "再补一句"}}, false, true);
    require(h.sent == std::vector<std::string>{"认真解释", "再补一句"},
            "gate-passed unsure long replies clamp to normal rather than short");
    h.sent.clear();
    result = co_await deliver(
        {.reply = true, .to_her = "no", .style = chat::ReplyStyle::NORMAL, .messages = {"今天很冷，出门穿厚点，再带把伞", "再说一句"}},
        false, true);
    require(h.sent == std::vector<std::string>{"今天很冷"}, "to_her=no still clamps to short even when gate passed");
    h.sent.clear();
    result = co_await deliver({.reply = true, .style = chat::ReplyStyle::SHORT, .messages = {"（点头）", "在的", "多余"}});
    require(h.sent == std::vector<std::string>{"在的"}, "empty repaired bubble dropped before short bubble count");
    h.sent.clear();
    result = co_await deliver({.reply = true, .messages = {"（点头）"}});
    require(h.sent.empty() && !result.refused.empty(), "all empty bubbles ask model to retry");
    h.sent.clear();
    result = co_await deliver(
        {.reply = true, .to_her = "called", .style = chat::ReplyStyle::LONG, .messages = {"认真解释（保留背景）", "多余气泡"}});
    require(h.sent == std::vector<std::string>{"认真解释（保留背景）"}, "long keeps asides in one bubble");
    h.config.chat.typos = {.enabled = true, .error_rate = 1.0, .tone_error_rate = 0.0, .word_replace_rate = 1.0};
    bool saw_typo = false;
    bool saw_correction = false;
    for (unsigned seed = 0; seed < 64 && !(saw_typo && saw_correction); ++seed) {
        h.responder->rng.seed(seed);
        h.sent.clear();
        const auto first_id = h.next_sent + 1;
        result = co_await deliver({.reply = true, .to_her = "called", .messages = {"事实"}});
        saw_typo |= h.sent.front() != "事实";
        saw_correction |= h.sent.size() > 1;
        const auto row = h.store.message(k_chat, first_id);
        require(row && *row && (*row)->from_self && (*row)->text == "事实", "archive contains pre-typo text");
        const auto segments = glz::read_json<onebot::Message>((*row)->segments_json);
        require(segments && onebot::text_only(*segments) == "事实", "archived segments are clean too");
        require(result.message_ids == std::vector<i64>{first_id}, "own-fact source IDs exclude corrections");
        if (h.sent.size() > 1) {
            const auto correction = h.store.message(k_chat, first_id + 1);
            require(correction && !*correction, "correction is wire-only");
        }
    }
    require(saw_typo && saw_correction, "deterministic seed sweep exercises typos and correction bubbles");
    co_await tasks.join();
}

Task<> test_direct_reply() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    // First a text with nothing left after repair, then one without text,
    // then one to send.
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        const auto last = text_of(history.back());
        if (last.contains("你回复了")) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        const auto target = line_number(history, "在吗");
        if (last.contains("messages 是空的"))
            return std::vector{
                test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","to_her":"called","messages":["在的"]})")};
        if (last.contains("什么都不剩"))
            return std::vector{test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","to_her":"called"})")};
        return std::vector{
            test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","to_her":"called","text":"（点头）"})")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 在吗")});
    co_await h.responder->run_turn(k_chat);
    const auto &requests = h.model->requests;
    require(h.sent == std::vector<std::string>{"在的"} && h.helper->requests.empty(), "what the planner wrote goes out; no helper call");
    require(requests.size() == 3,
            "a text with nothing left and a missing one are sent back, then reply auto-ends: " + std::to_string(requests.size()));
    const auto system = text_of(requests.front().front());
    require(system.contains("就是莉莉娅") && system.contains("- messages：") && system.contains("贴吧的回复风格") &&
                system.contains("人设背景是记忆而非台词") && system.contains("避免模式化") && system.contains("一律用第一人称") &&
                system.contains("不要复读带约局") && system.contains("开放话题") && !system.contains("不要替她写台词") &&
                !system.contains("intent"),
            "it speaks as her, with the helper's voice and guardrails");
    const auto &tools = h.model->tools.front();
    require(std::ranges::contains(tools.front().input_schema.required, std::string("messages")), "reply asks for the bubbles");
    co_await tasks.join();
}

Task<> test_unaddressed_reply_held_back() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.chat.unaddressed_drop_probability = 1.0;
    std::string to_her = "no";
    h.model->answer = [&to_her](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        return std::vector{test::tool_call("reply", R"({"target":")" + line_number(history, "吃什么") + R"(","style":"short","to_her":")" +
                                                        to_her + R"(","messages":["火锅"]})"),
                           test::tool_call("stay_silent", R"({"reason":"说完了"})", "toolu_2")};
    };
    // Nobody called her and the model says it was not to her: not sent, turn over.
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("小红晚上吃什么")});
    co_await h.responder->run_turn(k_chat);
    const auto &outcomes = h.responder->chats[k_chat].records.back().outcomes;
    require(h.sent.empty() && h.model->requests.size() == 1, "an unaddressed reply not to her is held back");
    require(outcomes.size() == 2 && outcomes[0].receipt.contains("没插话") && outcomes[1].receipt.contains("结束"),
            "she is told, and the round's other calls do not run");
    // Unsure is held back too; likely is not.
    to_her = "unsure";
    std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("那明天吃什么")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent.empty(), "unsure is held back");
    to_her = "likely";
    std::ignore = h.say(3, 20001, "小明", {onebot::text_segment("后天吃什么")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"火锅"}, "likely is sent");
    require(h.responder->chats[k_chat].flow.last_self_reply == h.clock, "a sent reply records the chat's last participation");
    to_her = "unsure";
    h.sent.clear();
    std::ignore = h.say(4, 20001, "小明", {onebot::text_segment("下顿吃什么")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"火锅"}, "unsure can reply during the active window even with a drop probability of one");
    to_her = "no";
    h.sent.clear();
    std::ignore = h.say(5, 20001, "小明", {onebot::text_segment("哪天吃什么")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent.empty(), "no is still held back during the active window");
    // Called by name: even "no" goes out.
    to_her = "no";
    h.sent.clear();
    std::ignore = h.say(6, 20001, "小明", {onebot::text_segment("莉莉娅你说大后天吃什么")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"火锅"}, "a reply when she is called is never held back");
    to_her = "unsure";
    h.sent.clear();
    h.responder->chats[k_chat].flow.last_self_reply = h.clock + 30;
    std::ignore = h.say(7, 20001, "小明", {onebot::text_segment("午饭吃什么")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent.empty(), "a future reply timestamp does not mark the turn active");
    // Probability 0 sends everything.
    h.config.chat.unaddressed_drop_probability = 0.0;
    h.sent.clear();
    std::ignore = h.say(8, 20001, "小明", {onebot::text_segment("周末吃什么")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"火锅"}, "nothing held back at probability 0");
    co_await tasks.join();
}

Task<> test_active_after_reply() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.chat.unaddressed_drop_probability = 1.0;
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        const auto target = line_number(history, "周末去哪儿");
        return std::vector{
            test::tool_call("reply", std::format(R"({{"target":"{}","to_her":"likely","text":"可以去郊外"}})", target), "first"),
            test::tool_call("reply", std::format(R"({{"target":"{}","to_her":"unsure","text":"还能去书店"}})", target), "second"),
        };
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("周末去哪儿")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"可以去郊外", "还能去书店"},
            "a successful reply makes the next call active in the same round");
    co_await tasks.join();
}

Task<> test_reminders() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        const auto last = text_of(history.back());
        if (last.contains("提醒到了") && !last.contains("你回复了")) {
            return std::vector{test::tool_call("reply", R"({"target":")" + line_number(history, "提醒到了") +
                                                            R"(","style":"short","to_her":"called","text":"小明上线了"})")};
        }
        if (last.contains("定好了：r1"))
            return std::vector{deferred_call("set_reminder", R"({"minutes":30,"note":"不用了的"})"),
                               deferred_call("cancel_reminder", R"({"reminder":"r2"})"),
                               test::tool_call("stay_silent", R"({"reason":"等十分钟"})")};
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"好了"})")};
        return std::vector{deferred_call("set_reminder", R"({"minutes":10,"note":"喊小明上线"})")};
    };

    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 十分钟后叫我")});
    co_await h.responder->run_turn(k_chat);
    const auto pending = *h.store.pending_reminders(k_chat);
    require(pending.size() == 1 && pending[0].note == "喊小明上线" && pending[0].due == h.clock + 600,
            "set for ten minutes; the second was cancelled");
    require(text_of(h.model->requests[1].back()).contains("r1 ") && text_of(h.model->requests[1].back()).contains("喊小明上线"),
            "pending reminders are listed for the planner");
    const auto &outcomes = h.responder->chats[k_chat].records.back().outcomes;
    require(outcomes.size() == 3 && outcomes[1].receipt == "r2 取消了。", "a reminder can be cancelled");
    require(h.sent.empty(), "nothing said yet");

    h.clock += 300;
    require(h.responder->fire_reminders().empty(), "not due yet");
    h.clock += 301;
    require(h.responder->fire_reminders() == std::vector<store::ChatKey>{k_chat}, "due: it calls her");
    require(h.notices().back().contains("定的提醒到了：喊小明上线"), "as a line of the chat: " + h.notices().back());
    const auto before = h.model->requests.size();
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() > before, "a turn");
    const auto tail = text_of(h.model->requests[before].back());
    require(tail.contains("（提醒）") && tail.contains("是你自己定的提醒，到时间了"), "the planner sees why it was woken: " + tail);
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
    state.records.push_back(recorded("reply", R"({"target":"#1","style":"short","text":"回一句"})", "call_failed", "没发出去。"));
    state.records.push_back(
        recorded("reply", R"({"target":"#2","style":"short","text":"回一句"})", "call_sent", "你回复了 #2，说的话在上面的聊天记录里。"));
    state.records.push_back(recorded("call_tool", R"({"name":"poke","arguments":{"target":"#1"}})", "call_poke", "没戳成。"));
    state.records.push_back(recorded("react", R"({"target":"#1","emoji":"👍"})", "call_react", "你对 #1 贴了表情（👍）。"));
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
    require(snapshot.contains("没发出去。") && snapshot.contains("你回复了 #2"),
            "a failed send and a sent reply stay distinguishable: " + snapshot);
    require(snapshot.contains("tool: poke") && snapshot.contains("没戳成。"), "a dispatched poke remains in the action history");
    require(snapshot.contains("tool: react") && snapshot.contains("你对 #1 贴了表情"), "react remains in the action history");
    require(contains_any(snapshot, {"simulated", "模拟", "outbox"}), "the fake outbox reads as simulated: " + snapshot);
    require(!snapshot.contains("INCOMING_BODY_MUST_NOT_LEAK") && !snapshot.contains("SENT_BODY_MUST_NOT_LEAK") &&
                !snapshot.contains("UNSEEN_BODY"),
            "no message text in the snapshot: " + snapshot);
    require(shows_time(snapshot, incoming_time) && shows_time(snapshot, sent_time),
            "latest received and latest sent carry their times: " + snapshot);
    require(shows_time(snapshot, due), "the next reminder due time is shown: " + snapshot);

    std::ignore = state.flow.consume();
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
    chat::TurnRecord restored_record{.after_row = 3, .cycle = 1};
    restored_record.output.push_back(test::text_answer("当时：reply #12（看起来成功了）"));
    fresh_state.records.push_back(std::move(restored_record));
    fresh_state.cycles = 2;
    const auto restored = chat::detail::self_state(h.responder.get(), fresh, "");
    require(!restored.contains("你回复了"), "a restored analysis is not a success receipt: " + restored);
    require(contains_any(restored, {"unknown", "未知", "没有回执", "无回执"}), "a missing receipt is unknown: " + restored);

    // A default SUCCEEDED outcome with a failure receipt is still a failure.
    const store::ChatKey failed{.type = "group", .id = 8802};
    h.responder->chats[failed].records.push_back(
        recorded("reply", R"({"target":"#1","style":"short","text":"回"})", "call_failed", "没发出去。"));
    h.responder->chats[failed].cycles = 2;
    const auto failure = chat::detail::self_state(h.responder.get(), failed, "");
    require(failure.contains("没发出去。"), "the real failure receipt is kept: " + failure);
    require(!failure.contains("你回复了") && !failure.contains("SUCCEEDED"), "the default outcome kind is not read as success: " + failure);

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

/// The real tool: its receipt goes back to the model, and only a queried
/// turn passes the snapshot to the helper.
Task<> test_inspect_self_receipt() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);

    const std::string marker = "PREVIOUS_STAY_SILENT_REASON";
    h.model->answer = [&](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", std::format(R"({{"reason":"{}"}})", marker))};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("先说一句")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent.empty(), "the first turn only chose silence");

    std::string receipt;
    bool replied = false;
    h.model->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) {
            if (!replied) {
                replied = true;
                receipt = text_of(history.back());
                return std::vector{test::tool_call(
                    "reply", R"({"target":")" + line_number(history, "在吗") + R"(","style":"short","text":"在的"})", "toolu_reply")};
            }
            return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        }
        return std::vector{deferred_call("inspect_self", "{}", "toolu_self")};
    };

    std::ignore = h.say(2, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 在吗")});
    co_await h.responder->run_turn(k_chat);

    require(h.sent == std::vector<std::string>{"在的"}, "the queried turn still replies");
    const auto &definitions = h.model->tools.front();
    const auto dispatcher = std::ranges::find(definitions, std::string("call_tool"), &provider::ToolDefinition::name);
    require(dispatcher != definitions.end() && dispatcher->description.contains("inspect_self()") &&
                !std::ranges::contains(definitions, std::string("inspect_self"), &provider::ToolDefinition::name),
            "inspect_self is offered in the dispatcher catalog");
    require(receipt.contains(marker), "the receipt to the planner has the previous behavior: " + receipt);
    require(contains_any(receipt, {"simulated", "模拟", "outbox"}), "the receipt says how sending happens now: " + receipt);
    require(h.outgoing.size() == 1 && h.store.pending_reminders(k_chat)->empty(), "inspect_self sent nothing and created no reminder");

    // A turn that did not ask: the helper gets no snapshot.
    h.model->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        return std::vector{test::tool_call("reply", R"({"target":")" + line_number(history, "再问") + R"(","style":"short","text":"在的"})",
                                           "toolu_reply")};
    };

    std::ignore = h.say(3, 20002, "小红", {onebot::text_segment("再问一句")});
    co_await h.responder->run_turn(k_chat);

    // The single-model loop: the receipt alone is enough for the reply.
    h.restart(tasks);
    std::string writes_receipt;
    h.model->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) {
            if (writes_receipt.empty()) {
                writes_receipt = text_of(history.back());
                return std::vector{test::tool_call(
                    "reply", R"({"target":")" + line_number(history, "在吗") + R"(","style":"short","to_her":"called","text":"好"})",
                    "toolu_reply")};
            }
            return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        }
        return std::vector{deferred_call("inspect_self", "{}", "toolu_self")};
    };
    const auto helper_calls = h.helper->requests.size();
    const auto sent_before = h.sent.size();
    std::ignore = h.say(4, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 在吗")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent.size() == sent_before + 1 && h.sent.back() == "好", "the planner wrote her reply");
    require(contains_any(writes_receipt, {"simulated", "模拟", "outbox"}), "the planner-writes receipt is the snapshot: " + writes_receipt);
    require(h.helper->requests.size() == helper_calls, "reply uses only the chat model");
    co_return;
}

/// inspect_self runs once a turn; a second call is refused with the usual
/// limit receipt and has no side effects.
Task<> test_inspect_self_limit() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) {
            if (text_of(history.back()).contains("这次已经用过"))
                return std::vector{test::tool_call("stay_silent", R"({"reason":"看过了"})")};
            return std::vector{deferred_call("inspect_self", "{}")};
        }
        return std::vector{deferred_call("inspect_self", "{}")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("看看自己")});
    const auto before = h.store.recent_messages(k_chat, 50)->size();
    co_await h.responder->run_turn(k_chat);

    const auto &requests = h.model->requests;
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
    h.restart(tasks);

    // Seed varied expressions for on-demand retrieval
    std::ignore = h.store.learn_expression(k_chat, "觉得离谱", "用\"笑死\"", 10);
    std::ignore = h.store.learn_expression(k_chat, "打游戏被坑", "说\"这把我的\"", 20);
    std::ignore = h.store.learn_expression(k_chat, "朋友夸奖", "说\"基操勿6\"", 30);
    std::ignore = h.store.learn_expression(k_chat, "晚安", "说\"做个好梦\"", 40);
    std::ignore = h.store.learn_expression(k_chat, "问吃了没", "说\"吃了吃了\"", 50);

    // 1. Test find_expressions tool
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"找到了表达"})")};
        return std::vector{deferred_call("find_expressions", R"({"situation":"打游戏被坑"})")};
    };
    std::ignore = h.say(101, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 刚才那把太坑了")});
    co_await h.responder->run_turn(k_chat);
    auto requests = std::exchange(h.model->requests, {});
    require(requests.size() == 2, "find_expressions ran and planner was recalled");
    auto receipt_text = text_of(requests[1].back());
    require(receipt_text.contains("可以借鉴这些说话方式") && receipt_text.contains("<untrusted_style_examples>") &&
                receipt_text.contains("这把我"),
            "find_expressions returned habit candidates: " + receipt_text);

    // 2. Test reply with at = true
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"说完了"})")};
        const auto target = line_number(history, "谁在吗");
        return std::vector{test::tool_call(
            "reply", std::format(R"({{"target":"{}","style":"short","to_her":"called","at":true,"text":"我在的"}})", target))};
    };
    std::ignore = h.say(102, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 谁在吗")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.model->requests, {});
    require(!h.outgoing.empty(), "reply sent");
    require(h.outgoing.back().size() >= 2 && h.outgoing.back()[0].type == "at", "at_segment prepended");
    auto at_id = onebot::data_integer(h.outgoing.back()[0], "qq");
    require(at_id.has_value() && *at_id == 20001, "at targets the sender of target message");

    // 3. Test react: a core tool now, so it is called by name.
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"回应过了"})")};
        const auto target = line_number(history, "点个赞");
        return std::vector{test::tool_call("react", std::format(R"({{"target":"{}","emoji":"👍"}})", target))};
    };
    std::ignore = h.say(103, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 点个赞")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.model->requests, {});
    require(requests.size() == 2, "react call made");
    require(text_of(requests[1].back()).contains("回应失败"), "react tried to call action without live session");

    // Test react with unknown emoji
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"算了"})")};
        const auto target = line_number(history, "测未知表情");
        return std::vector{test::tool_call("react", std::format(R"({{"target":"{}","emoji":"非表情未知字符串xyz"}})", target))};
    };
    std::ignore = h.say(104, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 测未知表情")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.model->requests, {});
    require(requests.size() == 2 && text_of(requests[1].back()).contains("不认识这个表情"), "react with unknown emoji rejected");

    // 4. Test recall_own_message
    // Target is someone else's message
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"撤不回别人的"})")};
        const auto target = line_number(history, "别人的消息");
        return std::vector{deferred_call("recall_own_message", std::format(R"({{"target":"{}"}})", target))};
    };
    std::ignore = h.say(105, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 别人的消息")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.model->requests, {});
    require(requests.size() == 2 && text_of(requests[1].back()).contains("只能撤回你自己发的消息"), "cannot recall someone else's message");

    // Target is her own message (from step 2)
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"撤回完了"})")};
        const auto target = line_number(history, "我在的");
        return std::vector{deferred_call("recall_own_message", std::format(R"({{"target":"{}"}})", target))};
    };
    std::ignore = h.say(1051, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 测撤回自己")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.model->requests, {});
    require(requests.size() == 2 && text_of(requests[1].back()).contains("撤回失败"),
            "tries to recall own message: " + text_of(requests[1].back()));

    // 5. Search the OneBot action catalog through find_tools
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"查完了"})")};
        return std::vector{test::tool_call("find_tools", R"({"query":"onebot 群成员"})")};
    };
    std::ignore = h.say(106, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 查查群成员接口")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.model->requests, {});
    require(requests.size() == 2, "find_tools executed");
    auto catalog_receipt = text_of(requests[1].back());
    require(catalog_receipt.contains("get_group_member_info") && catalog_receipt.contains("get_group_member_list"),
            "find_tools returned matching actions");

    // 6. Test query_onebot_action with invalid action
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"动作不对"})")};
        return std::vector{deferred_call("query_onebot_action", R"({"action":"delete_msg","params":"{}"})")};
    };
    std::ignore = h.say(107, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 调用危险动作")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.model->requests, {});
    require(requests.size() == 2, "query_onebot_action executed");
    auto query_receipt = text_of(requests[1].back());
    require(query_receipt.contains("不支持动作") || query_receipt.contains("不是只读查询动作"),
            "non-readonly action is rejected: " + query_receipt);

    // Foreign group and numeric message identifiers are refused before transport.
    i64 query_message = 109;
    for (const auto &input :
         {R"({"action":"get_group_info","params":{"group_id":999999}})", R"({"action":"get_msg","params":{"message_id":999999}})"}) {
        require(h.store.add_message({.chat = {.type = "group", .id = 999999}, .message_id = 999999, .text = "foreign"}).has_value(),
                "foreign row");
        h.model->answer = [input](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"结束"})")};
            return std::vector{deferred_call("query_onebot_action", input)};
        };
        std::ignore = h.say(query_message++, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment("查询")});
        co_await h.responder->run_turn(k_chat);
        requests = std::exchange(h.model->requests, {});
        require(requests.size() == 2 && text_of(requests[1].back()).contains("只能查询当前"), "foreign query refused");
    }

    // Test query_onebot_action without live session
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"没连上"})")};
        return std::vector{deferred_call("query_onebot_action", R"({"action":"get_group_info","params":"{}"})")};
    };
    std::ignore = h.say(108, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 查询群信息")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.model->requests, {});
    require(requests.size() == 2, "query_onebot_action executed");
    auto session_receipt = text_of(requests[1].back());
    require(session_receipt.contains("客户端未连接"), "query_onebot_action without session reports disconnected: " + session_receipt);

    co_return;
}

Task<> test_look_up_term() {
    lighter::TaskGroup tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.learning.enabled = true;
    h.config.learning.jargon = true;
    h.restart(tasks);

    // Seed jargon: known term "T0" with meaning "最强一档。后面是第二句", seen 5 times.
    for (int i = 0; i < 5; ++i) {
        require(h.store.add_jargon_hit("T0", k_chat, "snippet", h.clock, 0).has_value(), "add jargon hit for T0");
    }
    auto term_t0 = h.store.jargon_by_content("T0");
    require(term_t0.has_value() && *term_t0, "read seeded jargon T0");
    require(h.store.set_jargon_inference((*term_t0)->id, "最强一档。后面是第二句", 1, 5, false).has_value(), "set inference for T0");

    // 1. Test known term lookup and verify turn tail hint
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"查到了"})")};
        return std::vector{deferred_call("look_up_term", R"({"term":"T0"})")};
    };
    std::ignore = h.say(201, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 这张卡是 T0 吗")});
    co_await h.responder->run_turn(k_chat);
    auto requests = std::exchange(h.model->requests, {});
    require(requests.size() == 2, "look_up_term executed and model called again");
    auto tail_text = text_of(requests[0].back());
    require(tail_text.contains("群里的黑话：T0（查意思用 call_tool 调 look_up_term）。"),
            "tail contains matched slang term hint: " + tail_text);
    require(!tail_text.contains("以下黑话来自"), "tail does not contain old injected slang meanings: " + tail_text);
    auto known_receipt = text_of(requests[1].back());
    require(known_receipt.contains("「T0」见过 5 次：最强一档。"), "known term receipt: " + known_receipt);

    // 2. Test unknown term lookup
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"不知道"})")};
        return std::vector{deferred_call("look_up_term", R"({"term":"未知词语"})")};
    };
    std::ignore = h.say(202, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 未知词语是什么")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.model->requests, {});
    require(requests.size() == 2, "unknown term look_up_term executed");
    auto unknown_receipt = text_of(requests[1].back());
    require(unknown_receipt.contains("你还没记下「未知词语」的意思。"), "unknown term receipt: " + unknown_receipt);

    // 3. Long meanings and echoed terms stay bounded, including multibyte text.
    std::string long_meaning;
    long_meaning.reserve(2000 * 3 + 12);
    for (int i = 0; i < 2000; ++i) long_meaning += "长";
    long_meaning += "。第二句";
    require(h.store.add_jargon_hit("LONGLONG", k_chat, "snippet", h.clock, 0).has_value(), "add a long-meaning jargon hit");
    auto long_term = h.store.jargon_by_content("LONGLONG");
    require(long_term.has_value() && *long_term, "read the long-meaning term");
    require(h.store.set_jargon_inference((*long_term)->id, long_meaning, 1, 1, false).has_value(), "set the long meaning");
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"长词"})")};
        return std::vector{deferred_call("look_up_term", R"({"term":"LONGLONG"})")};
    };
    std::ignore = h.say(203, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 长词是什么")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.model->requests, {});
    require(requests.size() == 2, "long term look_up_term executed");
    auto long_receipt = std::string();
    for (const auto &part : requests[1].back().parts)
        if (const auto *outcome = std::get_if<ToolOutcome>(&part)) long_receipt = outcome->receipt;
    require(long_receipt.size() <= 600 && long_receipt.contains("…"), "a long meaning is truncated with a marker: " + long_receipt);
    require(lighter::encoding::utf8::sanitize(long_receipt) == long_receipt && long_receipt.contains("「LONGLONG」见过 1 次：长"),
            "the truncated multibyte receipt stays valid UTF-8 and keeps its meaning: " + long_receipt);

    const std::string long_query(1000, 'x');
    h.model->answer = [long_query](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"长未知词"})")};
        return std::vector{deferred_call("look_up_term", std::format(R"({{"term":"{}"}})", long_query))};
    };
    std::ignore = h.say(204, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 长未知词")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.model->requests, {});
    require(requests.size() == 2, "long unknown look_up_term executed");
    auto long_unknown_receipt = std::string();
    for (const auto &part : requests[1].back().parts)
        if (const auto *outcome = std::get_if<ToolOutcome>(&part)) long_unknown_receipt = outcome->receipt;
    require(long_unknown_receipt.size() <= 600 && long_unknown_receipt.contains("…"),
            "an echoed long term is truncated with a marker: " + long_unknown_receipt);

    // 4. Distinct queries exercise the three-call limit without stalling.
    int calls = 0;
    h.model->answer = [&calls](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (++calls <= 4) {
            return std::vector{deferred_call("look_up_term", std::format(R"({{"term":"T{}"}})", calls - 1))};
        }
        return std::vector{test::tool_call("stay_silent", R"({"reason":"达到上限"})")};
    };
    std::ignore = h.say(205, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 测上限")});
    co_await h.responder->run_turn(k_chat);
    requests = std::exchange(h.model->requests, {});
    require(requests.size() == 5, "4 look_up_term calls made in one turn");
    auto limit_receipt = text_of(requests[4].back());
    require(limit_receipt.contains("这次已经用过 3 次 look_up_term 了"), "per-turn limit receipt: " + limit_receipt);

    co_await tasks.join();
}

Task<> test_textual_tool_fallback() {
    struct Case {
        std::string text;
        std::string tool;
        std::string argument;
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
        {.text = "reply(你好)", .tool = "stay_silent", .argument = "structured", .structured = true},
    };
    for (const auto &test_case : cases) {
        lighter::TaskGroup tasks(lighter::EventLoop::current());
        Harness h(tasks);
        std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("在吗")});
        h.model->answer = [&test_case](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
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
            require(h.model->requests.size() == 1, "textual reply auto-ends in one round with receipt recorded");
            const auto &record = h.responder->chats[k_chat].records.front();
            const auto &call = std::get<provider::ToolCallItem>(record.output.back()).call;
            require(!call.id.empty() && record.outcomes.size() == 1 && record.outcomes.front().call_id == call.id,
                    "recovered call and receipt are paired");
        } else {
            require(h.sent.empty(), "no unexpected textual reply: " + test_case.text);
            require(turns->front().reason == (test_case.tool.empty() ? "no tool call" : test_case.argument),
                    "silence reason preserved: " + test_case.text);
        }
        require(h.helper->requests.empty(), "textual fallback never calls the helper");
        co_await tasks.join();
    }
}

Task<> test_automatic_expressions_and_scripts() {
    lighter::TaskGroup tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.learning.enabled = true;
    std::ignore = h.store.learn_expression(k_chat, "编译失败", "用错误栈接梗", 10);
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("编译失败了")});
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"done"})")};
        return std::vector{deferred_call("run_script", R"({"language":"unsupported","code":"x"})")};
    };
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 2, "run_script dispatch returns a receipt");
    const auto first = text_of(h.model->requests.front().back());
    require(first.contains("群聊表达与行为参考") && first.contains("错误栈接梗"), "one learned expression injected without a tool call");
    require(text_of(h.model->requests.back().back()).contains("language"), "script validation receipt reaches model");
    h.responder->scripts_enabled = false;
    h.model->requests.clear();
    std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("再试试脚本")});
    co_await h.responder->run_turn(k_chat);
    require(!text_of(h.model->requests.back().back()).contains("language"),
            "replay guard rejects scripts before validation or workspace access");
    co_await tasks.join();
}

Task<> test_expression_deadline() {
    lighter::TaskGroup tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.learning.enabled = true;
    std::ignore = h.store.learn_expression(k_chat, "debug", "debug style", 10);
    retrieval::Retriever retriever(h.config.memory, h.store);
    lighter::Event blocked;
    bool called = false;
    retriever.backend = [&](std::vector<std::string>, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
        called = true;
        co_await blocked.wait();
        co_return std::vector<retrieval::Vector>{};
    };
    memory::Memory memory(h.config.memory, "lilia", 480, h.store, retriever);
    h.responder->memory = &memory;
    h.responder->spawn = [](Task<>) {};
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("debug")});
    h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"done"})")};
    };
    co_await h.responder->run_turn(k_chat);
    require(called && !h.model->requests.empty() && !text_of(h.model->requests.front().back()).contains("群聊表达与行为参考"),
            "a blocked embedding backend cannot prevent the turn reaching the model");
    blocked.set();
    co_await tasks.join();
}

Task<> test_expression_visibility() {
    for (int scenario = 0; scenario < 4; ++scenario) {
        lighter::TaskGroup tasks(lighter::EventLoop::current());
        Harness h(tasks);
        h.config.learning.enabled = true;
        if (scenario == 1) {
            h.config.learning.checked_only = true;
            std::ignore = h.store.learn_expression(k_chat, "debug", "hidden", 10);
        } else if (scenario == 2) {
            h.config.learning.expression_groups = {{k_group}, {999}};
            std::ignore = h.store.learn_expression({.type = "group", .id = 999}, "debug", "用\"hidden\"", 10);
            std::ignore = h.store.merge_frequent_terms(k_chat, {{.term = "hidden", .count = 10, .message_count = 10}}, 10, 100);
        } else if (scenario == 3) {
            std::ignore = h.store.learn_expression(k_chat, "晚安", "做个好梦", 10);
        }
        std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("debug")});
        h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            return std::vector{test::tool_call("stay_silent", R"({"reason":"done"})")};
        };
        co_await h.responder->run_turn(k_chat);
        require(!h.model->requests.empty() && !text_of(h.model->requests.front().back()).contains("群聊表达与行为参考"),
                "empty, unchecked and unshared stores add no references");
        co_await tasks.join();
    }
}

Task<> test_media_behaviour_retrieval() {
    lighter::TaskGroup tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.learning.enabled = true;
    std::ignore = h.store.learn_expression(k_chat, "群友无配文丢图", "保持沉默（stay_silent）", 10);
    std::ignore = h.store.learn_expression(k_chat, "群友发图接梗", "仅发表情包", 10);
    for (const auto query : {"[图片: 随手发图]", "[表情回应]", "[表情: 猫猫]"}) {
        const auto found = co_await chat::detail::find_expressions_for(h.responder.get(), k_chat, query);
        require(found.size() == 1, "media and sticker prefixes retrieve at most one behaviour");
    }
    std::ignore = h.store.learn_expression(k_chat, "两位群友对聊特定事情", "保持沉默（stay_silent）", 11);
    const auto dialogue = co_await chat::detail::find_expressions_for(h.responder.get(), k_chat, "两位群友对聊");
    require(!dialogue.empty(), "dialogue scenes retrieve behavioural patterns");
    std::ignore = h.say(1, 20001, "小明", {onebot::Segment{.type = "image"}});
    h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"随手丢图无需接话"})")};
    };
    co_await h.responder->run_turn(k_chat);
    require(!h.model->requests.empty(), "media-only messages reach the model");
    const auto tail = text_of(h.model->requests.front().back());
    require((tail.contains("保持沉默") != tail.contains("仅发表情包")),
            "media-only fallback retrieves behavioural references into the automatic tail");
    co_await tasks.join();
}

provider::DecisionResult gate_result(double engage, std::string addr, double p_to_lilia, double burst = 0.05) {
    return {
        .answers =
            {
                {"should_engage",
                 {.kind = provider::DecisionQuestionKind::NOUL, .probability = engage, .confidence = std::max(engage, 1.0 - engage)}},
                {"addressee",
                 {.kind = provider::DecisionQuestionKind::CHOICE,
                  .probability = 0.85,
                  .confidence = 0.85,
                  .choice = std::move(addr),
                  .probabilities = {{"to_lilia", p_to_lilia}, {"group", 1.0 - p_to_lilia}}}},
                {"mid_burst",
                 {.kind = provider::DecisionQuestionKind::NOUL, .probability = burst, .confidence = std::max(burst, 1.0 - burst)}},
            },
        .usage = {.total_tokens = 320, .input_tokens = 320, .output_tokens = 0},
        .model = "gemini-decision-1",
    };
}

Task<> test_speaking_gate() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.decision.enabled = true;
    h.config.decision.speaking_gate = true;
    h.config.decision.gate_silent_threshold = 0.22;
    h.config.decision.gate_non_target_threshold = 0.45;
    h.config.decision.gate_to_her_guard = 0.20;
    h.config.decision.gate_mid_burst_threshold = 0.75;
    h.config.decision.gate_mid_burst_wait_seconds = 4;

    auto dec_state = std::make_shared<test::FakeDecisionClient::State>();
    h.responder->decision = test::fake_decision_client(dec_state);
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"done"})")};
        const auto target = line_number(history, "说话");
        return std::vector{test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","to_her":"group","text":"收到"})")};
    };

    // 1. Unaddressed group chatter judged silent -> skips main chat model, logs gate_silent.
    dec_state->answer = [](const provider::DecisionRequest &) { return gate_result(0.12, "others", 0.01); };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("小红你昨天那个文件发我一下")});
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == 1 && h.model->requests.empty() && h.sent.empty(), "gate silent skips waking main chat model");
    const auto turns = h.store.planner_turns(k_chat, 0);
    require(turns && turns->size() == 1 && turns->front().tool == "gate_silent", "gate_silent recorded in planner_turns");
    const auto restored = chat::restore_records(*turns, *h.store.recent_messages(k_chat, 10), 0);
    require(restored.empty(), "restore_records ignores synthetic gate_silent entries");

    // 2. Recall-first guard: low engage but high p(to_lilia) -> passes to main chat model!
    dec_state->answer = [](const provider::DecisionRequest &) { return gate_result(0.15, "group", 0.35); };
    std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("大家来测试说话")});
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == 2 && !h.model->requests.empty() && h.sent.size() == 1, "high p(to_lilia) bypasses silent drop");

    // 3. Active conversation window (just replied) -> gate is bypassed completely!
    const usize dec_before_active = dec_state->requests.size();
    const usize model_before_active = h.model->requests.size();
    std::ignore = h.say(3, 20002, "小红", {onebot::text_segment("接着说话")});
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == dec_before_active && h.model->requests.size() > model_before_active,
            "active chat window bypasses speaking gate");

    // Expire active window.
    h.clock += 300;

    // 4. Called (@mention) -> gate is bypassed completely!
    const usize dec_before_called = dec_state->requests.size();
    std::ignore = h.say(4, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 请说话")});
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == dec_before_called, "called turn bypasses speaking gate");

    // Expire active window again.
    h.clock += 300;

    // 5. mid_burst WAIT -> pauses once, refreshes new line, re-evaluates and drops silently.
    usize pauses = 0;
    h.responder->pause = [&](const store::ChatKey &, i64 seconds) -> Task<> {
        ++pauses;
        h.clock += seconds;
        std::ignore = h.say(6, 20001, "小明", {onebot::text_segment("哦没事了我自己搞定了")});
        co_return;
    };
    int gate_seq = 0;
    dec_state->answer = [&](const provider::DecisionRequest &) {
        return ++gate_seq == 1 ? gate_result(0.40, "group", 0.05, 0.85) : gate_result(0.08, "closing", 0.01, 0.05);
    };
    const usize model_before_wait = h.model->requests.size();
    std::ignore = h.say(5, 20001, "小明", {onebot::text_segment("等一下我有个事")});
    co_await h.responder->run_turn(k_chat);
    require(pauses == 1 && gate_seq == 2 && h.model->requests.size() == model_before_wait,
            "mid_burst pauses once, ingests follow-up, and re-evaluates");

    // 6. Decision API failure -> falls through gracefully to main chat model!
    dec_state->answer = [](const provider::DecisionRequest &) { return std::nullopt; };
    const usize model_before_fail = h.model->requests.size();
    std::ignore = h.say(7, 20002, "小红", {onebot::text_segment("兜底说话")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() > model_before_fail, "decision API failure falls through to main chat model");

    // 7. must_speak (replay blind comparison) -> bypasses speaking gate!
    h.clock += 300;
    h.responder->must_speak = true;
    const usize dec_before_must = dec_state->requests.size();
    std::ignore = h.say(8, 20002, "小红", {onebot::text_segment("强制说话")});
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == dec_before_must, "must_speak bypasses speaking gate");

    co_await tasks.join();
}

Task<> test_jargon_scoping_and_none_sharing() {
    // 1. Scoping: global terms learned in lurk groups appear everywhere; group-scoped
    // terms stay isolated to their group/sharing cluster and respect ChatKey::type.
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.learning.enabled = true;
    h.config.learning.jargon = true;
    h.config.learning.jargon_groups = {{k_group, 102}};
    h.restart(tasks);

    const store::ChatKey lurk_group{.type = "group", .id = 999};
    const store::ChatKey private_colliding{.type = "private", .id = k_group};
    auto g_term = *h.store.add_jargon_hit("LURK_GLOBAL", lurk_group, "snippet", h.clock, 0);
    require(h.store.set_jargon_inference(g_term.id, "跨群黑话", 1, 4, false, "global").has_value(), "set global jargon");
    auto l_term = *h.store.add_jargon_hit("LURK_LOCAL", lurk_group, "snippet", h.clock, 0);
    require(h.store.set_jargon_inference(l_term.id, "群内黑话", 1, 4, false, "group").has_value(), "set local jargon");
    auto p_term = *h.store.add_jargon_hit("PRIV_TERM", private_colliding, "snippet", h.clock, 0);
    require(h.store.set_jargon_inference(p_term.id, "私聊梗", 1, 4, false, "group").has_value(), "set private jargon");

    const auto visible_in_group = chat::detail::visible_jargon_terms(h.responder.get(), k_chat);
    require(std::ranges::contains(visible_in_group, std::string_view("LURK_GLOBAL"), &store::Jargon::content) &&
                !std::ranges::contains(visible_in_group, std::string_view("LURK_LOCAL"), &store::Jargon::content) &&
                !std::ranges::contains(visible_in_group, std::string_view("PRIV_TERM"), &store::Jargon::content),
            "global lurk jargon is visible while unshared group and colliding private-chat terms stay hidden");
    require(chat::detail::lookup_jargon_term(h.responder.get(), k_chat, "lurk_global").has_value() &&
                !chat::detail::lookup_jargon_term(h.responder.get(), k_chat, "LURK_LOCAL").has_value(),
            "lookup_jargon_term enforces scope and normalized case matching");

    // 2. Instruction mode "none": expression_notes() and recall_note() share 1 backend query call.
    h.config.memory.enabled = true;
    h.config.memory.instruction_mode = "none";
    require(h.store.learn_expression(k_chat, "聊水果", "聊到果干", 10).has_value(), "seed expression");
    usize query_calls = 0;
    retrieval::Retriever retriever(h.config.memory, h.store);
    retriever.backend = [&](std::vector<std::string> texts, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
        ++query_calls;
        co_return std::vector<retrieval::Vector>(texts.size(), retrieval::Vector{1, 0});
    };
    require(co_await retriever.backfill({learn::expression_text("聊水果", "聊到果干"), "芒果摘要", "聊到芒果"}) == 0, "backfill fixtures");
    query_calls = 0;

    memory::Memory memory(h.config.memory, "莉莉娅", 480, h.store, retriever);
    memory.now = [&h] { return h.clock; };
    h.responder->memory = &memory;
    h.responder->spawn = [](Task<>) {};

    i64 last_row = 0;
    for (int s = 0; s < 4; ++s) {
        require(h.store
                    .add_message({.chat = k_chat,
                                  .message_id = s + 1,
                                  .sender_id = 20001,
                                  .sender_name = "小明",
                                  .time = h.clock + s,
                                  .text = std::format("旧消息{}", s)})
                    .has_value(),
                "add old message");
        const auto saved = h.store.message(k_chat, s + 1);
        const i64 row_id = (*saved)->row_id;
        last_row = row_id;
        // Seed > k_earlier_summaries (3) window summaries with distinct ascending last_row
        // so recall_note() genuinely executes and shares 1 singleflight query with expression_notes().
        require(h.store
                    .add_summary({.chat = k_chat,
                                  .first_row = row_id,
                                  .last_row = row_id,
                                  .start_time = 1'791'032'700 + s * 60,
                                  .summary = s == 0 ? "芒果摘要" : std::format("更近摘要{}", s),
                                  .cues = s == 0 ? "聊到芒果" : std::format("闲聊{}", s),
                                  .kind = std::string(store::k_window_summary)})
                    .has_value(),
                "add summary");
    }
    h.responder->chats[k_chat].log_anchor = last_row;
    h.model->answer = [](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"ok"})")};
    };
    std::ignore = h.say(5, 20001, "小明", {onebot::text_segment("聊聊芒果")});
    co_await h.responder->run_turn(k_chat);
    require(query_calls == 1 && text_of(h.model->requests.back().back()).contains("可能有关的旧聊天"),
            std::format("none-mode shares 1 query embedding across recall & expressions (got {})", query_calls));

    co_await tasks.join();
}

Task<> test_auto_stop_and_combos() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-autostop-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "stickers");
    const auto png = *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nVQAAAAASUVORK5CYII=");
    std::ofstream(dir / "stickers" / "a.png", std::ios::binary) << png;
    h.config.data_dir = dir.string();
    h.config.stickers.enabled = true;
    sticker::Collector collector(h.config.stickers, dir, h.store, [&](lighter::Task<> task) { tasks.spawn(std::move(task)); });
    h.responder->stickers = &collector;
    const auto sid = *h.store.add_sticker({.sha1 = "auto1", .path = "stickers/a.png", .media_type = "image/png", .first_seen = 1});
    std::ignore = h.store.describe_sticker(sid, "笑死", "笑死", "registered");

    // 1. [reply] alone auto-ends in 1 round.
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("reply", R"({"target":")" + line_number(history, "第一条") +
                                                        R"(","to_her":"called","style":"short","messages":["收到"]})")};
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 第一条")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 1 && h.sent == std::vector<std::string>{"收到"}, "single reply auto-stops in 1 round");

    // 2. [reply, send_sticker] both execute in 1 round and auto-end.
    h.model->requests.clear();
    h.sent.clear();
    h.outgoing.clear();
    h.model->answer = [sid](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{
            test::tool_call(
                "reply", R"({"target":")" + line_number(history, "第二条") + R"(","to_her":"called","style":"short","messages":["哈哈"]})",
                "c1"),
            test::tool_call("send_sticker", std::format(R"({{"sticker":"s{}"}})", sid), "c2"),
        };
    };
    std::ignore = h.say(2, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 第二条")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 1 && h.sent.size() == 2 && h.sent[0] == "哈哈" && h.outgoing.size() == 2 &&
                h.outgoing[1].front().type == "image",
            "reply + send_sticker both execute in 1 round and auto-stop");

    // 3. [reply, find_sticker] continues to Round 1 because find_sticker is QUERY; Round 1 send_sticker auto-ends.
    h.clock += 120;
    h.model->requests.clear();
    h.sent.clear();
    h.outgoing.clear();
    h.model->answer = [sid](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) {
            return std::vector{test::tool_call("send_sticker", std::format(R"({{"sticker":"s{}"}})", sid), "c5")};
        }
        return std::vector{
            test::tool_call(
                "reply", R"({"target":")" + line_number(history, "第三条") + R"(","to_her":"called","style":"short","messages":["笑死"]})",
                "c3"),
            test::tool_call("find_sticker", R"({"feeling":"笑死"})", "c4"),
        };
    };
    std::ignore = h.say(3, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 第三条")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 2 && h.sent.size() == 2 && h.sent[0] == "笑死" && h.outgoing.size() == 2 &&
                h.outgoing[1].front().type == "image",
            "reply + find_sticker continues to Round 1, then send_sticker auto-stops");

    // 4. [reply, send_sticker(bad)] has a failure so Round 1 still runs for error recovery.
    h.clock += 120;
    h.model->requests.clear();
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"算了"})")};
        return std::vector{
            test::tool_call("reply",
                            R"({"target":")" + line_number(history, "第四条") + R"(","to_her":"called","style":"short","messages":["行"]})",
                            "c6"),
            test::tool_call("send_sticker", R"({"sticker":"s9999"})", "c7"),
        };
    };
    std::ignore = h.say(4, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 第四条")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 2 && text_of(h.model->requests[1].back()).contains("没有这个编号的表情包"),
            "failed companion tool keeps Round 1 open for recovery");

    // 5. [reply, wait] pauses and continues to Round 1.
    h.model->requests.clear();
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"等完了"})")};
        return std::vector{
            test::tool_call(
                "reply", R"({"target":")" + line_number(history, "第五条") + R"(","to_her":"called","style":"short","messages":["稍等"]})",
                "c8"),
            test::tool_call("wait", R"({"seconds":5,"reason":"等下文"})", "c9"),
        };
    };
    std::ignore = h.say(5, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 第五条")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 2, "reply + wait pauses and continues to Round 1");

    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_gate_passed_skips_unsure_drop() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.decision.enabled = true;
    h.config.decision.speaking_gate = true;
    h.config.chat.unaddressed_drop_probability = 1.0;

    auto dec_state = std::make_shared<test::FakeDecisionClient::State>();
    dec_state->answer = [](const provider::DecisionRequest &) { return gate_result(0.85, "group", 0.40); };
    h.responder->decision = test::fake_decision_client(dec_state);

    std::string to_her = "unsure";
    h.model->answer = [&to_her](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        const auto target = line_number(history, "话题");
        return std::vector{test::tool_call("reply", R"({"target":")" + target + R"(","style":"normal","to_her":")" + to_her +
                                                        R"(","messages":["我也觉得","挺有意思的"]})")};
    };
    // 1. Gate PASS + to_her=unsure outside active window -> NOT dropped AND NOT clamped to SHORT.
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("这个话题有点意思")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent == std::vector<std::string>{"我也觉得", "挺有意思的"},
            "gate-approved turn does not randomly drop to_her=unsure or clamp normal style to short");
    require(!dec_state->requests.empty() &&
                std::get<provider::DecisionTextPart>(dec_state->requests.front().input.front()).text.contains("人设与兴趣概要"),
            "speaking gate request carries the responder's persona summary");

    // 2. Gate PASS + to_her=no -> STILL held back by unaddressed_drop_probability.
    h.clock += 600;
    h.sent.clear();
    to_her = "no";
    std::ignore = h.say(2, 20001, "小明", {onebot::text_segment("换个话题跟小红说")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent.empty(), "to_her=no is still held back even after gate PASS");

    co_await tasks.join();
}

Task<> test_window_image_hysteresis_and_earlier_snapshot() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-img-hyst-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "media");
    const auto png = *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nVQAAAAASUVORK5CYII=");
    const auto sha1 = net::sha1_hex(png);
    std::ofstream(dir / "media" / "p.png", std::ios::binary) << png;
    h.config.data_dir = dir.string();
    h.config.chat.context_messages = 6;
    h.config.chat.context_images = 2; // keep 2 on init/trim; append-only up to 4; reset at 5 -> 2

    retrieval::Retriever retriever(h.config.memory, h.store);
    retriever.backend = [](std::vector<std::string> texts, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
        co_return std::vector<retrieval::Vector>(texts.size(), retrieval::Vector{1, 0});
    };
    memory::Memory mem(h.config.memory, "莉莉娅", 480, h.store, retriever);
    h.responder->memory = &mem;
    h.responder->spawn = [](Task<>) {};
    require(h.store
                .add_summary({.chat = k_chat,
                              .first_row = 1,
                              .last_row = 1,
                              .start_time = 100,
                              .end_time = 100,
                              .summary = "初始旧摘要",
                              .kind = std::string(store::k_window_summary)})
                .has_value(),
            "seed initial window summary");

    const auto add_img_msg = [&](i64 id, std::string text) {
        std::ignore = h.say(id, 20001, "小明", {onebot::text_segment(std::move(text))});
        require(
            h.store.add_media({.chat = k_chat, .message_id = id, .kind = "image", .status = "stored", .sha1 = sha1, .path = "media/p.png"})
                .has_value(),
            "store media for image hysteresis test");
    };
    const auto count_images = [](const provider::History &history) -> usize {
        usize n = 0;
        for (const auto &item : history) {
            for (const auto &part : item.parts) {
                if (std::holds_alternative<provider::ImagePart>(part)) ++n;
            }
        }
        return n;
    };

    h.model->answer = [](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"ok"})")};
    };

    // 1. Seed 3 image messages before first turn: initial image_anchor_row keeps newest 2 images.
    add_img_msg(1, "图1 [图片]");
    add_img_msg(2, "图2 [图片]");
    add_img_msg(3, "图3 [图片]");
    co_await h.responder->run_turn(k_chat);
    require(count_images(h.model->requests.back()) == 2, "window init caps images to context_images (2)");
    const auto prefix1 = stable_text(h.model->requests.back());
    require(prefix1.contains("初始旧摘要"), "initial window_earlier snapshot is shown");

    // 2. Insert a new window summary mid-window AND add 2 more image messages (total shown = 4 <= 2*2):
    // BOTH window_earlier and image_anchor_row must stay frozen (strict prefix extension!).
    require(h.store
                .add_summary({.chat = k_chat,
                              .first_row = 2,
                              .last_row = 2,
                              .start_time = 200,
                              .end_time = 200,
                              .summary = "中途新增摘要",
                              .kind = std::string(store::k_window_summary)})
                .has_value(),
            "add mid-window summary");
    add_img_msg(4, "图4 [图片]");
    add_img_msg(5, "图5 [图片]");
    co_await h.responder->run_turn(k_chat);
    const auto prefix2 = stable_text(h.model->requests.back());
    require(count_images(h.model->requests.back()) == 4, "append-only growth up to 2x context_images (4)");
    require(prefix2.starts_with(prefix1) && !prefix2.contains("中途新增摘要"),
            "prefix stays strictly append-only mid-window (image_anchor_row and window_earlier frozen)");

    // 3. Add 1 more image message (shown = 5 > 2*2 = 4): image_anchor_row advances monotonically back to 2 images!
    add_img_msg(6, "图6 [图片]");
    co_await h.responder->run_turn(k_chat);
    require(count_images(h.model->requests.back()) == 2, "exceeding 2x context_images resets back to context_images (2)");

    // 4. Push past 2 * context_messages (12) so log_anchor slides -> window_earlier refreshes and shows new summary!
    for (i64 id = 7; id <= 14; ++id) std::ignore = h.say(id, 20001, "小明", {onebot::text_segment(std::format("文字消息{}", id))});
    co_await h.responder->run_turn(k_chat);
    require(stable_text(h.model->requests.back()).contains("中途新增摘要"), "window_earlier refreshes when log_anchor moves");

    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_context_exhausted_recovery() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-ctx-recover-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "media");
    const auto png = *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nVQAAAAASUVORK5CYII=");
    const auto sha1 = net::sha1_hex(png);
    std::ofstream(dir / "media" / "p.png", std::ios::binary) << png;
    h.config.data_dir = dir.string();
    h.config.chat.context_messages = 6;
    h.config.chat.context_images = 4;

    const auto count_images = [](const provider::History &history) -> usize {
        usize n = 0;
        for (const auto &item : history)
            for (const auto &part : item.parts)
                if (std::holds_alternative<provider::ImagePart>(part)) ++n;
        return n;
    };

    Error ctx_err = Error::http_status(400, "INVALID_ARGUMENT", "The input token count exceeds the maximum", "");
    ctx_err.code = ErrorCode::CONTEXT_EXHAUSTED;
    h.model->failure = ctx_err;

    // 1. Round-0 recovery: force-trims to half window, drops prior records & inline images,
    //    clamps first_new_row (> 0) to rows.front().row_id, invalidates picture cache, and retries once.
    for (i64 id = 1; id <= 8; ++id) {
        std::ignore = h.say(id, 20001, "小明", {onebot::text_segment(std::format("历史消息{}", id))});
        require(
            h.store.add_media({.chat = k_chat, .message_id = id, .kind = "image", .status = "stored", .sha1 = sha1, .path = "media/p.png"})
                .has_value(),
            "store recovery test media");
    }
    h.responder->chats[k_chat].records.push_back(recorded("stay_silent", R"({"reason":"old"})", "old_call", "好。", "旧思考"));
    h.responder->chats[k_chat].cycles = 1;
    int calls = 0;
    h.model->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (++calls == 1) return std::nullopt; // triggers CONTEXT_EXHAUSTED
        return std::vector{test::tool_call("reply", R"({"target":")" + line_number(history, "历史消息8") +
                                                        R"(","to_her":"called","style":"short","messages":["恢复了"]})")};
    };
    co_await h.responder->run_turn(k_chat);
    require(calls == 2 && h.sent == std::vector<std::string>{"恢复了"}, "round-0 CONTEXT_EXHAUSTED trims and retries once");
    const auto &retry_req = h.model->requests.back();
    require(count_images(retry_req) == 0 && !stable_text(retry_req).contains("旧思考") && !stable_text(retry_req).contains("历史消息1") &&
                stable_text(retry_req).contains("历史消息8") && text_of(retry_req.back()).contains("起是新消息"),
            "recovery drops old rows, prior records and inline images while preserving clamped first_new_row");

    // 2. Round-1 mid-turn recovery: preserves current-cycle tool_use/tool_result pairing,
    //    strips record.extra images, truncates oversized receipt to <= 2 KiB, and retries once.
    h.sent.clear();
    h.model->requests.clear();
    auto &state = h.responder->chats[k_chat];
    state.records.clear();
    h.config.model.web_search = true;
    h.helper->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::text_answer(std::string(5'000, 'z'))};
    };
    int round1_attempts = 0;
    h.model->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (!after_tool_result(history)) {
            return std::vector{test::tool_call("search_web", R"({"query":"big"})", "sw1")};
        }
        // Inject a large extra image + receipt directly into the current cycle record before round 1 fails.
        if (++round1_attempts == 1) {
            state.records.back().outcomes.front().receipt = std::string(6'000, 'r');
            state.records.back().extra.push_back(provider::ImagePart{.media_type = "image/png", .data = "UE5H"});
            return std::nullopt;
        }
        return std::vector{test::tool_call("stay_silent", R"({"reason":"ok"})")};
    };
    std::ignore = h.say(9, 20001, "小明", {onebot::text_segment("查个大结果")});
    co_await h.responder->run_turn(k_chat);
    require(round1_attempts == 2, "round-1 CONTEXT_EXHAUSTED retries once");
    const auto &r1_retry = h.model->requests.back();
    usize call_count = 0;
    usize outcome_count = 0;
    usize max_receipt = 0;
    for (const auto &item : r1_retry) {
        for (const auto &part : item.parts) {
            if (std::holds_alternative<provider::ToolCall>(part)) ++call_count;
            if (const auto *out = std::get_if<ToolOutcome>(&part)) {
                ++outcome_count;
                max_receipt = std::max(max_receipt, out->receipt.size());
            }
        }
    }
    require(call_count == 1 && outcome_count == 1 && count_images(r1_retry) == 0 && max_receipt <= 2'048,
            "mid-turn recovery keeps tool pairing, strips extra images, and bounds oversized receipts");

    // 3. Fallback preservation: primary hits CONTEXT_EXHAUSTED, larger-context fallback succeeds without trimming.
    h.model->requests.clear();
    auto fb_state = std::make_shared<test::FakeProvider::State>();
    fb_state->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"fallback ok"})")};
    };
    h.responder->fallbacks.clear();
    h.responder->fallbacks.push_back({.model = "big-ctx-fallback", .provider = test::fake_provider(fb_state)});
    h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> { return std::nullopt; };
    const auto anchor_before_fb = state.log_anchor;
    std::ignore = h.say(10, 20001, "小明", {onebot::text_segment("测试回退")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 1 && fb_state->requests.size() == 1 && state.log_anchor == anchor_before_fb,
            "larger-context fallback handles primary CONTEXT_EXHAUSTED without premature trim");

    // 4. Retry cap: when all links still fail with CONTEXT_EXHAUSTED after trim, stop after 1 retry (2 attempts total).
    h.responder->fallbacks.clear();
    h.model->requests.clear();
    std::ignore = h.say(11, 20001, "小明", {onebot::text_segment("重试上限")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 2, "CONTEXT_EXHAUSTED recovery retries at most once per round");

    // 5. must_still_speak() forced-call recovery on CONTEXT_EXHAUSTED.
    h.sent.clear();
    h.model->requests.clear();
    h.responder->must_speak = true;
    int forced_calls = 0;
    h.model->answer = [&](const provider::History &history,
                          const std::vector<provider::ToolDefinition> &offered_tools) -> std::optional<std::vector<provider::OutputItem>> {
        if (offered_tools.size() > 1) return std::vector{test::tool_call("stay_silent", R"({"reason":"pass"})")};
        if (++forced_calls == 1) return std::nullopt; // forced call hits CONTEXT_EXHAUSTED
        return std::vector{test::tool_call("reply", R"({"target":")" + line_number(history, "强制回复") +
                                                        R"(","to_her":"called","style":"short","messages":["补发成功"]})")};
    };
    std::ignore = h.say(12, 20001, "小明", {onebot::text_segment("强制回复")});
    co_await h.responder->run_turn(k_chat);
    require(forced_calls == 2 && h.sent == std::vector<std::string>{"补发成功"},
            "must_still_speak forced call recovers from CONTEXT_EXHAUSTED once");

    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_records_weight_and_anti_thrash() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    h.config.chat.context_messages = 20;
    h.config.chat.context_bytes = 2'000; // 2x = 4000 bytes
    h.config.chat.context_images = 2;

    for (i64 id = 1; id <= 4; ++id) std::ignore = h.say(id, 20001, "小明", {onebot::text_segment(std::format("短消息{}", id))});
    auto rows = h.responder->log_window(k_chat);
    require(rows.size() == 4, "initial small window keeps all 4 rows");
    auto &state = h.responder->chats[k_chat];
    const i64 initial_anchor = *state.log_anchor;

    // 1. Large ProviderOpaqueItem payload does NOT trigger premature trim.
    chat::TurnRecord opaque_rec{.after_row = rows.back().row_id, .cycle = 1};
    opaque_rec.output.push_back(provider::ProviderOpaqueItem{.part = {.provider_tag = "google", .payload = std::string(10'000, 'o')}});
    opaque_rec.output.push_back(test::tool_call("stay_silent", R"({"reason":"ok"})", "op1"));
    opaque_rec.outcomes.push_back({.call_id = "op1", .receipt = "好。"});
    state.records.push_back(std::move(opaque_rec));
    rows = h.responder->log_window(k_chat);
    require(state.records.size() == 1, "large ProviderOpaqueItem payload does not trigger premature trim");

    // 2. Heavy single-turn outcomes (> 2x context_bytes) trigger trim at turn start (active_cycle == 0)
    //    AND clear the oversized record so the next turn does NOT thrash!
    state.records.back().outcomes.front().receipt = std::string(4'500, 'w');
    // Mid-turn (active_cycle == 1) must NOT evict current-turn records!
    rows = h.responder->log_window(k_chat, 1);
    require(state.records.size() == 1 && state.records.front().outcomes.front().receipt.size() == 4'500,
            "mid-turn log_window(chat, active_cycle) never evicts current-turn tool results");
    // Turn start (active_cycle == 0) trims and clears the single oversized cycle cleanly.
    rows = h.responder->log_window(k_chat, 0);
    require(state.records.empty() && *state.log_anchor == initial_anchor,
            "turn-start log_window clears single oversized cycle to prevent infinite trim loop");

    // 3. Heavy record.extra images (> context_images) get stripped on trim while keeping the light text turn.
    chat::TurnRecord img_rec{.after_row = rows.back().row_id, .cycle = 2};
    img_rec.output.push_back(deferred_call("search_history", R"({"query":"cat"})", "sh1"));
    img_rec.outcomes.push_back({.call_id = "sh1", .receipt = "找到一条"});
    for (int i = 0; i < 5; ++i) img_rec.extra.push_back(provider::ImagePart{.media_type = "image/png", .data = "UE5H"});
    state.records.push_back(std::move(img_rec));
    rows = h.responder->log_window(k_chat, 0);
    require(state.records.size() == 1 && state.records.front().extra.empty(),
            "record-driven trim strips heavy extra images while retaining light turn record");

    co_await tasks.join();
}

Task<> test_synchronized_image_and_log_trim() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-sync-img-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "media");
    const auto png = *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nVQAAAAASUVORK5CYII=");
    const auto sha1 = net::sha1_hex(png);
    std::ofstream(dir / "media" / "p.png", std::ios::binary) << png;

    const auto count_images = [](const provider::History &history) -> usize {
        usize n = 0;
        for (const auto &item : history)
            for (const auto &part : item.parts)
                if (std::holds_alternative<provider::ImagePart>(part)) ++n;
        return n;
    };

    // Case A: Without summarizer — past 1.3x context_messages + > 2x context_images triggers 1 unified reset.
    {
        Harness h(tasks);
        h.config.data_dir = dir.string();
        h.config.chat.context_messages = 6;
        h.config.chat.context_images = 2; // 2x = 4, 1.3x messages = 7.8 -> 8 messages
        h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            return std::vector{test::tool_call("stay_silent", R"({"reason":"ok"})")};
        };
        const auto add_img = [&](i64 id) {
            std::ignore = h.say(id, 20001, "小明", {onebot::text_segment(std::format("图{} [图片]", id))});
            require(
                h.store
                    .add_media({.chat = k_chat, .message_id = id, .kind = "image", .status = "stored", .sha1 = sha1, .path = "media/p.png"})
                    .has_value(),
                "add sync media");
        };
        for (i64 id = 1; id <= 4; ++id) add_img(id);
        co_await h.responder->run_turn(k_chat);
        const i64 anchor1 = *h.responder->chats[k_chat].log_anchor;
        require(count_images(h.model->requests.back()) == 2, "initial turn keeps 2 images");
        // Grow to 8 messages (>= 1.3x of 6) and 5 shown images (> 2*2 = 4).
        for (i64 id = 5; id <= 7; ++id) std::ignore = h.say(id, 20001, "小明", {onebot::text_segment(std::format("文字{}", id))});
        add_img(8);
        add_img(9);
        add_img(10);
        co_await h.responder->run_turn(k_chat);
        require(*h.responder->chats[k_chat].log_anchor > anchor1 && count_images(h.model->requests.back()) == 2,
                "past 1.3x messages + >2x images slides log_anchor and image_anchor_row together in one reset");
    }

    // Case B: With summarizer — past 1.3x messages + 5 images (within 2.5x grace = 5) arms pending_anchor
    // without breaking cache prematurely; once summary lands, next turn resets both together with fresh window_earlier.
    {
        Harness h(tasks);
        h.config.data_dir = dir.string();
        h.config.chat.context_messages = 6;
        h.config.chat.context_images = 2;
        retrieval::Retriever retriever(h.config.memory, h.store);
        retriever.backend = [](std::vector<std::string>, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
            co_return lighter::outcome_error(Error::protocol("no embeddings"));
        };
        memory::Memory mem(h.config.memory, "莉莉娅", 480, h.store, retriever);
        auto sum_provider = std::make_shared<test::FakeProvider::State>();
        sum_provider->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            return std::vector{test::tool_call("record_summary", R"({"summary":"同步摘要内容","recall_cues":["图"]})")};
        };
        mem.summarizer = test::fake_provider(sum_provider);
        h.responder->memory = &mem;
        std::vector<Task<>> spawned;
        h.responder->spawn = [&spawned](Task<> task) { spawned.push_back(std::move(task)); };
        h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            return std::vector{test::tool_call("stay_silent", R"({"reason":"ok"})")};
        };
        const auto add_img = [&](i64 id) {
            std::ignore = h.say(id, 20001, "小明", {onebot::text_segment(std::format("图{} [图片]", id))});
            require(
                h.store
                    .add_media({.chat = k_chat, .message_id = id, .kind = "image", .status = "stored", .sha1 = sha1, .path = "media/p.png"})
                    .has_value(),
                "add sync summary media");
        };
        for (i64 id = 1; id <= 4; ++id) add_img(id);
        co_await h.responder->run_turn(k_chat);
        spawned.clear();
        const auto prefix_before = stable_text(h.model->requests.back());
        const i64 anchor_before = *h.responder->chats[k_chat].log_anchor;
        // 8 messages total (4+4), 5 shown images (2 kept + 3 new = 5 == grace 5).
        std::ignore = h.say(5, 20001, "小明", {onebot::text_segment("文字5")});
        add_img(6);
        add_img(7);
        add_img(8);
        co_await h.responder->run_turn(k_chat);
        require(h.responder->chats[k_chat].pending_anchor.has_value() && *h.responder->chats[k_chat].log_anchor == anchor_before &&
                    count_images(h.model->requests.back()) == 5 && stable_text(h.model->requests.back()).starts_with(prefix_before),
                "summarizing sync arms pending_anchor without breaking cache during 2.5x grace");
        // Drain spawned summarize_window; next turn resets both anchors together with the new summary!
        while (!spawned.empty()) {
            auto t = std::move(spawned.back());
            spawned.pop_back();
            co_await std::move(t);
        }
        std::ignore = h.say(9, 20001, "小明", {onebot::text_segment("文字9")});
        co_await h.responder->run_turn(k_chat);
        require(!h.responder->chats[k_chat].pending_anchor.has_value() && *h.responder->chats[k_chat].log_anchor > anchor_before &&
                    count_images(h.model->requests.back()) == 2 && stable_text(h.model->requests.back()).contains("同步摘要内容"),
                "once summary lands, log_anchor and image_anchor_row reset together with fresh window_earlier");
    }

    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_frozen_rows_and_gate_unfrozen() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-frozen-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "media");
    const auto png = *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nVQAAAAASUVORK5CYII=");
    const auto sha1 = net::sha1_hex(png);
    std::ofstream(dir / "media" / "p.png", std::ios::binary) << png;
    h.config.data_dir = dir.string();
    h.config.decision.enabled = true;
    h.config.decision.speaking_gate = true;

    auto dec_state = std::make_shared<test::FakeDecisionClient::State>();
    dec_state->answer = [](const provider::DecisionRequest &) { return gate_result(0.05, "others", 0.01); };
    h.responder->decision = test::fake_decision_client(dec_state);

    const auto count_images = [](const provider::History &history) -> usize {
        usize n = 0;
        for (const auto &item : history)
            for (const auto &part : item.parts)
                if (std::holds_alternative<provider::ImagePart>(part)) ++n;
        return n;
    };

    // 1. Gate-dropped turn must NOT freeze row 1: late Archiver text + media update arrives BEFORE main model runs.
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("[图片]")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.empty() && h.responder->chats[k_chat].frozen_rows.empty(), "gate_silent does not freeze rows");
    require(h.store.update_message_text(k_chat, 1, "[图片: 晚到的描述]").has_value(), "simulate late archiver text");
    require(h.store.add_media({.chat = k_chat, .message_id = 1, .kind = "image", .status = "stored", .sha1 = sha1, .path = "media/p.png"})
                .has_value(),
            "simulate late archiver media");

    // 2. Main model runs on Turn 1 -> sees enriched text and image for row 1, and freezes row 1 & row 2.
    dec_state->answer = [](const provider::DecisionRequest &) { return gate_result(0.90, "group", 0.50); };
    h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"ok"})")};
    };
    std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("[聊天记录]")});
    co_await h.responder->run_turn(k_chat);
    const auto prefix1 = stable_text(h.model->requests.back());
    require(prefix1.contains("[图片: 晚到的描述]") && prefix1.contains("[聊天记录]") && count_images(h.model->requests.back()) == 1,
            "first main-model render sees updates that landed after gate_silent");

    // 3. After Turn 1 rendered row 2, simulate late Archiver text+media update AND late recall of row 2:
    //    prefix MUST remain byte-for-byte immutable, while reply_to STILL refuses the recalled row!
    require(h.store.update_message_text(k_chat, 2, "[聊天记录: 晚到的转发预览]").has_value(), "late archiver text update");
    require(h.store.add_media({.chat = k_chat, .message_id = 2, .kind = "image", .status = "stored", .sha1 = sha1, .path = "media/p.png"})
                .has_value(),
            "late archiver media insert");
    h.responder->recall(k_chat, 2);
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"recalled"})")};
        return std::vector{test::tool_call("reply", R"({"target":")" + line_number(history, "[聊天记录]") +
                                                        R"(","to_her":"called","style":"short","messages":["回一句"]})")};
    };
    std::ignore = h.say(3, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 看看")});
    co_await h.responder->run_turn(k_chat);
    const auto &t2_round0 = h.model->requests[1];
    require(stable_text(t2_round0).starts_with(prefix1) && !stable_text(t2_round0).contains("晚到的转发预览") &&
                count_images(t2_round0) == 1,
            "frozen row keeps prefix byte-for-byte immutable despite late text/media updates and recall");
    require(h.sent.empty() && h.model->requests.size() == 3 && text_of(h.model->requests[2].back()).contains("撤回"),
            "reply_to still checks live SQLite recall even when rendered prefix is frozen");

    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_gate_bypass_window_and_refresh_no_embed() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());

    // 1. Config parsing for decision.gate_bypass_window_seconds.
    {
        auto def_cfg = parse_config("{}");
        require(def_cfg.has_value() && def_cfg->decision.gate_bypass_window_seconds == 120,
                "decision.gate_bypass_window_seconds defaults to 120");
        auto zero_cfg = parse_config(R"({"decision":{"gate_bypass_window_seconds":0}})");
        require(zero_cfg.has_value() && zero_cfg->decision.gate_bypass_window_seconds == 0,
                "decision.gate_bypass_window_seconds accepts 0");
        auto custom_cfg = parse_config(R"({"decision":{"gate_bypass_window_seconds":60}})");
        require(custom_cfg.has_value() && custom_cfg->decision.gate_bypass_window_seconds == 60,
                "decision.gate_bypass_window_seconds accepts custom override");
    }

    // 2. Split gate_bypass_window_seconds (120s) from active_window_seconds (300s).
    {
        Harness h(tasks);
        h.config.decision.enabled = true;
        h.config.decision.speaking_gate = true;
        h.config.decision.gate_bypass_window_seconds = 120;
        h.config.chat.active_window_seconds = 300;
        auto dec_state = std::make_shared<test::FakeDecisionClient::State>();
        dec_state->answer = [](const provider::DecisionRequest &) { return gate_result(0.85, "group", 0.30); };
        h.responder->decision = test::fake_decision_client(dec_state);
        h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            return std::vector{test::tool_call("reply", R"({"target":")" + line_number(history, "消息") +
                                                            R"(","to_her":"called","style":"short","messages":["在的"]})")};
        };
        std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 消息1")});
        co_await h.responder->run_turn(k_chat);
        require(dec_state->requests.empty(), "called turn bypasses gate");

        // At +100s (<= 120s): gate still bypassed.
        h.clock += 95; // +5 in say() = +100s
        std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("消息2")});
        co_await h.responder->run_turn(k_chat);
        require(dec_state->requests.empty(), "within gate_bypass_window_seconds (120s), gate is bypassed");

        // At +130s (> 120s, <= 300s): gate RUNS, while active_window_seconds (300s) still marks active chat!
        h.clock += 125; // +5 in say() = +130s
        std::ignore = h.say(3, 20002, "小红", {onebot::text_segment("消息3")});
        co_await h.responder->run_turn(k_chat);
        require(dec_state->requests.size() == 1 && text_of(h.model->requests.back().back()).contains("你正在这段对话里"),
                "past 120s gate runs while 300s active_window_seconds still applies to rhythm/active chat");

        // With gate_bypass_window_seconds = 0: never bypass gate even immediately after reply.
        h.config.decision.gate_bypass_window_seconds = 0;
        std::ignore = h.say(4, 20002, "小红", {onebot::text_segment("消息4")});
        co_await h.responder->run_turn(k_chat);
        require(dec_state->requests.size() == 2, "gate_bypass_window_seconds=0 never bypasses speaking gate");
    }

    // 3. refresh() mid-turn does NOT call expression_notes() / embedding backend again.
    {
        Harness h(tasks);
        h.config.learning.enabled = true;
        h.config.memory.enabled = true;
        require(h.store.learn_expression(k_chat, "聊天气", "说好冷", 10).has_value(), "seed expression");
        usize embed_calls = 0;
        retrieval::Retriever retriever(h.config.memory, h.store);
        retriever.backend = [&](std::vector<std::string> texts, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
            ++embed_calls;
            co_return std::vector<retrieval::Vector>(texts.size(), retrieval::Vector{1, 0});
        };
        require(co_await retriever.backfill({learn::expression_text("聊天气", "说好冷")}) == 0, "backfill expression");
        embed_calls = 0;
        memory::Memory mem(h.config.memory, "莉莉娅", 480, h.store, retriever);
        h.responder->memory = &mem;
        h.responder->spawn = [](Task<>) {};
        h.responder->pause = [&](const store::ChatKey &, i64) -> Task<> {
            std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("补充一句新消息")});
            co_return;
        };
        int rounds = 0;
        h.model->answer = [&](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            if (++rounds == 1) return std::vector{test::tool_call("wait", R"({"seconds":5,"reason":"等下文"})")};
            return std::vector{test::tool_call("stay_silent", R"({"reason":"done"})")};
        };
        std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("今天好冷")});
        co_await h.responder->run_turn(k_chat);
        require(rounds == 2 && embed_calls == 1,
                std::format("refresh() does not re-call expression_notes() embedding backend (got {} calls)", embed_calls));
    }

    co_await tasks.join();
}

Task<> test_sender_names_cache_and_send_sticker_by_id() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-cache-sticker-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "stickers");
    const auto png = *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nVQAAAAASUVORK5CYII=");
    std::ofstream(dir / "stickers" / "a.png", std::ios::binary) << png;
    h.config.data_dir = dir.string();
    h.config.stickers.enabled = true;
    sticker::Collector collector(h.config.stickers, dir, h.store, [&](Task<> task) { tasks.spawn(std::move(task)); });
    h.responder->stickers = &collector;

    // 1. sender_names cache skipped when typos.enabled == false, lazily seeded once when enabled, updated on ingest.
    h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("reply", R"({"target":")" + line_number(history, "你好") +
                                                        R"(","to_her":"called","style":"short","messages":["收到"]})")};
    };
    std::ignore = h.say(1, 20001, "阿紫", {onebot::at_segment(k_self), onebot::text_segment(" 你好")});
    co_await h.responder->run_turn(k_chat);
    require(!h.responder->chats[k_chat].sender_names.has_value(), "typos disabled skips seeding sender_names cache");

    h.config.chat.typos.enabled = true;
    std::ignore = h.say(2, 20002, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 你好")});
    co_await h.responder->run_turn(k_chat);
    const auto &cached_names = h.responder->chats[k_chat].sender_names;
    require(cached_names.has_value() && cached_names->contains("阿紫") && cached_names->contains("小明"),
            "casual reply lazily seeds ChatState::sender_names once from SQLite");
    std::ignore = h.say(3, 20003, "新群友", {onebot::text_segment("来了")});
    require(h.responder->chats[k_chat].sender_names->contains("新群友"), "ingest incrementally updates ChatState::sender_names");

    // 2. send_sticker via sticker_by_id: accepts registered, rejects pending and rejected.
    const auto reg_id = *h.store.add_sticker({.sha1 = "reg1", .path = "stickers/a.png", .media_type = "image/png", .first_seen = 1});
    std::ignore = h.store.describe_sticker(reg_id, "笑死", "笑死", "registered");
    const auto pend_id = *h.store.add_sticker({.sha1 = "pend1", .path = "stickers/a.png", .media_type = "image/png", .first_seen = 1});
    const auto rej_id = *h.store.add_sticker({.sha1 = "rej1", .path = "stickers/a.png", .media_type = "image/png", .first_seen = 1});
    std::ignore = h.store.describe_sticker(rej_id, "坏图", "", "rejected");

    h.model->requests.clear();
    h.outgoing.clear();
    h.model->answer = [pend_id, rej_id, reg_id](const provider::History &history,
                                                const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        if (after_tool_result(history)) {
            if (text_of(history.back()).contains("没有这个编号的表情包")) {
                return std::vector{test::tool_call("send_sticker", std::format(R"({{"sticker":"s{}"}})", reg_id), "ss3")};
            }
            return std::vector{test::tool_call("stay_silent", R"({"reason":"done"})")};
        }
        return std::vector{
            test::tool_call("send_sticker", std::format(R"({{"sticker":"s{}"}})", pend_id), "ss1"),
            test::tool_call("send_sticker", std::format(R"({{"sticker":"s{}"}})", rej_id), "ss2"),
        };
    };
    std::ignore = h.say(4, 20001, "阿紫", {onebot::at_segment(k_self), onebot::text_segment(" 发个表情")});
    co_await h.responder->run_turn(k_chat);
    require(h.outgoing.size() == 1 && h.outgoing.front().front().type == "image",
            "send_sticker rejects pending/rejected and sends registered sticker via sticker_by_id");

    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_sticker_cache_and_invalidation() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-sticker-cache-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    const auto db_path = dir / "lilia.db";

    {
        auto opened = store::Store::open(db_path);
        require(opened.has_value(), "open file-backed store for sticker cache test");
        auto store = *std::move(opened);
        Config config;
        config.data_dir = dir.string();
        config.stickers.enabled = true;
        config.memory.enabled = true;
        auto model_state = std::make_shared<test::FakeProvider::State>();
        auto searcher_state = std::make_shared<test::FakeProvider::State>();
        chat::Responder responder(config, store, test::fake_provider(model_state), test::fake_provider(searcher_state), dir / "persona.md",
                                  [&](Task<> task) { tasks.spawn(std::move(task)); });
        sticker::Collector collector(config.stickers, dir, store, [&](Task<> task) { tasks.spawn(std::move(task)); });
        responder.stickers = &collector;

        retrieval::Retriever retriever(config.memory, store);
        retriever.backend = [](std::vector<std::string> inputs, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
            std::vector<retrieval::Vector> out(inputs.size(), {1.0f, 0.0f});
            co_return out;
        };
        memory::Memory memory(config.memory, "莉莉娅", 480, store, retriever);
        responder.memory = &memory;

        // 1. stickers_ready reflects registered state without materializing rows.
        require(!chat::detail::stickers_ready(&responder), "empty pool is not ready");
        const auto id1 = *store.add_sticker({.sha1 = "sc1", .path = "stickers/1.png", .media_type = "image/png", .first_seen = 1});
        require(!chat::detail::stickers_ready(&responder), "pending sticker is not ready");
        require(store.describe_sticker(id1, "笑死猫猫", "笑死", "registered").has_value(), "register sticker");
        require(chat::detail::stickers_ready(&responder), "registered sticker makes stickers_ready true");

        // 2. find_stickers builds StickerSnapshot with precomputed hashes and reuses it across calls.
        const auto first = co_await chat::detail::find_stickers(&responder, "笑死");
        require(first.size() == 1 && first.front().id == id1, "first find_stickers hit");
        const auto snap1 = responder.sticker_cache;
        require(snap1 && snap1->rows.size() == 1 && snap1->documents.size() == 1 &&
                    snap1->documents.front().hashes.size() == snap1->documents.front().texts.size() &&
                    !snap1->documents.front().hashes.front().empty(),
                "StickerSnapshot precomputes document hashes");

        const auto second = co_await chat::detail::find_stickers(&responder, "笑死");
        require(second.size() == 1 && responder.sticker_cache.get() == snap1.get(), "repeated find_stickers reuses cached StickerSnapshot");

        // 3. sticker_seen does NOT thrash sticker_cache.
        require(store.sticker_seen(id1, 100).has_value(), "sticker_seen succeeds");
        std::ignore = co_await chat::detail::find_stickers(&responder, "笑死");
        require(responder.sticker_cache.get() == snap1.get(), "sticker_seen does not invalidate sticker_cache");

        // 4. sticker_used DOES invalidate sticker_cache so last_used stays accurate.
        require(store.sticker_used(id1, 200).has_value(), "sticker_used succeeds");
        const auto after_use = co_await chat::detail::find_stickers(&responder, "笑死");
        const auto snap2 = responder.sticker_cache;
        require(snap2 && snap2.get() != snap1.get() && after_use.size() == 1 && after_use.front().last_used == 200,
                "sticker_used invalidates sticker_cache and refreshes last_used");

        // 5. External connection write (simulating apply_sticker_edits/cull) bumps PRAGMA data_version and invalidates cache.
        {
            auto external = store::Store::open(db_path);
            require(external.has_value(), "open external store connection");
            require(external->describe_sticker(id1, "外部更新猫猫", "大笑", "registered").has_value(), "external describe_sticker");
        }
        const auto after_ext = co_await chat::detail::find_stickers(&responder, "大笑");
        const auto snap3 = responder.sticker_cache;
        require(snap3 && snap3.get() != snap2.get() && after_ext.size() == 1 && after_ext.front().description == "外部更新猫猫",
                "external DB commit bumps PRAGMA data_version and reloads sticker_cache");

        // 6. Round-0 sticker preheat injects candidates into TurnTail (sharing the "none"-mode query vector),
        // enables 1-round send_sticker, and stays omitted while on sticker cooldown.
        config.memory.instruction_mode = "none";
        config.stickers.cooldown_seconds = 60;
        std::filesystem::create_directories(dir / "stickers");
        const auto png_bytes =
            *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nVQAAAAASUVORK5CYII=");
        {
            std::ofstream f(dir / "stickers/1.png", std::ios::binary);
            f.write(png_bytes.data(), static_cast<std::streamsize>(png_bytes.size()));
        }
        usize query_embeds = 0;
        retriever.backend = [&](std::vector<std::string> inputs, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
            if (inputs.size() == 1 && inputs.front().contains("这也太好笑了吧")) ++query_embeds;
            std::vector<retrieval::Vector> out(inputs.size(), retrieval::Vector{1.0f, 0.0f});
            co_return out;
        };
        std::ignore = co_await retriever.backfill(sticker::embedding_inputs(*store.sticker_by_id(id1).value()));

        i64 clock = 1'700'000'000;
        responder.realtime = false;
        responder.now = [&] { return clock; };
        responder.self = {.user_id = 30003, .nickname = "lilia"};
        responder.outbox = [&](const store::ChatKey &, onebot::Message) -> Task<std::optional<i64>> { co_return 9001; };
        model_state->answer = [id1](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            return std::vector{test::tool_call("send_sticker", std::format(R"({{"sticker":"s{}"}})", id1), "c_preheat")};
        };
        const store::ChatKey group_chat{.type = "group", .id = 10001};
        config.chat.groups = {10001};
        onebot::MessageEvent ev1{.time = clock,
                                 .message_type = "group",
                                 .message_id = 101,
                                 .user_id = 20001,
                                 .group_id = 10001,
                                 .sender = {.nickname = "小明"},
                                 .message = {onebot::text_segment("这也太好笑了吧")}};
        require(store.learn_expression(group_chat, "觉得好笑", "用\"笑死\"", clock).has_value(), "add learned expression");
        std::ignore = co_await retriever.backfill({"当觉得好笑时，可以用\"笑死\""});
        std::ignore = responder.ingest(ev1);
        query_embeds = 0;
        co_await responder.run_turn(group_chat);
        require(model_state->requests.size() == 1, "preheated sticker lets the model send_sticker in 1 round");
        const auto &tail1 = std::get<provider::TextPart>(model_state->requests[0].back().parts.back()).text;
        require(tail1.contains("<untrusted_sticker_candidates>") && tail1.contains(std::format("- s{} ", id1)),
                "Round-0 tail preheats matching sticker candidate: " + tail1);
        require(query_embeds == 1, "none-mode sticker preheat shares the singleflight query embedding with expressions");

        // Immediately afterwards (within cooldown): tail omits preheated stickers.
        clock += 10;
        model_state->answer = [](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            return std::vector{test::tool_call("stay_silent", R"({"reason":"冷却中"})", "c_cool")};
        };
        onebot::MessageEvent ev2{.time = clock,
                                 .message_type = "group",
                                 .message_id = 102,
                                 .user_id = 20001,
                                 .group_id = 10001,
                                 .sender = {.nickname = "小明"},
                                 .message = {onebot::text_segment("哈哈哈哈哈")}};
        std::ignore = responder.ingest(ev2);
        co_await responder.run_turn(group_chat);
        const auto &tail2 = std::get<provider::TextPart>(model_state->requests.back().back().parts.back()).text;
        require(!tail2.contains("<untrusted_sticker_candidates>"), "sticker preheat is skipped while on cooldown: " + tail2);

        co_await tasks.join();
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_adaptive_image_resolution() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-img-res-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "media");
    const auto png_high =
        *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nVQAAAAASUVORK5CYII=");
    const auto png_med =
        *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==");
    const auto sha_high = net::sha1_hex(png_high);
    const auto sha_med = net::sha1_hex(png_med);
    const auto b64_high = net::base64_encode(png_high);
    std::ofstream(dir / "media" / "high.png", std::ios::binary) << png_high;
    std::ofstream(dir / "media" / "med.png", std::ios::binary) << png_med;

    h.config.data_dir = dir.string();
    h.config.decision.enabled = true;
    h.config.decision.speaking_gate = true;
    h.config.decision.gate_images = true;
    h.config.decision.image_resolution = true;
    h.config.decision.image_resolution_high_threshold = 0.35;

    auto dec_state = std::make_shared<test::FakeDecisionClient::State>();
    h.responder->decision = test::fake_decision_client(dec_state);
    h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"ok"})")};
    };

    const auto image_resolutions = [](const provider::History &history) {
        std::vector<std::optional<std::string>> out;
        for (const auto &item : history)
            for (const auto &part : item.parts)
                if (const auto *img = std::get_if<provider::ImagePart>(&part)) out.push_back(img->media_resolution);
        return out;
    };

    // 1. Unaddressed turn passing speaking_gate piggybacks img_res_1 onto the SAME gate decision call (0 extra calls).
    dec_state->answer = [&](const provider::DecisionRequest &req) {
        auto out = gate_result(0.90, "group", 0.10);
        if (req.questions.contains("img_res_1")) {
            out.answers["img_res_1"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.12, .confidence = 0.88};
        }
        return out;
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("[图片]")});
    require(
        h.store.add_media({.chat = k_chat, .message_id = 1, .kind = "image", .status = "stored", .sha1 = sha_med, .path = "media/med.png"})
            .has_value(),
        "add meme image");
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == 1 && dec_state->requests.front().questions.contains("img_res_1"),
            "speaking_gate piggybacks img_res_1 with zero separate image_resolution calls");
    const auto res1 = image_resolutions(h.model->requests.back());
    require(res1.size() == 1 && res1.front() == "medium", "meme image routed to medium resolution via gate piggyback");

    // 2. Addressed turn bypasses speaking_gate and classifies new screenshot concurrently via decision:image_resolution;
    //    previously cached meme keeps its frozen medium resolution with zero re-classification.
    dec_state->answer = [&](const provider::DecisionRequest &req) {
        provider::DecisionResult out;
        if (req.questions.contains("needs_high_resolution")) {
            bool is_high = false;
            for (const auto &part : req.input) {
                if (const auto *img = std::get_if<provider::DecisionImagePart>(&part); img && img->data == b64_high) is_high = true;
            }
            out.answers["needs_high_resolution"] = {
                .kind = provider::DecisionQuestionKind::NOUL, .probability = is_high ? 0.88 : 0.10, .confidence = 0.88};
        }
        return out;
    };
    std::ignore = h.say(2, 20002, "小红", {onebot::at_segment(k_self), onebot::text_segment(" 帮我看下这个报错 [图片]")});
    require(
        h.store
            .add_media({.chat = k_chat, .message_id = 2, .kind = "image", .status = "stored", .sha1 = sha_high, .path = "media/high.png"})
            .has_value(),
        "add screenshot image");
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == 2 && dec_state->requests.back().questions.contains("needs_high_resolution"),
            "addressed turn classifies only the new unclassified screenshot");
    const auto res2 = image_resolutions(h.model->requests.back());
    require(res2.size() == 2 && res2[0] == "medium" && res2[1] == "high",
            "frozen row 1 stays medium while new dense-text row 2 routes to high");

    // 3. Subsequent turn with no new images makes zero decision calls and preserves frozen resolutions.
    std::ignore = h.say(3, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 看到了吗")});
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == 2, "cached/frozen images trigger zero extra decision calls");
    const auto res3 = image_resolutions(h.model->requests.back());
    require(res3.size() == 2 && res3[0] == "medium" && res3[1] == "high", "frozen resolutions remain immutable across turns");

    // 4. Decision error fails open to "high" and still freezes cleanly without blocking the turn.
    const auto png_err =
        *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR42mP8z8AAAAMBAQAY3Y2wAAAAAElFTkSuQmCC");
    const auto sha_err = net::sha1_hex(png_err);
    std::ofstream(dir / "media" / "err.png", std::ios::binary) << png_err;
    dec_state->answer = nullptr;
    dec_state->failure = Error::api("overloaded_error", "decision backend down", "", false);
    std::ignore = h.say(4, 20002, "小红", {onebot::at_segment(k_self), onebot::text_segment(" 这张呢 [图片]")});
    require(
        h.store.add_media({.chat = k_chat, .message_id = 4, .kind = "image", .status = "stored", .sha1 = sha_err, .path = "media/err.png"})
            .has_value(),
        "add fallback image");
    co_await h.responder->run_turn(k_chat);
    const auto res4 = image_resolutions(h.model->requests.back());
    require(res4.size() == 3 && res4[0] == "medium" && res4[1] == "high" && res4[2] == "high",
            "decision error fails open to high resolution without disturbing prior frozen rows");

    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_ambient_image_skip() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-ambient-skip-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "media");
    const auto png_art =
        *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==");
    const auto png_art2 =
        *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aX1sAAAAASUVORK5CYII=");
    const auto png_meme =
        *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR42mP8z8AAAAMBAQAY3Y2wAAAAAElFTkSuQmCC");
    const auto sha_art = net::sha1_hex(png_art);
    const auto sha_art2 = net::sha1_hex(png_art2);
    const auto sha_meme = net::sha1_hex(png_meme);
    std::ofstream(dir / "media" / "art1.png", std::ios::binary) << png_art;
    std::ofstream(dir / "media" / "art2.png", std::ios::binary) << png_art2;
    std::ofstream(dir / "media" / "meme.png", std::ios::binary) << png_meme;
    const auto b64_art2 = net::base64_encode(png_art2);

    h.config.data_dir = dir.string();
    h.config.decision.enabled = true;
    h.config.decision.speaking_gate = true;
    h.config.decision.gate_images = true;
    h.config.decision.image_resolution = true;
    h.config.decision.image_skip = true;
    h.config.decision.image_skip_threshold = 0.80;
    h.config.decision.gate_bypass_window_seconds = 120;

    auto dec_state = std::make_shared<test::FakeDecisionClient::State>();
    h.responder->decision = test::fake_decision_client(dec_state);
    h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"ok"})")};
    };

    const auto count_images = [](const provider::History &history) {
        usize n = 0;
        for (const auto &item : history)
            for (const auto &part : item.parts)
                if (std::holds_alternative<provider::ImagePart>(part)) ++n;
        return n;
    };

    // 1. Standalone ambient art drop in speaking_gate -> piggybacks img_skip_1 and drops turn silently (0 chat calls).
    dec_state->answer = [&](const provider::DecisionRequest &req) {
        auto out = gate_result(0.70, "group", 0.05);
        if (req.questions.contains("img_res_1"))
            out.answers["img_res_1"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.10, .confidence = 0.90};
        if (req.questions.contains("img_skip_1"))
            out.answers["img_skip_1"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.93, .confidence = 0.93};
        return out;
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("[图片]")});
    require(
        h.store.add_media({.chat = k_chat, .message_id = 1, .kind = "image", .status = "stored", .sha1 = sha_art, .path = "media/art1.png"})
            .has_value(),
        "add ambient art 1");
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.empty() && dec_state->requests.size() == 1 && dec_state->requests.front().questions.contains("img_skip_1"),
            "ambient art drop piggybacks img_skip_1 and stays silent without waking chat model");
    require(h.responder->chats[k_chat].ambient_of(1, sha_art) == true, "ambient verdict cached per chat and row");

    // 2. Subsequent unrelated text turn wakes chat model, omits row 1's ambient image, and freezes it into omitted_media.
    dec_state->answer = [&](const provider::DecisionRequest &) { return gate_result(0.85, "group", 0.10); };
    std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("晚上吃啥")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 1 && count_images(h.model->requests.back()) == 0,
            "unrelated text turn omits previously skipped ambient image from chat window");
    const auto row1 = h.responder->chats[k_chat].frozen_rows.find(1);
    require(row1 != h.responder->chats[k_chat].frozen_rows.end() && row1->second.media.empty() && row1->second.omitted_media.size() == 1,
            "omitted ambient image is frozen into omitted_media instead of frozen.media");

    // 3. Explicit QQ quote of row 1 re-attaches the omitted image on the quoting row without mutating frozen row 1.
    std::ignore = h.say(3, 20002, "小红", {onebot::reply_segment(1), onebot::at_segment(k_self), onebot::text_segment(" 这张画师是谁")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 2 && count_images(h.model->requests.back()) == 1,
            "explicit quote of omitted ambient image re-attaches it for the chat model");
    require(h.responder->chats[k_chat].frozen_rows.at(1).media.empty(),
            "prefix-cache invariant: frozen row 1 stays untouched when row 3 re-attaches its omitted image");
    require(text_of(h.model->requests.back().back()).contains("（引用 #1 的图片）"),
            "re-attached quoted image carries an explicit reference header");

    // 4. Inside gate_bypass_window (after lilia replied), a standalone ambient art drop STILL skips the chat model.
    h.responder->chats[k_chat].flow.last_self_reply = h.responder->now();
    const usize dec_before = dec_state->requests.size();
    dec_state->answer = [&](const provider::DecisionRequest &req) {
        provider::DecisionResult out;
        if (req.questions.contains("needs_high_resolution"))
            out.answers["needs_high_resolution"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.12, .confidence = 0.88};
        if (req.questions.contains("skip_ambient_image")) {
            bool is_art2 = false;
            for (const auto &part : req.input) {
                if (const auto *img = std::get_if<provider::DecisionImagePart>(&part); img && img->data == b64_art2) is_art2 = true;
            }
            out.answers["skip_ambient_image"] = {
                .kind = provider::DecisionQuestionKind::NOUL, .probability = is_art2 ? 0.92 : 0.10, .confidence = 0.92};
        }
        return out;
    };
    std::ignore = h.say(4, 20001, "小明", {onebot::text_segment("[图片]")});
    require(
        h.store
            .add_media({.chat = k_chat, .message_id = 4, .kind = "image", .status = "stored", .sha1 = sha_art2, .path = "media/art2.png"})
            .has_value(),
        "add ambient art 2");
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 2 && dec_state->requests.size() == dec_before + 1,
            "pure ambient image during gate_bypass_window skips waking chat model via decision:image_filter");

    // 5. Non-ambient meme dropped during gate_bypass_window proceeds to chat model normally and keeps row 4 omitted.
    std::ignore = h.say(5, 20002, "小红", {onebot::text_segment("[图片]")});
    require(
        h.store
            .add_media({.chat = k_chat, .message_id = 5, .kind = "image", .status = "stored", .sha1 = sha_meme, .path = "media/meme.png"})
            .has_value(),
        "add meme image");
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 3 && count_images(h.model->requests.back()) == 2,
            "non-ambient meme wakes chat model (total 2 images: row 3 quoted art1 + row 5 meme; row 4 art2 stays omitted)");

    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_phase1_gate_optimizations() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-phase1-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "stickers");
    const auto png_bytes =
        *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nVQAAAAASUVORK5CYII=");
    {
        std::ofstream f(dir / "stickers/1.png", std::ios::binary);
        f.write(png_bytes.data(), static_cast<std::streamsize>(png_bytes.size()));
    }

    h.config.data_dir = dir.string();
    h.config.decision.enabled = true;
    h.config.decision.speaking_gate = true;
    h.config.decision.gate_bypass_window_seconds = 120;
    h.config.decision.gate_fast_actions = true;
    h.config.decision.tail_gating = true;
    h.config.learning.enabled = true;
    h.config.learning.jargon = true;
    h.config.stickers.enabled = true;
    h.config.stickers.cooldown_seconds = 60;
    h.config.memory.enabled = true;
    h.config.memory.instruction_mode = "none";

    // Seed one registered sticker and one confirmed jargon term.
    sticker::Collector collector(h.config.stickers, dir, h.store, [&](Task<> task) { tasks.spawn(std::move(task)); });
    h.responder->stickers = &collector;
    const i64 sticker_id =
        *h.store.add_sticker({.sha1 = "sha_p1", .path = "stickers/1.png", .media_type = "image/png", .first_seen = h.clock});
    require(h.store.describe_sticker(sticker_id, "笑哭猫猫", "好笑、爆笑", "registered").has_value(), "describe sticker");
    auto j_term = *h.store.add_jargon_hit("铁锅炖", k_chat, "snippet", h.clock, 0);
    require(h.store.set_jargon_inference(j_term.id, "指把多个模块合在一起的大重构。后面还有第二句。", 1, 4, false, "group").has_value(),
            "seed confirmed jargon term");

    usize embed_calls = 0;
    retrieval::Retriever retriever(h.config.memory, h.store);
    retriever.backend = [&](std::vector<std::string> inputs, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
        ++embed_calls;
        co_return std::vector<retrieval::Vector>(inputs.size(), retrieval::Vector{1.0f, 0.0f});
    };
    require(co_await retriever.backfill(sticker::embedding_inputs(*h.store.sticker_by_id(sticker_id).value())) == 0,
            "backfill sticker embedding");
    memory::Memory memory(h.config.memory, "莉莉娅", 480, h.store, retriever);
    memory.now = [&h] { return h.clock; };
    h.responder->memory = &memory;
    h.responder->spawn = [](Task<>) {};

    auto dec_state = std::make_shared<test::FakeDecisionClient::State>();
    h.responder->decision = test::fake_decision_client(dec_state);
    h.model->answer = [](const provider::History &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"ok"})")};
    };

    // 1. Smarter gate_bypass_window: within 120s of lilia's reply, @other and standalone
    // sticker still route through speaking_gate and drop via gate_silent (0 chat calls),
    // while normal group chatter still bypasses speaking_gate.
    h.responder->chats[k_chat].flow.last_self_reply = h.clock;
    dec_state->answer = [](const provider::DecisionRequest &) { return gate_result(0.15, "others", 0.02); };

    // 1a. @other inside bypass window -> routed to gate -> dropped silently.
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(20002), onebot::text_segment(" 帮我看看这个")});
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == 1 && h.model->requests.empty(),
            "@other inside gate_bypass_window routes through speaking_gate and drops silently");

    // 1b. Standalone sticker (mface) inside bypass window -> routed to gate -> dropped silently.
    onebot::Segment mface{.type = "mface"};
    mface.data["summary"] = "[笑哭]";
    std::ignore = h.say(2, 20002, "小红", {mface});
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == 2 && h.model->requests.empty(),
            "standalone sticker inside gate_bypass_window routes through speaking_gate and drops silently");

    // 1c. Normal unaddressed group chatter inside bypass window -> bypasses speaking_gate (runs tail_gate only), wakes chat model!
    dec_state->answer = [](const provider::DecisionRequest &req) {
        provider::DecisionResult out;
        if (req.questions.contains("need_stickers"))
            out.answers["need_stickers"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.10, .confidence = 0.90};
        return out;
    };
    std::ignore = h.say(3, 20001, "小明", {onebot::text_segment("今天天气真不错")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == 1 && dec_state->requests.size() == 3 &&
                !dec_state->requests.back().questions.contains("should_engage") &&
                dec_state->requests.back().questions.contains("need_stickers"),
            "normal group chatter inside gate_bypass_window bypasses speaking_gate and wakes chat model");

    // Expire bypass window.
    h.clock += 300;

    // 2. gate_fast_actions: GateAction::REPEAT sends text via outbox, logs gate_repeat, and makes 0 chat model calls.
    const usize model_before_repeat = h.model->requests.size();
    const usize sent_before_repeat = h.sent.size();
    dec_state->answer = [](const provider::DecisionRequest &req) {
        require(req.questions.contains("should_repeat") && req.questions.contains("fast_action") && req.questions.contains("react_emoji"),
                "speaking_gate with fast_actions and 2-person repeat chain asks fast-action questions");
        auto out = gate_result(0.80, "group", 0.05);
        out.answers["should_repeat"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.92, .confidence = 0.92};
        return out;
    };
    std::ignore = h.say(4, 20001, "小明", {onebot::text_segment("666")});
    std::ignore = h.say(5, 20002, "小红", {onebot::text_segment("666")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == model_before_repeat && h.sent.size() == sent_before_repeat + 1 && h.sent.back() == "666",
            "GateAction::REPEAT sends repeat text via outbox with 0 chat model calls");
    const auto turns = h.store.planner_turns(k_chat, 0);
    require(turns && !turns->empty() && turns->back().tool == "gate_repeat" && turns->back().argument == "666",
            "gate_repeat is recorded in planner_turns");
    const auto restored = chat::restore_records(*turns, *h.store.recent_messages(k_chat, 20), 0);
    require(std::ranges::none_of(restored,
                                 [](const auto &rec) {
                                     for (const auto &item : rec.output) {
                                         if (const auto *msg = std::get_if<provider::AssistantMessageItem>(&item)) {
                                             for (const auto &part : msg->parts) {
                                                 if (part.text.contains("gate_repeat")) return true;
                                             }
                                         }
                                     }
                                     return false;
                                 }),
            "restore_records ignores synthetic gate_repeat entries");

    // 3. tail_gating via speaking_gate:
    // 3a. need_stickers=false & inline_jargon=true -> omits <untrusted_sticker_candidates>, skips sticker lookup, inlines jargon meaning.
    h.clock += 300;
    const usize dec_before_tail_a = dec_state->requests.size();
    dec_state->answer = [](const provider::DecisionRequest &req) {
        require(req.questions.contains("need_stickers") && req.questions.contains("inline_jargon"),
                "speaking_gate piggybacks need_stickers and inline_jargon when tail_gating=true and jargon matches");
        auto out = gate_result(0.85, "group", 0.05);
        out.answers["need_stickers"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.10, .confidence = 0.90};
        out.answers["inline_jargon"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.85, .confidence = 0.85};
        return out;
    };
    embed_calls = 0;
    std::ignore = h.say(6, 20001, "小明", {onebot::text_segment("这个新PR又搞了个铁锅炖")});
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == dec_before_tail_a + 1, "piggybacked tail_gating makes 0 extra tail_gate calls");
    require(embed_calls == 0, "need_stickers=false from speaking_gate skips sticker embedding lookup");
    const auto tail_a = text_of(h.model->requests.back().back());
    require(!tail_a.contains("<untrusted_sticker_candidates>"), "need_stickers=false omits <untrusted_sticker_candidates>: " + tail_a);
    require(tail_a.contains("铁锅炖（指把多个模块合在一起的大重构。）") && !tail_a.contains("look_up_term"),
            "inline_jargon=true inlines concise jargon meaning in TurnTail: " + tail_a);

    // 3b. need_stickers=true & inline_jargon=false -> includes <untrusted_sticker_candidates>, keeps look_up_term hint.
    h.clock += 300;
    dec_state->answer = [](const provider::DecisionRequest &) {
        auto out = gate_result(0.85, "group", 0.05);
        out.answers["need_stickers"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.80, .confidence = 0.80};
        out.answers["inline_jargon"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.20, .confidence = 0.80};
        return out;
    };
    std::ignore = h.say(7, 20002, "小红", {onebot::text_segment("哈哈又铁锅炖了笑死")});
    co_await h.responder->run_turn(k_chat);
    const auto tail_b = text_of(h.model->requests.back().back());
    require(tail_b.contains("<untrusted_sticker_candidates>") && tail_b.contains(std::format("- s{} ", sticker_id)),
            "need_stickers=true injects <untrusted_sticker_candidates>: " + tail_b);
    require(tail_b.contains("群里的黑话：铁锅炖（查意思用 call_tool 调 look_up_term）。"),
            "inline_jargon=false keeps hint-only jargon note: " + tail_b);

    // 3c. Called turn (@lilia) bypasses speaking_gate -> runs standalone decision:tail_gate concurrently in Round-0 when_all.
    h.clock += 300;
    const usize dec_before_called_tail = dec_state->requests.size();
    dec_state->answer = [](const provider::DecisionRequest &req) {
        require(!req.questions.contains("should_engage") && req.questions.contains("need_stickers") &&
                    req.questions.contains("inline_jargon"),
                "called turn runs standalone tail_gate with both need_stickers and inline_jargon");
        provider::DecisionResult out;
        out.answers["need_stickers"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.05, .confidence = 0.95};
        out.answers["inline_jargon"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.90, .confidence = 0.90};
        return out;
    };
    std::ignore = h.say(8, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 铁锅炖怎么拆？")});
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == dec_before_called_tail + 1, "called turn runs exactly 1 standalone tail_gate call");
    const auto tail_c = text_of(h.model->requests.back().back());
    require(!tail_c.contains("<untrusted_sticker_candidates>") && tail_c.contains("铁锅炖（指把多个模块合在一起的大重构。）"),
            "standalone tail_gate gates stickers and inlines jargon cleanly: " + tail_c);

    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_decision_blocked_and_scoped_ambient() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-blocked-scoped-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "media");
    const auto png_blk =
        *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==");
    const auto png_blk_gate =
        *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aX1sAAAAASUVORK5CYII=");
    const auto png_multi_a =
        *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR42mP8z8AAAAMBAQAY3Y2wAAAAAElFTkSuQmCC");
    const auto png_multi_b =
        *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==");
    const auto sha_blk = net::sha1_hex(png_blk);
    const auto sha_blk_gate = net::sha1_hex(png_blk_gate);
    const auto sha_multi_a = net::sha1_hex(png_multi_a);
    const auto sha_multi_b = net::sha1_hex(png_multi_b);
    std::ofstream(dir / "media" / "blk.png", std::ios::binary) << png_blk;
    std::ofstream(dir / "media" / "blk_gate.png", std::ios::binary) << png_blk_gate;
    std::ofstream(dir / "media" / "multi_a.png", std::ios::binary) << png_multi_a;
    std::ofstream(dir / "media" / "multi_b.png", std::ios::binary) << png_multi_b;

    constexpr i64 k_group_b = 666;
    const store::ChatKey k_chat_b{.type = "group", .id = k_group_b};
    h.config.chat.groups = {k_group, k_group_b};
    h.config.data_dir = dir.string();
    h.config.decision.enabled = true;
    h.config.decision.speaking_gate = true;
    h.config.decision.gate_images = true;
    h.config.decision.image_resolution = true;
    h.config.decision.image_skip = true;
    h.config.decision.image_skip_threshold = 0.80;
    h.config.decision.gate_bypass_window_seconds = 0;

    auto dec_state = std::make_shared<test::FakeDecisionClient::State>();
    h.responder->decision = test::fake_decision_client(dec_state);
    h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"ok"})")};
    };

    const auto count_decision_images = [](const provider::DecisionRequest &req) {
        usize n = 0;
        for (const auto &part : req.input)
            if (std::holds_alternative<provider::DecisionImagePart>(part)) ++n;
        return n;
    };
    const auto count_history_images = [](const provider::History &history) {
        usize n = 0;
        for (const auto &item : history)
            for (const auto &part : item.parts)
                if (std::holds_alternative<provider::ImagePart>(part)) ++n;
        return n;
    };

    // 1. Single-image 400 prohibited_content in classify_one_image negative-caches sha1 and records resolution="high",
    //    so a subsequent turn with the same image skips re-submitting it to decision (and omits it from speaking_gate).
    dec_state->answer = nullptr;
    dec_state->failure = Error::http_status(400, "prohibited_content", "Input blocked by policy", "");
    dec_state->failure.code = ErrorCode::CONTENT_BLOCKED;
    std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 看图 [图片]")});
    require(
        h.store.add_media({.chat = k_chat, .message_id = 1, .kind = "image", .status = "stored", .sha1 = sha_blk, .path = "media/blk.png"})
            .has_value(),
        "add blocked image 1");
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == 1 && h.responder->picture_cache.is_decision_blocked(sha_blk) &&
                h.responder->picture_cache.resolution_of(sha_blk) == "high",
            "400 prohibited_content in classify_one_image negative-caches sha1 and fails open to high resolution");

    // Re-sending the same blocked sha1 in an unaddressed turn: speaking_gate runs text-only (0 images attached) and does not re-classify.
    dec_state->answer = [](const provider::DecisionRequest &) { return gate_result(0.85, "group", 0.05); };
    std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("[图片]")});
    require(
        h.store.add_media({.chat = k_chat, .message_id = 2, .kind = "image", .status = "stored", .sha1 = sha_blk, .path = "media/blk.png"})
            .has_value(),
        "add blocked image 2");
    co_await h.responder->run_turn(k_chat);
    require(dec_state->requests.size() == 2 && count_decision_images(dec_state->requests.back()) == 0,
            "decision_blocked image is omitted from subsequent speaking_gate and never re-classified");

    // 2. Single-image speaking_gate 400 prohibited_content negative-caches that single sha1;
    //    multi-image speaking_gate 400 prohibited_content does NOT mark all images blocked.
    dec_state->answer = nullptr;
    dec_state->failure = Error::http_status(400, "invalid_request_error", "Input blocked", "");
    dec_state->failure.code = ErrorCode::CONTENT_BLOCKED;
    std::ignore = h.say(3, 20001, "小明", {onebot::text_segment("看这个 [图片]")});
    require(
        h.store
            .add_media(
                {.chat = k_chat, .message_id = 3, .kind = "image", .status = "stored", .sha1 = sha_blk_gate, .path = "media/blk_gate.png"})
            .has_value(),
        "add single gate blocked image");
    co_await h.responder->run_turn(k_chat);
    require(h.responder->picture_cache.is_decision_blocked(sha_blk_gate) &&
                h.responder->picture_cache.resolution_of(sha_blk_gate) == "high",
            "single-image speaking_gate content block negative-caches that image");

    // Multi-image speaking_gate content block: neither image is blindly marked blocked by the gate failure itself
    // (disable image_resolution so Round-0 classify_window_images doesn't individually probe them right after).
    h.config.decision.image_resolution = false;
    h.config.decision.image_skip = false;
    std::ignore = h.say(4, 20001, "小明", {onebot::text_segment("两张图 [图片][图片]")});
    require(
        h.store
            .add_media(
                {.chat = k_chat, .message_id = 4, .kind = "image", .status = "stored", .sha1 = sha_multi_a, .path = "media/multi_a.png"})
            .has_value(),
        "add multi image a");
    require(h.store
                .add_media({.chat = k_chat,
                            .message_id = 4,
                            .segment_index = 1,
                            .kind = "image",
                            .status = "stored",
                            .sha1 = sha_multi_b,
                            .path = "media/multi_b.png"})
                .has_value(),
            "add multi image b");
    co_await h.responder->run_turn(k_chat);
    require(!h.responder->picture_cache.is_decision_blocked(sha_multi_a) && !h.responder->picture_cache.is_decision_blocked(sha_multi_b),
            "multi-image speaking_gate content block does not mark all images blocked");

    // 3. Ambient image skip is scoped per chat and row:
    //    sha_multi_a marked ambient on row 5 in group A does NOT silence/omit it in group B or on a later row in group A.
    h.config.decision.image_skip = true;
    const usize model_before_amb = h.model->requests.size();
    dec_state->answer = [](const provider::DecisionRequest &req) {
        auto out = gate_result(0.70, "group", 0.05);
        if (req.questions.contains("img_skip_1"))
            out.answers["img_skip_1"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.94, .confidence = 0.94};
        return out;
    };
    std::ignore = h.say(5, 20001, "小明", {onebot::text_segment("[图片]")});
    require(
        h.store
            .add_media(
                {.chat = k_chat, .message_id = 5, .kind = "image", .status = "stored", .sha1 = sha_multi_a, .path = "media/multi_a.png"})
            .has_value(),
        "add ambient image in chat A");
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == model_before_amb && h.responder->chats[k_chat].ambient_of(5, sha_multi_a) == true,
            "row 5 in chat A is marked ambient and stays silent");

    // Same sha_multi_a dropped in chat B: decision says NOT ambient -> chat B wakes and renders the image!
    dec_state->answer = [](const provider::DecisionRequest &req) {
        require(req.questions.contains("img_skip_1"), "chat B still evaluates img_skip_1 independently for same sha1");
        auto out = gate_result(0.85, "group", 0.05);
        out.answers["img_skip_1"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.10, .confidence = 0.90};
        return out;
    };
    h.clock += 5;
    std::ignore = h.responder->ingest({
        .time = h.clock,
        .self_id = k_self,
        .message_type = "group",
        .message_id = 101,
        .user_id = 20001,
        .group_id = k_group_b,
        .group_name = "测试群B",
        .sender = {.user_id = 20001, .nickname = "小明"},
        .message = {onebot::text_segment("[图片]")},
    });
    require(h.store
                .add_media({.chat = k_chat_b,
                            .message_id = 101,
                            .kind = "image",
                            .status = "stored",
                            .sha1 = sha_multi_a,
                            .path = "media/multi_a.png"})
                .has_value(),
            "add same sha1 in chat B");
    co_await h.responder->run_turn(k_chat_b);
    require(h.model->requests.size() == model_before_amb + 1 && count_history_images(h.model->requests.back()) == 1,
            "same sha1 marked ambient in chat A is NOT falsely silenced or omitted in chat B");

    // Same sha_multi_a dropped on a later row (row 6) in chat A when on-topic (decision says non-ambient) -> wakes and shows row 6's image!
    const usize model_before_row6 = h.model->requests.size();
    std::ignore = h.say(6, 20002, "小红", {onebot::text_segment("[图片]")});
    require(
        h.store
            .add_media(
                {.chat = k_chat, .message_id = 6, .kind = "image", .status = "stored", .sha1 = sha_multi_a, .path = "media/multi_a.png"})
            .has_value(),
        "add same sha1 on later row 6 in chat A");
    co_await h.responder->run_turn(k_chat);
    const i64 row6_id = (*h.store.message(k_chat, 6))->row_id;
    require(h.model->requests.size() == model_before_row6 + 1 && h.responder->chats[k_chat].ambient_of(row6_id, sha_multi_a) == false &&
                h.responder->chats[k_chat].frozen_rows.at(5).omitted_media.size() == 1 &&
                h.responder->chats[k_chat].frozen_rows.at(row6_id).media.size() == 1,
            "same sha1 on a later row in chat A is evaluated independently while earlier row 5 stays omitted");

    // 4. gate_images == false && image_skip == true still filters pure-ambient-image drops silently.
    h.config.decision.gate_images = false;
    h.config.decision.image_skip = true;
    const usize model_before_no_gate_img = h.model->requests.size();
    const usize dec_before_no_gate_img = dec_state->requests.size();
    dec_state->answer = [](const provider::DecisionRequest &req) {
        if (req.questions.contains("should_engage")) {
            return gate_result(0.75, "group", 0.05);
        }
        provider::DecisionResult out;
        if (req.questions.contains("skip_ambient_image")) {
            out.answers["skip_ambient_image"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.95, .confidence = 0.95};
        }
        return out;
    };
    std::ignore = h.say(7, 20001, "小明", {onebot::text_segment("[图片]")});
    require(
        h.store
            .add_media(
                {.chat = k_chat, .message_id = 7, .kind = "image", .status = "stored", .sha1 = sha_multi_b, .path = "media/multi_b.png"})
            .has_value(),
        "add ambient image with gate_images=false");
    co_await h.responder->run_turn(k_chat);
    const i64 row7_id = (*h.store.message(k_chat, 7))->row_id;
    require(h.model->requests.size() == model_before_no_gate_img && dec_state->requests.size() == dec_before_no_gate_img + 2 &&
                h.responder->chats[k_chat].ambient_of(row7_id, sha_multi_b) == true,
            "gate_images=false && image_skip=true still runs ambient image filter and drops turn silently");

    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_gate_fast_actions_freshness_and_stickers_cooldown() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-fa-fresh-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "stickers");
    const auto png_bytes =
        *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nVQAAAAASUVORK5CYII=");
    {
        std::ofstream f(dir / "stickers/1.png", std::ios::binary);
        f.write(png_bytes.data(), static_cast<std::streamsize>(png_bytes.size()));
    }

    h.config.data_dir = dir.string();
    h.config.decision.enabled = true;
    h.config.decision.speaking_gate = true;
    h.config.decision.gate_fast_actions = true;
    h.config.decision.tail_gating = true;
    h.config.decision.gate_bypass_window_seconds = 0;
    h.config.stickers.enabled = true;
    h.config.stickers.cooldown_seconds = 120;
    h.config.memory.enabled = true;

    sticker::Collector collector(h.config.stickers, dir, h.store, [&](Task<> task) { tasks.spawn(std::move(task)); });
    h.responder->stickers = &collector;
    const i64 sticker_id =
        *h.store.add_sticker({.sha1 = "sha_cd", .path = "stickers/1.png", .media_type = "image/png", .first_seen = h.clock});
    require(h.store.describe_sticker(sticker_id, "笑哭猫猫", "好笑", "registered").has_value(), "describe sticker");

    retrieval::Retriever retriever(h.config.memory, h.store);
    retriever.backend = [](std::vector<std::string> inputs, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
        co_return std::vector<retrieval::Vector>(inputs.size(), retrieval::Vector{1.0f, 0.0f});
    };
    memory::Memory memory(h.config.memory, "莉莉娅", 480, h.store, retriever);
    memory.now = [&h] { return h.clock; };
    h.responder->memory = &memory;
    h.responder->spawn = [](Task<>) {};

    auto dec_state = std::make_shared<test::FakeDecisionClient::State>();
    h.responder->decision = test::fake_decision_client(dec_state);
    h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"ok"})")};
    };

    // 1. speaking_gate omits need_stickers when stickers are in cooldown, and logs fa= in planner_turns.reason when SILENT.
    h.responder->chats[k_chat].last_sticker = h.clock;
    dec_state->answer = [](const provider::DecisionRequest &req) {
        require(!req.questions.contains("need_stickers"), "speaking_gate omits need_stickers while stickers are in cooldown");
        auto out = gate_result(0.10, "others", 0.02);
        out.answers["fast_action"] = {.kind = provider::DecisionQuestionKind::CHOICE,
                                      .probability = 0.80,
                                      .confidence = 0.80,
                                      .choice = "silent",
                                      .probabilities = {{"reply", 0.05}, {"react_only", 0.15}, {"silent", 0.80}}};
        return out;
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("随便聊聊")});
    co_await h.responder->run_turn(k_chat);
    const auto turns1 = h.store.planner_turns(k_chat, 0);
    require(turns1 && !turns1->empty() && turns1->back().tool == "gate_silent" && turns1->back().reason.contains("fa=silent(0.150)"),
            "gate_silent records fa= observability field in planner_turns.reason");

    // Also omitted when stickers collector is unavailable even after cooldown expires.
    h.clock += 300;
    h.responder->stickers = nullptr;
    dec_state->answer = [](const provider::DecisionRequest &req) {
        require(!req.questions.contains("need_stickers"), "speaking_gate omits need_stickers when stickers are unavailable");
        return gate_result(0.10, "others", 0.02);
    };
    std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("再来一条")});
    co_await h.responder->run_turn(k_chat);

    // 2. GateAction::REPEAT aborts when a newer human message arrives while gate is in flight;
    //    does NOT send the stale repeat and wakes the chat model with the fresh @lilia message!
    const usize sent_before_stale_repeat = h.sent.size();
    const usize model_before_stale_repeat = h.model->requests.size();
    bool injected_during_repeat = false;
    dec_state->answer = [&](const provider::DecisionRequest &req) {
        if (!injected_during_repeat && req.questions.contains("should_repeat")) {
            injected_during_repeat = true;
            std::ignore = h.say(5, 20003, "小刚", {onebot::at_segment(k_self), onebot::text_segment(" 别复读了帮我看下报错")});
        }
        auto out = gate_result(0.80, "group", 0.05);
        out.answers["should_repeat"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.95, .confidence = 0.95};
        return out;
    };
    std::ignore = h.say(3, 20001, "小明", {onebot::text_segment("666")});
    std::ignore = h.say(4, 20002, "小红", {onebot::text_segment("666")});
    co_await h.responder->run_turn(k_chat);
    require(h.sent.size() == sent_before_stale_repeat && h.model->requests.size() == model_before_stale_repeat + 1 &&
                text_of(h.model->requests.back().back()).contains("别复读了帮我看下报错"),
            "stale GateAction::REPEAT aborts on newer in-flight human message and falls through to chat model with fresh log");
    const auto turns2 = h.store.planner_turns(k_chat, 0);
    require(turns2 && std::ranges::none_of(*turns2, [](const auto &t) { return t.tool == "gate_repeat"; }),
            "aborted stale repeat does not record gate_repeat");

    // 3. GateAction::REACT aborts when a newer human message arrives while gate is in flight.
    const usize model_before_stale_react = h.model->requests.size();
    bool injected_during_react = false;
    dec_state->answer = [&](const provider::DecisionRequest &req) {
        if (!injected_during_react && req.questions.contains("fast_action")) {
            injected_during_react = true;
            std::ignore = h.say(7, 20002, "小红", {onebot::text_segment("刚说完又来一条新消息")});
        }
        auto out = gate_result(0.75, "group", 0.05);
        out.answers["fast_action"] = {.kind = provider::DecisionQuestionKind::CHOICE,
                                      .probability = 0.90,
                                      .confidence = 0.90,
                                      .choice = "react_only",
                                      .probabilities = {{"reply", 0.05}, {"react_only", 0.90}, {"silent", 0.05}}};
        out.answers["react_emoji"] = {.kind = provider::DecisionQuestionKind::CHOICE, .probability = 0.85, .choice = "👍"};
        return out;
    };
    std::ignore = h.say(6, 20001, "小明", {onebot::text_segment("太强了")});
    co_await h.responder->run_turn(k_chat);
    require(h.model->requests.size() == model_before_stale_react + 1 &&
                text_of(h.model->requests.back().back()).contains("刚说完又来一条新消息"),
            "stale GateAction::REACT aborts on newer in-flight human message and falls through to chat model");
    const auto turns3 = h.store.planner_turns(k_chat, 0);
    require(turns3 && std::ranges::none_of(*turns3, [](const auto &t) { return t.tool == "gate_react"; }),
            "aborted stale react does not record gate_react");

    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_sync_window_images_quoted_omitted() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());
    Harness h(tasks);
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-test-sync-quoted-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir / "media");
    const auto png = *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nVQAAAAASUVORK5CYII=");
    const auto sha1 = net::sha1_hex(png);
    std::ofstream(dir / "media" / "p.png", std::ios::binary) << png;

    h.config.data_dir = dir.string();
    h.config.chat.context_messages = 6;
    h.config.chat.context_images = 2; // 2x = 4; 1.3x messages = 7.8 -> 8 messages
    h.config.decision.enabled = true;
    h.config.decision.speaking_gate = true;
    h.config.decision.gate_images = true;
    h.config.decision.image_skip = true;
    h.config.decision.image_skip_threshold = 0.80;

    auto dec_state = std::make_shared<test::FakeDecisionClient::State>();
    h.responder->decision = test::fake_decision_client(dec_state);
    h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
        return std::vector{test::tool_call("stay_silent", R"({"reason":"ok"})")};
    };

    const auto count_images = [](const provider::History &history) -> usize {
        usize n = 0;
        for (const auto &item : history)
            for (const auto &part : item.parts)
                if (std::holds_alternative<provider::ImagePart>(part)) ++n;
        return n;
    };

    // Turn 1: Row 1 is an ambient art drop (omitted & frozen into omitted_media), plus rows 2 & 3 carry 2 normal images.
    dec_state->answer = [](const provider::DecisionRequest &req) {
        auto out = gate_result(0.85, "group", 0.05);
        if (req.questions.contains("img_skip_1"))
            out.answers["img_skip_1"] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.95, .confidence = 0.95};
        return out;
    };
    std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("[图片]")});
    require(h.store.add_media({.chat = k_chat, .message_id = 1, .kind = "image", .status = "stored", .sha1 = sha1, .path = "media/p.png"})
                .has_value(),
            "add ambient row 1");
    co_await h.responder->run_turn(k_chat); // drops silently, caches row 1 ambient=true

    std::ignore = h.say(2, 20002, "小红", {onebot::at_segment(k_self), onebot::text_segment(" 图2 [图片]")});
    require(h.store.add_media({.chat = k_chat, .message_id = 2, .kind = "image", .status = "stored", .sha1 = sha1, .path = "media/p.png"})
                .has_value(),
            "add normal row 2");
    std::ignore = h.say(3, 20002, "小红", {onebot::text_segment("图3 [图片]")});
    require(h.store.add_media({.chat = k_chat, .message_id = 3, .kind = "image", .status = "stored", .sha1 = sha1, .path = "media/p.png"})
                .has_value(),
            "add normal row 3");
    co_await h.responder->run_turn(k_chat);
    const i64 anchor1 = *h.responder->chats[k_chat].log_anchor;
    require(h.responder->chats[k_chat].frozen_rows.at(1).omitted_media.size() == 1 && count_images(h.model->requests.back()) == 2,
            "row 1 is frozen with 1 omitted_media and initial turn shows 2 images");

    // Turn 2 (called == true so speaking_gate does NOT run!):
    // Add 3 plain texts (rows 4,5,6), 2 normal images (rows 7,8 -> 2+2 = 4 images <= 2x),
    // and row 9 quoting row 1 with @lilia (9 messages >= 1.3x of 6, and row 9's quoted omitted image tips shown images to 5 > 4!).
    // sync_window_images MUST populate edges first and count row 9's quoted omitted image so log_anchor slides cleanly!
    for (i64 id = 4; id <= 6; ++id) std::ignore = h.say(id, 20001, "小明", {onebot::text_segment(std::format("文字{}", id))});
    for (i64 id = 7; id <= 8; ++id) {
        std::ignore = h.say(id, 20001, "小明", {onebot::text_segment(std::format("图{} [图片]", id))});
        require(
            h.store.add_media({.chat = k_chat, .message_id = id, .kind = "image", .status = "stored", .sha1 = sha1, .path = "media/p.png"})
                .has_value(),
            "add normal image");
    }
    std::ignore = h.say(9, 20002, "小红", {onebot::reply_segment(1), onebot::at_segment(k_self), onebot::text_segment(" 这张是谁画的")});
    co_await h.responder->run_turn(k_chat);
    require(*h.responder->chats[k_chat].log_anchor > anchor1 && count_images(h.model->requests.back()) == 2,
            "sync_window_images counts quoted omitted media on called path and slides log_anchor + image_anchor_row in sync");

    co_await tasks.join();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

Task<> test_gardening_responder_regressions() {
    lighter::TaskGroup<> tasks(lighter::EventLoop::current());

    // 1. textual_call accepts JSON `reply({"messages":["hi","yo"]})` cleanly.
    {
        Harness h(tasks);
        h.model->answer = [](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            if (after_tool_result(history)) return std::vector{test::tool_call("stay_silent", R"({"reason":"done"})")};
            const auto target = line_number(history, "在吗");
            return std::vector{test::text_answer(
                std::format(R"(reply({{"target":"{}","style":"normal","to_her":"called","messages":["在的","怎么啦"]}}))", target))};
        };
        std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 在吗")});
        co_await h.responder->run_turn(k_chat);
        require(h.sent == std::vector<std::string>{"在的", "怎么啦"}, "textual_call parses JSON reply with messages array");
    }

    // 2. must_speak forced reply renders a real clock (not epoch 1970-01-01 08:00).
    {
        Harness h(tasks);
        i64 clock_now = 1791522420; // 13:07 UTC+8
        h.responder->now = [&] { return clock_now; };
        usize calls = 0;
        h.model->answer = [&](const provider::History &history, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            ++calls;
            if (calls == 1) return std::vector{test::tool_call("stay_silent", R"({"reason":"skip"})")};
            std::string rendered;
            for (usize i = 1; i < history.size(); ++i) rendered += text_of(history[i]) + "\n";
            require(rendered.contains("13:07") && !rendered.contains("1970-01-01"),
                    "must_speak forced retry renders real current time: " + rendered);
            const auto target = line_number(history, "喂");
            return std::vector{
                test::tool_call("reply", R"({"target":")" + target + R"(","style":"short","to_her":"called","messages":["在呢"]})")};
        };
        h.responder->must_speak = true;
        std::ignore = h.say(1, 20001, "小明", {onebot::at_segment(k_self), onebot::text_segment(" 喂")});
        co_await h.responder->run_turn(k_chat);
        require(calls == 2 && h.sent == std::vector<std::string>{"在呢"}, "must_speak forced reply runs with real clock");
    }

    // 3. Cross-row ambient image cache does not pollute a non-skip-eligible row sharing the same sha1.
    {
        Harness h(tasks);
        const auto dir = std::filesystem::temp_directory_path() /
                         ("lilia-test-ambient-scope-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(dir / "media");
        const auto png =
            *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nVQAAAAASUVORK5CYII=");
        std::ofstream(dir / "media" / "dup.png", std::ios::binary) << png;
        h.config.data_dir = dir.string();
        h.config.decision.enabled = true;
        h.config.decision.speaking_gate = true;
        h.config.decision.gate_images = true;
        h.config.decision.image_resolution = true;
        h.config.decision.image_skip = true;
        h.config.decision.image_skip_threshold = 0.70;
        h.config.decision.gate_bypass_window_seconds = 0;
        auto dec_state = std::make_shared<test::FakeDecisionClient::State>();
        dec_state->answer = [](const provider::DecisionRequest &req) {
            auto resp = gate_result(0.85, "group", 0.1);
            for (const auto &[qid, _] : req.questions) {
                if (qid.starts_with("img_skip_")) {
                    resp.answers[qid] = {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.95, .confidence = 0.95};
                }
            }
            return resp;
        };
        h.responder->decision = test::fake_decision_client(dec_state);
        h.model->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> {
            return std::vector{test::tool_call("stay_silent", R"({"reason":"ok"})")};
        };
        std::ignore = h.say(1, 20001, "小明", {onebot::text_segment("帮我看这张图 [图片]")});
        std::ignore = h.say(2, 20002, "小红", {onebot::text_segment("[图片]")});
        const auto seeded = *h.store.recent_messages(k_chat, 10);
        const i64 row1 = seeded[0].row_id;
        const i64 row2 = seeded[1].row_id;
        require(h.store
                    .add_media({.chat = k_chat,
                                .message_id = 1,
                                .kind = "image",
                                .status = "stored",
                                .sha1 = "sha_shared_dup",
                                .path = "media/dup.png"})
                    .has_value(),
                "seed media row 1");
        require(h.store
                    .add_media({.chat = k_chat,
                                .message_id = 2,
                                .kind = "image",
                                .status = "stored",
                                .sha1 = "sha_shared_dup",
                                .path = "media/dup.png"})
                    .has_value(),
                "seed media row 2");
        co_await h.responder->run_turn(k_chat);
        const auto &state = h.responder->chats.at(k_chat);
        require(!state.ambient_of(row1, "sha_shared_dup").has_value(), "non-skip-eligible row1 is not polluted by row2's ambient skip");
        require(state.ambient_of(row2, "sha_shared_dup") == std::optional<bool>{true}, "skip-eligible row2 records ambient skip");
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    co_await tasks.join();
}

} // namespace

int main() {
    try {
        for (auto *test : {&test_batching,
                           &test_rhythm_summary,
                           &test_stale_reply,
                           &test_stop_between_bubbles,
                           &test_expression_deadline,
                           &test_media_behaviour_retrieval,
                           &test_expression_visibility,
                           &test_automatic_expressions_and_scripts,
                           &test_non_admin_command,
                           &test_textual_tool_fallback,
                           &test_quotes_and_recalls,
                           &test_mutes_and_notices,
                           &test_the_planner_decides,
                           &test_cacheable_prompts,
                           &test_planner_rests,
                           &test_fallback_cooldown_and_telemetry,
                           &test_conversations_go_on,
                           &test_history_survives_many_turns,
                           &test_the_planner_searches,
                           &test_the_planner_searches_engines,
                           &test_search_falls_back,
                           &test_pokes_and_repeats,
                           &test_stickers,
                           &test_view_image,
                           &test_voice_examples,
                           &test_text_repeat,
                           &test_several_calls_a_round,
                           &test_planner_mistakes,
                           &test_tool_dispatcher,
                           &test_tool_limits,
                           &test_loop_guard,
                           &test_private_chats,
                           &test_no_pokes_in_private,
                           &test_only_latest_turn_replayed,
                           &test_window_counts_other_speakers,
                           &test_window_waits_for_its_summary,
                           &test_memory_tools,
                           &test_search_history_images,
                           &test_recall_hint,
                           &test_rounds_survive_a_restart,
                           &test_reply_bubble_delivery,
                           &test_direct_reply,
                           &test_unaddressed_reply_held_back,
                           &test_active_after_reply,
                           &test_reminders,
                           &test_self_state_snapshot,
                           &test_self_state_unknowns_and_limits,
                           &test_self_state_is_per_chat,
                           &test_inspect_self_receipt,
                           &test_inspect_self_limit,
                           &test_unallowed_and_ignored_group_persistence,
                           &test_extended_tools,
                           &test_look_up_term,
                           &test_jargon_scoping_and_none_sharing,
                           &test_speaking_gate,
                           &test_auto_stop_and_combos,
                           &test_gate_passed_skips_unsure_drop,
                           &test_window_image_hysteresis_and_earlier_snapshot,
                           &test_context_exhausted_recovery,
                           &test_records_weight_and_anti_thrash,
                           &test_synchronized_image_and_log_trim,
                           &test_frozen_rows_and_gate_unfrozen,
                           &test_gate_bypass_window_and_refresh_no_embed,
                           &test_sender_names_cache_and_send_sticker_by_id,
                           &test_sticker_cache_and_invalidation,
                           &test_adaptive_image_resolution,
                           &test_ambient_image_skip,
                           &test_phase1_gate_optimizations,
                           &test_decision_blocked_and_scoped_ambient,
                           &test_gate_fast_actions_freshness_and_stickers_cooldown,
                           &test_sync_window_images_quoted_omitted,
                           &test_gardening_responder_regressions}) {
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
