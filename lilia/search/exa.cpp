#include "search.h"

#include <optional>

#include <glaze/json.hpp>

namespace lilia::search::exa {

namespace {

// Exa's fields are camelCase.

struct Highlights {
    u32 max_characters = 800;

    struct glaze {
        using T = Highlights;
        static constexpr auto value = glz::object("maxCharacters", &T::max_characters);
    };
};

struct Contents {
    Highlights highlights;
};

struct Request {
    std::string query;
    std::string type = "auto";
    usize num_results = 0;
    Contents contents;

    struct glaze {
        using T = Request;
        static constexpr auto value =
            glz::object("query", &T::query, "type", &T::type, "numResults", &T::num_results, "contents", &T::contents);
    };
};

struct Item {
    std::optional<std::string> title;
    std::string url;
    std::optional<std::string> published_date;
    std::optional<std::vector<std::string>> highlights;

    struct glaze {
        using T = Item;
        static constexpr auto value =
            glz::object("title", &T::title, "url", &T::url, "publishedDate", &T::published_date, "highlights", &T::highlights);
    };
};

struct Response {
    std::vector<Item> results;
};

} // namespace

std::string encode_request(std::string_view query, usize count) {
    return glz::write_json(Request{.query = std::string(query), .num_results = count}).value_or("{}");
}

Result<std::vector<Hit>> decode_hits(std::string_view body) {
    Response response;
    if (glz::read<glz::opts{.null_terminated = false, .error_on_unknown_keys = false}>(response, body))
        return lighter::outcome_error(Error::protocol("cannot read Exa's search results"));
    std::vector<Hit> hits;
    for (auto &item : response.results) {
        std::string text;
        for (const auto &passage : item.highlights.value_or(std::vector<std::string>{})) {
            if (!text.empty()) text += " … ";
            text += passage;
        }
        hits.push_back({
            .title = item.title.value_or(""),
            .url = item.url,
            .site = detail::host_of(item.url),
            .date = item.published_date.value_or("").substr(0, 10),
            .text = std::move(text),
        });
    }
    return hits;
}

} // namespace lilia::search::exa
