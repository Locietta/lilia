#include <algorithm>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <glaze/json.hpp>

#include <lighter/async/io/loop.h>
#include <lighter/async/io/stream.h>
#include <lighter/async/runtime/task.h>

#include <lilia/onebot/catalog.h>
#include <lilia/onebot/message.h>
#include <lilia/onebot/session.h>
#include <lilia/tests/support/fake_ws_peer.h>

namespace {

using namespace lilia::onebot;
using lilia::test::FakeWsPeer;
using lilia::test::require;
using namespace lighter::types;

constexpr i64 k_self_id = 10001;
constexpr i64 k_group_id = 987654321;

// Shape captured from NapCat 4.18 with messagePostFormat "array".
constexpr std::string_view k_group_message = R"json({
  "self_id": 10001, "user_id": 20002, "time": 1759400000, "message_id": -2147480001, "message_seq": 4321,
  "real_id": 4321, "real_seq": "1234", "message_type": "group",
  "sender": {"user_id": 20002, "nickname": "魔王", "card": "", "role": "member"},
  "raw_message": "[CQ:reply,id=1500][CQ:at,qq=10001] 看看这个", "font": 14, "sub_type": "normal",
  "message": [
    {"type": "reply", "data": {"id": "1500"}},
    {"type": "at", "data": {"qq": "10001", "name": "lilia"}},
    {"type": "text", "data": {"text": " 看看这个"}},
    {"type": "image", "data": {"summary": "[动画表情]", "file": "a.gif", "sub_type": 1, "url": "https://example.invalid/a.gif"}},
    {"type": "mface", "data": {"emoji_package_id": 1, "emoji_id": "x", "key": "k", "summary": "[开心]"}},
    {"type": "image", "data": {"summary": "", "file": "b.jpg", "sub_type": 0}},
    {"type": "poke", "data": {}}
  ],
  "message_format": "array", "post_type": "message", "group_id": 987654321, "group_name": "测试群"
})json";

constexpr std::string_view k_heartbeat = R"json({"time": 1759400001, "self_id": 10001, "post_type": "meta_event",
  "meta_event_type": "heartbeat", "status": {"online": true, "good": true}, "interval": 30000})json";

