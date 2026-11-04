#include <chrono>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <glaze/json.hpp>

#include <lighter/async/io/loop.h>

#include <lilia/calls.h>
#include <lilia/provider/detail/anthropic_protocol.h>
#include <lilia/provider/detail/completion_retry.h>
#include <lilia/provider/fallback.h>
#include <lilia/provider/opencode.h>
#include <lilia/tests/support/fake_provider.h>
#include <lilia/tests/support/fake_ws_peer.h>

namespace {

using namespace lilia;
using lilia::test::require;

const glz::generic *field(const glz::generic &json, std::string_view key) {
    if (!json.is_object()) return nullptr;
    const auto &object = json.get_object();
    const auto it = object.find(key);
    return it == object.end() ? nullptr : &it->second;
}

bool cached(const glz::generic &json) { return field(json, "cache_control") != nullptr; }

glz::generic encode(const provider::History &history, bool prompt_cache) {
    const std::vector<provider::ToolDefinition> tools{{.name = "first"}, {.name = "last"}};
    auto body = anthropic::protocol::encode_complete_request(history, tools, {.model = "m", .prompt_cache = prompt_cache});
    require(body.has_value(), "request encodes");
    glz::generic json;
    require(!glz::read_json(json, *body), "request is JSON");
    return json;
}

void test_system_cache() {
    provider::History history;
    provider::append_system(history, "PERSONA");
    provider::append_developer(history, "NOW");
    provider::append_user(history, "hi");

    // Without caching (DeepSeek, MiniMax) system stays one string, no markers.
    const auto plain = encode(history, false);
    const auto *prompt = field(plain, "system");
    require(prompt && prompt->is_string(), "plain system is a string");
    const std::string expected = "Instruction hierarchy: SYSTEM instructions take precedence over DEVELOPER instructions.\n"
                                 "\n[SYSTEM]\nPERSONA\n[DEVELOPER]\nNOW";
    require(prompt->get_string() == expected, "plain system text");
    require(!cached(plain), "no top-level cache marker");
    for (const auto &tool : field(plain, "tools")->get_array()) require(!cached(tool), "no tool cache marker");

    // With caching the same text goes as blocks, the breakpoint after SYSTEM.
    const auto json = encode(history, true);
    const auto *blocks = field(json, "system");
    require(blocks && blocks->is_array() && blocks->get_array().size() == 2, "one system block per instruction");
    std::string joined;
    for (const auto &block : blocks->get_array()) {
        require(field(block, "type")->get_string() == "text", "text blocks");
        joined += field(block, "text")->get_string();
    }
    require(joined == expected, "blocks spell the same system text");
    const auto &stable = blocks->get_array()[0];
    require(cached(stable) && field(*field(stable, "cache_control"), "type")->get_string() == "ephemeral",
            "breakpoint on the SYSTEM block");
    require(!cached(blocks->get_array()[1]), "none on the DEVELOPER block");
    require(cached(json), "top-level automatic caching");
    const auto &tools = field(json, "tools")->get_array();
    require(!cached(tools[0]) && !cached(tools[1]), "no tool breakpoint: the system one covers the tools before it");

    // A prompt that opens with DEVELOPER text has no stable part to mark.
    provider::History dynamic;
    provider::append_developer(dynamic, "NOW");
    provider::append_system(dynamic, "PERSONA");
    provider::append_user(dynamic, "hi");
    const auto dynamic_json = encode(dynamic, true);
    for (const auto &block : field(dynamic_json, "system")->get_array()) {
        require(!cached(block), "no breakpoint after changing text");
    }
    require(cached(field(dynamic_json, "tools")->get_array().back()), "then the last tool gets the breakpoint");
}

void test_part_cache() {
    provider::History history;
    provider::append_system(history, "PERSONA");
    history.push_back(
        {.role = provider::Role::USER, .parts = {provider::TextPart{.text = "LOG", .cache = true}, provider::TextPart{.text = "NOW"}}});

    const auto json = encode(history, true);
    const auto &content = field(field(json, "messages")->get_array()[0], "content")->get_array();
    require(content.size() == 2 && cached(content[0]) && !cached(content[1]), "a breakpoint after the log part only");

    // A block's bytes must not depend on whether it ends its message: trailing
    // whitespace would be dropped there and the cached prefix would differ.
    provider::History trailing;
    trailing.push_back({.role = provider::Role::USER,
                        .parts = {provider::TextPart{.text = "#1 line\n", .cache = true}, provider::TextPart{.text = "  \n"},
                                  provider::TextPart{.text = "tail"}}});
    const auto sent = field(field(encode(trailing, true), "messages")->get_array()[0], "content")->get_array();
    require(sent.size() == 2 && field(sent[0], "text")->get_string() == "#1 line", "no trailing whitespace, no empty blocks");
    const auto plain = encode(history, false);
    for (const auto &block : field(field(plain, "messages")->get_array()[0], "content")->get_array()) {
        require(!cached(block), "no part markers without caching");
    }
}

void test_opencode() {
    const auto options = opencode::client_options({.base_url = std::string(opencode::k_base_url) + "/", .model = "deepseek-v4.1-flash"});
    require(options.base_url == "https://opencode.ai/inference/go/anthropic", "the Anthropic route under the root");
    require(options.session_header == "x-opencode-session", "the conversation goes in OpenCode's header");
    require(options.user_agent.starts_with("lilia/"), "lilia names herself");
    require(options.model == "deepseek-v4.1-flash", "the rest is kept");
    const auto argon = opencode::client_options({.base_url = std::string(opencode::k_base_url), .model = "gemini-4-argon"});
    require(argon.model == "gemini-4-argon" && argon.session_header == "x-opencode-session" && argon.user_agent.starts_with("lilia/"),
            "Argon uses the same model-agnostic OpenCode route and identity headers");
    provider::History history;
    provider::append_user(history, "发一张表情包");
    const auto body = anthropic::protocol::encode_complete_request(history, {{.name = "send_sticker"}}, argon);
    require(body.has_value(), "Argon tool request encodes");
    glz::generic wire;
    require(!glz::read_json(wire, *body), "Argon request is JSON");
    require(field(wire, "model")->get_string() == "gemini-4-argon" &&
                field(field(wire, "tools")->get_array().front(), "name")->get_string() == "send_sticker" && !field(wire, "service_tier") &&
                !field(wire, "serviceTier"),
            "Argon and sticker tools pass through without requesting a special service tier");

    const auto group = session_id({.type = "group", .id = 123456789});
    require(group == session_id({.type = "group", .id = 123456789}), "a chat keeps its session");
    require(group.size() == 22 && group.starts_with("lilia-") && group.find("123456789") == std::string::npos,
            "a hash, never the QQ number");
    require(group != session_id({.type = "private", .id = 123456789}), "a private chat is another conversation");
    require(group != session_id({.type = "group", .id = 123456780}), "and so is another group");
}

/// A 429 that asks to wait hours fails at once (the fallbacks answer); a
/// short one is waited out and retried.
lighter::Task<> test_retry_after() {
    for (const auto wait : {std::chrono::milliseconds(2'000), std::chrono::milliseconds(3'600'000)}) {
        usize attempts = 0;
        std::vector<std::chrono::milliseconds> sleeps;
        const provider::detail::CompletionAttempts calls{
            .stream = [&](const std::string &, const provider::StreamCallbacks &,
                          bool &) -> lighter::Task<provider::ProviderCallCompletion, Error> {
                if (++attempts == 1) co_await lighter::fail(Error::http_status(429, "rate_limit_error", "slow down", "", wait));
                co_return provider::ProviderCallCompletion{.stop = provider::StopKind::DONE};
            },
            .sleep = [&](std::chrono::milliseconds delay) -> lighter::Task<> {
                sleeps.push_back(delay);
                co_return;
            },
        };
        const auto done = co_await provider::detail::complete_with_retry(calls, "{}", {}, 2, std::chrono::milliseconds(500));
        if (wait.count() == 2'000) {
            require(done.has_value() && attempts == 2 && sleeps == std::vector{wait}, "a short retry-after is waited out");
        } else {
            require(done.has_error() && done.error().status == 429 && attempts == 1 && sleeps.empty(), "a long one fails at once");
        }
    }
}

/// A chain passes on only the answering provider's items, and its model;
/// when all fail, the last error.
lighter::Task<> test_chain() {
    auto failing = std::make_shared<test::FakeProvider::State>();
    failing->answer = [](const auto &, const auto &) -> std::optional<std::vector<provider::OutputItem>> { return std::nullopt; };
    auto answering = std::make_shared<test::FakeProvider::State>();
    answering->answer = [](const auto &, const auto &) { return std::optional(std::vector{test::text_answer("second")}); };
    std::vector<provider::Link> links;
    links.push_back({"first", test::fake_provider(failing)});
    links.push_back({"second", test::fake_provider(answering)});
    auto chain = provider::make_chain(std::move(links));

    std::vector<provider::OutputItem> seen;
    const provider::StreamCallbacks callbacks{.on_item_completed = [&seen](const provider::OutputItem &item) { seen.push_back(item); }};
    provider::History history;
    provider::append_user(history, "hi");
    const auto done = co_await chain->complete(history, {}, callbacks, {.session = "s"});
    require(done.has_value(), "the second answers");
    require(failing->requests.size() == 1 && answering->requests.size() == 1 && answering->sessions.front() == "s",
            "each tried once, with the call's session");
    require(seen.size() == 1 && std::get<provider::AssistantMessageItem>(seen.front()).parts.front().text == "second",
            "only the answer's items reach the caller");

    std::vector<provider::Link> broken;
    broken.push_back({"first", test::fake_provider(failing)});
    broken.push_back({"again", test::fake_provider(failing)});
    const auto failed = co_await provider::make_chain(std::move(broken))->complete(history, {}, callbacks, {});
    require(failed.has_error() && failing->requests.size() == 3, "all fail: the error, after trying each");
}

} // namespace

int main() {
    try {
        test_system_cache();
        test_part_cache();
        test_opencode();
        lighter::EventLoop loop;
        auto task = test_retry_after();
        loop.schedule(task);
        auto chain = test_chain();
        loop.schedule(chain);
        loop.run();
        std::ignore = task.value();
        std::ignore = chain.value();
        return 0;
    } catch (const std::exception &e) {
        std::fputs(e.what(), stderr);
        std::fputc('\n', stderr);
        return 1;
    }
}
