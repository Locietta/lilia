#include "search.h"

#include <chrono>

#include <lighter/http/bound_client.h>

namespace lilia::search {

using lighter::Task;

namespace detail {

Task<Result<std::string>> post_json(lighter::http::Client &http, std::string url, std::string body,
                                    std::vector<std::pair<std::string, std::string>> headers) {
    auto request = http.on().post(std::move(url));
    request.json_text(std::move(body));
    request.timeout(std::chrono::seconds(20));
    for (auto &[name, value] : headers) request.header(std::move(name), std::move(value));
    auto response = co_await std::move(request).send();
    if (response.has_error()) co_return lighter::outcome_error(Error::http(std::move(response).error()));
    if (!response->ok()) {
        co_return lighter::outcome_error(Error::http_status(response->status, "", std::string(response->text().substr(0, 300)), ""));
    }
    co_return std::string(response->text());
}

Task<Result<std::vector<Hit>>> JsonEngine::search(std::string query, usize count) {
    auto body = co_await post_json(http, url, encode(query, count), headers);
    if (body.has_error()) co_return lighter::outcome_error(std::move(body).error());
    co_return decode(*body);
}

std::string host_of(std::string_view url) {
    if (const auto scheme = url.find("://"); scheme != std::string_view::npos) url.remove_prefix(scheme + 3);
    url = url.substr(0, url.find_first_of("/?#"));
    if (url.starts_with("www.")) url.remove_prefix(4);
    return std::string(url);
}

} // namespace detail

Engine make_engine(const SearchEngineConfig &config) {
    detail::JsonEngine engine;
    const auto root = [&](std::string_view own) {
        std::string url = config.url.empty() ? std::string(own) : config.url;
        while (url.ends_with('/')) url.pop_back();
        return url;
    };
    if (config.kind == "tavily") {
        engine.url = root(tavily::k_url) + "/search";
        engine.headers = {{"Authorization", "Bearer " + config.api_key}};
        engine.encode = tavily::encode_request;
        engine.decode = tavily::decode_hits;
    } else if (config.kind == "exa") {
        engine.url = root(exa::k_url) + "/search";
        engine.headers = {{"x-api-key", config.api_key}};
        engine.encode = exa::encode_request;
        engine.decode = exa::decode_hits;
    } else {
        engine.url = root(deepseek::k_url) + "/v1/tools/search";
        engine.headers = {{"Authorization", "Bearer " + config.api_key}};
        engine.encode = deepseek::encode_request;
        engine.decode = deepseek::decode_hits;
    }
    return pro::make_proxy<EngineFacade, detail::JsonEngine>(std::move(engine));
}

Task<Web::Found> Web::search(std::string query) {
    Found found;
    for (auto &[kind, engine] : engines) {
        const auto started = std::chrono::steady_clock::now();
        auto hits = co_await engine->search(query, results);
        auto &attempt = found.attempts.emplace_back(Attempt{
            .kind = kind,
            .milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count(),
        });
        if (hits.has_error()) {
            attempt.error = hits.error().message();
            continue;
        }
        attempt.hits = hits->size();
        if (hits->empty()) continue;
        if (hits->size() > results) hits->resize(results);
        found.hits = *std::move(hits);
        break;
    }
    co_return found;
}

Web make_web(const SearchConfig &config) {
    Web web{.results = config.results};
    for (const auto &engine : config.engines) web.engines.push_back({.kind = engine.kind, .engine = make_engine(engine)});
    return web;
}

} // namespace lilia::search