void test_decode_and_render() {
    auto event = decode_event(k_group_message, "message");
    require(event.has_value(), event ? std::string() : std::string(event.error().message()));
    const auto *message = std::get_if<MessageEvent>(&*event);
    require(message != nullptr, "post_type message must decode to MessageEvent");
    require(message->is_group() && *message->group_id == k_group_id, "group id");
    require(message->message_id == -2147480001, "negative message ids must survive");
    require(message->sender.nickname == "魔王", "sender nickname");
    require(mentions(message->message, k_self_id), "the bot is mentioned");
    require(!mentions(message->message, 30003), "others are not mentioned");
    require(reply_target(message->message) == 1500, "reply target parsed from a string id");
    require(text_only(message->message) == " 看看这个", "text_only keeps only text segments");

    const auto rendered = render_plain(message->message);
    require(rendered == "@lilia 看看这个[表情: 动画表情][表情: 开心][图片][poke]", "render_plain: " + rendered);

    auto heartbeat = decode_event(k_heartbeat, "meta_event");
    require(heartbeat.has_value(), "heartbeat must decode");
    const auto *meta = std::get_if<MetaEvent>(&*heartbeat);
    require(meta && meta->meta_event_type == "heartbeat" && meta->interval == 30000, "heartbeat fields");

    auto request = decode_event(R"({"post_type":"request","request_type":"friend"})", "request");
    require(request.has_value() && std::holds_alternative<OtherEvent>(*request), "unknown post types become OtherEvent");
    auto poke = decode_event(
        R"({"post_type":"notice","notice_type":"notify","sub_type":"poke","group_id":7,"user_id":20001,"target_id":10001,"self_id":10001,"time":1})",
        "notice");
    require(poke.has_value() && std::holds_alternative<NoticeEvent>(*poke), "notices decode");
    const auto &notice = std::get<NoticeEvent>(*poke);
    require(notice.sub_type == "poke" && notice.group_id == 7 && notice.user_id == 20001 && notice.target_id == 10001, "a poke");
    auto other_notice = decode_event(R"({"post_type":"notice","notice_type":"group_increase","user_id":3})", "notice");
    require(other_notice.has_value() && std::get<NoticeEvent>(*other_notice).notice_type == "group_increase", "other notices too");
    auto recall = decode_event(
        R"({"post_type":"notice","notice_type":"group_recall","group_id":7,"user_id":3,"operator_id":3,"message_id":-21,"time":1})",
        "notice");
    require(recall.has_value() && std::get<NoticeEvent>(*recall).message_id == -21 && std::get<NoticeEvent>(*recall).operator_id == 3,
            "a recall names the message");
    auto ban = decode_event(
        R"({"post_type":"notice","notice_type":"group_ban","sub_type":"ban","group_id":7,"user_id":10001,"operator_id":4,"duration":600})",
        "notice");
    require(ban.has_value() && std::get<NoticeEvent>(*ban).duration == 600, "a mute has a duration");
    auto like = decode_event(R"({"post_type":"notice","notice_type":"group_msg_emoji_like","group_id":7,"user_id":3,"message_id":9,)"
                             R"("likes":[{"emoji_id":"76","count":1}],"is_add":true})",
                             "notice");
    require(like.has_value() && std::get<NoticeEvent>(*like).likes && std::get<NoticeEvent>(*like).likes->is_array() &&
                std::get<NoticeEvent>(*like).is_add == true,
            "a reaction keeps its likes");

    const Message outgoing{reply_segment(-5), at_segment(k_self_id), text_segment("hi")};
    const auto encoded = glz::write_json(outgoing).value_or("");
    require(encoded == R"([{"type":"reply","data":{"id":"-5"}},{"type":"at","data":{"qq":"10001"}},{"type":"text","data":{"text":"hi"}}])",
            "outgoing segments encode as OneBot arrays: " + encoded);
}

Message parse_message(std::string_view json) {
    Message message;
    require(!glz::read<k_read_opts>(message, json), "test message must parse");
    return message;
}

