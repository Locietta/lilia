#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <glaze/json.hpp>

#include <lighter/async/io/loop.h>
#include <lighter/async/runtime/timeout.h>
#include <lighter/async/runtime/when.h>

#include <lilia/calls.h>
#include <lilia/config.h>
#include <lilia/provider/cooldown.h>
#include <lilia/provider/detail/anthropic_protocol.h>
#include <lilia/provider/detail/completion_retry.h>
#include <lilia/provider/detail/error_classify.h>
#include <lilia/provider/detail/google_protocol.h>
#include <lilia/provider/fallback.h>
#include <lilia/provider/google_decision.h>
#include <lilia/provider/opencode.h>
#include <lilia/replay.h>
#include <lilia/tests/support/fake_decision.h>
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
    require(!cached(json), "top-level automatic caching omitted when a message block carries an explicit breakpoint");

    // A whitespace-only TextPart marked cache=true is skipped in to_wire, so
    // message_cached stays false and top-level automatic caching still fires.
    provider::History skipped_marker;
    provider::append_system(skipped_marker, "PERSONA");
    skipped_marker.push_back(
        {.role = provider::Role::USER, .parts = {provider::TextPart{.text = "  \n", .cache = true}, provider::TextPart{.text = "NOW"}}});
    const auto skipped_json = encode(skipped_marker, true);
    const auto &skipped_content = field(field(skipped_json, "messages")->get_array()[0], "content")->get_array();
    require(skipped_content.size() == 1 && !cached(skipped_content[0]) && cached(skipped_json),
            "skipped whitespace-only part does not suppress top-level automatic caching");

    // Round > 0 with no new chat lines: ToolOutcome carries the cache breakpoint
    // before the ephemeral tail, and top-level cache_control stays omitted.
    provider::History tool_round;
    provider::append_system(tool_round, "PERSONA");
    provider::append_user(tool_round, "LOG");
    provider::append_output_item(tool_round, provider::ToolCallItem{.id = {"t1"}, .call = {.id = "t1", .name = "first"}});
    tool_round.push_back({.role = provider::Role::USER,
                          .parts = {ToolOutcome{.call_id = "t1", .receipt = "done", .cache = true}, provider::TextPart{.text = "TAIL"}}});
    const auto tool_json = encode(tool_round, true);
    const auto &tool_content = field(field(tool_json, "messages")->get_array().back(), "content")->get_array();
    require(tool_content.size() == 2 && field(tool_content[0], "type")->get_string() == "tool_result" && cached(tool_content[0]) &&
                !cached(tool_content[1]) && !cached(tool_json),
            "ToolOutcome cache breakpoint lands on tool_result and suppresses top-level caching of tail");
    const auto tool_plain = encode(tool_round, false);
    const auto &tool_plain_content = field(field(tool_plain, "messages")->get_array().back(), "content")->get_array();
    require(!cached(tool_plain_content[0]) && !cached(tool_plain), "no ToolOutcome breakpoint when prompt_cache is false");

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

void test_vision_stripping() {
    provider::History mixed;
    provider::append_system(mixed, "PERSONA");
    mixed.push_back({.role = provider::Role::USER,
                     .parts = {provider::TextPart{.text = "look:"}, provider::ImagePart{.media_type = "image/png", .data = "AAAA"},
                               provider::TextPart{.text = "done"}}});

    // Anthropic: vision=false replaces ImagePart with deterministic text placeholder.
    const auto anth_no_vision = anthropic::protocol::encode_complete_request(mixed, {}, {.model = "deepseek-flash", .vision = false});
    glz::generic wire;
    require(anth_no_vision && !glz::read_json(wire, *anth_no_vision), "anthropic vision=false encodes");
    const auto &anth_blocks = field(field(wire, "messages")->get_array()[0], "content")->get_array();
    require(anth_blocks.size() == 3 && field(anth_blocks[1], "type")->get_string() == "text" &&
                field(anth_blocks[1], "text")->get_string() == provider::k_vision_omitted_placeholder,
            "anthropic vision=false replaces image with placeholder");

    // Anthropic: image-only USER message stays non-empty (preserves role alternation).
    provider::History image_only;
    image_only.push_back({.role = provider::Role::USER, .parts = {provider::ImagePart{.media_type = "image/png", .data = "AAAA"}}});
    const auto anth_img_only = anthropic::protocol::encode_complete_request(image_only, {}, {.model = "deepseek-flash", .vision = false});
    wire = glz::generic{};
    require(anth_img_only && !glz::read_json(wire, *anth_img_only), "anthropic image-only vision=false encodes");
    const auto &img_only_msgs = field(wire, "messages")->get_array();
    require(img_only_msgs.size() == 1 && field(img_only_msgs[0], "role")->get_string() == "user" &&
                field(field(img_only_msgs[0], "content")->get_array()[0], "text")->get_string() == provider::k_vision_omitted_placeholder,
            "image-only user message stays non-empty under anthropic vision=false");

    // Google: vision=false replaces ImagePart with placeholder text, even on a trailing image-only user turn.
    provider::History google_trail;
    provider::append_user(google_trail, "hi");
    google_trail.push_back({.role = provider::Role::ASSISTANT, .parts = {provider::TextPart{.text = "ok"}}});
    google_trail.push_back({.role = provider::Role::USER, .parts = {provider::ImagePart{.media_type = "image/png", .data = "AAAA"}}});
    const auto goog_no_vision = google::protocol::encode_complete_request(google_trail, {}, {.model = "gemini-test", .vision = false});
    wire = glz::generic{};
    require(goog_no_vision && !glz::read_json(wire, *goog_no_vision), "google vision=false encodes trailing image-only user turn");
    const auto &goog_contents = field(wire, "contents")->get_array();
    require(goog_contents.size() == 3 && field(goog_contents.back(), "role")->get_string() == "user",
            "trailing user turn preserved under google vision=false");
    const auto &goog_last_parts = field(goog_contents.back(), "parts")->get_array();
    require(goog_last_parts.size() == 1 && !field(goog_last_parts[0], "inlineData") &&
                field(goog_last_parts[0], "text")->get_string() == provider::k_vision_omitted_placeholder,
            "google vision=false emits placeholder instead of inlineData");
}

