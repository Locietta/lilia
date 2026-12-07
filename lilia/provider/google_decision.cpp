#include "google_decision.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include <glaze/json.hpp>
#include <xmake/version/lilia.hpp>

#include <lighter/async/io/watcher.h>

#include <lilia/json.h>
#include <lilia/provider/detail/error_classify.h>
#include <lilia/text.h>

namespace lilia::google_decision {
namespace {

using Json = glz::generic;
using Object = Json::object_t;
using Array = Json::array_t;

constexpr std::chrono::seconds k_longest_retry_wait{5};

Result<Json> parse(std::string_view body) {
    Json value;
    if (glz::read<glz::opts{.null_terminated = false}>(value, body))
        return lighter::outcome_error(Error::protocol("invalid Gemini Decisions JSON response"));
    return value;
}

bool valid_probability(const Json *value, double &out) {
    if (!value || !value->is_number()) return false;
    const double number = value->get_number();
    if (!std::isfinite(number) || number < -1e-6 || number > 1.0 + 1e-6) return false;
    out = std::clamp(number, 0.0, 1.0);
    return true;
}

} // namespace

namespace protocol {

std::string request_url(const ClientOptions &options) {
    std::string root(strip_trailing_slash(options.base_url));
    if (options.provider == "opencode") {
        if (root.ends_with("/systemone")) return root;
        if (root.ends_with("/systemone/v1") || root.ends_with("/v1")) return root + "/systemone";
        return root + "/systemone/v1/systemone";
    }
    if (root.ends_with("/decisions")) return root;
    const auto authority = root.find("://");
    const auto path = root.find('/', authority == std::string::npos ? 0 : authority + 3);
    if (path == std::string::npos) return root + "/v1beta/decisions";
    return root + "/decisions";
}

Result<std::string> encode_request(const provider::DecisionRequest &request, const ClientOptions &options) {
    if (options.model.empty()) return lighter::outcome_error(Error::config("decision model is required"));
    if (request.input.empty()) return lighter::outcome_error(Error::protocol("decision request has no input", ErrorCode::INVALID_REQUEST));
    if (request.questions.empty())
        return lighter::outcome_error(Error::protocol("decision request has no questions", ErrorCode::INVALID_REQUEST));

    const bool systemone = options.provider == "opencode";
    const std::string input_key = systemone ? "state" : "input";

    Json body = Object{};
    body["model"] = options.model;

    if (request.input.size() == 1 && std::holds_alternative<provider::DecisionTextPart>(request.input.front())) {
        const auto &part = std::get<provider::DecisionTextPart>(request.input.front());
        if (part.text.empty())
            return lighter::outcome_error(Error::protocol("decision request text input is empty", ErrorCode::INVALID_REQUEST));
        body[input_key] = part.text;
    } else {
        Array parts;
        for (const auto &part : request.input) {
            if (const auto *t = std::get_if<provider::DecisionTextPart>(&part)) {
                if (t->text.empty()) continue;
                parts.push_back(Object{{"type", "text"}, {"text", t->text}});
            } else if (const auto *img = std::get_if<provider::DecisionImagePart>(&part)) {
                if (img->data.empty() || img->media_type.empty()) continue;
                if (systemone) {
                    parts.push_back(
                        Object{{"type", "image_url"}, {"image_url", Object{{"url", "data:" + img->media_type + ";base64," + img->data}}}});
                } else {
                    parts.push_back(Object{{"type", "image"}, {"data", img->data}, {"mime_type", img->media_type}});
                }
            }
        }
        if (parts.empty())
            return lighter::outcome_error(Error::protocol("decision request has no non-empty input parts", ErrorCode::INVALID_REQUEST));
        body[input_key] = std::move(parts);
    }

    Object questions;
    for (const auto &[id, spec] : request.questions) {
        if (id.empty() || spec.instructions.empty()) {
            return lighter::outcome_error(
                Error::protocol("decision question id and instructions must be non-empty", ErrorCode::INVALID_REQUEST));
        }
        Object q{{"instructions", spec.instructions}};
        if (spec.kind == provider::DecisionQuestionKind::NOUL) {
            q["type"] = "noul";
        } else {
            if (spec.criteria.empty()) {
                return lighter::outcome_error(Error::protocol("choice decision question requires criteria", ErrorCode::INVALID_REQUEST));
            }
            q["type"] = "choice";
            Object criteria;
            for (const auto &[opt, desc] : spec.criteria) {
                if (opt.empty()) {
                    return lighter::outcome_error(
                        Error::protocol("choice decision option key must be non-empty", ErrorCode::INVALID_REQUEST));
                }
                criteria[opt] = desc;
            }
            q["criteria"] = std::move(criteria);
        }
        questions[id] = std::move(q);
    }
    body["questions"] = std::move(questions);

    auto encoded = glz::write_json(body);
    if (!encoded) return lighter::outcome_error(Error::protocol("cannot encode Gemini Decisions request", ErrorCode::INVALID_REQUEST));
    return *std::move(encoded);
}

Error decode_status_error(int status, std::string_view body, std::string request_id, std::optional<std::chrono::milliseconds> retry_after) {
    std::string type;
    std::string detail = "Gemini Decisions request failed";
    auto value = parse(body);
    const Json *error_object = value ? field(*value, "error") : nullptr;
    if (error_object) {
        type = string_field(*error_object, "status");
        if (type.empty()) type = string_field(*error_object, "type");
        if (type.empty()) type = string_field(*error_object, "code");
        if (auto message = string_field(*error_object, "message"); !message.empty()) detail = std::move(message);
        if (status == 0) {
            if (const auto parsed_code = provider::detail::safe_http_code(field(*error_object, "code"))) status = *parsed_code;
        }
    } else if (auto snippet = provider::detail::error_body_snippet(body); !snippet.empty()) {
        detail = std::move(snippet);
    }
    auto error = Error::http_status(status, std::move(type), std::move(detail), std::move(request_id), retry_after);
    if (status == 0 && (error.api_type == "UNAVAILABLE" || error.api_type == "RESOURCE_EXHAUSTED" || error.api_type == "INTERNAL")) {
        error.transient = true;
    }
    provider::detail::classify_google_context_exhausted(error);
    if (error_object) provider::detail::apply_google_error_details(*error_object, error);
    provider::detail::classify_quota_error(error);
    provider::detail::classify_content_blocked(error);
    return error;
}

Result<provider::DecisionResult> decode_response(std::string_view body, const provider::DecisionRequest &request, std::string_view model) {
    auto value = parse(body);
    if (!value) return lighter::outcome_error(std::move(value).error());
    if (field(*value, "error")) return lighter::outcome_error(decode_status_error(0, body));

    provider::DecisionResult out{.model = std::string(model)};
    if (auto returned_model = string_field(*value, "model"); !returned_model.empty()) out.model = std::move(returned_model);
    if (const auto *usage = field(*value, "usage")) {
        const auto count = [&](std::string_view key) -> u64 { return provider::detail::safe_usage_count(field(*usage, key)); };
        out.usage.input_tokens = count("total_input_tokens");
        if (out.usage.input_tokens == 0) out.usage.input_tokens = count("input_tokens");
        out.usage.output_tokens = count("total_output_tokens");
        if (out.usage.output_tokens == 0) out.usage.output_tokens = count("output_tokens");
        out.usage.total_tokens = count("total_tokens");
        if (out.usage.total_tokens == 0) {
            const u64 max_u64 = std::numeric_limits<u64>::max();
            out.usage.total_tokens =
                out.usage.input_tokens > max_u64 - out.usage.output_tokens ? max_u64 : out.usage.input_tokens + out.usage.output_tokens;
        }
    }

    const auto *answers = field(*value, "answers");
    if (!answers || !answers->is_object())
        return lighter::outcome_error(Error::protocol("Gemini Decisions response has no answers object"));

    for (const auto &[id, spec] : request.questions) {
        const auto *raw = field(*answers, id);
        if (!raw || !raw->is_object())
            return lighter::outcome_error(Error::protocol("Gemini Decisions response missing answer for question: " + id));
        const auto kind_text = string_view_field(*raw, "type");
        provider::DecisionAnswer parsed{.kind = spec.kind};
        if (spec.kind == provider::DecisionQuestionKind::NOUL) {
            if (!kind_text.empty() && kind_text != "noul")
                return lighter::outcome_error(Error::protocol("unexpected answer type for noul question: " + id));
            if (!valid_probability(field(*raw, "noul"), parsed.probability))
                return lighter::outcome_error(Error::protocol("invalid noul probability for question: " + id));
            if (!valid_probability(field(*raw, "confidence"), parsed.confidence))
                parsed.confidence = std::max(parsed.probability, 1.0 - parsed.probability);
        } else {
            if (!kind_text.empty() && kind_text != "choice")
                return lighter::outcome_error(Error::protocol("unexpected answer type for choice question: " + id));
            parsed.choice = string_field(*raw, "choice");
            if (parsed.choice.empty()) return lighter::outcome_error(Error::protocol("missing choice value for question: " + id));
            if (!spec.criteria.contains(parsed.choice)) {
                return lighter::outcome_error(Error::protocol("unknown choice value for question " + id + ": " + parsed.choice));
            }
            if (!valid_probability(field(*raw, "confidence"), parsed.confidence))
                return lighter::outcome_error(Error::protocol("invalid choice confidence for question: " + id));
            parsed.probability = parsed.confidence;
            if (const auto *probs = field(*raw, "probabilities")) {
                if (!probs->is_object()) {
                    return lighter::outcome_error(Error::protocol("invalid probabilities field for choice question: " + id));
                }
                for (const auto &[opt, pval] : probs->get_object()) {
                    if (!spec.criteria.contains(opt)) {
                        return lighter::outcome_error(Error::protocol("unknown option in probabilities for question " + id + ": " + opt));
                    }
                    double p = 0.0;
                    if (!valid_probability(&pval, p))
                        return lighter::outcome_error(Error::protocol("invalid option probability in choice question: " + id));
                    parsed.probabilities.emplace(opt, p);
                }
            }
        }
        out.answers.emplace(id, std::move(parsed));
    }
    return out;
}

} // namespace protocol

Client::Client(ClientOptions options) : options(std::move(options)) {}

lighter::Task<provider::DecisionResult, Error> Client::decide(const provider::DecisionRequest &request) {
    const auto body = co_await lighter::or_fail(protocol::encode_request(request, options));
    for (usize attempt = 0;; ++attempt) {
        if (!options.auth) co_await lighter::fail(Error::config("decision provider has no authentication resolver"));
        auto auth = co_await options.auth().or_fail();
        auto http = http_client.on().post(protocol::request_url(options));
        http.json_text(body);
        if (options.provider == "opencode") {
            const auto &token = !auth.bearer_token.empty() ? auth.bearer_token : auth.api_key;
            if (!token.empty()) http.bearer_auth(token);
            http.header("x-opencode-session", "lilia-decision");
            http.user_agent("lilia/" + std::string(xmake::version::version));
        } else {
            if (!auth.api_key.empty()) http.header("x-goog-api-key", auth.api_key);
            if (!auth.bearer_token.empty()) http.bearer_auth(auth.bearer_token);
        }
        auto response = co_await std::move(http).send();
        Error error;
        if (!response) {
            error = Error::http(std::move(response).error());
        } else {
            const auto request_id = std::string(response->header_value("x-request-id").value_or(""));
            if (!response->ok()) {
                error = protocol::decode_status_error(response->status, response->text(), request_id,
                                                      provider::detail::parse_retry_after(response->header_value("retry-after")));
            } else {
                auto decoded = protocol::decode_response(response->text(), request, options.model);
                if (decoded.has_value()) {
                    decoded->request_id = request_id;
                    co_return *std::move(decoded);
                }
                error = std::move(decoded).error();
                if (error.request_id.empty()) error.request_id = request_id;
            }
        }
        if (attempt >= options.max_retries || !error.retryable() || error.retry_after > k_longest_retry_wait)
            co_await lighter::fail(std::move(error));
        const auto delay = error.retry_after.value_or(options.initial_retry_delay * (1 << attempt));
        co_await lighter::sleep(delay);
    }
}

} // namespace lilia::google_decision