void test_rich_segments() {
    require(face_name(14) == "微笑" && face_name(179) == "doge" && face_name(9999).empty(), "QQ faces by id");
    require(render_plain(parse_message(R"([{"type":"face","data":{"id":"14"}},{"type":"face","data":{"id":9999}}])")) ==
                "[表情: 微笑][表情]",
            "faces render by name, unknown ones bare");

    // A mini-program share: the prompt and the title say the same thing once.
    const auto app = render_card(R"({"app":"com.tencent.miniapp_01","prompt":"[QQ小程序]哔哩哔哩",)"
                                 R"("meta":{"detail_1":{"title":"哔哩哔哩","desc":"【4K】这集作画太顶了"}}})");
    require(app == "[卡片: [QQ小程序]哔哩哔哩｜【4K】这集作画太顶了]", "card: " + app);
    // Group announcements carry base64 text when encode is 1.
    const auto announce = render_card(R"({"app":"com.tencent.mannounce","prompt":"[群公告]",)"
                                      R"("meta":{"mannounce":{"encode":1,"title":"576k5YWs5ZGK","text":"5ZGo5YWt5byA6buR"}}})");
    require(announce == "[卡片: [群公告]｜周六开黑]", "announcement: " + announce);
    require(render_card("not json") == "[卡片]" && render_card("{}") == "[卡片]", "unreadable cards stay bare");
    require(render_plain(parse_message(R"([{"type":"json","data":{"data":"{\"prompt\":\"[分享]某链接\"}"}}])")) == "[卡片: [分享]某链接]",
            "json segments render their card");

    // NapCat sends forward nodes inline with parseMultMsg.
    const auto inline_forward = parse_message(R"([{"type":"forward","data":{"id":"7","content":[
        {"sender":{"nickname":"小明","card":"明"},"message":[{"type":"text","data":{"text":"今晚打吗"}}]},
        {"sender":{"nickname":"小红","card":""},"message":[{"type":"face","data":{"id":"14"}},{"type":"text","data":{"text":"打"}}]}
    ]}}])");
    require(forward_nodes(inline_forward[0]) != nullptr, "inline nodes are found");
    require(render_plain(inline_forward) == "[聊天记录: 明: 今晚打吗 / 小红: [表情: 微笑]打（共2条）]", render_plain(inline_forward));
    const auto by_id = parse_message(R"([{"type":"forward","data":{"id":"7"}}])");
    require(!forward_nodes(by_id[0]) && render_plain(by_id) == "[聊天记录]", "a forward by id waits for get_forward_msg");
    require(render_plain(by_id, {{0, "A: x（共1条）"}}) == "[聊天记录: A: x（共1条）]", "and renders its fetched preview");

    // get_forward_msg answers {"messages": [...]}; go-cqhttp-style nodes use nickname + content.
    glz::generic_i64 fetched;
    require(!glz::read_json(fetched, R"({"messages":[{"nickname":"A","content":[{"type":"text","data":{"text":"x"}}]},)"
                                     R"({"nickname":"B","content":"纯文本"},{"nickname":"C","content":[]}]})"),
            "fetched nodes parse");
    require(render_forward(fetched) == "A: x / B: 纯文本（共3条）", render_forward(fetched));
    glz::generic_i64 many;
    std::string nodes = "[";
    for (int i = 0; i < 10; ++i) nodes += std::string(i ? "," : "") + R"({"nickname":"N","content":"第)" + std::to_string(i) + R"(条"})";
    require(!glz::read_json(many, nodes + "]"), "many nodes parse");
    const auto preview = render_forward(many);
    require(preview.contains("第5条") && !preview.contains("第6条") && preview.ends_with("（共10条）"), "only the first few: " + preview);
}

struct Request {
    std::string action;
    glz::generic_i64 params;
    std::string echo;
};

Request parse_request(std::string_view text) {
    Request request;
    auto ec = glz::read<glz::opts{.error_on_unknown_keys = false}>(request, text);
    require(!ec, "client request must be valid JSON: " + std::string(text));
    return request;
}

std::string response(std::string_view echo, std::string_view data) {
    return std::string(R"({"status":"ok","retcode":0,"data":)") + std::string(data) + R"(,"message":"","wording":"","echo":")" +
           std::string(echo) + R"("})";
}

lighter::Task<> fake_onebot(lighter::Tcp::Acceptor listener) {
    auto peer = co_await FakeWsPeer::accept(listener);
    listener = {};
    require(peer.has_header("Authorization: Bearer token-123"), "access token must be sent as a bearer header");

    auto login = parse_request(co_await peer.read_text());
    require(login.action == "get_login_info", "first action");
    // An event may arrive between a request and its response.
    co_await peer.send_text(k_group_message);
    co_await peer.send_text(response(login.echo, R"({"user_id":10001,"nickname":"lilia"})"));

    auto send = parse_request(co_await peer.read_text());
    require(send.action == "send_group_msg", "second action");
    require(send.params["group_id"].get<i64>() == k_group_id, "group_id param");
    require(send.params["message"].get_array().size() == 2, "message param segments");
    co_await peer.send_text(response(send.echo, R"({"message_id":555})"));

    auto unsupported = parse_request(co_await peer.read_text());
    co_await peer.send_text(R"({"status":"failed","retcode":1404,"data":null,"message":"不支持的Api","wording":"不支持的Api","echo":")" +
                            unsupported.echo + R"("})");

    // SnowLuma v2.2.1 extended.ts: message_id/reverse_order, inclusive anchor;
    // message-actions.ts returns sanitized events in ascending sequence order.
    auto history = parse_request(co_await peer.read_text());
    require(history.action == "get_group_msg_history", "history action");
    co_await peer.send_text(response(
        history.echo,
        R"({"messages":[{"message_id":-12,"time":100,"message_type":"group","group_id":7,"message":[]},{"message_id":13,"time":100,"message_type":"group","group_id":7,"message":[]}]})"));
    history = parse_request(co_await peer.read_text());
    require(history.params["message_id"].get<i64>() == -12 && history.params["reverse_order"].get<bool>(),
            "SnowLuma paging uses the oldest message id and reverse_order");
    co_await peer.send_text(response(
        history.echo,
        R"({"messages":[{"message_id":-11,"time":99,"message_type":"group","group_id":7,"message":[]},{"message_id":-12,"time":100,"message_type":"group","group_id":7,"message":[]}]})"));

    // Never answered: the close must fail it.
    std::ignore = parse_request(co_await peer.read_text());
    co_await peer.send_close(1001);
    std::ignore = co_await peer.read_frame(); // the client's close echo
}