void test_google() {
    using namespace google::protocol;
    require(request_url({.model = "gemini-test"}) == "https://generativelanguage.googleapis.com/v1beta/models/gemini-test:generateContent",
            "AI Studio route");
    require(request_url({.base_url = "https://aiplatform.googleapis.com/", .model = "gemini-test", .kind = "google-vertex"}) ==
                "https://aiplatform.googleapis.com/v1/publishers/google/models/gemini-test:generateContent",
            "Vertex express route");
    require(request_url({.base_url = "https://aiplatform.googleapis.com/v1/projects/p/locations/global",
                         .model = "gemini-test",
                         .kind = "google-vertex"}) ==
                "https://aiplatform.googleapis.com/v1/projects/p/locations/global/publishers/google/models/gemini-test:generateContent",
            "Vertex standard route");
    provider::History history;
    provider::append_system(history, "persona");
    provider::append_developer(history, "now");
    provider::append_user(history, "hello");
    const std::string response = R"({"candidates":[{"finishReason":"STOP","content":{"parts":[
        {"text":"hello back"},{"functionCall":{"name":"lookup","args":{"query":"x"}},"thoughtSignature":"signed"}]}}],
        "usageMetadata":{"promptTokenCount":10,"candidatesTokenCount":3,"thoughtsTokenCount":2,"totalTokenCount":15}})";
    std::vector<provider::OutputItem> items;
    const auto decoded =
        decode_response(response, {.on_item_completed = [&](const provider::OutputItem &item) { items.push_back(item); }}, "m");
    require(decoded && decoded->stop == provider::StopKind::NEEDS_TOOL_RESULTS, "function calls require results");
    require(decoded->usage.input_tokens == 10 && decoded->usage.output_tokens == 5 && decoded->usage.total_tokens == 15, "Google usage");
    require(items.size() == 3 && std::get<provider::AssistantMessageItem>(items[0]).parts[0].text == "hello back",
            "text and signed call decoded");
    for (const auto &item : items) provider::append_output_item(history, item);
    history.push_back({.parts = {ToolOutcome{.call_id = std::get<provider::ToolCallItem>(items.back()).call.id, .receipt = "found"},
                                 provider::ImagePart{.media_type = "image/png", .data = "base64"}}});
    const auto encoded = encode_complete_request(
        history, {{.name = "lookup", .description = "search"}},
        {.model = "m", .service_tier = "flex", .max_tokens = 512, .thinking = glz::generic::object_t{{"thinkingBudget", 0}}});
    require(encoded.has_value(), "Google history encodes");
    glz::generic wire;
    require(!glz::read_json(wire, *encoded), "Google request JSON");
    require(field(*field(wire, "systemInstruction"), "parts")->get_array().size() == 2, "instructions encoded");
    const auto &config = *field(wire, "generationConfig");
    require(field(wire, "serviceTier")->get_string() == "flex" && !field(config, "service_tier") && !field(config, "serviceTier") &&
                field(config, "maxOutputTokens")->get_number() == 512 && field(config, "thinkingConfig"),
            "generation configuration");
    const auto &contents = field(wire, "contents")->get_array();
    require(contents.size() == 3 && field(contents[1], "role")->get_string() == "model", "adjacent model items merged");
    const auto &parts = field(contents[1], "parts")->get_array();
    require(parts.size() == 2 && field(parts.back(), "thoughtSignature")->get_string() == "signed", "signed call round trips once");
    const auto &result = field(contents.back(), "parts")->get_array();
    require(field(*field(result[0], "functionResponse"), "name")->get_string() == "lookup" && field(result[1], "inlineData"),
            "result name and image");
    require(field(field(wire, "tools")->get_array()[0], "functionDeclarations"), "function declarations");
    // A call another provider made carries no signature; Gemini 3+ needs a placeholder.
    provider::History foreign;
    provider::append_user(foreign, "hi");
    provider::append_output_item(foreign, provider::ToolCallItem{.id = {"ds-1"}, .call = {.id = "ds-1", .name = "lookup"}});
    foreign.push_back({.parts = {ToolOutcome{.call_id = "ds-1", .receipt = "found"}}});
    const auto unsigned_call = encode_complete_request(foreign, {{.name = "lookup", .description = "search"}}, {.model = "m"});
    wire = glz::generic{};
    require(unsigned_call && !glz::read_json(wire, *unsigned_call), "unsigned call encodes");
    const auto &foreign_parts = field(field(wire, "contents")->get_array()[1], "parts")->get_array();
    require(foreign_parts.size() == 1 && field(foreign_parts[0], "functionCall") &&
                field(foreign_parts[0], "thoughtSignature")->get_string() == "skip_thought_signature_validator",
            "unsigned call gets the placeholder signature");
    const auto plain = encode_complete_request(history, {}, {.model = "m"});
    wire = glz::generic{};
    require(plain && !glz::read_json(wire, *plain) && !field(wire, "serviceTier") &&
                !field(*field(wire, "generationConfig"), "service_tier"),
            "tier omitted by default");
    const auto error = decode_status_error(429, R"({"error":{"code":429,"message":"quota","status":"RESOURCE_EXHAUSTED"}})");
    require(error.status == 429 && error.retryable() && error.detail == "quota" && error.api_type == "RESOURCE_EXHAUSTED",
            "Google 429 classified");
    require(decode_status_error(503, "bad gateway").retryable(), "non-JSON HTTP failure retained");
    const auto embedded = decode_response(R"({"error":{"code":429,"message":"quota"}})", {}, "m");
    require(embedded.has_error() && embedded.error().status == 429, "embedded error retains code");
    require(decode_response("{}", {}, "m").has_error(), "missing candidates rejected");
    usize published = 0;
    const auto invalid = decode_response(R"({"candidates":[{"content":{"parts":[{"text":"partial"},{"functionCall":{}}]}}]})",
                                         {.on_item_completed = [&](const auto &) { ++published; }}, "m");
    require(invalid.has_error() && published == 0, "validate all parts before publishing");
    const auto config_result = parse_config(R"({"model":{"provider":"google-vertex","bearer":true,"service_tier":"flex",
        "media_resolution":"medium","chat_media_resolution":"HIGH","vision":true,"chat_vision":false,
        "fallbacks":[{"provider":"google","service_tier":"flex","media_resolution":"MEDIA_RESOLUTION_LOW","vision":false}],
        "helper_fallbacks":[{"provider":"anthropic","model":"deepseek-flash","vision":false}]}})");
    require(config_result && config_result->model.bearer && config_result->model.media_resolution == "medium" &&
                config_result->model.chat_media_resolution == "HIGH" && config_result->model.chat_vision == false &&
                config_result->model.fallbacks[0].service_tier == "flex" &&
                config_result->model.fallbacks[0].media_resolution == "MEDIA_RESOLUTION_LOW" && !config_result->model.fallbacks[0].vision &&
                !config_result->model.helper_fallbacks[0].vision,
            "Google config with media_resolution and vision accepted");
    require(parse_config(R"({"model":{"media_resolution":"ultra"}})").has_error(), "invalid model media_resolution rejected");
    require(parse_config(R"({"model":{"chat_media_resolution":""}})").has_error(), "empty chat_media_resolution rejected");
    require(parse_config(R"({"model":{"fallbacks":[{"media_resolution":"bad"}]}})").has_error(),
            "invalid fallback media_resolution rejected");
    require(parse_config(R"({"model":{"helper_fallbacks":[{"media_resolution":"bad"}]}})").has_error(),
            "invalid helper_fallback media_resolution rejected");
    require(parse_config(R"({"search":{"hosted":{"media_resolution":"bad"}}})").has_error(), "invalid hosted media_resolution rejected");

    require(google::normalize_media_resolution("low") == "MEDIA_RESOLUTION_LOW" &&
                google::normalize_media_resolution("MeDiUm") == "MEDIA_RESOLUTION_MEDIUM" &&
                google::normalize_media_resolution("MEDIA_RESOLUTION_HIGH") == "MEDIA_RESOLUTION_HIGH" &&
                !google::normalize_media_resolution("ultra").has_value() && !google::normalize_media_resolution("").has_value(),
            "media_resolution normalization");

    // Usage normalization: input_tokens is uncached input tokens (prompt - cached).
    const std::string cached_response = R"({"candidates":[{"finishReason":"STOP","content":{"parts":[{"text":"hi"}]}}],
        "usageMetadata":{"promptTokenCount":20000,"cachedContentTokenCount":18000,"candidatesTokenCount":200,"thoughtsTokenCount":100,"totalTokenCount":20300}})";
    const auto cached_decoded = decode_response(cached_response, {}, "gemini-4-neon");
    require(cached_decoded && cached_decoded->usage.input_tokens == 2000 && cached_decoded->usage.cache_read_tokens == 18000 &&
                cached_decoded->usage.output_tokens == 300 && cached_decoded->usage.total_tokens == 20300,
            "Google usage normalizes input_tokens to uncached prompt tokens");
    const std::string clamped_response = R"({"candidates":[{"finishReason":"STOP","content":{"parts":[{"text":"hi"}]}}],
        "usageMetadata":{"promptTokenCount":100,"cachedContentTokenCount":150,"candidatesTokenCount":5,"totalTokenCount":105}})";
    const auto clamped_decoded = decode_response(clamped_response, {}, "gemini-4-neon");
    require(clamped_decoded && clamped_decoded->usage.input_tokens == 0 && clamped_decoded->usage.cache_read_tokens == 100,
            "Google usage clamps cached tokens to promptTokenCount without underflow");

    for (const auto kind : {"google", "google-vertex"}) {
        for (const auto model : {"gemini-2.5-flash", "gemini-3-pro", "projects/p/publishers/google/models/gemini-4-argon"}) {
            const bool budget_model = std::string_view(model).starts_with("gemini-2.5");
            for (const auto level : {"minimal", "low", "MeDiUm", "HIGH"}) {
                const auto body = encode_complete_request(history, {},
                                                          {.model = model,
                                                           .service_tier = "flex",
                                                           .thinking = glz::generic::object_t{{"thinkingLevel", level}},
                                                           .media_resolution = "medium",
                                                           .kind = kind});
                wire = glz::generic{};
                require(body && !glz::read_json(wire, *body), "thinking request encodes");
                require((field(wire, "serviceTier") != nullptr) == (std::string_view(kind) == "google"), "tier is AI Studio only");
                const auto &generation = *field(wire, "generationConfig");
                require(!field(generation, "serviceTier") && !field(generation, "service_tier"), "tier never in generationConfig");
                require(field(generation, "mediaResolution")->get_string() == "MEDIA_RESOLUTION_MEDIUM",
                        "mediaResolution encoded on both AI Studio and Vertex");
                const auto &thinking = *field(generation, "thinkingConfig");
                if (budget_model) {
                    const int budget = std::string_view(level) == "minimal" ? 0 :
                                       std::string_view(level) == "low"     ? 1024 :
                                       std::string_view(level) == "MeDiUm"  ? 8192 :
                                                                              24576;
                    require(!field(thinking, "thinkingLevel") && field(thinking, "thinkingBudget")->get_number() == budget,
                            "older Gemini uses budgets only");
                } else {
                    const auto expected = std::string_view(level) == "minimal" ? "MINIMAL" :
                                          std::string_view(level) == "low"     ? "LOW" :
                                          std::string_view(level) == "MeDiUm"  ? "MEDIUM" :
                                                                                 "HIGH";
                    require(!field(thinking, "thinkingBudget") && field(thinking, "thinkingLevel")->get_string() == expected,
                            "new Gemini uses uppercase levels only");
                }
            }
            for (const bool disabled : {false, true}) {
                google::ClientOptions options{.model = model, .kind = kind};
                if (disabled) options.thinking = glz::generic::object_t{{"thinkingBudget", 0}};
                const auto body = encode_complete_request(history, {}, options);
                wire = glz::generic{};
                require(body && !glz::read_json(wire, *body), "default thinking request encodes");
                const auto &generation = *field(wire, "generationConfig");
                require(!field(generation, "mediaResolution"), "mediaResolution omitted by default");
                const auto thinking = field(generation, "thinkingConfig");
                if (!disabled) {
                    require(thinking == nullptr, "default thinking omits thinkingConfig");
                } else if (budget_model) {
                    require(thinking != nullptr && field(*thinking, "thinkingBudget")->get_number() == 0 &&
                                !field(*thinking, "thinkingLevel"),
                            "older Gemini disables thinking with budget 0");
                } else {
                    require(thinking != nullptr && field(*thinking, "thinkingLevel")->get_string() == "LOW" &&
                                !field(*thinking, "thinkingBudget"),
                            "new Gemini maps disabled thinking to LOW instead of falling back to default high");
                }
            }
        }
    }
    const auto bad_level =
        encode_complete_request(history, {}, {.model = "gemini-3-flash", .thinking = glz::generic::object_t{{"thinkingLevel", "turbo"}}});
    require(bad_level.has_error() && bad_level.error().kind == ErrorKind::CONFIG, "invalid thinkingLevel rejected");

    // Per-part ImagePart::media_resolution emits Part.mediaResolution.level on both Google and Vertex,
    // omits mediaResolution when unset, rejects invalid levels, and is ignored by Anthropic.
    provider::History per_part_history;
    per_part_history.push_back({.role = provider::Role::USER,
                                .parts = {provider::TextPart{.text = "看图"},
                                          provider::ImagePart{.media_type = "image/png", .data = "AA==", .media_resolution = "high"},
                                          provider::ImagePart{.media_type = "image/jpeg", .data = "BB==", .media_resolution = "medium"},
                                          provider::ImagePart{.media_type = "image/png", .data = "CC=="}}});
    for (const auto kind : {"google", "google-vertex"}) {
        const auto encoded = encode_complete_request(per_part_history, {}, {.model = "gemini-4-neon", .kind = kind});
        glz::generic parsed;
        require(encoded && !glz::read_json(parsed, *encoded), "per-part mediaResolution encodes");
        const auto &parts = field(field(parsed, "contents")->get_array()[0], "parts")->get_array();
        require(parts.size() == 4, "4 parts encoded");
        const auto *r1 = field(parts[1], "mediaResolution");
        const auto *r2 = field(parts[2], "mediaResolution");
        require(r1 && r1->is_object() && field(*r1, "level")->get_string() == "MEDIA_RESOLUTION_HIGH",
                "high per-part mediaResolution encodes as {level: MEDIA_RESOLUTION_HIGH}");
        require(r2 && r2->is_object() && field(*r2, "level")->get_string() == "MEDIA_RESOLUTION_MEDIUM",
                "medium per-part mediaResolution encodes as {level: MEDIA_RESOLUTION_MEDIUM}");
        require(!field(parts[3], "mediaResolution"), "unset per-part mediaResolution omits field");
    }
    provider::History bad_part_history;
    bad_part_history.push_back({.role = provider::Role::USER,
                                .parts = {provider::ImagePart{.media_type = "image/png", .data = "AA==", .media_resolution = "ultra"}}});
    const auto bad_part = encode_complete_request(bad_part_history, {}, {.model = "gemini-4-neon"});
    require(bad_part.has_error() && bad_part.error().kind == ErrorKind::CONFIG, "invalid per-part media_resolution rejected");

    const auto anthropic_ok = anthropic::protocol::encode_complete_request(per_part_history, {}, {.model = "deepseek-flash"});
    require(anthropic_ok.has_value(), "Anthropic encoder ignores per-part media_resolution cleanly");

    require(parse_config(R"({"decision":{"image_resolution":true,"image_resolution_high_threshold":0.4}})").has_value(),
            "decision image_resolution config parses");
    require(parse_config(R"({"decision":{"image_resolution_high_threshold":1.5}})").has_error(),
            "out-of-range image_resolution_high_threshold rejected");
    const auto bad_res = encode_complete_request(history, {}, {.model = "gemini-4-neon", .media_resolution = "ultra"});
    require(bad_res.has_error() && bad_res.error().kind == ErrorKind::CONFIG, "invalid media_resolution rejected in encoder");

    provider::History empty;
    provider::append_system(empty, "persona");
    provider::append_user(empty, "");
    const auto no_contents = encode_complete_request(empty, {}, {});
    require(no_contents.has_error() && no_contents.error().kind == ErrorKind::PROTOCOL &&
                no_contents.error().code == ErrorCode::INVALID_REQUEST,
            "empty contents rejected as INVALID_REQUEST");
    provider::append_user(empty, "hello");
    const auto filtered = encode_complete_request(empty, {}, {});
    require(filtered && !glz::read_json(wire, *filtered), "empty text filtered");
    require(field(field(wire, "contents")->get_array().front(), "parts")->get_array().size() == 1, "no empty text part");

    // Leading and trailing role invariants: Gemini requires conversation to start and end with a user turn.
    provider::History trailing_model;
    provider::append_user(trailing_model, "hello");
    trailing_model.push_back({.role = provider::Role::ASSISTANT, .parts = {provider::TextPart{.text = "hi"}}});
    const auto ends_model = encode_complete_request(trailing_model, {}, {});
    require(ends_model.has_error() && ends_model.error().kind == ErrorKind::PROTOCOL &&
                ends_model.error().code == ErrorCode::INVALID_REQUEST,
            "trailing model turn rejected as INVALID_REQUEST");
    provider::append_user(trailing_model, ""); // empty trailing user turn must not bypass trailing-model guard
    const auto ends_empty_user = encode_complete_request(trailing_model, {}, {});
    require(ends_empty_user.has_error() && ends_empty_user.error().code == ErrorCode::INVALID_REQUEST,
            "empty trailing user turn after model turn rejected");
    provider::History leading_model;
    leading_model.push_back({.role = provider::Role::ASSISTANT, .parts = {provider::TextPart{.text = "hi"}}});
    provider::append_user(leading_model, "hello");
    const auto starts_model = encode_complete_request(leading_model, {}, {});
    require(starts_model.has_error() && starts_model.error().code == ErrorCode::INVALID_REQUEST,
            "leading model turn rejected as INVALID_REQUEST");

    for (const auto thought : {"false", "true", "\"false\""}) {
        provider::History signed_history;
        provider::append_user(signed_history, "hello");
        signed_history.push_back(
            {.role = provider::Role::ASSISTANT,
             .parts = {provider::OpaquePart{.provider_tag = "google",
                                            .payload = std::string("{\"text\":\"signed\",\"thoughtSignature\":\"sig\",\"thought\":") +
                                                       thought + "}"}}});
        signed_history.push_back({.role = provider::Role::ASSISTANT, .parts = {provider::TextPart{.text = "signed"}}});
        provider::append_user(signed_history, "next");
        const auto body = encode_complete_request(signed_history, {}, {});
        wire = glz::generic{};
        require(body && !glz::read_json(wire, *body), "signed text encodes");
        const auto count = field(field(wire, "contents")->get_array()[1], "parts")->get_array().size();
        require(count == (std::string_view(thought) == "true" ? 2 : 1), "only boolean true marks thought text");
    }
    const auto exhausted = decode_status_error(
        400,
        R"({"error":{"status":"INVALID_ARGUMENT","message":"The input token count (100) exceeds the maximum number of tokens allowed (50)."}})",
        "request-id");
    require(exhausted.code == ErrorCode::CONTEXT_EXHAUSTED && exhausted.request_id == "request-id" && !exhausted.retryable(),
            "Google input token overflow classified with metadata");
    require(decode_status_error(400, R"({"error":{"status":"INVALID_ARGUMENT","message":"Unknown field"}})").code == ErrorCode::NONE,
            "other invalid arguments are not context exhaustion");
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

