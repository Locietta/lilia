#pragma once

#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <proxy/proxy.h>

#include <lighter/async/runtime/task.h>
#include <lighter/http/client.h>
#include <lighter/types.hpp>

#include <lilia/config.h>
#include <lilia/error.h>

namespace lilia::search {

using namespace lighter::types;

/// One web page an engine found.
struct Hit {
    std::string title;
    std::string url;
    std::string site; ///< may be empty
    std::string date; ///< as the engine gives it; may be empty
    /// What the page says about the query: a summary or excerpts, for a model.
    std::string text;
};

// A web search service: a query and how many results, the pages it found
// (empty when nothing matched).

PRO_DEF_MEM_DISPATCH(SearchDispatch, search);

struct EngineFacade : pro::facade_builder //
                      ::add_convention<SearchDispatch, lighter::Task<Result<std::vector<Hit>>>(std::string query, usize count)>::build {};

using Engine = pro::proxy<EngineFacade>;

/// The engine of `config.kind`; requests go to `config.url` when set.
Engine make_engine(const SearchEngineConfig &config);

/// DeepSeek's search API (POST /v1/tools/search): its own engine, strong on
/// Chinese pages; each hit carries a summary written for models.
namespace deepseek {
inline constexpr std::string_view k_url = "https://api.deepseek.com";
std::string encode_request(std::string_view query, usize count);
Result<std::vector<Hit>> decode_hits(std::string_view body);
} // namespace deepseek

/// Tavily (POST /search), basic depth (one credit a call).
namespace tavily {
inline constexpr std::string_view k_url = "https://api.tavily.com";
std::string encode_request(std::string_view query, usize count);
Result<std::vector<Hit>> decode_hits(std::string_view body);
} // namespace tavily

/// Exa (POST /search), with highlights: the passages that match the query.
namespace exa {
inline constexpr std::string_view k_url = "https://api.exa.ai";
std::string encode_request(std::string_view query, usize count);
Result<std::vector<Hit>> decode_hits(std::string_view body);
} // namespace exa

/// How one engine did on a query.
struct Attempt {
    std::string kind;
    usize hits = 0;
    std::string error; ///< empty unless it failed
    i64 milliseconds = 0;
};

/// What search_web looks things up with: every engine at once, `results`
/// of each, merged.
struct Web {
    using Wait = std::move_only_function<lighter::Task<>(std::chrono::milliseconds)>;

    struct Named {
        std::string kind;
        Engine engine;
    };

    struct Found {
        /// Each engine's best first, then their second best, ..., in the
        /// engines' order; a page two of them found comes once. Empty: no
        /// engine found anything.
        std::vector<Hit> hits;
        std::vector<Attempt> attempts; ///< one per engine, in order
    };

    /// Asks every engine at once; one failing leaves the others' results. Once
    /// any engine returns non-empty hits, slower engines get `grace` to finish
    /// before being cancelled.
    lighter::Task<Found> search(std::string query);

    std::vector<Named> engines;
    usize results = 5;
    /// Grace window after the first non-empty hit; <= 0 disables hedging (wait all).
    std::chrono::milliseconds grace{2500};
    /// Replaces lighter::sleep(grace) in deterministic tests when set.
    Wait wait_grace;
};

/// The engines of `config`, in order.
Web make_web(const SearchConfig &config);

namespace detail {

inline constexpr std::chrono::seconds k_engine_timeout{10};

/// POSTs `body` (JSON) to `url` with `headers`; the response body, or an
/// HTTP-status error with the start of what the service said.
lighter::Task<Result<std::string>> post_json(lighter::http::Client &http, std::string url, std::string body,
                                             std::vector<std::pair<std::string, std::string>> headers);

/// "https://www.example.com/a?b" -> "example.com".
std::string host_of(std::string_view url);

/// The same page, however an engine wrote its address: no scheme, "www.",
/// fragment or trailing slash ("https://www.a.com/b/#1" -> "a.com/b").
std::string page_key(std::string_view url);

/// A search service: its codec, where it is and the headers it wants.
struct JsonEngine {
    lighter::Task<Result<std::vector<Hit>>> search(std::string query, usize count);

    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string (*encode)(std::string_view query, usize count) = nullptr;
    Result<std::vector<Hit>> (*decode)(std::string_view body) = nullptr;
    lighter::http::Client http;
};

} // namespace detail

} // namespace lilia::search
