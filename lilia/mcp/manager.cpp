#include "manager.h"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <map>
#include <set>
#include <stdexcept>
#include <uv.h>

#include <lighter/async/io/process.h>
#include <lighter/async/io/watcher.h>
#include <lighter/async/runtime/sync.h>
#include <lighter/async/runtime/task_group.h>
#include <lighter/async/runtime/timeout.h>
#include <lilia/log.h>
#include <lilia/text.h>

namespace lilia::mcp {
using lighter::Task;
using Json = glz::generic;
namespace {
struct OnExit {
    std::move_only_function<void()> run;
    ~OnExit() { run(); }
};
Json object() { return Json::object_t{}; }
const Json *field(const Json &j, std::string_view key) {
    if (!j.is_object()) return nullptr;
    auto it = j.get_object().find(std::string(key));
    return it == j.get_object().end() ? nullptr : &it->second;
}
std::string string(const Json &j, std::string_view key) {
    auto *v = field(j, key);
    return v && v->is_string() ? v->get_string() : std::string();
}
bool supported(std::string_view version) { return version == "2025-11-25" || version == "2025-06-18" || version == "2025-03-26"; }
std::string encode(const Json &j) { return glz::write_json(j).value(); }
bool contains(const std::vector<std::string> &names, const std::string &name) { return std::ranges::find(names, name) != names.end(); }
} // namespace

struct Server {
    McpServerConfig config;
    std::optional<lighter::Process::SpawnResult> child;
    struct Pending {
        lighter::Event done;
        std::optional<Json> response;
    };
    std::map<std::string, std::shared_ptr<Pending>> pending;
    lighter::Mutex writer;
    u64 next_id = 0;
    usize failures = 0;
    bool connected = false;
    bool initialized = false;
    lighter::Event discovered;
    std::vector<Tool> tools;

    void disconnect() {
        connected = false;
        if (child) std::ignore = child->proc.kill_tree(SIGKILL);
        for (auto &[id, p] : pending) p->done.set();
    }
    Task<bool> send(Json message) {
        co_await writer.lock();
        OnExit unlock([&] { writer.unlock(); });
        if (!connected || !child) co_return false;
        auto line = encode(message) + "\n";
        auto written = co_await child->stdin_pipe.write(line);
        co_return written.has_value();
    }
    Task<std::optional<Json>> request(std::string method, Json params) {
        if (!connected) co_return std::nullopt;
        const auto id = std::to_string(++next_id);
        auto p = std::make_shared<Pending>();
        pending.emplace(id, p);
        OnExit erase([&] { pending.erase(id); });
        auto request = object();
        request["jsonrpc"] = "2.0";
        request["id"] = id;
        request["method"] = std::move(method);
        request["params"] = std::move(params);
        if (!(co_await send(std::move(request)))) co_return std::nullopt;
        co_await p->done.wait();
        if (!p->response || field(*p->response, "error")) co_return std::nullopt;
        if (auto *result = field(*p->response, "result")) co_return *result;
        co_return std::nullopt;
    }
    Task<> read() {
        OnExit closed([&] { disconnect(); });
        std::string buffer;
        while (connected) {
            auto chunk = co_await child->stdout_pipe.read();
            if (!chunk || chunk->empty()) co_return;
            buffer += *chunk;
            // A finite transport bound independent of the much smaller model budget.
            if (buffer.size() > 4 * 1024 * 1024) co_return;
            for (auto newline = buffer.find('\n'); newline != std::string::npos; newline = buffer.find('\n')) {
                Json message;
                auto error = glz::read_json(message, std::string_view(buffer).substr(0, newline));
                buffer.erase(0, newline + 1);
                if (error || !message.is_object()) co_return;
                const auto *id = field(message, "id");
                if (field(message, "method")) {
                    if (!id) continue;
                    auto response = object();
                    response["jsonrpc"] = "2.0";
                    response["id"] = *id;
                    auto failure = object();
                    failure["code"] = -32601;
                    failure["message"] = "Method not found";
                    response["error"] = std::move(failure);
                    if (!(co_await send(std::move(response)))) co_return;
                } else if (id && id->is_string()) {
                    if (auto it = pending.find(id->get_string()); it != pending.end()) {
                        it->second->response = std::move(message);
                        it->second->done.set();
                    }
                }
            }
        }
    }
    Task<> stderr_log() {
        auto window = std::chrono::steady_clock::now();
        usize emitted = 0;
        std::string buffer;
        bool discard = false;
        for (;;) {
            auto chunk = co_await child->stderr_pipe.read();
            if (!chunk || chunk->empty()) co_return;
            for (char c : *chunk) {
                if (c != '\n') {
                    if (!discard) buffer += c;
                    if (buffer.size() > 16384) {
                        buffer.clear();
                        discard = true;
                    }
                    continue;
                }
                auto text = std::exchange(buffer, {});
                if (std::exchange(discard, false)) continue;
                auto now = std::chrono::steady_clock::now();
                if (now - window >= std::chrono::seconds(1)) {
                    window = now;
                    emitted = 0;
                }
                if (emitted++ >= 4) continue;
                for (const auto &[key, secret] : config.env) {
                    if (secret.empty()) continue;
                    for (usize pos = 0; (pos = text.find(secret, pos)) != std::string::npos; pos += 8)
                        text.replace(pos, secret.size(), "[masked]");
                }
                log::debug("MCP {} stderr: {}", config.name, bounded_utf8(text, 1024));
            }
        }
    }
    Task<bool> initialize() {
        auto params =
            glz::read_json<Json>(R"({"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"lilia","version":"1"}})")
                .value();
        auto hello = co_await request("initialize", std::move(params));
        if (!hello || !supported(string(*hello, "protocolVersion"))) {
            log::warn("MCP {}: unsupported or missing protocol version", config.name);
            co_return false;
        }
        auto notification = object();
        notification["jsonrpc"] = "2.0";
        notification["method"] = "notifications/initialized";
        if (!(co_await send(std::move(notification)))) co_return false;
        std::vector<Tool> listed;
        const auto *capabilities = field(*hello, "capabilities");
        if (!capabilities || !field(*capabilities, "tools")) {
            tools.clear();
            co_return true;
        }
        std::string cursor;
        for (usize page = 0; page < 8; ++page) {
            auto args = object();
            if (!cursor.empty()) args["cursor"] = cursor;
            auto result = co_await request("tools/list", std::move(args));
            if (!result) co_return false;
            const auto *items = field(*result, "tools");
            if (!items || !items->is_array()) co_return false;
            for (const auto &item : items->get_array()) {
                const auto name = string(item, "name");
                const auto *schema = field(item, "inputSchema");
                if (name.empty() || !schema || !schema->is_object()) continue;
                if (contains(config.deny, name) || (!config.allow.empty() && !contains(config.allow, name))) continue;
                if (encode(*schema).size() > 8192) {
                    log::warn("MCP {}: oversized schema dropped", config.name);
                    continue;
                }
                std::string exposed = "mcp__" + config.name + "__" + name;
                for (auto &c : exposed)
                    if (std::string_view("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-").find(c) ==
                        std::string_view::npos)
                        c = '_';
                if (exposed.size() > 64) {
                    u64 hash = 14695981039346656037ull;
                    for (unsigned char c : exposed) {
                        hash ^= c;
                        hash *= 1099511628211ull;
                    }
                    exposed = exposed.substr(0, 47) + std::format("_{:016x}", hash);
                }
                listed.push_back(
                    {.definition = {.name = std::move(exposed), .description = string(item, "description"), .raw_schema = *schema},
                     .original = name});
            }
            cursor = string(*result, "nextCursor");
            if (cursor.empty()) break;
            if (page == 7) log::warn("MCP {}: tools/list page cap reached", config.name);
        }
        tools = std::move(listed);
        co_return true;
    }
    Task<> lifecycle(lighter::TaskGroup<> &tasks, u32 seconds) {
        auto ready = co_await lighter::with_timeout(initialize(), std::chrono::seconds(seconds));
        discovered.set();
        if (ready && *ready) {
            failures = 0;
            initialized = true;
            std::ignore = co_await child->proc.wait();
        } else
            log::warn("MCP {}: initialization failed", config.name);
        disconnect();
        tasks.cancel();
    }
};