struct Observed {
    std::vector<Event> events;
    std::optional<OneBotError> run_end;
    bool done = false;
};

lighter::Task<> run_session(std::shared_ptr<Session> session, Observed &observed) {
    auto ended = co_await session->run([&observed](Event event) { observed.events.push_back(std::move(event)); });
    require(ended.has_error(), "run() always ends with an error");
    observed.run_end = std::move(ended).error();
}

lighter::Task<> client(i32 port, Observed &observed) {
    auto opened = co_await Session::open({
        .connect = {.host = "127.0.0.1", .port = port},
        .access_token = "token-123",
    });
    require(opened.has_value(), opened ? std::string() : opened.error().message());
    auto session = std::move(*opened);
    lighter::EventLoop::current().schedule(run_session(session, observed));

    auto login = co_await session->get_login_info();
    require(login.has_value() && login->user_id == k_self_id && login->nickname == "lilia", "get_login_info result");
    require(observed.events.size() == 1 && std::holds_alternative<MessageEvent>(observed.events[0]),
            "the interleaved event must be delivered before the response resolves");

    auto sent = co_await session->send_group_msg(k_group_id, {reply_segment(1500), text_segment("你好")});
    require(sent.has_value() && sent->message_id == 555, "send_group_msg result");

    auto failed = co_await session->call("unsupported_action", "{}");
    require(failed.has_error() && failed.error().kind == OneBotErrorKind::ACTION_FAILED && failed.error().retcode == 1404,
            "a failed status must surface as ACTION_FAILED with its retcode");

    auto history = co_await group_history(session, 7, 3);
    require(history.size() == 3 && history[0].message_id == -11 && history[1].message_id == -12 && history[2].message_id == 13,
            "history pages back, deduplicates the anchor and preserves same-second sequence order");

    auto orphaned = co_await session->call("get_status", "{}");
    require(orphaned.has_error() && orphaned.error().kind == OneBotErrorKind::DISCONNECTED,
            "a pending call must fail with DISCONNECTED when the connection closes");
    require(!session->is_open(), "session must be closed");
    observed.done = true;
}

void test_session() {
    lighter::EventLoop loop;
    auto listener = lighter::Tcp::listen("127.0.0.1", 0, {}, loop);
    require(static_cast<bool>(listener), "listener");
    auto port = lighter::Tcp::local_port(*listener);
    require(static_cast<bool>(port), "listener port");

    Observed observed;
    auto server_task = fake_onebot(std::move(*listener));
    auto client_task = client(*port, observed);
    loop.schedule(server_task);
    loop.schedule(client_task);
    loop.run();

    std::ignore = server_task.value();
    std::ignore = client_task.value();
    require(observed.done, "client finished");
    require(observed.run_end && observed.run_end->kind == OneBotErrorKind::TRANSPORT && observed.run_end->ws &&
                observed.run_end->ws->close_code == 1001,
            "run() must end with the peer's close");
}

