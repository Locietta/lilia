#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <glaze/json.hpp>

#include <lighter/async/io/loop.h>
#include <lighter/async/io/stream.h>
#include <lighter/async/runtime/task_group.h>
#include <lighter/async/runtime/timeout.h>
#include <lighter/async/runtime/when.h>

#include <lilia/retrieval/lexical.h>
#include <lilia/retrieval/retriever.h>
#include <lilia/store/store.h>
#include <lilia/tests/support/require.h>

namespace {

using namespace lilia;
using lilia::test::require;
using lighter::Task;

/// Hold each wave until every request arrives, then reply in reverse order.
/// This checks concurrency and ordering without timing assumptions.
Task<> embedding_server(lighter::Tcp::Acceptor &listener, const MemoryConfig &config, const std::vector<std::string> &inputs,
                        const std::vector<std::string> &replies, std::string instruction = {}, int status = 200,
                        bool allow_early_stop = false, usize *received = nullptr) {
    const bool multimodal = config.embedding_path.ends_with("/embeddings/multimodal") || config.embedding_path.ends_with("/multimodal");
    const usize requests = multimodal ? inputs.size() : 1;
    std::vector<bool> seen(inputs.size());
    for (usize start = 0; start < requests; start += 8) {
        std::vector<lighter::Tcp> connections;
        std::vector<usize> indices;
        for (usize i = start; i < std::min(requests, start + 8); ++i) {
            auto accepted = co_await lighter::with_timeout(listener.accept(), std::chrono::seconds(2));
            if (allow_early_stop && accepted.has_error() && accepted.error() == lighter::Error::k_connection_timed_out) break;
            require(accepted.has_value(), "accept embedding request");
            if (received) ++*received;
            auto connection = *std::move(accepted);
            std::string bytes;
            while (!bytes.contains("\r\n\r\n")) {
                auto chunk = co_await connection.read();
                require(chunk.has_value() && !chunk->empty(), "read embedding headers");
                bytes += *chunk;
            }
            const auto head_end = bytes.find("\r\n\r\n");
            const auto head = bytes.substr(0, head_end);
            require(head.starts_with("POST " + config.embedding_path + " HTTP/1.1\r\n"), "embedding POST path");
            if (config.api_key.empty()) {
                require(!head.contains("Authorization:"), "empty API key omits Authorization");
            } else {
                require(head.contains("Authorization: Bearer " + config.api_key), "embedding Bearer authorization");
            }
            const auto length_at = head.find("Content-Length: ");
            require(length_at != std::string::npos, "embedding content length");
            const auto length = std::stoull(head.substr(length_at + 16));
            while (bytes.size() < head_end + 4 + length) {
                auto chunk = co_await connection.read();
                require(chunk.has_value() && !chunk->empty(), "read embedding body");
                bytes += *chunk;
            }
            glz::generic json;
            require(!glz::read_json(json, bytes.substr(head_end + 4, length)), "embedding JSON");
            const auto &object = json.get_object();
            require(object.at("model").get_string() == config.embedding_model, "embedding model");
            const auto &input = object.at("input").get_array();
            require(input.size() == (multimodal ? 1 : inputs.size()), "one entity per multimodal request");
            std::string text;
            if (multimodal) {
                require(input[0].get_object().at("type").get_string() == "text", "multimodal text entity");
                text = input[0].get_object().at("text").get_string();
            } else {
                for (usize k = 0; k < inputs.size(); ++k) require(input[k].get_string() == inputs[k], "OpenAI string inputs");
                text = input[0].get_string();
            }
            const auto field = multimodal ? "instructions" : "instruction";
            if (instruction.empty()) {
                require(!object.contains("instruction") && !object.contains("instructions"), "no instruction for documents or none mode");
            } else {
                require(object.at(field).get_string() == instruction, "instruction field spelling");
                require(!object.contains(multimodal ? "instruction" : "instructions"), "only the endpoint's instruction field");
            }
            const auto found = std::ranges::find(inputs, text);
            require(found != inputs.end(), "expected embedding text");
            const usize index = static_cast<usize>(found - inputs.begin());
            require(!seen[index], "each entity requested once");
            seen[index] = true;
            indices.push_back(index);
            connections.push_back(std::move(connection));
        }
        if (connections.empty()) co_return;
        for (usize i = connections.size(); i > 0; --i) {
            const auto &body = replies[indices[i - 1]];
            const auto response = "HTTP/1.1 " + std::to_string(status) +
                                  " Test\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
                                  "\r\nConnection: close\r\n\r\n" + body;
            require((co_await connections[i - 1].write(std::span<const char>(response.data(), response.size()))).has_value(),
                    "write embedding response");
        }
    }
}

Task<> test_http_embeddings() {
    auto listener = lighter::Tcp::listen("127.0.0.1", 0, {}, lighter::EventLoop::current());
    require(listener.has_value(), "embedding listener");
    auto port = lighter::Tcp::local_port(*listener);
    require(port.has_value(), "embedding port");
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    MemoryConfig config{.embedding_url = "http://127.0.0.1:" + std::to_string(*port),
                        .embedding_path = "/api/v3/embeddings/multimodal",
                        .embedding_model = "doubao-embedding-vision-251215",
                        .api_key = "test-key",
                        .instruction_mode = "field"};
    retrieval::Retriever retriever(config, *db);
    {
        const std::vector<std::string> inputs{"query"}, replies{R"({"data":{"embedding":[3,4],"object":"embedding"},"usage":{}})"};
        lighter::TaskGroup tasks(lighter::EventLoop::current());
        tasks.spawn(embedding_server(*listener, config, inputs, replies, "Find it"));
        const auto result = co_await retriever.query("Find it", "query");
        co_await tasks.join();
        require(result && std::abs((*result)[0] - 0.6f) < 1e-6 && std::abs((*result)[1] - 0.8f) < 1e-6,
                "multimodal query parses data object and normalizes");
    }
    std::vector<std::string> inputs, replies;
    for (usize i = 0; i < 19; ++i) {
        inputs.push_back("document " + std::to_string(i));
        replies.push_back("{\"data\":{\"embedding\":[" + std::to_string(i) + ",1],\"object\":\"embedding\"}}");
    }
    {
        lighter::TaskGroup tasks(lighter::EventLoop::current());
        tasks.spawn(embedding_server(*listener, config, inputs, replies));
        const auto result = co_await retriever.backend(inputs, {});
        co_await tasks.join();
        require(result.has_value() && result->size() == inputs.size(), "multimodal batch size");
        for (usize i = 0; i < inputs.size(); ++i)
            require((*result)[i] == retrieval::Vector{static_cast<float>(i), 1}, "multimodal vectors retain input order");
    }
    // A failure in one wave must fail the whole batch, including malformed envelopes.
    for (const std::string bad : {"invalid JSON", "{\"data\":[{\"embedding\":[1,2]}]}", "{\"data\":{}}", "{\"data\":{\"embedding\":[]}}"}) {
        auto broken = replies;
        broken[3] = bad;
        lighter::TaskGroup tasks(lighter::EventLoop::current());
        tasks.spawn(embedding_server(*listener, config, inputs, broken, {}, 200, true));
        const auto result = co_await retriever.backend(inputs, {});
        co_await tasks.join();
        require(result.has_error(), "any invalid entity fails the batch");
    }
    {
        // Every in-flight request fails: none of the remaining eleven may start.
        const std::vector<std::string> broken(inputs.size(), "invalid JSON");
        usize received = 0;
        lighter::TaskGroup tasks(lighter::EventLoop::current());
        tasks.spawn(embedding_server(*listener, config, inputs, broken, {}, 200, true, &received));
        const auto result = co_await retriever.backend(inputs, {});
        co_await tasks.join();
        require(result.has_error() && received == 8, "failure stops scheduling beyond the in-flight workers");
    }
    {
        const std::vector<std::string> single{"error"}, bodies{"{}"};
        lighter::TaskGroup tasks(lighter::EventLoop::current());
        tasks.spawn(embedding_server(*listener, config, single, bodies, {}, 429));
        const auto result = co_await retriever.backend(single, {});
        co_await tasks.join();
        require(result.has_error(), "multimodal HTTP failure");
    }
    config.instruction_mode = "none";
    config.api_key.clear();
    config.embedding_path = "/multimodal";
    {
        const std::vector<std::string> single{"bare"}, bodies{replies.front()};
        lighter::TaskGroup tasks(lighter::EventLoop::current());
        tasks.spawn(embedding_server(*listener, config, single, bodies));
        const auto result = co_await retriever.backend(single, "ignored");
        co_await tasks.join();
        require(result.has_value(), "none mode omits instructions even if supplied");
    }
    config.instruction_mode = "field";
    for (const std::string path : {"/v1/embeddings", "/multimodal-proxy/v1/embeddings", "/v1/notmultimodal"}) {
        config.embedding_path = path;
        const std::vector<std::string> batch{"a", "b"},
            bodies{R"({"data":[{"index":1,"embedding":[0,1]},{"index":0,"embedding":[1,0]}],"usage":{}})"};
        lighter::TaskGroup tasks(lighter::EventLoop::current());
        tasks.spawn(embedding_server(*listener, config, batch, bodies, "Find it"));
        const auto result = co_await retriever.backend(batch, "Find it");
        co_await tasks.join();
        require(result.has_value() && *result == std::vector<retrieval::Vector>{{1, 0}, {0, 1}}, "OpenAI batch sorts data array by index");
    }
    config.embedding_path = "/api/v3/embeddings/multimodal";
    const auto empty = co_await retriever.backend({}, {});
    require(empty.has_value() && empty->empty(), "empty multimodal batch needs no requests");
}

/// A fake embedding service: a direction per known word (unknown text points
/// elsewhere), counting what it is asked to embed.
struct FakeService {
    std::map<std::string, retrieval::Vector> words{
        {"芒果", {1, 0, 0}},
        {"MC", {0, 1, 0}},
        {"无语", {0, 0, 1}},
    };
    usize requests = 0;
    usize texts = 0;
    bool down = false;
    std::vector<std::string> last_batch;
    std::string last_instruction;

