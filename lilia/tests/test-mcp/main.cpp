#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <memory>
#include <string>
#include <uv.h>
#include <lighter/async/io/loop.h>
#include <lighter/async/runtime/task_group.h>
#include <lighter/async/runtime/timeout.h>
#include <lilia/chat/responder.h>
#include <lilia/mcp/manager.h>
#include <lilia/onebot/message.h>
#include <lilia/tests/support/fake_provider.h>
#include <lilia/tests/support/fake_ws_peer.h>

namespace {
using namespace lilia;
using lighter::Task;
using test::require;
using Json = glz::generic;
int server(const std::filesystem::path &death_marker) {
    bool initialized = false;
    for (std::string line; std::getline(std::cin, line);) {
        auto message = glz::read_json<Json>(line).value();
        auto method = message["method"].get_string();
        if (method == "notifications/initialized") {
            initialized = true;
            continue;
        }
        Json response = Json::object_t{};
        response["jsonrpc"] = "2.0";
        response["id"] = message["id"];
        if (method == "initialize") {
            if (!death_marker.empty() && std::filesystem::exists(death_marker)) return 0;
            if (message["params"]["protocolVersion"].get_string() != "2025-11-25") return 2;
            response["result"] =
                glz::read_json<Json>(
                    R"({"protocolVersion":"2025-11-25","capabilities":{"tools":{}},"serverInfo":{"name":"echo","version":"1"}})")
                    .value();
        } else if (!initialized)
            return 3;
        else if (method == "tools/list") {
            bool second = message["params"].get_object().contains("cursor");
            response["result"] = glz::read_json<
                                     Json
            >(second ?
                  R"({"tools":[{"name":"denied","inputSchema":{"type":"object"}},{"name":"unlisted","inputSchema":{"type":"object"}}]})" :
                  R"({"tools":[{"name":"echo","description":"Echo","inputSchema":{"type":"object","properties":{"text":{"type":"string","enum":["hello"]}}}}],"nextCursor":"page2"})")
                                     .value();
        } else if (method == "tools/call") {
            auto &args = message["params"]["arguments"];
            if (args.get_object().contains("kill")) {
                // Keep restart attempts unavailable until the parent finishes
                // checking isolation, without racing the backoff timer.
                std::ofstream(death_marker).put('1');
                std::_Exit(0);
            }
            auto result = glz::read_json<Json>(R"({"content":[{"type":"text","text":""}]})").value();
            result["content"].get_array()[0]["text"] = args["text"];
            response["result"] = std::move(result);
        }
        std::cout << glz::write_json(response).value() << std::endl;
    }
    return 0;
}
Task<> run(std::string executable) {
    const auto death_marker = std::filesystem::temp_directory_path() /
                              ("lilia-mcp-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Config config;
    config.chat.groups = {555};
    config.chat.typos.enabled = false;
    config.learning.enabled = false;
    config.model.web_search = false;
    config.mcp.enabled = true;
    config.mcp.servers = {
        {.name = "echo", .command = executable, .args = {"--as-mcp-server", death_marker.string()}},
        {.name = "filtered", .command = executable, .args = {"--as-mcp-server"}, .allow = {"echo", "denied"}, .deny = {"denied"}},
        {.name = "elsewhere", .command = executable, .args = {"--as-mcp-server"}, .chats = {999}}};
    auto manager = std::make_shared<mcp::Manager>(config.mcp);
    lighter::TaskGroup tasks(lighter::EventLoop::current());
    manager->start([&](Task<> task) { tasks.spawn(std::move(task)); });
    std::exception_ptr failure;
    try {
        auto ready = co_await lighter::with_timeout(manager->ready(), std::chrono::seconds(15));
        require(ready.has_value(), "discovery completes");
        auto listed = manager->snapshot(555);
        require(listed.size() == 4, "handshake, second page, allow/deny and chat filter");
        auto found = std::ranges::find_if(listed, [](const auto &t) { return t.definition.name == "mcp__echo__echo"; });
        require(found != listed.end() && found->definition.raw_schema.has_value(), "raw schema discovered");
        auto store = std::move(*store::Store::open_memory());
        auto model = std::make_shared<test::FakeProvider::State>();
        chat::Responder responder(config, store, test::fake_provider(model), test::fake_provider(model), "missing-persona.md",
                                  [&](Task<> task) { tasks.spawn(std::move(task)); });
        responder.mcp = manager;
        responder.realtime = false;
        responder.self = {.user_id = 10001, .nickname = "lilia"};
        responder.now = [] { return 1791032700; };
        usize sent = 0;
        // Unseeded, the random split now and then sends 收到 as 收 and 到.
        responder.rng.seed(1);
        responder.outbox = [&](const store::ChatKey &, onebot::Message) -> Task<std::optional<i64>> {
            ++sent;
            co_return 900 + sent;
        };
        for (int turn = 0; turn < 4; ++turn) {
            usize round = 0;
            bool receipt_seen = false;
            model->answer =
                [&](const provider::History &history,
                    const std::vector<provider::ToolDefinition> &definitions) -> std::optional<std::vector<provider::OutputItem>> {
                auto has = [&](std::string_view name) {
                    return std::ranges::any_of(definitions, [&](const auto &t) { return t.name == name; });
                };
                require(!has("mcp__filtered__denied") && !has("mcp__filtered__unlisted"), "deny and non-allow absent from model");
                require(!has("mcp__elsewhere__echo"), "other chat absent from model");
                require(has("mcp__echo__echo") == (turn < 3), "two failures hide tools on next turn");
                if (round++ == 0 && turn < 3)
                    return std::vector{test::tool_call("mcp__echo__echo", turn == 0 ? R"({"text":"hello"})" : R"({"kill":true})")};
                for (const auto &item : history)
                    for (const auto &part : item.parts) {
                        if (auto *outcome = std::get_if<ToolOutcome>(&part);
                            outcome && outcome->receipt.contains("[工具 mcp__echo__echo 结果]")) {
                            if (turn == 0) require(outcome->receipt.contains("hello\n[结果结束]"), "echo framed");
                            if (turn > 0 && outcome->kind == ToolOutcomeKind::FAILED) receipt_seen = true;
                            if (turn == 0) receipt_seen = true;
                        }
                    }
                if (round == (turn < 3 ? 2u : 1u))
                    return std::vector{test::tool_call(
                        "reply", "{\"target\":\"#" + std::to_string(turn * 2 + 1) + "\",\"text\":\"收到\",\"style\":\"short\"}", "reply")};
                return std::vector<provider::OutputItem>{};
            };
            responder.ingest({.time = 1791032700,
                              .self_id = 10001,
                              .message_type = "group",
                              .message_id = turn + 1,
                              .user_id = 20002,
                              .group_id = 555,
                              .sender = {.user_id = 20002, .nickname = "friend"},
                              .message = {onebot::text_segment("lilia hi")}});
            co_await responder.run_turn({.type = "group", .id = 555});
            require(turn == 3 || receipt_seen, "turn receives MCP receipt");
            require(sent == static_cast<usize>(turn + 1), std::format("turn {} still sends reply (sent {})", turn, sent));
        }
        auto filtered = std::ranges::find_if(listed, [](const auto &t) { return t.definition.name == "mcp__filtered__echo"; });
        mcp::Budget budget;
        Json args = Json::object_t{};
        args["text"] = std::string(16000, 'x');
        auto large =
            co_await manager->call(*filtered, {.id = "large", .name = filtered->definition.name, .input = std::move(args)}, budget);
        require(large.payload_truncated && large.receipt.size() <= config.mcp.max_result_bytes && large.receipt.ends_with("[结果结束]"),
                "large result bounded with framing");
    } catch (...) {
        failure = std::current_exception();
    }
    tasks.cancel();
    co_await tasks.join();
    std::filesystem::remove(death_marker);
    if (failure) std::rethrow_exception(failure);
}
} // namespace
int main(int argc, char **argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--as-mcp-server") return server(argc > 2 ? argv[2] : "");
    try {
        lighter::EventLoop loop;
        // argv[0] may be a bare name found on PATH (xmake test); ask the OS.
        char self[4096];
        size_t size = sizeof self;
        auto task = run(uv_exepath(self, &size) == 0 ? std::string(self, size) : std::filesystem::absolute(argv[0]).string());
        loop.schedule(task);
        loop.run();
        std::ignore = task.value();
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