void test_action_catalog() {
    // 1. readonly_actions
    const auto actions = readonly_actions();
    require(actions.size() >= 20, "catalog has at least 20 actions");
    for (const auto &action : actions) {
        require(!action.name.empty(), "action name must not be empty");
        require(!action.category.empty(), "action category must not be empty");
        require(!action.summary.empty(), "action summary must not be empty");
        require(!action.params_hint.empty(), "action params_hint must not be empty");
    }

    // 2. find_readonly_action
    const auto *get_msg = find_readonly_action("get_msg");
    require(get_msg != nullptr && get_msg->category == "message" && get_msg->message_scoped, "find get_msg");
    const auto *get_msg_upper = find_readonly_action("GET_MSG");
    require(get_msg_upper == get_msg, "case-insensitive find_readonly_action");
    const auto *get_msg_spaces = find_readonly_action("  get_msg  ");
    require(get_msg_spaces == get_msg, "whitespace trimmed find_readonly_action");
    const auto *group_info = find_readonly_action("get_group_info");
    require(group_info != nullptr && group_info->group_scoped, "find get_group_info");

    // Aliases
    const auto *notice1 = find_readonly_action("_get_group_notice");
    const auto *notice2 = find_readonly_action("get_group_notice");
    require(notice1 != nullptr && notice1 == notice2, "notice alias");

    const auto *fs1 = find_readonly_action("get_GroupFileSystemInfo");
    const auto *fs2 = find_readonly_action("get_group_file_system_info");
    require(fs1 != nullptr && fs1 == fs2, "filesystem info alias");

    require(find_readonly_action("nonexistent_action") == nullptr, "unknown action returns nullptr");

    // 3. search_readonly_actions
    require(search_readonly_actions("").size() == actions.size(), "empty query returns all");
    require(search_readonly_actions("   ").size() == actions.size(), "whitespace query returns all");

    const auto msg_search = search_readonly_actions("get_msg");
    require(std::ranges::any_of(msg_search, [](const ActionEntry *e) { return e->name == "get_msg"; }), "search get_msg");

    const auto fs_search = search_readonly_actions("get_group_file_system_info");
    require(!fs_search.empty() && fs_search[0]->name == "get_group_file_system_info", "search snake_case get_group_file_system_info");

    const auto essence_search = search_readonly_actions("精华");
    require(!essence_search.empty() && essence_search[0]->name == "get_essence_msg_list", "search 精华");

    const auto title_search = search_readonly_actions("头衔");
    require(!title_search.empty() && title_search[0]->name == "get_group_member_info", "search 头衔");

    const auto honor_search = search_readonly_actions("荣誉 龙王");
    require(!honor_search.empty() && honor_search[0]->name == "get_group_honor_info", "search 荣誉 龙王");

    require(search_readonly_actions("完全不存在的动作关键词xyz").empty(), "empty on no match");

    // 4. render_action_catalog
    const auto rendered_essence = render_action_catalog(essence_search);
    require(rendered_essence.contains("get_essence_msg_list") && rendered_essence.contains("精华") && rendered_essence.contains("参数:"),
            "render_action_catalog with entries: " + rendered_essence);
    std::vector<const ActionEntry *> empty_entries;
    const auto rendered_empty = render_action_catalog(empty_entries);
    require(rendered_empty.contains("未找到"), "render_action_catalog empty: " + rendered_empty);

    // 5. resolve_emoji_id
    // numeric
    require(resolve_emoji_id("76") == "76", "numeric 76");
    require(resolve_emoji_id("128077") == "128077", "numeric 128077");
    require(resolve_emoji_id("[76]") == "76", "bracketed numeric [76]");

    // Chinese face names
    require(resolve_emoji_id("赞") == "76", "赞");
    require(resolve_emoji_id("[赞]") == "76", "[赞]");
    require(resolve_emoji_id("点赞") == "201", "点赞 -> 201 via face_name");
    require(resolve_emoji_id("狗头") == "179", "狗头");
    require(resolve_emoji_id("[狗头]") == "179", "[狗头]");
    require(resolve_emoji_id("笑哭") == "182", "笑哭");
    require(resolve_emoji_id("捂脸") == "264", "捂脸");
    require(resolve_emoji_id("爱心") == "66", "爱心");
    require(resolve_emoji_id("握手") == "78", "握手");
    require(resolve_emoji_id("OK") == "124", "OK");
    require(resolve_emoji_id("ok") == "124", "ok");
    require(resolve_emoji_id("加油") == "30", "加油");
    require(resolve_emoji_id("汗") == "27", "汗");
    require(resolve_emoji_id("流泪") == "5", "流泪");
    require(resolve_emoji_id("擦汗") == "97", "擦汗");
    require(resolve_emoji_id("鼓掌") == "99", "鼓掌");
    require(resolve_emoji_id("呲牙") == "13", "呲牙");
    require(resolve_emoji_id("偷笑") == "20", "偷笑");
    require(resolve_emoji_id("微笑") == "14", "微笑");
    require(resolve_emoji_id("难过") == "15", "难过");
    require(resolve_emoji_id("惊讶") == "0", "惊讶");
    require(resolve_emoji_id("疑问") == "32", "疑问");
    require(resolve_emoji_id("酷") == "16", "酷");

    // Unicode emojis
    require(resolve_emoji_id("👍") == "76", "👍 -> 76");
    require(resolve_emoji_id("❤️") == "66", "❤️ -> 66");
    require(resolve_emoji_id("😂") == "182", "😂 -> 182");
    require(resolve_emoji_id("😭") == "5", "😭 -> 5");
    require(resolve_emoji_id("👌") == "124", "👌 -> 124");
    require(resolve_emoji_id("👏") == "99", "👏 -> 99");
    require(resolve_emoji_id("🍉") == "89", "🍉 -> 89");
    require(!resolve_emoji_id("🔥").has_value(), "🔥 is not a QQ face and has no false mapping");
    require(resolve_emoji_id("🎉") == "144", "🎉 -> 144");

    require(!resolve_emoji_id("").has_value(), "empty emoji");
    require(!resolve_emoji_id("完全未知的表情xyz").has_value(), "unknown emoji");

    // 6. summarize_action_result
    // get_forward_msg with messages
    glz::generic_i64 forward_data;
    require(!glz::read_json(forward_data, R"({"messages":[{"nickname":"小明","content":"今晚打游戏吗"}]})"), "forward_data parse");
    const auto fwd_summary = summarize_action_result("get_forward_msg", forward_data);
    require(fwd_summary == "小明: 今晚打游戏吗（共1条）", "summarize get_forward_msg: " + fwd_summary);

    // generic action json dump
    glz::generic_i64 group_data;
    require(!glz::read_json(group_data, R"({"group_id":123,"group_name":"测试群"})"), "group_data parse");
    const auto grp_summary = summarize_action_result("get_group_info", group_data);
    require(grp_summary.contains("group_id") && grp_summary.contains("测试群"), "summarize get_group_info: " + grp_summary);

    // max_bytes truncation with ellipsis
    const auto truncated = summarize_action_result("get_group_info", group_data, 15);
    require(truncated.size() <= 15 && truncated.ends_with("…"), "truncated summary: " + truncated);
}

} // namespace

int main() {
    try {
        test_decode_and_render();
        test_rich_segments();
        test_session();
        test_action_catalog();
        return 0;
    } catch (const std::exception &e) {
        std::fputs(e.what(), stderr);
        std::fputc('\n', stderr);
        return 1;
    }
}