void test_google_decision() {
    using namespace google_decision::protocol;
    require(request_url({}) == "https://generativelanguage.googleapis.com/v1beta/decisions", "default decision route");
    require(request_url({.base_url = "https://generativelanguage.googleapis.com/"}) ==
                "https://generativelanguage.googleapis.com/v1beta/decisions",
            "trailing slash normalized");
    require(request_url({.base_url = "https://proxy.example/v1beta"}) == "https://proxy.example/v1beta/decisions", "path prefix kept");
    require(request_url({.base_url = "https://proxy.example/v1beta/decisions"}) == "https://proxy.example/v1beta/decisions",
            "explicit decisions route kept");

    provider::DecisionRequest req{
        .input = {provider::DecisionTextPart{.text = "hello"}},
        .questions =
            {{"ok", {.kind = provider::DecisionQuestionKind::NOUL, .instructions = "is ok?"}},
             {"cat",
              {.kind = provider::DecisionQuestionKind::CHOICE, .instructions = "pick one", .criteria = {{"a", "alpha"}, {"b", "beta"}}}}},
    };
    const auto encoded = encode_request(req, {.model = "gemini-decision-1"});
    require(encoded.has_value(), "text decision request encodes");
    glz::generic wire;
    require(!glz::read_json(wire, *encoded), "request is valid JSON");
    require(field(wire, "model")->get_string() == "gemini-decision-1", "model encoded");
    require(field(wire, "input")->is_string() && field(wire, "input")->get_string() == "hello", "single text encodes as string");
    const auto &qs = *field(wire, "questions");
    require(field(*field(qs, "ok"), "type")->get_string() == "noul", "noul question encoded");
    require(field(*field(qs, "cat"), "type")->get_string() == "choice" && field(*field(qs, "cat"), "criteria")->is_object(),
            "choice question encoded");

    // Multimodal input encodes as array with inline base64 image using mime_type.
    provider::DecisionRequest mm{
        .input = {provider::DecisionTextPart{.text = "look:"}, provider::DecisionImagePart{.media_type = "image/png", .data = "AAAA"}},
        .questions = {{"q", {.kind = provider::DecisionQuestionKind::NOUL, .instructions = "red?"}}},
    };
    const auto mm_encoded = encode_request(mm, {.model = "gemini-decision-1"});
    wire = glz::generic{};
    require(mm_encoded && !glz::read_json(wire, *mm_encoded), "multimodal decision request encodes");
    const auto &parts = field(wire, "input")->get_array();
    require(parts.size() == 2 && field(parts[0], "type")->get_string() == "text" && field(parts[1], "type")->get_string() == "image" &&
                field(parts[1], "data")->get_string() == "AAAA" && field(parts[1], "mime_type")->get_string() == "image/png",
            "multimodal parts match Gemini Decisions schema");

    // Validation failures
    require(encode_request({}, {.model = "gemini-decision-1"}).has_error(), "empty request rejected");
    require(encode_request(req, {.model = ""}).has_error(), "empty model rejected");
    provider::DecisionRequest bad_choice{
        .input = {provider::DecisionTextPart{.text = "x"}},
        .questions = {{"c", {.kind = provider::DecisionQuestionKind::CHOICE, .instructions = "pick"}}},
    };
    require(encode_request(bad_choice, {.model = "gemini-decision-1"}).has_error(), "choice without criteria rejected");

    // Valid response decoding
    const std::string ok_body = R"({
        "answers": {
            "ok": {"type": "noul", "noul": 0.88, "confidence": 0.88},
            "cat": {"type": "choice", "choice": "a", "confidence": 0.91, "probabilities": {"a": 0.91, "b": 0.09}}
        },
        "usage": {"total_input_tokens": 321, "total_output_tokens": 0, "total_tokens": 321}
    })";
    const auto decoded = decode_response(ok_body, req, "gemini-decision-1");
    require(decoded.has_value(), "valid decision response decodes");
    require(decoded->usage.input_tokens == 321 && decoded->usage.output_tokens == 0 && decoded->usage.total_tokens == 321,
            "decision usage decoded");
    require(decoded->answers.at("ok").probability == 0.88 && decoded->answers.at("cat").choice == "a" &&
                decoded->answers.at("cat").option_probability("b") == 0.09,
            "decision answers decoded");

    // Error envelopes & malformed responses
    const auto err400 = decode_status_error(400, R"({"error":{"message":"Unknown parameter","code":"invalid_request"}})");
    require(err400.status == 400 && !err400.retryable() && err400.api_type == "invalid_request" && err400.detail == "Unknown parameter",
            "string error code decoded");
    require(decode_status_error(429, R"({"error":{"message":"quota","status":"RESOURCE_EXHAUSTED"}})").retryable(), "429 is retryable");
    require(decode_response(R"({"answers":{"ok":{"type":"noul","noul":0.5}}})", req, "m").has_error(), "missing answer rejected");
    require(
        decode_response(R"({"answers":{"ok":{"type":"noul","noul":1.5},"cat":{"type":"choice","choice":"a","confidence":0.9}}})", req, "m")
            .has_error(),
        "out-of-range probability rejected");

    // OpenCode SystemOne decision protocol
    require(request_url({.provider = "opencode", .base_url = "https://opencode.ai/inference/go"}) ==
                "https://opencode.ai/inference/go/systemone/v1/systemone",
            "opencode root maps to systemone route");
    require(request_url({.provider = "opencode", .base_url = "https://opencode.ai/inference/go/"}) ==
                "https://opencode.ai/inference/go/systemone/v1/systemone",
            "opencode trailing slash normalized");
    require(request_url({.provider = "opencode", .base_url = "https://opencode.ai/inference/go/systemone/v1"}) ==
                "https://opencode.ai/inference/go/systemone/v1/systemone",
            "opencode systemone/v1 prefix kept");
    require(request_url({.provider = "opencode", .base_url = "https://opencode.ai/inference/go/systemone/v1/systemone"}) ==
                "https://opencode.ai/inference/go/systemone/v1/systemone",
            "explicit systemone route kept");

    const auto sys1_encoded = encode_request(req, {.provider = "opencode", .model = "gemini-decision-1"});
    wire = glz::generic{};
    require(sys1_encoded && !glz::read_json(wire, *sys1_encoded), "systemone text request encodes");
    require(!field(wire, "input") && field(wire, "state")->is_string() && field(wire, "state")->get_string() == "hello",
            "systemone uses state instead of input");

    const auto sys1_mm_encoded = encode_request(mm, {.provider = "opencode", .model = "gemini-decision-1"});
    wire = glz::generic{};
    require(sys1_mm_encoded && !glz::read_json(wire, *sys1_mm_encoded), "systemone multimodal request encodes");
    const auto &sys1_parts = field(wire, "state")->get_array();
    require(sys1_parts.size() == 2 && field(sys1_parts[0], "type")->get_string() == "text" &&
                field(sys1_parts[1], "type")->get_string() == "image_url" &&
                field(*field(sys1_parts[1], "image_url"), "url")->get_string() == "data:image/png;base64,AAAA",
            "systemone multimodal encodes images as data-URI image_url parts");

    const std::string sys1_body = R"({
        "model": "gemini-decision-1",
        "answers": {
            "ok": {"type": "noul", "noul": 0.77, "confidence": 0.77},
            "cat": {"type": "choice", "choice": "b", "confidence": 0.85, "probabilities": {"a": 0.15, "b": 0.85}}
        },
        "usage": {"input_tokens": 153, "output_tokens": 0, "cost": 0}
    })";
    const auto sys1_decoded = decode_response(sys1_body, req, "fallback");
    require(sys1_decoded && sys1_decoded->model == "gemini-decision-1" && sys1_decoded->usage.input_tokens == 153 &&
                sys1_decoded->usage.output_tokens == 0 && sys1_decoded->usage.total_tokens == 153 &&
                sys1_decoded->answers.at("ok").probability == 0.77 && sys1_decoded->answers.at("cat").choice == "b",
            "systemone response and input_tokens usage decode");
    const auto sys1_err =
        decode_status_error(401, R"({"error":{"type":"authentication_error","message":"OpenCode Go requires an API key"}})");
    require(sys1_err.status == 401 && sys1_err.api_type == "authentication_error" && sys1_err.detail == "OpenCode Go requires an API key",
            "opencode error type decoded");

    // Config validation
    const auto defaults = parse_config("{}");
    require(defaults && defaults->decision.gate_silent_threshold == 0.30 && !defaults->decision.gate_fast_actions &&
                defaults->decision.gate_react_threshold == 0.75 && defaults->decision.gate_repeat_threshold == 0.75 &&
                !defaults->decision.tail_gating && defaults->decision.tail_sticker_threshold == 0.35 &&
                defaults->decision.tail_jargon_inline_threshold == 0.50,
            "decision Phase 1 defaults match calibrated values");
    const auto cfg = parse_config(R"({
        "decision": {
            "enabled": true,
            "api_key": "$GEMINI_API_KEY",
            "gate_silent_threshold": 0.25,
            "gate_fast_actions": true,
            "gate_react_threshold": 0.80,
            "gate_repeat_threshold": 0.70,
            "tail_gating": true,
            "tail_sticker_threshold": 0.40,
            "tail_jargon_inline_threshold": 0.55,
            "image_skip": true,
            "image_skip_threshold": 0.78,
            "fallbacks": [
                {"provider": "google", "api_key": "$GEMINI_API_KEY2"},
                {"provider": "opencode", "api_key": "$OPENCODE_API_KEY", "model": "gemini-decision-1"}
            ]
        }
    })");
    require(cfg && cfg->decision.enabled && cfg->decision.gate_silent_threshold == 0.25 && cfg->decision.gate_fast_actions &&
                cfg->decision.gate_react_threshold == 0.80 && cfg->decision.gate_repeat_threshold == 0.70 && cfg->decision.tail_gating &&
                cfg->decision.tail_sticker_threshold == 0.40 && cfg->decision.tail_jargon_inline_threshold == 0.55 &&
                cfg->decision.image_skip && cfg->decision.image_skip_threshold == 0.78 && cfg->decision.fallbacks.size() == 2 &&
                cfg->decision.fallbacks[1].provider == "opencode",
            "valid decision config with fallbacks and Phase 1 fields parses");
    require(parse_config(R"({"decision":{"provider":"anthropic"}})").has_error(), "unknown decision provider rejected");
    require(parse_config(R"({"decision":{"fallbacks":[{"provider":"anthropic"}]}})").has_error(),
            "unknown decision fallback provider rejected");
    require(parse_config(R"({"decision":{"gate_silent_threshold":1.5}})").has_error(), "threshold > 1 rejected");
    require(parse_config(R"({"decision":{"gate_react_threshold":1.2}})").has_error(), "gate_react_threshold > 1 rejected");
    require(parse_config(R"({"decision":{"gate_repeat_threshold":-0.01}})").has_error(), "negative gate_repeat_threshold rejected");
    require(parse_config(R"({"decision":{"tail_sticker_threshold":1.1}})").has_error(), "tail_sticker_threshold > 1 rejected");
    require(parse_config(R"({"decision":{"tail_jargon_inline_threshold":-0.2}})").has_error(),
            "negative tail_jargon_inline_threshold rejected");
    require(parse_config(R"({"decision":{"image_skip_threshold":-0.1}})").has_error(), "negative image_skip_threshold rejected");
    require(parse_config(R"({"decision":{"timeout_seconds":0}})").has_error(), "zero timeout rejected");
    require(parse_config(R"({"decision":{"enabled":true,"model":""}})").has_error(), "empty model when enabled rejected");
}

