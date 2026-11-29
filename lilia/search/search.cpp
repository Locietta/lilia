#include "search.h"

#include <algorithm>
#include <chrono>
#include <optional>
#include <unordered_set>

#include <lighter/async/io/watcher.h>
#include <lighter/async/runtime/sync.h>
#include <lighter/async/runtime/when.h>
#include <lighter/http/bound_client.h>

namespace lilia::search {

using lighter::Task;

namespace detail {

Task<Result<std::string>> post_json(lighter::http::Client &http, std::string url, std::string body,
                                    std::vector<std::pair<std::string, std::string>> headers) {
    auto request = http.on().post(std::move(url));
    request.json_text(std::move(body));
    request.timeout(k_engine_timeout);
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

std::string page_key(std::string_view url) {
    url = url.substr(0, url.find('#'));
    if (const auto scheme = url.find("://"); scheme != std::string_view::npos) url.remove_prefix(scheme + 3);
    if (url.starts_with("www.")) url.remove_prefix(4);
    while (url.ends_with('/')) url.remove_suffix(1);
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

namespace {

/// What one engine answered, and how long it took.
struct Answer {
    Result<std::vector<Hit>> hits;
    i64 milliseconds = 0;
};

struct EngineSlot {
    std::optional<Answer> answer;
    std::chrono::steady_clock::time_point started;
};

struct HedgeState {
    std::vector<EngineSlot> slots;
    lighter::Event first_hits;
    bool got_hits = false;
};

Task<Answer> ask(Engine &engine, std::string query, usize count) {
    const auto started = std::chrono::steady_clock::now();
    auto hits = co_await engine->search(std::move(query), count);
    co_return Answer{
        .hits = std::move(hits),
        .milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count(),
    };
}

Task<> run_one_engine(Engine &engine, std::string query, usize count, EngineSlot &slot, HedgeState &state) {
    slot.started = std::chrono::steady_clock::now();
    auto answer = co_await ask(engine, std::move(query), count);
    const bool has_hits = answer.hits.has_value() && !answer.hits->empty();
    slot.answer = std::move(answer);
    if (has_hits && !state.got_hits) {
        state.got_hits = true;
        state.first_hits.set();
    }
}

Task<> run_all_engines(std::vector<Web::Named> &engines, std::string query, usize count, HedgeState &state) {
    std::vector<Task<>> tasks;
    tasks.reserve(engines.size());
    for (usize i = 0; i < engines.size(); ++i) {
        tasks.push_back(run_one_engine(engines[i].engine, query, count, state.slots[i], state));
    }
    co_await lighter::when_all(std::move(tasks));
}

Task<> wait_grace_window(lighter::Event &first_hits, std::chrono::milliseconds grace, Web::Wait &wait_grace) {
    co_await first_hits.wait();
    if (wait_grace) {
        co_await wait_grace(grace);
    } else {
        co_await lighter::sleep(grace);
    }
}

} // namespace

Task<Web::Found> Web::search(std::string query) {
    if (engines.empty()) co_return Found{};

    const auto search_started = std::chrono::steady_clock::now();
    HedgeState state;
    state.slots.resize(engines.size());
    for (auto &slot : state.slots) slot.started = search_started;

    if (engines.size() <= 1 || grace <= std::chrono::milliseconds::zero()) {
        co_await run_all_engines(engines, std::move(query), results, state);
    } else {
        std::ignore = co_await lighter::when_any(run_all_engines(engines, std::move(query), results, state),
                                                 wait_grace_window(state.first_hits, grace, wait_grace));
    }

    const auto finished = std::chrono::steady_clock::now();
    Found found;
    std::vector<std::vector<Hit>> lists;
    for (usize i = 0; i < engines.size(); ++i) {
        if (!state.slots[i].answer) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(finished - state.slots[i].started).count();
            found.attempts.push_back(Attempt{
                .kind = engines[i].kind,
                .hits = 0,
                .error = "cancelled after grace window",
                .milliseconds = std::max<i64>(0, elapsed),
            });
            continue;
        }
        auto &answer = *state.slots[i].answer;
        auto &attempt = found.attempts.emplace_back(Attempt{.kind = engines[i].kind, .milliseconds = answer.milliseconds});
        if (answer.hits.has_error()) {
            attempt.error = answer.hits.error().message();
            continue;
        }
        attempt.hits = answer.hits->size();
        if (answer.hits->size() > results) answer.hits->resize(results);
        lists.push_back(*std::move(answer.hits));
    }
    // Each engine's best first, in the engines' order; a page two of them
    // found is shown once.
    std::unordered_set<std::string> seen;
    for (usize rank = 0;; ++rank) {
        bool more = false;
        for (auto &list : lists) {
            if (rank >= list.size()) continue;
            more = true;
            if (seen.insert(detail::page_key(list[rank].url)).second) found.hits.push_back(std::move(list[rank]));
        }
        if (!more) break;
    }
    co_return found;
}

Web make_web(const SearchConfig &config) {
    Web web{.results = config.results};
    for (const auto &engine : config.engines) web.engines.push_back({.kind = engine.kind, .engine = make_engine(engine)});
    return web;
}

} // namespace lilia::search