    retrieval::Retriever::Backend backend() {
        return [this](std::vector<std::string> batch, std::string instruction) -> Task<Result<std::vector<retrieval::Vector>>> {
            ++requests;
            texts += batch.size();
            last_batch = batch;
            last_instruction = std::move(instruction);
            if (down) co_return lighter::outcome_error(Error::protocol("down"));
            std::vector<retrieval::Vector> out;
            for (const auto &text : batch) {
                retrieval::Vector vector{0.05f, 0.05f, 0.05f};
                for (const auto &[word, direction] : words) {
                    if (text.find(word) == std::string::npos) continue;
                    for (usize i = 0; i < 3; ++i) vector[i] += 2 * direction[i]; // unnormalized on purpose
                }
                out.push_back(std::move(vector));
            }
            co_return out;
        };
    }
};

void test_vectors_and_text() {
    const retrieval::Vector v{0.5f, -1.25f, 3.0f};
    require(retrieval::decode(retrieval::encode(v)) == v && retrieval::encode(v).size() == 12, "vectors round-trip as float32 bytes");
    auto unit = retrieval::Vector{3, 4};
    retrieval::normalize(unit);
    require(std::abs(unit[0] - 0.6f) < 1e-6 && std::abs(retrieval::dot(unit, unit) - 1) < 1e-6, "normalized to unit length");
    require(retrieval::dot({1, 0}, {1, 0, 0}) == 0 && retrieval::dot({}, {}) == 0, "mismatched or empty vectors score 0");
    require(retrieval::query_text("Find it", "芒果") == "Instruct: Find it\nQuery:芒果" && retrieval::query_text("", "芒果") == "芒果",
            "Qwen3's query form");
    require(retrieval::text_hash("abc") == "a9993e364706816aba3e25717850c26c9cd0d89d", "SHA-1 of the text");
    require(retrieval::profile_of({.embedding_model = "Qwen3-Embedding-0.6B"}) == "Qwen3-Embedding-0.6B/v1", "profile");
}

void test_lexical() {
    const auto words = retrieval::terms("周六一起打 MC 吗，Godot4 也行");
    const auto has = [&](std::string_view word) { return std::ranges::contains(words, word); };
    require(has("周六") && has("一起") && has("mc") && has("godot4") && !has("吗") && !has("打"),
            "jieba words of two or more characters and lower-cased ASCII words");
    require(has("起打") && has("周六") && std::ranges::count(words, std::string("周六")) == 2, "plus every Han pair");

    const std::vector<std::string> a{"芒果", "过敏"}, b{"周六", "mc", "一起"}, c{"芒果", "芒果", "冰淇淋", "好吃", "夏天"};
    const auto scores = retrieval::bm25({"芒果", "过敏"}, {&a, &b, &c});
    require(scores[0] > scores[2] && scores[2] > 0 && scores[1] == 0, "rarer and denser matches score higher; no match is 0");
    require(retrieval::bm25({}, {&a})[0] == 0 && retrieval::bm25({"x"}, {}).empty(), "nothing to match");
}

void test_fusion() {
    // 0 and 1 by meaning, 2 by words, 3 below the gate, 4 found by neither.
    const std::vector<std::optional<double>> dense{0.9, 0.8, 0.5, 0.2, std::nullopt};
    const std::vector<double> lexical{0, 0, 3.0, 5.0, 0};
    auto matches = retrieval::fuse(dense, {}, lexical, {.top_k = 3, .min_similarity = 0.3});
    require(matches.size() == 3 && matches[0].index == 2 && matches[1].index == 0 && matches[2].index == 1,
            "RRF: found by both legs ranks first; the gate drops a keyword hit that means something else");
    matches = retrieval::fuse({std::nullopt, std::nullopt}, {}, {0, 2.0}, {.top_k = 5, .min_similarity = 0.3});
    require(matches.size() == 1 && matches[0].index == 1 && !matches[0].similarity, "without vectors, keyword hits still count");
    matches = retrieval::fuse({0.80, 0.79}, {0, 0.05}, {}, {.top_k = 2});
    require(matches[0].index == 1 && *matches[0].similarity == 0.79, "a boost reorders, the similarity is reported as it is");
    matches = retrieval::fuse({0.80, 0.79}, {0, 0.05}, {}, {.top_k = 2, .min_similarity = 0.795});
    require(matches.size() == 1 && matches[0].index == 0, "but never lets a document past the gate");

    // MMR: the near twin of the best gives way to something different, while keeping best_text.
    const retrieval::Vector x{1, 0}, twin{0.995f, 0.0998f}, y{0, 1};
    matches = retrieval::fuse({0.9, 0.89, 0.6}, {}, {}, {.top_k = 2, .mmr_lambda = 0.5}, {&x, &twin, &y}, {2, 1, 3});
    require(matches.size() == 2 && matches[0].index == 0 && matches[0].best_text == 2 && matches[1].index == 2 && matches[1].best_text == 3,
            "MMR picks for variety and preserves best_text");
    matches = retrieval::fuse({0.9, 0.8}, {}, {}, {.top_k = 2}, {}, {4, 2});
    require(matches.size() == 2 && matches[0].best_text == 4 && matches[1].best_text == 2, "fuse propagates best_text");
}

Task<> test_cache() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    const MemoryConfig config{.embedding_model = "fake"};
    FakeService service;
    {
        retrieval::Retriever retriever(config, *db);
        retriever.backend = service.backend();
        auto found = co_await retriever.vectors({"芒果", "MC", "芒果", ""});
        require(found.size() == 4 && found[0] && found[1] && found[0] == found[2] && !found[3], "one vector per text; empty has none");
        require(service.requests == 1 && service.texts == 2, "each text embedded once, in one batch");
        require(std::abs(retrieval::dot(*found[0], *found[0]) - 1) < 1e-6, "stored normalized");
        std::ignore = co_await retriever.vectors({"芒果"});
        require(service.requests == 1, "then served from memory");
        require(co_await retriever.backfill({"芒果", "无语", "新的"}) == 0 && service.texts == 4, "backfill embeds only what is missing");
    }
    {
        retrieval::Retriever again(config, *db);
        again.backend = service.backend();
        std::ignore = co_await again.vectors({"芒果", "MC", "无语"});
        require(service.requests == 2, "a new process reads them from the store");
    }
    {
        const MemoryConfig another{.embedding_model = "another"};
        retrieval::Retriever other(another, *db);
        other.backend = service.backend();
        std::ignore = co_await other.vectors({"芒果"});
        require(service.requests == 3, "another model has its own profile");
        require(*db->delete_embeddings_except(other.profile) == 4 &&
                    db->embeddings(other.profile, {retrieval::text_hash("芒果")})->size() == 1,
                "old profiles can be dropped");
    }
    {
        retrieval::Retriever failing(config, *db);
        service.down = true;
        failing.backend = service.backend();
        const auto found = co_await failing.vectors({"没见过的"});
        require(!found[0] && co_await failing.backfill({"没见过的"}) == 1, "a failure leaves the text without a vector");
        require(!co_await failing.query("task", "芒果"), "and a query without one");
        service.down = false;
    }
}

