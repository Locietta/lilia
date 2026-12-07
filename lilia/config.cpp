#include "config.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <glaze/json.hpp>

#include <lighter/codec/json/json.h>

#include <lilia/provider/google.h>

namespace lilia {

namespace {

constexpr lighter::codec::json::Opts k_config_opts{{.null_terminated = false, .comments = true}};

std::optional<std::string> environment(const char *name) {
    const char *value = std::getenv(name);
    if (!value || !*value) return std::nullopt;
    return std::string(value);
}

std::filesystem::path home_directory() {
#ifdef _WIN32
    if (auto profile = environment("USERPROFILE")) return *profile;
#endif
    if (auto home = environment("HOME")) return *home;
    return std::filesystem::current_path();
}

bool is_reference(std::string_view value) { return value.starts_with('$'); }

/// On POSIX, refuses literal secrets in a file other users can read.
Result<void> check_private(const std::filesystem::path &path) {
#ifdef _WIN32
    (void) path;
    return {};
#else
    std::error_code ec;
    const auto status = std::filesystem::status(path, ec);
    if (ec) return lighter::outcome_error(Error::config("cannot stat " + path.string() + ": " + ec.message()));
    using std::filesystem::perms;
    const auto shared = perms::group_all | perms::others_all;
    if ((status.permissions() & shared) != perms::none) {
        return lighter::outcome_error(Error::config(path.string() + " contains a literal secret but is readable by other users; "
                                                                    "chmod 600 it or use \"$VAR\" references"));
    }
    return {};
#endif
}

/// Defaults and "~/" expansion for the path settings.
void expand_paths(Config &config) {
    if (config.data_dir.empty()) {
        config.data_dir = default_data_dir().string();
    } else if (config.data_dir.starts_with("~/")) {
        config.data_dir = (home_directory() / config.data_dir.substr(2)).string();
    }
    if (config.archive.host_qq_dir.starts_with("~/")) {
        config.archive.host_qq_dir = (home_directory() / config.archive.host_qq_dir.substr(2)).string();
    }
}

/// Every secret setting, with its name for error messages.
std::vector<std::pair<std::string *, std::string>> secret_fields(Config &config) {
    std::vector<std::pair<std::string *, std::string>> fields{
        {&config.onebot.access_token, "onebot.access_token"}, {&config.model.api_key, "model.api_key"},
        {&config.model.chat_api_key, "model.chat_api_key"},   {&config.decision.api_key, "decision.api_key"},
        {&config.memory.api_key, "memory.api_key"},           {&config.search.hosted.api_key, "search.hosted.api_key"},
    };
    for (auto &fallback : config.model.fallbacks) fields.emplace_back(&fallback.api_key, "model.fallbacks.api_key");
    for (auto &fallback : config.model.helper_fallbacks) fields.emplace_back(&fallback.api_key, "model.helper_fallbacks.api_key");
    for (auto &fallback : config.decision.fallbacks) fields.emplace_back(&fallback.api_key, "decision.fallbacks.api_key");
    for (auto &engine : config.search.engines) fields.emplace_back(&engine.api_key, "search.engines." + engine.kind + ".api_key");
    for (auto &server : config.mcp.servers)
        for (auto &[key, value] : server.env) fields.emplace_back(&value, "mcp.servers." + server.name + ".env." + key);
    return fields;
}

} // namespace

Result<std::string> resolve_secret(std::string_view value, std::string_view field) {
    if (!is_reference(value)) return std::string(value);
    const std::string name(value.substr(1));
    if (name.empty()) return lighter::outcome_error(Error::config(std::string(field) + ": empty environment variable name"));
    auto resolved = environment(name.c_str());
    if (!resolved) {
        return lighter::outcome_error(
            Error::config(std::string(field) + ": environment variable " + name + " is not set", ErrorCode::AUTH_NOT_CONFIGURED));
    }
    return *std::move(resolved);
}

Result<Config> parse_config(std::string_view text) {
    Config config;
    if (auto ec = glz::read<k_config_opts>(config, text)) {
        return lighter::outcome_error(Error::config("invalid config: " + glz::format_error(ec, text)));
    }
    if (config.onebot.port < 1 || config.onebot.port > 65535) {
        return lighter::outcome_error(Error::config("onebot.port must be in 1..65535"));
    }
    if (config.log_level != "debug" && config.log_level != "info" && config.log_level != "warn" && config.log_level != "error") {
        return lighter::outcome_error(Error::config("log_level must be \"debug\", \"info\", \"warn\" or \"error\""));
    }
    if (!config.model.max_tokens || !config.model.timeout_seconds || !config.model.search_timeout_seconds) {
        return lighter::outcome_error(Error::config("model: max_tokens, timeout_seconds and search_timeout_seconds must be positive"));
    }
    if (config.memory.instruction_mode != "inline" && config.memory.instruction_mode != "field" &&
        config.memory.instruction_mode != "none") {
        return lighter::outcome_error(Error::config("memory.instruction_mode must be \"inline\", \"field\" or \"none\""));
    }
    std::set<std::string> names;
    for (const auto &server : config.mcp.servers) {
        if (server.name.empty() || server.name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos)
            return lighter::outcome_error(Error::config("mcp: invalid server name"));
        if (!names.insert(server.name).second) return lighter::outcome_error(Error::config("mcp: duplicate server name"));
        if (server.command.empty() || server.command.contains('$') ||
            std::ranges::any_of(server.args, [](const auto &arg) { return arg.contains('$'); }))
            return lighter::outcome_error(Error::config("mcp: command required; command/args must not contain $VAR"));
    }
    if (config.mcp.max_result_bytes < 128 || config.mcp.max_turn_bytes < 128 || !config.mcp.timeout_seconds ||
        !config.mcp.list_timeout_seconds)
        return lighter::outcome_error(Error::config("mcp: byte limits must be at least 128 and timeouts positive"));
    const auto known_provider = [](const std::string &kind) {
        return kind == "anthropic" || kind == "opencode" || kind == "google" || kind == "google-vertex";
    };
    const auto &model = config.model;
    const auto known_fallbacks = [&](const std::vector<ModelFallback> &fallbacks) {
        return std::ranges::all_of(fallbacks, [&](const ModelFallback &f) { return known_provider(f.provider); });
    };
    if (!known_provider(model.provider) || (!model.chat_provider.empty() && !known_provider(model.chat_provider)) ||
        !known_fallbacks(model.fallbacks) || !known_fallbacks(model.helper_fallbacks) || !known_provider(config.search.hosted.provider)) {
        return lighter::outcome_error(Error::config("unknown model provider"));
    }
    const auto valid_media_resolution = [](const std::optional<std::string> &value) {
        return !value || google::normalize_media_resolution(*value).has_value();
    };
    const auto valid_fallback_media = [&](const std::vector<ModelFallback> &fallbacks) {
        return std::ranges::all_of(fallbacks, [&](const ModelFallback &f) { return valid_media_resolution(f.media_resolution); });
    };
    if (!valid_media_resolution(model.media_resolution) || !valid_media_resolution(model.chat_media_resolution) ||
        !valid_fallback_media(model.fallbacks) || !valid_fallback_media(model.helper_fallbacks) ||
        !valid_media_resolution(config.search.hosted.media_resolution)) {
        return lighter::outcome_error(Error::config("model media_resolution must be \"low\", \"medium\" or \"high\""));
    }
    for (const auto &engine : config.search.engines) {
        if (engine.kind != "deepseek" && engine.kind != "tavily" && engine.kind != "exa")
            return lighter::outcome_error(Error::config("search.engines: kind must be \"deepseek\", \"tavily\" or \"exa\""));
    }
    const auto in_unit = [](double value) { return value >= 0.0 && value <= 1.0; };
    if (!in_unit(config.chat.unaddressed_drop_probability) || !in_unit(config.chat.typos.error_rate) ||
        !in_unit(config.chat.typos.tone_error_rate) || !in_unit(config.chat.typos.word_replace_rate)) {
        return lighter::outcome_error(Error::config("chat: probabilities must be in [0, 1]"));
    }
    const auto is_valid_http_url = [](std::string_view url) {
        if (!url.starts_with("http://") && !url.starts_with("https://")) return false;
        const auto scheme_end = url.find("://");
        const auto rest = url.substr(scheme_end + 3);
        return !rest.empty() && rest.front() != '/' && rest.find_first_of(" \t\r\n") == std::string_view::npos;
    };
    const auto valid_optional_url = [&](std::string_view url) { return url.empty() || is_valid_http_url(url); };
    if (!is_valid_http_url(model.base_url) || !valid_optional_url(model.chat_base_url) ||
        !valid_optional_url(config.search.hosted.base_url) ||
        !std::ranges::all_of(model.fallbacks, [&](const ModelFallback &f) { return valid_optional_url(f.base_url); }) ||
        !std::ranges::all_of(model.helper_fallbacks, [&](const ModelFallback &f) { return valid_optional_url(f.base_url); }) ||
        !std::ranges::all_of(config.search.engines, [&](const SearchEngineConfig &e) { return valid_optional_url(e.url); }) ||
        (!is_reference(config.memory.embedding_url) && !valid_optional_url(config.memory.embedding_url))) {
        return lighter::outcome_error(Error::config("endpoint URLs must be valid http(s) URLs"));
    }
    const auto &dec = config.decision;
    const auto known_decision_provider = [](const std::string &kind) { return kind == "google" || kind == "opencode"; };
    if (!known_decision_provider(dec.provider) ||
        !std::ranges::all_of(dec.fallbacks, [&](const DecisionFallback &f) { return known_decision_provider(f.provider); })) {
        return lighter::outcome_error(Error::config("unknown decision provider"));
    }
    if (!dec.timeout_seconds || dec.gate_mid_burst_wait_seconds > 30) {
        return lighter::outcome_error(Error::config("decision: timeout_seconds must be positive and gate_mid_burst_wait_seconds <= 30"));
    }
    if (!in_unit(dec.jargon_similar_threshold) || !in_unit(dec.review_keep_threshold) || !in_unit(dec.review_behaviour_threshold) ||
        !in_unit(dec.gate_silent_threshold) || !in_unit(dec.gate_non_target_threshold) || !in_unit(dec.gate_to_her_guard) ||
        !in_unit(dec.gate_react_threshold) || !in_unit(dec.gate_repeat_threshold) || !in_unit(dec.tail_sticker_threshold) ||
        !in_unit(dec.tail_jargon_inline_threshold) || !in_unit(dec.gate_mid_burst_threshold) ||
        !in_unit(dec.image_resolution_high_threshold) || !in_unit(dec.image_skip_threshold)) {
        return lighter::outcome_error(Error::config("decision: thresholds must be in [0, 1]"));
    }
    const auto same_decision_auth_domain = [](std::string_view decision_provider, std::string_view model_provider) {
        if (decision_provider == "opencode") return model_provider == "opencode";
        if (decision_provider == "google") return model_provider == "google";
        return false;
    };
    const auto is_google_host = [](std::string_view url) { return url.starts_with("https://generativelanguage.googleapis.com"); };
    const auto is_opencode_host = [](std::string_view url) { return url.starts_with("https://opencode.ai/"); };
    if (!dec.base_url.empty() && !is_valid_http_url(dec.base_url)) {
        return lighter::outcome_error(Error::config("decision: base_url must be a valid http(s) URL"));
    }
    if (dec.provider == "google" && is_opencode_host(dec.base_url)) {
        return lighter::outcome_error(Error::config("decision: google provider cannot use OpenCode's API host"));
    }
    if (dec.enabled && (dec.model.empty() || (dec.base_url.empty() && dec.provider != "opencode"))) {
        return lighter::outcome_error(Error::config("decision: model and base_url are required when enabled"));
    }
    if (dec.enabled && dec.api_key.empty() && !model.api_key.empty() && !same_decision_auth_domain(dec.provider, model.provider)) {
        return lighter::outcome_error(Error::config("decision: api_key is required when decision.provider differs from model.provider"));
    }
    for (const auto &fallback : dec.fallbacks) {
        if (fallback.provider != dec.provider && fallback.api_key.empty()) {
            return lighter::outcome_error(Error::config("decision.fallbacks: cross-provider fallback requires an explicit api_key"));
        }
        if (!fallback.base_url.empty() && !is_valid_http_url(fallback.base_url)) {
            return lighter::outcome_error(Error::config("decision.fallbacks: base_url must be a valid http(s) URL"));
        }
        if ((fallback.provider == "opencode" && is_google_host(fallback.base_url)) ||
            (fallback.provider == "google" && is_opencode_host(fallback.base_url))) {
            return lighter::outcome_error(Error::config("decision.fallbacks: base_url does not match fallback provider"));
        }
        if (fallback.provider == "google" && fallback.base_url.empty() && dec.provider == "google" && dec.base_url.empty()) {
            return lighter::outcome_error(Error::config("decision.fallbacks: base_url is required when decision.base_url is empty"));
        }
    }
    return config;
}

Result<Config> load_config(const std::filesystem::path &path, bool resolve_secrets) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return lighter::outcome_error(Error::config("cannot read " + path.string()));
    std::ostringstream buffer;
    buffer << file.rdbuf();

