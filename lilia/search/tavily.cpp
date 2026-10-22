#include "search.h"

#include <optional>

#include <glaze/json.hpp>

namespace lilia::search::tavily {

namespace {

struct Request {
    std::string query;
    usize max_results = 0;
    std::string search_depth = "basic";
    bool include_published_date = true;
};

struct Item {
    std::optional<std::string> title;
    std::string url;
    std::optional<std::string> content; ///< the passages that match the query
    std::optional<std::string> published_date;
};

struct Response {
    std::vector<Item> results;
};

} // namespace

std::string encode_request(std::string_view query, usize count) {
    return glz::write_json(Request{.query = std::string(query), .max_results = count}).value_or("{}");
}

Result<std::vector<Hit>> decode_hits(std::string_view body) {
    Response response;
    if (glz::read<glz::opts{.null_terminated = false, .error_on_unknown_keys = false}>(response, body))
        return lighter::outcome_error(Error::protocol("cannot read Tavily's search results"));
    std::vector<Hit> hits;
    for (auto &item : response.results) {
        hits.push_back({
            .title = item.title.value_or(""),
            .url = item.url,
            .site = detail::host_of(item.url),
            .date = item.published_date.value_or("").substr(0, 10),
            .text = item.content.value_or(""),
        });
    }
    return hits;
}

} // namespace lilia::search::tavily