Task<> test_search() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    FakeService service;
    const MemoryConfig config{.embedding_model = "fake"}, offline_config{.embedding_model = "offline"};
    retrieval::Retriever retriever(config, *db);
    retriever.backend = service.backend();
    const std::vector<retrieval::Document> documents{
        {.id = 10, .texts = {"我对芒果过敏"}, .lexical = "我对芒果过敏"},
        {.id = 11, .texts = {"周六一起打 MC"}, .lexical = "周六一起打 MC"},
        {.id = 12, .texts = {"早", "无语"}, .lexical = "早"},
    };
    auto matches = co_await retriever.search("task", "芒果", documents, {.top_k = 1, .min_similarity = 0.5, .lexical = true});
    require(matches.size() == 1 && documents[matches[0].index].id == 10 && *matches[0].similarity > 0.9 && matches[0].best_text == 0,
            "the closest by meaning");
    matches = co_await retriever.search("task", "无语", documents, {.top_k = 3, .min_similarity = 0.5});
    require(matches.size() == 1 && documents[matches[0].index].id == 12 && matches[0].best_text == 1,
            "a document matches through any of its texts and reports the winning text index");
    const std::vector<retrieval::Document> multi_text{
        {.id = 20, .texts = {"早", "芒果", "MC", "无语"}},
    };
    matches = co_await retriever.search("task", "MC", multi_text, {.top_k = 1, .min_similarity = 0.5});
    require(matches.size() == 1 && matches[0].index == 0 && matches[0].best_text == 2, "search records best_text for the third sub-text");
    matches = co_await retriever.search("task", "无语", multi_text, {.top_k = 1, .min_similarity = 0.5});
    require(matches.size() == 1 && matches[0].index == 0 && matches[0].best_text == 3, "search records best_text for the fourth sub-text");
    const usize asked = service.requests;
    std::ignore = co_await retriever.search("task", "无语", documents, {.top_k = 3});
    require(service.requests == asked, "a repeated query is not embedded again");

    service.down = true;
    retrieval::Retriever offline(offline_config, *db);
    offline.backend = service.backend();
    matches = co_await offline.search("task", "周六打MC", documents, {.top_k = 2, .min_similarity = 0.5, .lexical = true});
    require(matches.size() == 1 && documents[matches[0].index].id == 11, "the service down, keywords still find it");
    service.down = false;

    const auto alike = co_await retriever.similarities("芒果过敏", {"芒果冰淇淋", "打 MC"});
    require(alike && (*alike)[0] > 0.9 && (*alike)[1] < 0.2, "document to document likeness");
}