lighter::Task<> test_decision_chain() {
    auto first = std::make_shared<test::FakeDecisionClient::State>();
    auto second = std::make_shared<test::FakeDecisionClient::State>();
    second->answer = [](const provider::DecisionRequest &) {
        return provider::DecisionResult{
            .answers = {{"q", {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.8, .confidence = 0.8}}},
            .usage = {.total_tokens = 90, .input_tokens = 90, .output_tokens = 0},
            .model = "gemini-decision-1",
        };
    };
    provider::DecisionRequest req{
        .input = {provider::DecisionTextPart{.text = "hi"}},
        .questions = {{"q", {.kind = provider::DecisionQuestionKind::NOUL, .instructions = "ok?"}}},
    };
    std::vector<provider::DecisionLink> links;
    links.push_back({"google:gemini-decision-1", test::fake_decision_client(first)});
    links.push_back({"opencode:gemini-decision-1", test::fake_decision_client(second)});
    auto chain = provider::make_decision_chain(std::move(links));
    const auto res = co_await chain->decide(req);
    require(res.has_value() && res->answers.at("q").probability == 0.8 && first->requests.size() == 1 && second->requests.size() == 1,
            "decision chain fails over to fallback on error");

    auto err1 = std::make_shared<test::FakeDecisionClient::State>();
    auto err2 = std::make_shared<test::FakeDecisionClient::State>();
    std::vector<provider::DecisionLink> failing_links;
    failing_links.push_back({"first", test::fake_decision_client(err1)});
    failing_links.push_back({"second", test::fake_decision_client(err2)});
    auto failing = provider::make_decision_chain(std::move(failing_links));
    const auto failed = co_await failing->decide(req);
    require(failed.has_error() && err1->requests.size() == 1 && err2->requests.size() == 1,
            "decision chain returns error after trying every link");
}

