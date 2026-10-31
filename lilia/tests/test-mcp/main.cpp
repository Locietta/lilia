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
provider::OutputItem call_mcp(std::string name, std::string_view json, std::string id) {
    Json input = Json::object_t{};
    input["name"] = std::move(name);
    input["arguments"] = glz::read_json<Json>(json).value();
    return provider::ToolCallItem{.call = {.id = std::move(id), .name = "call_tool", .input = std::move(input)}};
}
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
                  R"({"tools":[{"name":"echo","description":"Echo","inputSchema":{"type":"object","properties":{"text":{"type":"string","enum":["hello"]},"options":{"type":"object","properties":{"repeat":{"type":"integer","minimum":1}}}},"required":["text"]}}],"nextCursor":"page2"})")
                                     .value();
            if (!second) {
                auto &tool = response["result"]["tools"].get_array()[0];
                tool["description"] = "Echo " + std::string(6000, 'y');
                tool["inputSchema"]["properties"]["options"]["description"] = std::string(7000, 'x');
            }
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
        const auto schema_size = glz::write_json(*found->definition.raw_schema).value().size();
        require(schema_size > 7000 && schema_size <= 8192, "a near-limit raw schema is accepted intact");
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
            bool schema_seen = false;
            bool budget_seen = false;
            std::string catalog_snapshot;
            model->answer =
                [&](const provider::History &history,
                    const std::vector<provider::ToolDefinition> &definitions) -> std::optional<std::vector<provider::OutputItem>> {
                auto has = [&](std::string_view name) {
                    return std::ranges::any_of(definitions, [&](const auto &t) { return t.name == name; });
                };
                require(std::ranges::none_of(definitions, [](const auto &tool) { return tool.name.starts_with("mcp__"); }),
                        "MCP tools are never top-level");
                const auto dispatcher = std::ranges::find(definitions, std::string("call_tool"), &provider::ToolDefinition::name);
                require(dispatcher != definitions.end() && has("find_tools"), "dispatcher and tool discovery are available");
                const auto &catalog = dispatcher->description;
                if (round == 0)
                    catalog_snapshot = catalog;
                else
                    require(catalog == catalog_snapshot, "the MCP catalog stays fixed throughout the turn");
                require(catalog.contains("mcp__echo__echo(text)") == (turn < 3), "two failures hide tools in the next catalog");
                require(catalog.contains("mcp__filtered__echo(text)") && !catalog.contains("mcp__filtered__denied") &&
                            !catalog.contains("mcp__filtered__unlisted") && !catalog.contains("mcp__elsewhere__echo"),
                        "catalog honors server and chat filters");
                const auto suffix = std::to_string(turn);
                if (round++ == 0) {
                    std::vector<provider::OutputItem> calls;
                    calls.push_back(test::tool_call("find_tools", R"({"query":"mcp__echo__echo"})", "schema_" + suffix));
                    if (turn == 0) {
                        calls.push_back(test::tool_call("find_tools", R"({"query":""})", "all_" + suffix));
                        calls.push_back(test::tool_call("find_tools", R"({"query":"mcp__"})", "all_mcp_" + suffix));
                        calls.push_back(test::tool_call("mcp__filtered__echo", R"({"text":"hello"})", "direct_" + suffix));
                        for (int i = 0; i < 4; ++i) {
                            const auto id = "mcp_" + suffix + "_" + std::to_string(i);
                            if (i == 1)
                                calls.push_back(
                                    test::tool_call("call_tool", R"({"name":"mcp__echo__echo","arguments":"{\"text\":\"hello\"}"})", id));
                            else
                                calls.push_back(call_mcp("mcp__echo__echo", R"({"text":"hello"})", id));
                        }
                    } else {
                        calls.push_back(
                            call_mcp("mcp__echo__echo", turn < 3 ? R"({"kill":true})" : R"({"text":"hello"})", "mcp_" + suffix + "_0"));
                    }
                    return calls;
                }
                const auto outcome = [&](const std::string &id) -> const ToolOutcome * {
                    for (const auto &item : history)
                        for (const auto &part : item.parts)
                            if (const auto *result = std::get_if<ToolOutcome>(&part); result && result->call_id == id) return result;
                    return nullptr;
                };
                const auto *schema_result = outcome("schema_" + suffix);
                require(schema_result && schema_result->receipt.size() <= 12 * 1024, "schema search returns a bounded receipt");
                if (turn < 3) {
                    const auto start = schema_result->receipt.find('{');
                    const auto end = schema_result->receipt.find('\n', start);
                    require(start != std::string::npos && end != std::string::npos, "the matching definition is complete JSON");
                    const auto definition = glz::read_json<Json>(std::string_view(schema_result->receipt).substr(start, end - start));
                    require(definition &&
                                glz::write_json((*definition)["input_schema"]) == glz::write_json(*found->definition.raw_schema) &&
                                (*definition)["description_truncated"].get_boolean(),
                            "find_tools preserves the entire nested schema and marks an oversized description");
                } else {
                    require(schema_result->receipt.contains("没有匹配") && !schema_result->receipt.contains("mcp__echo__echo"),
                            "hidden tools are absent from schema search");
                }
                schema_seen = true;
                const auto *result = outcome("mcp_" + suffix + "_0");
                require(result, "the dispatched call has a result");
                if (turn == 0) {
                    require(result->receipt.contains("[工具 mcp__echo__echo 结果]\nhello\n[结果结束]"), "echo is framed");
                    const auto *all = outcome("all_" + suffix);
                    require(all && all->receipt.size() <= 12 * 1024 && all->receipt.contains("get_group_member_info") &&
                                all->receipt.contains("mcp__echo__denied"),
                            "an empty search keeps OneBot actions and available MCP definitions within the bound");
                    const auto *all_mcp = outcome("all_mcp_" + suffix);
                    require(all_mcp && all_mcp->receipt.size() <= 12 * 1024 && all_mcp->receipt.contains("mcp__filtered__echo") &&
                                !all_mcp->receipt.contains("\"name\":\"mcp__filtered__echo\"") && all_mcp->receipt.contains("结果太多"),
                            "matches whose schemas do not fit are named for a more specific search");
                    const auto *direct = outcome("direct_" + suffix);
                    require(direct && direct->receipt.contains("call_tool"), "a direct MCP call is refused");
                    for (int i = 1; i < 3; ++i) {
                        const auto *next = outcome("mcp_" + suffix + "_" + std::to_string(i));
                        require(next && next->receipt.contains("hello\n[结果结束]"), "three inner calls reach the server");
                    }
                    const auto *over_budget = outcome("mcp_" + suffix + "_3");
                    require(over_budget && over_budget->kind == ToolOutcomeKind::FAILED &&
                                over_budget->receipt.contains("MCP turn budget exhausted"),
                            "the fourth inner call is refused by the turn budget");
                    budget_seen = true;
                } else if (turn < 3) {
                    require(result->kind == ToolOutcomeKind::FAILED && result->receipt.contains("[工具 mcp__echo__echo 结果]"),
                            "MCP failures remain framed");
                } else {
                    require(result->receipt == "现在用不了 mcp__echo__echo。", "a hidden MCP tool is refused");
                }
                receipt_seen = true;
                if (round == 2)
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
            require(receipt_seen && schema_seen && (turn != 0 || budget_seen), "turn receives MCP and schema receipts");
            require(sent == static_cast<usize>(turn + 1), std::format("turn {} still sends reply (sent {})", turn, sent));
        }
        const auto turns = store.planner_turns({.type = "group", .id = 555}, 0);
        require(turns && std::ranges::none_of(*turns, [](const auto &turn) { return turn.tool == "call_tool"; }) &&
                    std::ranges::any_of(*turns,
                                        [](const auto &turn) { return turn.tool == "mcp__echo__echo" && turn.argument.contains("hello"); }),
                "MCP calls log the inner name and arguments");
        auto filtered = std::ranges::find_if(listed, [](const auto &t) { return t.definition.name == "mcp__filtered__echo"; });
        mcp::Budget budget;
        usize total = 0;
        for (int i = 0; i < 3; ++i) {
            Json args = Json::object_t{};
            args["text"] = std::string(16000, 'x');
            auto large =
                co_await manager->call(*filtered, {.id = "large", .name = filtered->definition.name, .input = std::move(args)}, budget);
            require(large.payload_truncated && large.receipt.size() <= config.mcp.max_result_bytes && large.receipt.ends_with("[结果结束]"),
                    "large result bounded with framing");
            total += large.receipt.size();
        }
        require(total == budget.bytes && total <= 24000 && budget.calls == 3, "all three results share the 24,000-byte budget");
        const auto refused =
            co_await manager->call(*filtered, {.id = "over", .name = filtered->definition.name, .input = Json::object_t{}}, budget);
        require(refused.kind == ToolOutcomeKind::FAILED && refused.receipt.contains("MCP turn budget exhausted"),
                "a fourth call is refused after the result-byte budget is spent");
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