/// "field" mode sends the task beside the query.
Task<> test_instruction_field() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    FakeService service;
    const MemoryConfig config{.embedding_model = "fake", .instruction_mode = "field"};
    retrieval::Retriever retriever(config, *db);
    retriever.backend = service.backend();
    std::ignore = co_await retriever.query("Find stickers", "无语");
    require(service.last_batch == std::vector<std::string>{"无语"} && service.last_instruction == "Find stickers",
            "the query goes bare, the task as the instruction");
    std::ignore = co_await retriever.query("Find chats", "无语");
    require(service.requests == 2, "the same text under another task is another query");

    const auto found = co_await retriever.vectors({"无语的猫"});
    require(found[0] && service.last_batch.front() == "无语的猫" && service.last_instruction.empty(), "documents carry no instruction");
}

/// "none" mode sends the query text bare without task or instruction.
Task<> test_instruction_none() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    FakeService service;
    const MemoryConfig config{.embedding_model = "fake", .instruction_mode = "none"};
    retrieval::Retriever retriever(config, *db);
    retriever.backend = service.backend();
    std::ignore = co_await retriever.query("Find stickers", "无语");
    require(service.last_batch == std::vector<std::string>{"无语"} && service.last_instruction.empty(), "the query goes completely bare");
    std::ignore = co_await retriever.query("Find chats", "无语");
    require(service.requests == 1, "different tasks with the same query text share the cached vector in none mode");
}