lighter::Task<> test_decide_recorded() {
    auto store = store::Store::open_memory();
    require(store.has_value(), "open store");
    auto state = std::make_shared<test::FakeDecisionClient::State>();
    state->answer = [](const provider::DecisionRequest &) {
        return provider::DecisionResult{
            .answers = {{"q", {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.9, .confidence = 0.9}}},
            .usage = {.total_tokens = 120, .input_tokens = 120, .output_tokens = 0},
            .model = "gemini-decision-1",
            .request_id = "req-42",
        };
    };
    auto client = test::fake_decision_client(state);
    store::LlmCall call{.time = 100, .chat = {.type = "group", .id = 7}, .model = "gemini-decision-1", .purpose = "decision:gate"};
    provider::DecisionRequest req{
        .input = {provider::DecisionTextPart{.text = "hi"}},
        .questions = {{"q", {.kind = provider::DecisionQuestionKind::NOUL, .instructions = "ok?"}}},
    };
    const auto res = co_await decide_recorded(client, req, std::chrono::seconds(5), *store, call);
    require(res.has_value() && call.input_tokens == 120 && call.output_tokens == 0 && call.stop == "decision" &&
                call.request_id == "req-42",
            "decide_recorded populates telemetry fields");
    const auto chat_tokens = store->tokens_since(0, store::TokenScope::CHATS);
    require(chat_tokens.has_value() && *chat_tokens == 120, "decision tokens recorded under chat scope");
}

