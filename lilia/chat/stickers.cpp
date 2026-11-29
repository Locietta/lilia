#include <lilia/chat/detail/responder.h>

#include <algorithm>
#include <format>

#include <lilia/log.h>
#include <lilia/net/codec.h>

// Stickers the model sends itself: find_sticker shows it the closest few
// from her pool, send_sticker sends the one it picks.

namespace lilia::chat {

using lighter::Task;
using namespace detail;

namespace {

std::shared_ptr<const Responder::StickerSnapshot> ensure_sticker_cache(Responder *r) {
    const u64 version = r->store.sticker_version;
    const i64 data_version = r->store.data_version();
    if (r->sticker_cache && r->sticker_cache->version == version && data_version > 0 && r->sticker_cache->data_version == data_version) {
        return r->sticker_cache;
    }
    auto pool = r->store.stickers("registered");
    if (pool.has_error()) return {};
    auto next = std::make_shared<Responder::StickerSnapshot>();
    next->version = version;
    next->data_version = data_version;
    next->rows = *std::move(pool);
    next->documents.reserve(next->rows.size());
    for (const auto &sticker : next->rows) {
        auto texts = sticker::embedding_inputs(sticker);
        std::vector<std::string> hashes;
        hashes.reserve(texts.size());
        for (const auto &text : texts) hashes.push_back(text.empty() ? std::string() : retrieval::text_hash(text));
        next->documents.push_back(
            {.id = sticker.id, .texts = std::move(texts), .lexical = sticker::lexical_text(sticker), .hashes = std::move(hashes)});
    }
    r->sticker_cache = next;
    return next;
}

} // namespace

namespace detail {

bool stickers_ready(Responder *r) {
    if (!r->stickers) return false;
    auto ready = r->store.has_stickers("registered");
    return ready.has_value() && *ready;
}

Task<std::vector<store::Sticker>> find_stickers_for(Responder *r, std::string feeling, usize count, std::string dense_query,
                                                    double mmr_lambda) {
    if (!r->stickers) co_return std::vector<store::Sticker>{};
    auto snapshot = ensure_sticker_cache(r);
    if (!snapshot || snapshot->rows.empty()) co_return std::vector<store::Sticker>{};
    count = std::max<usize>(count, 1);
    // Live memory is the normal path: embeddings plus BM25 over tags,
    // description and usage. Uniform sampling is only the no-memory fallback.
    if (!r->memory) co_return sticker::match(snapshot->rows, feeling, count, r->rng);
    const auto matches = co_await r->memory->retriever.search(
        retrieval::k_sticker_task, dense_query.empty() ? std::move(feeling) : std::move(dense_query), snapshot->documents,
        {.top_k = count, .lexical = true, .mmr_lambda = mmr_lambda, .embed_missing = false});
    std::vector<store::Sticker> found;
    found.reserve(matches.size());
    for (const auto &match : matches) found.push_back(snapshot->rows[match.index]);
    co_return found;
}

Task<std::vector<store::Sticker>> find_stickers(Responder *r, std::string feeling) {
    co_return co_await find_stickers_for(r, std::move(feeling), r->config.stickers.candidates);
}

Task<bool> send_sticker(Responder *r, store::ChatKey chat, store::Sticker sticker) {
    const auto bytes = r->stickers ? r->stickers->read(sticker) : std::nullopt;
    if (!bytes) co_return false;
    onebot::Segment image{.type = "image"};
    image.data["file"] = "base64://" + net::base64_encode(*bytes);
    image.data["sub_type"] = i64{1};
    image.data["summary"] = "[动画表情]";
    const auto id = co_await send_message(r, chat, {std::move(image)});
    if (!id) co_return false;
    // The stored copy names the sticker instead of carrying its bytes.
    auto stored = r->store.add_message({
        .chat = chat,
        .message_id = *id,
        .sender_id = r->self.user_id,
        .sender_name = r->self_name(chat),
        .time = r->now(),
        .segments_json = std::format(R"([{{"type":"image","data":{{"file":"sticker:{}","sub_type":1}}}}])", sticker.sha1),
        .text = std::format("[表情: {}]", sticker.description),
        .from_self = true,
    });
    if (stored.has_error()) log::error("cannot record sent sticker: {}", stored.error().message());
    std::ignore = r->store.sticker_used(sticker.id, r->now());
    const i64 sent_at = r->now();
    r->chats[chat].last_sticker = sent_at;
    r->chats[chat].flow.last_self_reply = sent_at;
    // How the group takes it is evidence of what the sticker is for.
    if (r->stickers && chat.type == "group") r->stickers->observe_own(chat.id, sticker.id);
    log::info("{} sent sticker {}: [{}] {}", describe(chat), sticker::handle(sticker), sticker.tags, sticker.description);
    co_return true;
}

} // namespace detail

} // namespace lilia::chat