Task<> test_embed_missing_and_singleflight() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    FakeService service;
    const MemoryConfig config{.embedding_model = "fake", .instruction_mode = "none"};
    retrieval::Retriever retriever(config, *db);
    retriever.backend = service.backend();

    // 1. embed_missing = false never calls backend for uncached docs, but uses cached docs.
    require(co_await retriever.backfill({"芒果很甜"}) == 0, "backfill one doc");
    const usize req_after_backfill = service.requests;
    const std::vector<retrieval::Document> docs{
        {.id = 1, .texts = {"芒果很甜"}, .hashes = {retrieval::text_hash("芒果很甜")}},
        {.id = 2, .texts = {"未缓存文档"}, .hashes = {retrieval::text_hash("未缓存文档")}},
    };
    auto matches = co_await retriever.search("task", "芒果", docs, {.top_k = 2, .min_similarity = 0.5, .embed_missing = false});
    require(matches.size() == 1 && docs[matches[0].index].id == 1 && service.requests == req_after_backfill + 1,
            "embed_missing=false embeds query only and never backfills missing docs");

    // 2. Concurrent identical queries coalesce into 1 backend request; timeout of leader wakes waiter cleanly.
    lighter::Event gate;
    usize gate_calls = 0;
    retriever.backend = [&](std::vector<std::string> texts, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
        ++gate_calls;
        co_await gate.wait();
        co_return std::vector<retrieval::Vector>(texts.size(), retrieval::Vector{1, 0});
    };
    const auto q1 = [&]() -> Task<std::optional<retrieval::Vector>> { co_return co_await retriever.query("t1", "并发查询"); };
    const auto q2 = [&]() -> Task<std::optional<retrieval::Vector>> {
        gate.set();
        co_return co_await retriever.query("t2", "并发查询");
    };
    auto [r1, r2] = co_await lighter::when_all(q1(), q2());
    require(gate_calls == 1 && r1.has_value() && r2.has_value(),
            "concurrent identical none-mode queries coalesce into one backend request");

    lighter::Event never_set;
    retriever.backend = [&](std::vector<std::string>, std::string) -> Task<Result<std::vector<retrieval::Vector>>> {
        co_await never_set.wait();
        co_return std::vector<retrieval::Vector>{};
    };
    const auto leader = [&]() -> Task<std::optional<retrieval::Vector>> {
        auto timed = co_await lighter::with_timeout(retriever.query("t", "超时查询"), std::chrono::milliseconds(10));
        co_return timed ? *timed : std::nullopt;
    };
    const auto waiter = [&]() -> Task<std::optional<retrieval::Vector>> { co_return co_await retriever.query("t", "超时查询"); };
    auto [tl, tw] = co_await lighter::when_all(leader(), waiter());
    require(!tl.has_value() && !tw.has_value(), "cancelling the leader via timeout wakes waiting coroutine cleanly");
}

} // namespace

int main() {
    try {
        test_vectors_and_text();
        test_lexical();
        test_fusion();
        for (auto *test : {&test_cache, &test_search, &test_instruction_field, &test_instruction_none, &test_http_embeddings,
                           &test_embed_missing_and_singleflight}) {
            lighter::EventLoop loop;
            auto task = test();
            loop.schedule(task);
            loop.run();
            std::ignore = task.value();
        }
        return 0;
    } catch (const std::exception &e) {
        std::fputs(e.what(), stderr);
        std::fputc('\n', stderr);
        return 1;
    }
}