void test_quota_classification() {
    // Google spending cap & structured error.details
    const auto cap = google::protocol::decode_status_error(
        429, R"({"error":{"code":429,"status":"RESOURCE_EXHAUSTED","message":"Your project has exceeded its monthly spending cap."}})");
    require(cap.code == ErrorCode::QUOTA_EXHAUSTED && !cap.retryable(), "Google monthly spending cap is non-retryable QUOTA_EXHAUSTED");

    const auto error_info = google::protocol::decode_status_error(
        429, R"({"error":{"code":429,"status":"RESOURCE_EXHAUSTED","message":"Resource has been exhausted.","details":[
            {"@type":"type.googleapis.com/google.rpc.ErrorInfo","reason":"SPENDING_CAP_EXCEEDED"},
            {"@type":"type.googleapis.com/google.rpc.RetryInfo","retryDelay":"1800s"}]}})");
    require(error_info.code == ErrorCode::QUOTA_EXHAUSTED && !error_info.retryable() &&
                error_info.retry_after == std::chrono::milliseconds(1'800'000),
            "Google ErrorInfo SPENDING_CAP_EXCEEDED + RetryInfo retryDelay decoded");

    const auto daily_quota = google::protocol::decode_status_error(
        429, R"({"error":{"code":429,"status":"RESOURCE_EXHAUSTED","message":"Quota exceeded.","details":[
            {"@type":"type.googleapis.com/google.rpc.QuotaFailure","violations":[
                {"quotaId":"GenerateRequestsPerDayPerProjectPerModel","quotaValue":"100"}]}]}})");
    require(daily_quota.code == ErrorCode::QUOTA_EXHAUSTED && !daily_quota.retryable(), "Google PerDay QuotaFailure is QUOTA_EXHAUSTED");

    const auto zero_quota = google::protocol::decode_status_error(
        429, R"({"error":{"code":429,"status":"RESOURCE_EXHAUSTED","message":"Quota exceeded.","details":[
            {"@type":"type.googleapis.com/google.rpc.QuotaFailure","violations":[
                {"quotaId":"GenerateContentRequests","quotaValue":"0"}]}]}})");
    require(zero_quota.code == ErrorCode::QUOTA_EXHAUSTED && !zero_quota.retryable(), "Google quotaValue 0 is QUOTA_EXHAUSTED");

    // Negative guards: transient RPM / per-minute 429 MUST stay retryable
    const auto rpm_details = google::protocol::decode_status_error(
        429, R"({"error":{"code":429,"status":"RESOURCE_EXHAUSTED","message":"Quota exceeded for requests per minute.","details":[
            {"@type":"type.googleapis.com/google.rpc.QuotaFailure","violations":[
                {"quotaId":"GenerateRequestsPerMinutePerProjectPerModel","quotaValue":"60"}]},
            {"@type":"type.googleapis.com/google.rpc.RetryInfo","retryDelay":"2.5s"}]}})");
    require(rpm_details.code == ErrorCode::NONE && rpm_details.retryable() && rpm_details.retry_after == std::chrono::milliseconds(2500),
            "Google PerMinute QuotaFailure stays retryable with parsed RetryInfo");

    const auto rpm_text = google_decision::protocol::decode_status_error(
        429,
        R"json({"error":{"code":429,"status":"RESOURCE_EXHAUSTED","message":"Daily limit check: RPM exceeded (requests per minute)"}})json");
    require(rpm_text.code == ErrorCode::NONE && rpm_text.retryable(), "negative guard keeps RPM 429 retryable");

    const auto dec_cap = google_decision::protocol::decode_status_error(
        429, R"({"error":{"code":429,"status":"RESOURCE_EXHAUSTED","message":"Project exceeded its spending cap for this month"}})");
    require(dec_cap.code == ErrorCode::QUOTA_EXHAUSTED && !dec_cap.retryable(), "Google Decisions spending cap is QUOTA_EXHAUSTED");

    // Anthropic / OpenCode HTTP status + SSE error events
    const auto anth_402 = anthropic::protocol::decode_status_error(
        402, R"({"type":"error","error":{"type":"api_error","message":"Payment required"}})", "req-402");
    require(anth_402.code == ErrorCode::QUOTA_EXHAUSTED && !anth_402.retryable(), "HTTP 402 classified as QUOTA_EXHAUSTED");

    const auto anth_balance = anthropic::protocol::decode_status_error(
        429, R"({"type":"error","error":{"type":"rate_limit_error","message":"Insufficient balance in account"}})", "req-bal");
    require(anth_balance.code == ErrorCode::QUOTA_EXHAUSTED && !anth_balance.retryable(),
            "Anthropic insufficient balance 429 non-retryable");

    const auto anth_rpm = anthropic::protocol::decode_status_error(
        429, R"({"type":"error","error":{"type":"rate_limit_error","message":"Rate limit exceeded, please retry later"}})", "req-rpm");
    require(anth_rpm.code == ErrorCode::NONE && anth_rpm.retryable(), "Anthropic generic 429 stays retryable");

    auto sse_cap = Error::api("rate_limit_error", "Monthly spending limit reached", "req-sse", true);
    provider::detail::classify_quota_error(sse_cap);
    require(sse_cap.code == ErrorCode::QUOTA_EXHAUSTED && !sse_cap.retryable(), "SSE rate_limit_error spending cap becomes non-retryable");

    auto sse_rpm = Error::api("rate_limit_error", "Requests per minute exceeded", "req-sse2", true);
    provider::detail::classify_quota_error(sse_rpm);
    require(sse_rpm.code == ErrorCode::NONE && sse_rpm.retryable(), "SSE RPM rate_limit_error stays retryable");
}

lighter::Task<> test_quota_no_retry() {
    usize attempts = 0;
    std::vector<std::chrono::milliseconds> sleeps;
    auto quota_err = Error::http_status(429, "RESOURCE_EXHAUSTED", "spending cap exceeded", "");
    quota_err.code = ErrorCode::QUOTA_EXHAUSTED;
    const provider::detail::CompletionAttempts calls{
        .stream = [&](const std::string &, const provider::StreamCallbacks &,
                      bool &) -> lighter::Task<provider::ProviderCallCompletion, Error> {
            ++attempts;
            co_await lighter::fail(quota_err);
        },
        .sleep = [&](std::chrono::milliseconds delay) -> lighter::Task<> {
            sleeps.push_back(delay);
            co_return;
        },
    };
    const auto done = co_await provider::detail::complete_with_retry(calls, "{}", {}, 2, std::chrono::milliseconds(500));
    require(done.has_error() && done.error().code == ErrorCode::QUOTA_EXHAUSTED && attempts == 1 && sleeps.empty(),
            "QUOTA_EXHAUSTED fails immediately without retries or sleeps");
}

void test_fallback_breaker() {
    i64 clock = 1000;
    provider::FallbackBreaker breaker(2, [&] { return clock; });

    // Request-intrinsic errors (400 / 422 / CONTEXT_EXHAUSTED / INVALID_REQUEST) never cool down a link.
    auto ctx_err = Error::http_status(400, "INVALID_ARGUMENT", "too long", "");
    ctx_err.code = ErrorCode::CONTEXT_EXHAUSTED;
    require(breaker.record_failure(0, ctx_err) == 0 && breaker.down_until(0) == 0, "CONTEXT_EXHAUSTED does not cool down");
    const auto invalid_req = Error::protocol("Google request must end with a user turn", ErrorCode::INVALID_REQUEST);
    require(breaker.record_failure(0, invalid_req) == 0 && breaker.record_failure(0, invalid_req) == 0 && breaker.down_until(0) == 0,
            "local INVALID_REQUEST encode error never cools down a link");
    require(breaker.record_failure(0, Error::http_status(400, "invalid_request", "bad", "")) == 0 && breaker.down_until(0) == 0,
            "HTTP 400 does not cool down");
    require(breaker.record_failure(0, Error::http_status(422, "unprocessable", "bad", "")) == 0 && breaker.down_until(0) == 0,
            "HTTP 422 does not cool down");

    // Malformed upstream responses (PROTOCOL with ErrorCode::NONE) still cool down after 2 consecutive failures.
    const auto bad_resp = Error::protocol("Google response has no candidates");
    require(breaker.record_failure(1, bad_resp) == 0 && breaker.record_failure(1, bad_resp) == 120 && breaker.down_until(1) == 1120,
            "malformed upstream protocol error still cools down after 2 failures");
    breaker.record_success(1);

    // Soft 5xx/timeout: 2 consecutive failures -> 120s -> 300s -> 600s.
    const auto timeout_err = Error::api("timeout", "exceeded 30s deadline", "", true);
    require(breaker.record_failure(0, timeout_err) == 0 && breaker.down_until(0) == 0, "first soft failure does not rest");
    require(breaker.record_failure(0, timeout_err) == 120 && breaker.down_until(0) == 1120, "second soft failure rests 120s");
    require(breaker.select(2).candidates == std::vector<usize>{1}, "resting link 0 skipped");

    // Half-open ProbeGuard isolates concurrent callers while link 0 is probing.
    clock = 1120;
    require(breaker.select(2).candidates == std::vector<usize>({0, 1}), "expired link 0 becomes ready");
    {
        auto guard = breaker.begin_attempt(0);
        require(breaker.select(2).candidates == std::vector<usize>{1}, "concurrent caller skips probing link 0");
    }
    require(breaker.select(2).candidates == std::vector<usize>({0, 1}), "dropped ProbeGuard releases half-open slot");

    // Failed probe escalates immediately (1 failure is enough after rest): 300s -> 600s.
    require(breaker.record_failure(0, timeout_err) == 300 && breaker.down_until(0) == 1420, "failed probe escalates to 300s");
    clock = 1420;
    require(breaker.record_failure(0, timeout_err) == 600 && breaker.down_until(0) == 2020, "next failed probe escalates to 600s");
    breaker.record_success(0);
    require(breaker.down_until(0) == 0, "success clears cooldown");

    // Transient 429: 1 failure -> 60s -> 300s, honoring longer Retry-After clamped to 3600s.
    require(breaker.record_failure(0, Error::http_status(429, "rate_limit_error", "slow down", "")) == 60,
            "transient 429 rests 60s immediately");
    clock += 60;
    require(breaker.record_failure(0, Error::http_status(429, "rate_limit_error", "slow down", "", std::chrono::seconds(900))) == 900,
            "longer Retry-After overrides tier");
    breaker.record_success(0);

    // QUOTA_EXHAUSTED: immediate hard_down 1800s -> 3600s; both hard_down -> fail fast until expiry, then probe.
    auto quota_err = Error::http_status(429, "RESOURCE_EXHAUSTED", "monthly spending cap", "");
    quota_err.code = ErrorCode::QUOTA_EXHAUSTED;
    require(breaker.record_failure(0, quota_err) == 1800, "QUOTA_EXHAUSTED rests 1800s");
    require(breaker.record_failure(1, quota_err) == 1800, "link 1 QUOTA_EXHAUSTED rests 1800s");
    clock += 60; // > 30s, but both links are hard_down -> must still fail fast!
    const auto all_hard = breaker.select(2);
    require(all_hard.candidates.empty() && all_hard.retry_in_seconds > 1700, "all hard_down fails fast with 0 early probes");
    clock += 1740; // now >= down_until (1800s elapsed) -> normal half-open recovery probe!
    require(breaker.select(2).candidates == std::vector<usize>({0, 1}), "hard_down links probe normally once expired");
    breaker.record_success(0);
    breaker.record_success(1);

    // All links soft-down -> fail fast immediately, then 1 earliest-expiry probe after 30s.
    require(breaker.record_failure(0, Error::http_status(429, "rate_limit_error", "rpm", "")) == 60, "link 0 soft 60s");
    require(breaker.record_failure(1, timeout_err) == 0 && breaker.record_failure(1, timeout_err) == 120, "link 1 soft 120s");
    require(breaker.select(2).candidates.empty(), "immediate call after all soft-down fails fast");
    clock += 30;
    require(breaker.select(2).candidates == std::vector<usize>{0}, "after 30s, probes single earliest-expiring soft link");
    require(breaker.select(2).candidates.empty(), "subsequent call within 30s fails fast again");
}

