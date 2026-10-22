#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <glaze/json.hpp>

#include <lighter/async/io/loop.h>

#include <lilia/search/search.h>
#include <lilia/tests/support/fake_ws_peer.h>

namespace {

using namespace lilia;
using lilia::test::require;

glz::generic parsed(const std::string &json) {
    glz::generic value;
    require(!glz::read_json(value, json), "request is JSON: " + json);
    return value;
}

void test_deepseek() {
    const auto request = parsed(search::deepseek::encode_request("DeepSeek V4 发布", 5));
    require(request["query"].get_string() == "DeepSeek V4 发布" && request["count"].get<double>() == 5, "query and count");

    const auto hits = search::deepseek::decode_hits(R"({"results": [
        {"rerank_score": 2.1, "title": "DeepSeek-V4 发布", "url": "https://www.example.com/a?b=1", "snippet": "短",
         "summary": "长摘要", "content": "", "site_name": "示例网", "site_icon": null, "date": "2026-06-01T00:00:00+00:00",
         "authority": 3},
        {"title": "无站名", "url": "https://news.example.org/x", "snippet": "只有短摘要", "summary": "", "site_name": null,
         "date": null}]})");
    require(hits.has_value() && hits->size() == 2, "two results");
    const auto &first = (*hits)[0];
    require(first.title == "DeepSeek-V4 发布" && first.url == "https://www.example.com/a?b=1" && first.site == "示例网" &&
                first.date == "2026-06-01" && first.text == "长摘要",
            "the summary, the site's name and the day");
    const auto &second = (*hits)[1];
    require(second.site == "news.example.org" && second.date.empty() && second.text == "只有短摘要",
            "no name: the host; no summary: the snippet");
    require(search::deepseek::decode_hits(R"({"results": []})")->empty(), "nothing found");
    require(search::deepseek::decode_hits("<html>").has_error(), "not JSON");
}

void test_tavily() {
    const auto request = parsed(search::tavily::encode_request("杭州天气", 3));
    require(request["query"].get_string() == "杭州天气" && request["max_results"].get<double>() == 3 &&
                request["search_depth"].get_string() == "basic",
            "basic depth: one credit");
    const auto hits = search::tavily::decode_hits(R"({"query": "杭州天气", "answer": null, "results": [
        {"title": "杭州", "url": "https://weather.example.com/hz", "content": "小雨", "score": 0.9,
         "published_date": "2026-10-22T08:00:00Z", "raw_content": null}], "response_time": 1.2})");
    require(hits.has_value() && hits->size() == 1, "one result");
    const auto &hit = hits->front();
    require(hit.site == "weather.example.com" && hit.date == "2026-10-22" && hit.text == "小雨", "content and day");
}

void test_exa() {
    const auto request = parsed(search::exa::encode_request("openai math proofs", 4));
    require(request["numResults"].get<double>() == 4 && request["type"].get_string() == "auto" &&
                request["contents"]["highlights"]["maxCharacters"].get<double>() == 800,
            "camelCase fields, highlights asked for");
    const auto hits = search::exa::decode_hits(R"({"requestId": "r", "results": [
        {"id": "1", "title": null, "url": "https://example.net/p", "publishedDate": "2026-10-20T00:00:00.000Z",
         "author": null, "highlights": ["first passage", "second"], "highlightScores": [0.5, 0.4]}],
        "costDollars": {"total": 0.005}})");
    require(hits.has_value() && hits->size() == 1, "one result");
    const auto &hit = hits->front();
    require(hit.title.empty() && hit.date == "2026-10-20" && hit.text == "first passage … second", "highlights joined");
}

void test_host() {
    require(search::detail::host_of("https://www.example.com/a?b") == "example.com", "scheme, www and path go");
    require(search::detail::host_of("example.org") == "example.org", "a bare host stays");
    require(search::detail::page_key("https://www.a.com/b/#1") == "a.com/b" && search::detail::page_key("http://a.com/b") == "a.com/b",
            "one page however it is written");
    require(search::detail::page_key("https://a.com/b?p=1") != search::detail::page_key("https://a.com/b?p=2"), "the query counts");
}

/// An engine answering from a script, counting its calls.
struct ScriptedEngine {
    std::shared_ptr<usize> calls;
    std::optional<std::vector<search::Hit>> hits; ///< nullopt: fails

    lighter::Task<Result<std::vector<search::Hit>>> search(std::string, usize) {
        ++*calls;
        if (!hits) co_return lighter::outcome_error(Error::http_status(500, "", "down", ""));
        co_return *hits;
    }
};

search::Engine scripted(std::shared_ptr<usize> calls, std::optional<std::vector<search::Hit>> hits) {
    return pro::make_proxy<search::EngineFacade, ScriptedEngine>(ScriptedEngine{.calls = std::move(calls), .hits = std::move(hits)});
}

std::vector<std::string> titles(const std::vector<search::Hit> &hits) {
    std::vector<std::string> out;
    for (const auto &hit : hits) out.push_back(hit.title);
    return out;
}

lighter::Task<> test_web_merge() {
    auto calls = std::make_shared<usize>(0);
    search::Web web{.results = 2};
    web.engines.push_back({.kind = "deepseek", .engine = scripted(calls, std::nullopt)});
    web.engines.push_back({.kind = "tavily", .engine = scripted(calls, std::vector<search::Hit>{})});
    web.engines.push_back({.kind = "exa",
                           .engine = scripted(calls, std::vector<search::Hit>{{.title = "e1", .url = "https://www.a.com/x/#1"},
                                                                              {.title = "e2", .url = "https://b.com/y"},
                                                                              {.title = "e3", .url = "https://c.com/z"}})});
    web.engines.push_back({.kind = "deepseek",
                           .engine = scripted(calls, std::vector<search::Hit>{{.title = "d1", .url = "http://a.com/x"},
                                                                              {.title = "d2", .url = "https://d.com/w"}})});
    const auto found = co_await web.search("q");
    require(*calls == 4, "every engine is asked");
    require(titles(found.hits) == std::vector<std::string>{"e1", "e2", "d2"},
            "best of each first, `results` of each, a page found twice once: " + std::to_string(found.hits.size()));
    require(found.attempts.size() == 4 && !found.attempts[0].error.empty() && found.attempts[1].hits == 0 &&
                found.attempts[1].error.empty() && found.attempts[2].hits == 3 && found.attempts[3].kind == "deepseek",
            "every engine's attempt is reported, failures too");

    search::Web empty{};
    empty.engines.push_back({.kind = "deepseek", .engine = scripted(calls, std::vector<search::Hit>{})});
    empty.engines.push_back({.kind = "exa", .engine = scripted(calls, std::nullopt)});
    require((co_await empty.search("q")).hits.empty(), "no results anywhere: none");
}

} // namespace

int main() {
    try {
        test_deepseek();
        test_tavily();
        test_exa();
        test_host();
        lighter::EventLoop loop;
        auto task = test_web_merge();
        loop.schedule(task);
        loop.run();
        std::ignore = task.value();
        return 0;
    } catch (const std::exception &e) {
        std::fputs(e.what(), stderr);
        std::fputc('\n', stderr);
        return 1;
    }
}