namespace {
Task<> supervise(std::shared_ptr<Server> server, u32 timeout) {
    u32 backoff = 1;
    for (;;) {
        lighter::Process::Options options;
        options.file = server->config.command;
        options.args = {options.file};
        options.args.insert(options.args.end(), server->config.args.begin(), server->config.args.end());
        options.cwd = server->config.cwd;
        if (!server->config.env.empty()) {
            uv_env_item_t *items = nullptr;
            int count = 0;
            if (uv_os_environ(&items, &count) != 0) {
                log::warn("MCP {}: cannot read environment", server->config.name);
                co_return;
            }
            std::map<std::string, std::string> environment;
            for (int i = 0; i < count; ++i) environment[items[i].name] = items[i].value;
            uv_os_free_environ(items, count);
            for (const auto &[key, value] : server->config.env) environment[key] = value;
            for (const auto &[key, value] : environment) options.env.push_back(key + "=" + value);
        }
        options.creation.process_group = true;
        options.creation.windows_hide = true;
        options.streams = {lighter::Process::Stdio::pipe(true, false), lighter::Process::Stdio::pipe(false, true),
                           lighter::Process::Stdio::pipe(false, true)};
        auto child = lighter::Process::spawn(options);
        if (child) {
            server->child.emplace(std::move(*child));
            server->connected = true;
            OnExit cleanup([&] {
                server->disconnect();
                server->child.reset();
            });
            lighter::TaskGroup tasks(lighter::EventLoop::current());
            tasks.spawn(server->read());
            tasks.spawn(server->stderr_log());
            tasks.spawn(server->lifecycle(tasks, timeout));
            co_await tasks.join();
            // A server that came up and later died starts over from a short wait.
            if (std::exchange(server->initialized, false)) backoff = 1;
        } else {
            server->discovered.set();
            log::warn("MCP {}: spawn failed", server->config.name);
        }
        co_await lighter::sleep(std::chrono::seconds(backoff));
        backoff = std::min(backoff * 2, 60u);
    }
}
} // namespace
Manager::Manager(McpConfig settings) : config(std::move(settings)) {
    if (!config.enabled) return;
    for (const auto &entry : config.servers) {
        auto server = std::make_shared<Server>();
        server->config = entry;
        servers.push_back(std::move(server));
    }
}
void Manager::start(std::function_ref<void(Task<>)> spawn) {
    if (started) return;
    started = true;
    for (const auto &server : servers) spawn(supervise(server, config.list_timeout_seconds));
}
Task<> Manager::ready() {
    for (const auto &server : servers) co_await server->discovered.wait();
}
std::vector<Tool> Manager::snapshot(i64 chat) const {
    std::vector<Tool> result;
    std::set<std::string> names;
    for (const auto &server : servers) {
        if (server->failures >= 2) continue;
        const auto &chats = server->config.chats;
        if (!chats.empty() && std::ranges::find(chats, chat) == chats.end()) continue;
        for (auto tool : server->tools) {
            if (!names.insert(tool.definition.name).second) {
                log::warn("MCP tool collision: {}", tool.definition.name);
                continue;
            }
            tool.server = server;
            result.push_back(std::move(tool));
        }
    }
    return result;
}
Task<ToolOutcome> Manager::call(const Tool &tool, const provider::ToolCall &call, Budget &budget) {
    ToolOutcome outcome{.call_id = call.id};
    const auto prefix = "[工具 " + call.name + " 结果]\n";
    const std::string suffix = "\n[结果结束]";
    // Local budget refusals contain no server data and must remain legible
    // even after the external-result byte allowance is exhausted.
    const auto remaining = config.max_turn_bytes - std::min(budget.bytes, config.max_turn_bytes);
    if (budget.calls >= config.max_calls_per_turn || remaining < prefix.size() + suffix.size()) {
        outcome.kind = ToolOutcomeKind::FAILED;
        outcome.receipt = prefix + "MCP turn budget exhausted" + suffix;
        co_return outcome;
    }
    std::string text;
    if (budget.calls++ >= config.max_calls_per_turn || budget.bytes >= config.max_turn_bytes) {
        outcome.kind = ToolOutcomeKind::FAILED;
        text = "MCP turn budget exhausted";
    } else {
        auto params = object();
        params["name"] = tool.original;
        params["arguments"] = call.input;
        auto response = co_await lighter::with_timeout(tool.server->request("tools/call", std::move(params)),
                                                       std::chrono::seconds(config.timeout_seconds));
        if (!response || !*response) {
            outcome.kind = ToolOutcomeKind::FAILED;
            text = "MCP server unavailable or call timed out";
            tool.server->disconnect();
        } else {
            const auto &result = **response;
            const auto *error = field(result, "isError");
            if (error && error->is_boolean() && error->get_boolean()) outcome.kind = ToolOutcomeKind::FAILED;
            if (const auto *content = field(result, "content"); !content || !content->is_array()) {
                outcome.kind = ToolOutcomeKind::FAILED;
                text = "Invalid MCP tool result";
            }
            bool has_text = false;
            auto append = [&](std::string part) {
                if (!text.empty()) text += '\n';
                text += part;
            };
            if (const auto *content = field(result, "content"); content && content->is_array()) {
                for (const auto &item : content->get_array()) {
                    const auto type = string(item, "type");
                    if (type == "text") {
                        auto part = string(item, "text");
                        has_text |= !part.empty();
                        append(std::move(part));
                    } else if (type == "image")
                        append("[图片]");
                    else if (type == "audio")
                        append("[音频]");
                    else if (type == "resource_link")
                        append(string(item, "name") + " " + string(item, "uri"));
                    else if (type == "resource") {
                        if (auto *resource = field(item, "resource")) append(string(*resource, "text"));
                    }
                }
            }
            if (!has_text)
                if (auto *structured = field(result, "structuredContent")) append(encode(*structured));
        }
        if (outcome.kind == ToolOutcomeKind::FAILED) {
            if (++tool.server->failures >= 2) tool.server->disconnect();
        } else
            tool.server->failures = 0;
    }
    const auto limit = std::min(config.max_result_bytes, config.max_turn_bytes - std::min(budget.bytes, config.max_turn_bytes));
    if (limit >= prefix.size() + suffix.size()) {
        const auto available = limit - prefix.size() - suffix.size();
        outcome.payload_truncated = text.size() > available;
        constexpr std::string_view marker = "…(截断)";
        if (outcome.payload_truncated && available >= marker.size())
            outcome.receipt = prefix + bounded_utf8(text, available - marker.size()) + std::string(marker) + suffix;
        else
            outcome.receipt = prefix + bounded_utf8(text, available) + suffix;
    } else {
        outcome.kind = ToolOutcomeKind::FAILED;
        outcome.payload_truncated = true;
    }
    budget.bytes += outcome.receipt.size();
    co_return outcome;
}
} // namespace lilia::mcp