lighter::Task<> test_chain_cooldown_and_shared_decision() {
    i64 clock = 5000;
    auto shared = std::make_shared<provider::FallbackBreaker::State>();

    // Two DecisionChains sharing breaker state (as responder.decision and learner.decision do).
    auto dead_key = std::make_shared<test::FakeDecisionClient::State>();
    dead_key->failure = Error::http_status(429, "RESOURCE_EXHAUSTED", "spending cap exceeded", "");
    dead_key->failure.code = ErrorCode::QUOTA_EXHAUSTED;
    auto backup = std::make_shared<test::FakeDecisionClient::State>();
    backup->answer = [](const provider::DecisionRequest &) {
        return provider::DecisionResult{
            .answers = {{"q", {.kind = provider::DecisionQuestionKind::NOUL, .probability = 0.7, .confidence = 0.7}}},
            .model = "opencode:gemini-decision-1",
        };
    };

    auto make_links = [&] {
        std::vector<provider::DecisionLink> links;
        links.push_back({"google:key2", test::fake_decision_client(dead_key)});
        links.push_back({"opencode", test::fake_decision_client(backup)});
        return links;
    };
    auto learner_chain = provider::make_decision_chain(make_links(), {}, [&] { return clock; }, shared);
    auto gate_chain = provider::make_decision_chain(make_links(), {}, [&] { return clock; }, shared);

    provider::DecisionRequest req{
        .input = {provider::DecisionTextPart{.text = "hi"}},
        .questions = {{"q", {.kind = provider::DecisionQuestionKind::NOUL, .instructions = "ok?"}}},
    };
    const auto r1 = co_await learner_chain->decide(req);
    require(r1.has_value() && dead_key->requests.size() == 1 && backup->requests.size() == 1,
            "learner chain hits dead key once then fails over");
    const auto r2 = co_await gate_chain->decide(req);
    require(r2.has_value() && dead_key->requests.size() == 1 && backup->requests.size() == 2,
            "gate chain skips dead key immediately via shared breaker state");

    // When backup also hits QUOTA_EXHAUSTED, chain fails fast with non-retryable cooldown error.
    backup->answer = nullptr;
    backup->failure = dead_key->failure;
    const auto r3 = co_await gate_chain->decide(req);
    require(r3.has_error() && backup->requests.size() == 3, "backup tried once and enters hard cooldown");
    const auto r4 = co_await gate_chain->decide(req);
    require(r4.has_error() && r4.error().api_type == "cooldown" && !r4.error().retryable() && backup->requests.size() == 3,
            "all hard-down decision chain fails fast with cooldown error");

    // Helper Chain skips cooled-down link on subsequent calls.
    auto p1 = std::make_shared<test::FakeProvider::State>();
    p1->failure = dead_key->failure;
    auto p2 = std::make_shared<test::FakeProvider::State>();
    p2->answer = [](const auto &, const auto &) { return std::optional(std::vector{test::text_answer("ok")}); };
    std::vector<provider::Link> plinks;
    plinks.push_back({"primary", test::fake_provider(p1)});
    plinks.push_back({"backup", test::fake_provider(p2)});
    auto chain = provider::make_chain(std::move(plinks), {}, [&] { return clock; });
    provider::History history;
    provider::append_user(history, "hi");
    require((co_await chain->complete(history, {}, {}, {})).has_value() && p1->requests.size() == 1 && p2->requests.size() == 1,
            "chain trips link 0 on QUOTA_EXHAUSTED");
    require((co_await chain->complete(history, {}, {}, {})).has_value() && p1->requests.size() == 1 && p2->requests.size() == 2,
            "chain skips resting link 0 directly");
}

struct CapturedHttp {
    std::string head;
    glz::generic body;
};

lighter::Task<std::vector<CapturedHttp>> serve_http_sequence(lighter::Tcp::Acceptor &listener,
                                                             std::vector<std::pair<int, std::string>> responses) {
    std::vector<CapturedHttp> captured;
    captured.reserve(responses.size());
    for (const auto &[status, payload] : responses) {
        auto accepted = co_await lighter::with_timeout(listener.accept(), std::chrono::seconds(5));
        require(accepted.has_value(), "accept factory test HTTP request");
        auto conn = *std::move(accepted);
        std::string raw;
        while (!raw.contains("\r\n\r\n")) {
            auto chunk = co_await conn.read();
            require(chunk.has_value() && !chunk->empty(), "read HTTP headers");
            raw += *chunk;
        }
        const auto head_end = raw.find("\r\n\r\n");
        const auto head = raw.substr(0, head_end);
        std::string lower_head = head;
        for (char &c : lower_head) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        const auto len_pos = lower_head.find("content-length:");
        require(len_pos != std::string::npos, "HTTP Content-Length header");
        usize pos = len_pos + 15;
        while (pos < lower_head.size() && lower_head[pos] == ' ') ++pos;
        const usize content_length = std::stoull(lower_head.substr(pos));
        while (raw.size() < head_end + 4 + content_length) {
            auto chunk = co_await conn.read();
            require(chunk.has_value() && !chunk->empty(), "read HTTP body");
            raw += *chunk;
        }
        glz::generic json;
        require(!glz::read_json(json, raw.substr(head_end + 4, content_length)), "parse factory request JSON");
        captured.push_back({.head = std::move(lower_head), .body = std::move(json)});

        const bool sse = status == 200 && payload.starts_with("event:");
        const std::string reply = "HTTP/1.1 " + std::to_string(status) + (status == 200 ? " OK" : " Forbidden") +
                                  "\r\nContent-Type: " + (sse ? "text/event-stream" : "application/json") +
                                  "\r\nContent-Length: " + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload;
        auto written = co_await conn.write(std::span<const char>(reply.data(), reply.size()));
        require(static_cast<bool>(written), "write HTTP reply");
    }
    co_return captured;
}

std::string minimal_anthropic_sse() {
    return "event: message_start\ndata: "
           "{\"type\":\"message_start\",\"message\":{\"id\":\"m1\",\"model\":\"m\",\"usage\":{\"input_tokens\":1}}}\n\n"
           "event: content_block_start\ndata: "
           "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
           "event: content_block_delta\ndata: "
           "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"ok\"}}\n\n"
           "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
           "event: message_delta\ndata: "
           "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":1}}\n\n"
           "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
}

lighter::Task<std::optional<provider::ProviderCallCompletion>> complete_settled(provider::Provider &provider,
                                                                                const provider::History &history) {
    auto outcome = co_await provider->complete(history, {}, {}, {});
    if (outcome.has_error()) co_return std::nullopt;
    co_return *std::move(outcome);
}

lighter::Task<bool> complete_both(provider::Provider &first, provider::Provider &second, const provider::History &history) {
    auto r1 = co_await first->complete(history, {}, {}, {});
    auto r2 = co_await second->complete(history, {}, {}, {});
    co_return r1.has_value() && r2.has_value();
}

