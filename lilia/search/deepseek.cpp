#include "search.h"

#include <optional>

#include <glaze/json.hpp>

namespace lilia::search::deepseek {

namespace {

struct Request {
    std::string query;
    usize count = 0;
};

struct Item {
    std::optional<std::string> title;
    std::string url;
    std::optional<std::string> snippet;
    std::optional<std::string> summary; ///< 600-800 characters, meant for models
    std::optional<std::string> site_name;
    std::optional<std::string> date; ///< RFC 3339, UTC
};

struct Response {
    std::vector<Item> results;
};

} // namespace

std::string encode_request(std::string_view query, usize count) {
    return glz::write_json(Request{.query = std::string(query), .count = count}).value_or("{}");
}

Result<std::vector<Hit>> decode_hits(std::string_view body) {
    Response response;
    if (glz::read<glz::opts{.null_terminated = false, .error_on_unknown_keys = false}>(response, body))
        return lighter::outcome_error(Error::protocol("cannot read DeepSeek's search results"));
    std::vector<Hit> hits;
    for (auto &item : response.results) {
        auto text = item.summary.value_or("");
        if (text.empty()) text = item.snippet.value_or("");
        const std::string site = (item.site_name && !item.site_name->empty()) ? *item.site_name : detail::host_of(item.url);
        hits.push_back({
            .title = item.title.value_or(""),
            .url = item.url,
            .site = site,
            .date = item.date.value_or("").substr(0, 10),
            .text = std::move(text),
        });
    }
    return hits;
}

} // namespace lilia::search::deepseek
