#include "google.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <map>
#include <utility>

#include <lighter/async/io/watcher.h>

#include <lilia/provider/detail/completion_retry.h>
#include <lilia/provider/detail/error_classify.h>
#include <lilia/provider/detail/google_protocol.h>

namespace lilia::google {
namespace {
using Json = glz::generic;
using Object = Json::object_t;
using Array = Json::array_t;

const Json *field(const Json &value, std::string_view key) {
    if (!value.is_object()) return nullptr;
    const auto &object = value.get_object();
    auto it = object.find(key);
    return it == object.end() ? nullptr : &it->second;
}
std::string text(const Json &value, std::string_view key) {
    auto item = field(value, key);
    return item && item->is_string() ? item->get_string() : std::string();
}
Result<Json> parse(std::string_view body) {
    Json value;
    if (glz::read<glz::opts{.null_terminated = false}>(value, body))
        return lighter::outcome_error(Error::protocol("invalid Google JSON response"));
    return value;
}

// Note: Gemini 4 generation models (e.g. gemini-4-neon) reject thinkingLevel
// "MINIMAL" with HTTP 400 (LOW is the minimum valid level), and thinkingLevel
// partitions Gemini 4's implicit prefix cache (switching levels across turns
// causes a full cache miss). Keep a fixed thinkingLevel per endpoint on Gen 4.
Result<Json> thinking_config(const ClientOptions &options) {
    Json config = *options.thinking;
    if (!config.is_object()) return lighter::outcome_error(Error::config("Google thinkingConfig must be an object"));
    auto model = std::string_view(options.model);
    model = model.substr(model.find_last_of('/') + 1);
    int generation = 0;
    if (model.starts_with("gemini-")) {
        model.remove_prefix(7);
        std::from_chars(model.data(), model.data() + model.size(), generation);
    }
    auto level = text(config, "thinkingLevel");
    for (auto &c : level)
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
    if (field(config, "thinkingLevel") && level != "MINIMAL" && level != "LOW" && level != "MEDIUM" && level != "HIGH")
        return lighter::outcome_error(Error::config("Google thinkingLevel must be MINIMAL, LOW, MEDIUM or HIGH"));
    if (generation >= 3) {
        const auto *budget = field(config, "thinkingBudget");
        const bool disable_requested = budget && budget->is_number() && budget->get_number() == 0;
        config.get_object().erase("thinkingBudget");
        if (!level.empty())
            config["thinkingLevel"] = level;
        else if (disable_requested)
            config["thinkingLevel"] = "LOW";
    } else {
        config.get_object().erase("thinkingLevel");
        if (!level.empty() && !field(config, "thinkingBudget"))
            config["thinkingBudget"] = level == "MINIMAL" ? 0 : level == "LOW" ? 1024 : level == "MEDIUM" ? 8192 : 24576;
    }
    return config;
}
} // namespace

std::optional<std::string> normalize_media_resolution(std::string_view value) {
    std::string upper(value);
    for (char &c : upper) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    if (upper == "LOW" || upper == "MEDIA_RESOLUTION_LOW") return "MEDIA_RESOLUTION_LOW";
    if (upper == "MEDIUM" || upper == "MEDIA_RESOLUTION_MEDIUM") return "MEDIA_RESOLUTION_MEDIUM";
    if (upper == "HIGH" || upper == "MEDIA_RESOLUTION_HIGH") return "MEDIA_RESOLUTION_HIGH";
    return std::nullopt;
}

namespace protocol {
std::string request_url(const ClientOptions &options) {
    std::string root = options.base_url;
    while (root.ends_with('/')) root.pop_back();
    const bool vertex = options.kind == "google-vertex";
    const auto authority = root.find("://");
    const auto path = root.find('/', authority == std::string::npos ? 0 : authority + 3);
    if (path == std::string::npos) root += vertex ? "/v1" : "/v1beta";
    std::string model = options.model;
    if (vertex && !model.starts_with("projects/") && !model.starts_with("publishers/")) model = "publishers/google/models/" + model;
    if (!vertex && !model.starts_with("models/")) model = "models/" + model;
    return root + "/" + model + ":generateContent";
}

Result<std::string> encode_complete_request(const provider::History &history, const std::vector<provider::ToolDefinition> &tools,
                                            const ClientOptions &options) {
    Json request = Object{};
    Array system, contents;
    std::map<std::string, std::string> names;
    // Opaque parts carry the original signed wire part. The following neutral
    // call/text remains available to other providers but must not be sent twice.
    bool signed_part = false;
    for (const auto &item : history) {
        if (item.role != provider::Role::ASSISTANT) signed_part = false;
        const bool instruction = provider::is_instruction(item.role);
        if (instruction && !contents.empty())
            return lighter::outcome_error(Error::protocol("instructions must precede conversation messages", ErrorCode::INVALID_REQUEST));
        bool has_outcome = false;
        Array parts;
        for (const auto &part : item.parts) {
            if (instruction && !std::holds_alternative<provider::TextPart>(part))
                return lighter::outcome_error(Error::protocol("instruction messages may contain only text", ErrorCode::INVALID_REQUEST));
            if (const auto *opaque = std::get_if<provider::OpaquePart>(&part)) {
                if (opaque->provider_tag == "google") {
                    auto wire = parse(opaque->payload);
                    if (!wire) return lighter::outcome_error(std::move(wire).error());
                    const auto thought = field(*wire, "thought");
                    const bool is_thought = thought && thought->is_boolean() && thought->get_boolean();
                    signed_part = field(*wire, "functionCall") || (field(*wire, "text") && !is_thought);
                    if (const auto t = field(*wire, "text"); t && t->is_string() && t->get_string().empty()) continue;
                    parts.push_back(*std::move(wire));
                }
            } else if (const auto *t = std::get_if<provider::TextPart>(&part)) {
                if (signed_part) {
                    signed_part = false;
                    continue;
                }
                if (t->text.empty()) continue;
                std::string prompt = t->text;
                if (instruction) {
                    prompt = (system.empty() ? "Instruction hierarchy: SYSTEM instructions take precedence over DEVELOPER instructions.\n" :
                                               "") +
                             std::string(item.role == provider::Role::SYSTEM ? "\n[SYSTEM]\n" : "\n[DEVELOPER]\n") + prompt;
                }
                parts.push_back(Object{{"text", std::move(prompt)}});
            } else if (const auto *call = std::get_if<provider::ToolCall>(&part)) {
                names[call->id] = call->name;
                if (signed_part) {
                    signed_part = false;
                    continue;
                }
                // A call Gemini did not sign (another provider's turn, or one stored
                // without its wire part) is rejected by Gemini 3 and later unless it
                // carries the documented placeholder signature.
                parts.push_back(Object{{"functionCall", Object{{"name", call->name}, {"args", call->input}}},
                                       {"thoughtSignature", "skip_thought_signature_validator"}});
            } else if (const auto *result = std::get_if<ToolOutcome>(&part)) {
                has_outcome = true;
                const auto it = names.find(result->call_id);
                if (it == names.end())
                    return lighter::outcome_error(Error::protocol("Google tool result has no matching call", ErrorCode::INVALID_REQUEST));
                parts.push_back(
                    Object{{"functionResponse", Object{{"name", it->second},
                                                       {"response", Object{{tool_outcome_is_error(result->kind) ? "error" : "output",
                                                                            render_tool_outcome(*result)}}}}}});
            } else if (const auto *image = std::get_if<provider::ImagePart>(&part)) {
                if (options.vision) {
                    Object inline_part{{"inlineData", Object{{"mimeType", image->media_type}, {"data", image->data}}}};
                    if (image->media_resolution) {
                        auto resolution = normalize_media_resolution(*image->media_resolution);
                        if (!resolution) return lighter::outcome_error(Error::config("Google mediaResolution must be low, medium or high"));
                        inline_part["mediaResolution"] = Object{{"level", *std::move(resolution)}};
                    }
                    parts.push_back(std::move(inline_part));
                } else {
                    parts.push_back(Object{{"text", std::string(provider::k_vision_omitted_placeholder)}});
                }
            }
        }
        if (provider::is_instruction(item.role)) {
            for (auto &part : parts) system.push_back(std::move(part));
        } else if (!parts.empty()) {
            const std::string role = !has_outcome && item.role == provider::Role::ASSISTANT ? "model" : "user";
            if (!contents.empty() && text(contents.back(), "role") == role) {
                auto &tail = contents.back()["parts"].get_array();
                for (auto &part : parts) tail.push_back(std::move(part));
            } else
                contents.push_back(Object{{"role", role}, {"parts", std::move(parts)}});
        }
    }
    if (contents.empty())
        return lighter::outcome_error(Error::protocol("Google request has no conversation contents", ErrorCode::INVALID_REQUEST));
    if (text(contents.front(), "role") != "user")
        return lighter::outcome_error(Error::protocol("Google request must start with a user turn", ErrorCode::INVALID_REQUEST));
    if (text(contents.back(), "role") != "user")
        return lighter::outcome_error(Error::protocol("Google request must end with a user turn", ErrorCode::INVALID_REQUEST));
    if (!system.empty()) request["systemInstruction"] = Object{{"parts", std::move(system)}};
    request["contents"] = std::move(contents);
    Json config = Object{{"maxOutputTokens", options.max_tokens}};
    if (options.kind == "google" && options.service_tier) request["serviceTier"] = *options.service_tier;
    if (options.thinking) {
        auto thinking = thinking_config(options);
        if (!thinking) return lighter::outcome_error(std::move(thinking).error());
        if (!thinking->get_object().empty()) config["thinkingConfig"] = *std::move(thinking);
    }
    if (options.media_resolution) {
        auto resolution = normalize_media_resolution(*options.media_resolution);
        if (!resolution) return lighter::outcome_error(Error::config("Google mediaResolution must be low, medium or high"));
        config["mediaResolution"] = *std::move(resolution);
    }
    request["generationConfig"] = std::move(config);
    Array declarations;
    for (const auto &tool : tools) {
        if (tool.kind != provider::ToolKind::FUNCTION)
            return lighter::outcome_error(Error::config("Google client requires function tools"));
        Json schema;
        if (tool.raw_schema)
            schema = *tool.raw_schema;
        else {
            auto encoded = glz::write_json(tool.input_schema);
            if (!encoded || glz::read_json(schema, *encoded))
                return lighter::outcome_error(Error::protocol("cannot encode Google tool schema"));
        }
        // Gemini's Schema subset does not accept additionalProperties.
        if (schema.is_object()) schema.get_object().erase("additionalProperties");
        declarations.push_back(Object{{"name", tool.name}, {"description", tool.description}, {"parameters", std::move(schema)}});
    }
    if (!declarations.empty()) {
        request["tools"] = Array{Object{{"functionDeclarations", std::move(declarations)}}};
        if (options.require_tool) request["toolConfig"] = Object{{"functionCallingConfig", Object{{"mode", "ANY"}}}};
    }
    auto encoded = glz::write_json(request);
    if (!encoded) return lighter::outcome_error(Error::protocol("cannot encode Google request"));
    return *std::move(encoded);
}

Error decode_status_error(int status, std::string_view body, std::string request_id, std::optional<std::chrono::milliseconds> retry_after) {
    std::string type, detail = "Google request failed";
    auto value = parse(body);
    const Json *error_object = value ? field(*value, "error") : nullptr;
    if (error_object) {
        type = text(*error_object, "status");
        detail = text(*error_object, "message");
        if (status == 0) {
            if (auto code = field(*error_object, "code"); code && code->is_number()) status = static_cast<int>(code->get_number());
        }
    }
    auto error = Error::http_status(status, std::move(type), std::move(detail), std::move(request_id), retry_after);
    if (status == 400 && error.api_type == "INVALID_ARGUMENT" && error.detail.contains("The input token count") &&
        error.detail.contains("exceeds"))
        error.code = ErrorCode::CONTEXT_EXHAUSTED;
    if (error_object) provider::detail::apply_google_error_details(*error_object, error);
    provider::detail::classify_quota_error(error);
    return error;
}

Result<provider::ProviderCallCompletion> decode_response(std::string_view body, const provider::StreamCallbacks &callbacks,
                                                         std::string_view model) {
    auto value = parse(body);
    if (!value) return lighter::outcome_error(std::move(value).error());
    if (field(*value, "error")) return lighter::outcome_error(decode_status_error(0, body));
    provider::ProviderCallCompletion done{.model = std::string(model)};
    done.request_id = text(*value, "responseId");
    if (auto version = text(*value, "modelVersion"); !version.empty()) done.model = std::move(version);
    if (auto usage = field(*value, "usageMetadata")) {
        const auto count = [&](std::string_view key) -> u64 {
            const auto n = field(*usage, key);
            return n && n->is_number() && n->get_number() >= 0 ? static_cast<u64>(n->get_number()) : 0;
        };
        const u64 prompt_tokens = count("promptTokenCount");
        const u64 cached_tokens = std::min(count("cachedContentTokenCount"), prompt_tokens);
        done.usage.input_tokens = prompt_tokens - cached_tokens;
        done.usage.total_tokens = count("totalTokenCount");
        done.usage.output_tokens = count("candidatesTokenCount") + count("thoughtsTokenCount");
        done.usage.cache_read_tokens = cached_tokens;
    }
    const auto candidates = field(*value, "candidates");
    if (!candidates || !candidates->is_array() || candidates->get_array().empty()) {
        if (const auto feedback = field(*value, "promptFeedback"); feedback && !text(*feedback, "blockReason").empty()) {
            done.stop = provider::StopKind::REFUSED;
            done.stop_detail = text(*feedback, "blockReason");
            return done;
        }
        return lighter::outcome_error(Error::protocol("Google response has no candidates"));
    }
    const auto &candidate = candidates->get_array().front();
    done.stop_detail = text(candidate, "finishReason");
    if (done.stop_detail == "STOP")
        done.stop = provider::StopKind::DONE;
    else if (done.stop_detail == "MAX_TOKENS")
        done.stop = provider::StopKind::TRUNCATED;
    else if (done.stop_detail == "SAFETY" || done.stop_detail == "RECITATION" || done.stop_detail == "BLOCKLIST" ||
             done.stop_detail == "PROHIBITED_CONTENT")
        done.stop = provider::StopKind::REFUSED;
    const auto content = field(candidate, "content");
    const auto parts = content ? field(*content, "parts") : nullptr;
    std::vector<provider::OutputItem> items;
    bool has_calls = false;
    if (parts && parts->is_array()) {
        static std::atomic<u64> next_response{0};
        const auto prefix = "google-" + std::to_string(next_response.fetch_add(1, std::memory_order_relaxed)) + "-";
        usize index = 0;
        for (const auto &part : parts->get_array()) {
            const std::string id = prefix + std::to_string(index++);
            const bool thought = field(part, "thought") && field(part, "thought")->is_boolean() && field(part, "thought")->get_boolean();
            if (thought || field(part, "thoughtSignature")) {
                items.push_back(provider::ProviderOpaqueItem{.id = {id + "-opaque"},
                                                             .part = {.provider_tag = "google", .payload = glz::write_json(part).value()}});
            }
            if (const auto call = field(part, "functionCall")) {
                const auto args = field(*call, "args");
                const auto name = text(*call, "name");
                if (name.empty() || (args && !args->is_object()))
                    return lighter::outcome_error(Error::protocol("invalid Google functionCall"));
                items.push_back(
                    provider::ToolCallItem{.id = {id}, .call = {.id = id, .name = name, .input = args ? *args : Json(Object{})}});
                has_calls = true;
            } else if (!thought) {
                if (auto t = field(part, "text"); t && t->is_string())
                    items.push_back(provider::AssistantMessageItem{.id = {id}, .parts = {{.text = t->get_string()}}});
            }
        }
    } else if (done.stop != provider::StopKind::REFUSED) {
        return lighter::outcome_error(Error::protocol("Google response has no content parts"));
    }
    if (has_calls && done.stop == provider::StopKind::DONE) done.stop = provider::StopKind::NEEDS_TOOL_RESULTS;
    for (const auto &item : items)
        if (callbacks.on_item_completed) callbacks.on_item_completed(item);
    return done;
}
} // namespace protocol

Client::Client(ClientOptions options) : options(std::move(options)) {}

lighter::Task<provider::ProviderCallCompletion, Error> Client::complete(const provider::History &history,
                                                                        const std::vector<provider::ToolDefinition> &tools,
                                                                        const provider::StreamCallbacks &callbacks,
                                                                        const provider::CallContext &) {
    const auto body = co_await lighter::or_fail(protocol::encode_complete_request(history, tools, options));
    provider::detail::CompletionAttempts attempts{
        .stream = [this](const std::string &body, const provider::StreamCallbacks &callbacks,
                         bool &output_emitted) -> lighter::Task<provider::ProviderCallCompletion, Error> {
            if (!options.auth) co_await lighter::fail(Error::config("provider has no authentication resolver"));
            auto auth = co_await options.auth().or_fail();
            auto request = http_client.on().post(protocol::request_url(options));
            request.json_text(body);
            if (!auth.api_key.empty()) request.header("x-goog-api-key", auth.api_key);
            if (!auth.bearer_token.empty()) request.bearer_auth(auth.bearer_token);
            auto response = co_await std::move(request).send();
            if (!response) co_await lighter::fail(Error::http(std::move(response).error()));
            if (!response->ok()) {
                std::optional<std::chrono::milliseconds> retry_after;
                if (const auto header = response->header_value("retry-after")) {
                    u32 seconds = 0;
                    const auto parsed = std::from_chars(header->data(), header->data() + header->size(), seconds);
                    if (parsed.ec == std::errc{} && parsed.ptr == header->data() + header->size())
                        retry_after = std::chrono::seconds(seconds);
                }
                co_await lighter::fail(protocol::decode_status_error(
                    response->status, response->text(), std::string(response->header_value("x-request-id").value_or("")), retry_after));
            }
            auto result = protocol::decode_response(response->text(), callbacks, options.model);
            output_emitted = result.has_value();
            co_return co_await lighter::or_fail(std::move(result));
        },
        .sleep = [](std::chrono::milliseconds delay) { return lighter::sleep(delay); },
    };
    co_return co_await provider::detail::complete_with_retry(attempts, body, callbacks, options.max_retries, options.initial_retry_delay)
        .or_fail();
}
} // namespace lilia::google