/// Deterministic loopback tests for replay.cpp factories: vendor-prefixed Claude
/// prompt caching, cache=false on one-shot helpers/searcher, chat_bearer
/// inheritance, vision=false stripping in summarizer, excluding text-only
/// helper_fallbacks from make_vision, and chat_media_resolution / chat_vision.
lighter::Task<> test_provider_factories() {
    auto listener = lighter::Tcp::listen("127.0.0.1", 0, {}, lighter::EventLoop::current());
    require(listener.has_value(), "factory test listener");
    auto port = lighter::Tcp::local_port(*listener);
    require(port.has_value(), "factory test port");
    const std::string base = "http://127.0.0.1:" + std::to_string(*port);

    provider::History text_history;
    provider::append_system(text_history, "SYS");
    provider::append_user(text_history, "hello");

    provider::History image_history;
    provider::append_system(image_history, "SYS");
    image_history.push_back(
        {.role = provider::Role::USER,
         .parts = {provider::TextPart{.text = "see:"}, provider::ImagePart{.media_type = "image/png", .data = "AAAA"}}});

    const std::string err403 = R"({"type":"error","error":{"type":"permission_error","message":"denied"}})";
    const std::string sse_ok = minimal_anthropic_sse();

    // 1. make_chat: vendor-prefixed Claude enables prompt_cache, and chat_bearer follows chat_api_key.
    {
        ModelConfig cfg{
            .bearer = false,
            .base_url = base,
            .provider = "anthropic",
            .api_key = "base-key",
            .model = "anthropic/claude-sonnet-4-5",
            .chat_api_key = "chat-token",
            .chat_bearer = true,
        };
        auto chat = make_chat(cfg);
        auto [server_res, call_res] =
            co_await lighter::when_all(serve_http_sequence(*listener, {{200, sse_ok}}), complete_settled(chat, text_history));
        require(!server_res.empty() && call_res.has_value(), "make_chat call succeeds");
        const auto &req = server_res.front();
        require(req.head.contains("authorization: bearer chat-token") && !req.head.contains("x-api-key"),
                "make_chat honors chat_bearer when chat_api_key is set: " + req.head);
        require(cached(req.body) && field(req.body, "system")->is_array(),
                "make_chat enables prompt_cache for vendor-prefixed anthropic/claude-*");
    }

    // 2. make_learner & make_searcher: one-shot Claude calls must NOT set prompt_cache.
    {
        Config cfg;
        cfg.model.provider = "anthropic";
        cfg.model.base_url = base;
        cfg.model.api_key = "k";
        cfg.model.model = "anthropic/claude-sonnet-4-5";
        cfg.model.helper_fallbacks.push_back({.model = "us.anthropic.claude-3-7-sonnet", .provider = "anthropic"});
        cfg.search.hosted.model = "claude-sonnet-4-5";
        auto learner = make_learner(cfg.model);
        auto searcher = make_searcher(cfg);
        auto [server_res, call_res] = co_await lighter::when_all(
            serve_http_sequence(*listener, {{403, err403}, {200, sse_ok}, {200, sse_ok}}), complete_both(learner, searcher, text_history));
        require(server_res.size() == 3 && call_res, "learner fallback and searcher succeed");
        for (const auto &req : server_res) {
            require(!cached(req.body) && field(req.body, "system")->is_string(),
                    "one-shot helper primary, helper fallback, and searcher disable prompt_cache");
        }
    }

    // 3. make_vision excludes vision=false helper_fallbacks and preserves raw ImagePart on vision backup.
    {
        ModelConfig cfg{
            .base_url = base,
            .provider = "anthropic",
            .api_key = "k",
            .model = "primary-model",
            .vision_model = "primary-vision",
        };
        cfg.helper_fallbacks.push_back({.model = "deepseek-flash", .provider = "anthropic", .vision = false});
        cfg.helper_fallbacks.push_back({.model = "backup-vision", .provider = "anthropic", .vision = true});
        auto vision = make_vision(cfg);
        auto [server_res, call_res] = co_await lighter::when_all(serve_http_sequence(*listener, {{403, err403}, {200, sse_ok}}),
                                                                 complete_settled(vision, image_history));
        require(call_res.has_value() && server_res.size() == 2,
                "make_vision tries primary then skips text-only fallback directly to vision backup");
        require(field(server_res[0].body, "model")->get_string() == "primary-vision" &&
                    field(server_res[1].body, "model")->get_string() == "backup-vision",
                "deepseek-flash (vision=false) excluded from make_vision chain");
        const auto &backup_blocks = field(field(server_res[1].body, "messages")->get_array()[0], "content")->get_array();
        require(backup_blocks.size() == 2 && field(backup_blocks[1], "type")->get_string() == "image",
                "make_vision backup receives raw image block intact");
    }

    // 4. make_summarizer DOES fail over to vision=false helper_fallback and substitutes placeholder text.
    {
        ModelConfig cfg{
            .base_url = base,
            .provider = "anthropic",
            .api_key = "k",
            .model = "primary-helper",
        };
        cfg.helper_fallbacks.push_back({.model = "deepseek-flash", .provider = "anthropic", .vision = false});
        auto summarizer = make_summarizer(cfg);
        auto [server_res, call_res] = co_await lighter::when_all(serve_http_sequence(*listener, {{403, err403}, {200, sse_ok}}),
                                                                 complete_settled(summarizer, image_history));
        require(call_res.has_value() && server_res.size() == 2, "make_summarizer fails over to text-only deepseek-flash");
        require(field(server_res[1].body, "model")->get_string() == "deepseek-flash", "fallback model is deepseek-flash");
        const auto &fb_blocks = field(field(server_res[1].body, "messages")->get_array()[0], "content")->get_array();
        require(fb_blocks.size() == 2 && field(fb_blocks[1], "type")->get_string() == "text" &&
                    field(fb_blocks[1], "text")->get_string() == provider::k_vision_omitted_placeholder,
                "summarizer text-only fallback strips ImagePart cleanly");
    }

    // 5. make_chat (Google): chat_media_resolution overrides media_resolution and chat_vision overrides vision.
    {
        ModelConfig cfg{
            .base_url = base,
            .provider = "google",
            .api_key = "gkey",
            .model = "gemini-4-neon",
            .media_resolution = "high",
            .vision = true,
            .chat_media_resolution = "medium",
            .chat_vision = false,
        };
        const std::string google_ok =
            R"({"candidates":[{"finishReason":"STOP","content":{"parts":[{"text":"ok"}]}}],"usageMetadata":{"promptTokenCount":50,"cachedContentTokenCount":40,"candidatesTokenCount":5,"totalTokenCount":55}})";
        auto chat = make_chat(cfg);
        auto [server_res, call_res] =
            co_await lighter::when_all(serve_http_sequence(*listener, {{200, google_ok}}), complete_settled(chat, image_history));
        require(!server_res.empty() && call_res.has_value(), "make_chat google call succeeds");
        const auto &req = server_res.front();
        require(field(*field(req.body, "generationConfig"), "mediaResolution")->get_string() == "MEDIA_RESOLUTION_MEDIUM",
                "chat_media_resolution overrides media_resolution");
        const auto &parts = field(field(req.body, "contents")->get_array()[0], "parts")->get_array();
        require(parts.size() == 2 && !field(parts[1], "inlineData") &&
                    field(parts[1], "text")->get_string() == provider::k_vision_omitted_placeholder,
                "chat_vision=false overrides model.vision=true");
        require(call_res->usage.input_tokens == 10 && call_res->usage.cache_read_tokens == 40,
                "Google live response normalizes input_tokens to uncached prompt tokens");
    }
}

} // namespace

int main() {
    try {
        test_system_cache();
        test_part_cache();
        test_vision_stripping();
        test_opencode();
        test_google();
        test_google_decision();
        test_quota_classification();
        test_fallback_breaker();
        lighter::EventLoop loop;
        auto task = test_retry_after();
        loop.schedule(task);
        auto no_retry = test_quota_no_retry();
        loop.schedule(no_retry);
        auto chain = test_chain();
        loop.schedule(chain);
        auto recorded = test_decide_recorded();
        loop.schedule(recorded);
        auto decision_chain = test_decision_chain();
        loop.schedule(decision_chain);
        auto cooldown_chains = test_chain_cooldown_and_shared_decision();
        loop.schedule(cooldown_chains);
        auto factories = test_provider_factories();
        loop.schedule(factories);
        loop.run();
        std::ignore = task.value();
        std::ignore = no_retry.value();
        std::ignore = chain.value();
        std::ignore = recorded.value();
        std::ignore = decision_chain.value();
        std::ignore = cooldown_chains.value();
        std::ignore = factories.value();
        return 0;
    } catch (const std::exception &e) {
        std::fputs(e.what(), stderr);
        std::fputc('\n', stderr);
        return 1;
    }
}