    auto config = parse_config(buffer.str());
    if (config.has_error()) return config;
    const auto secrets = secret_fields(*config);
    // Model names and URLs may reference the environment, but their literal
    // values are public configuration and do not require a private file.
    std::vector<std::pair<std::string *, std::string>> references;
    if (is_reference(config->memory.embedding_model)) references.emplace_back(&config->memory.embedding_model, "memory.embedding_model");
    if (is_reference(config->memory.embedding_url)) references.emplace_back(&config->memory.embedding_url, "memory.embedding_url");
    if (!resolve_secrets) {
        for (const auto &[secret, field] : secrets) secret->clear();
        for (const auto &[value, field] : references) value->clear();
        expand_paths(*config);
        return config;
    }

    const auto disabled_field = [&](std::string_view field) {
        return (!config->memory.enabled && field.starts_with("memory.")) || (!config->decision.enabled && field.starts_with("decision.")) ||
               (!config->mcp.enabled && field.starts_with("mcp."));
    };
    const auto literal = [](const std::string &secret) { return !secret.empty() && !is_reference(secret); };
    if (std::ranges::any_of(secrets, [&](const auto &entry) { return !disabled_field(entry.second) && literal(*entry.first); })) {
        auto checked = check_private(path);
        if (checked.has_error()) return lighter::outcome_error(std::move(checked).error());
    }
    auto fields = secrets;
    fields.insert(fields.end(), references.begin(), references.end());
    for (const auto &[secret, field] : fields) {
        if (disabled_field(field) && is_reference(*secret)) {
            secret->clear();
            continue;
        }
        auto resolved = resolve_secret(*secret, field);
        if (resolved.has_error()) return lighter::outcome_error(std::move(resolved).error());
        *secret = *std::move(resolved);
    }
    if (config->model.api_key.empty()) {
        return lighter::outcome_error(Error::config("model.api_key is required", ErrorCode::AUTH_NOT_CONFIGURED));
    }
    expand_paths(*config);
    return config;
}

std::filesystem::path default_data_dir() {
#ifdef _WIN32
    if (auto local = environment("LOCALAPPDATA")) return std::filesystem::path(*local) / "lilia";
#endif
    if (auto xdg = environment("XDG_DATA_HOME")) return std::filesystem::path(*xdg) / "lilia";
    return home_directory() / ".local" / "share" / "lilia";
}

std::filesystem::path default_config_path() {
#ifdef _WIN32
    if (auto roaming = environment("APPDATA")) return std::filesystem::path(*roaming) / "lilia" / "config.json";
#endif
    if (auto xdg = environment("XDG_CONFIG_HOME")) return std::filesystem::path(*xdg) / "lilia" / "config.json";
    return home_directory() / ".config" / "lilia" / "config.json";
}

} // namespace lilia
