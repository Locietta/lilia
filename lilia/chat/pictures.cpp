#include "pictures.h"

#include <algorithm>
#include <fstream>
#include <sstream>

#include <lilia/image/preview.h>
#include <lilia/net/codec.h>

namespace lilia::chat {

namespace {

std::optional<image::Picture> load(const std::filesystem::path &file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::nullopt;
    std::ostringstream bytes;
    bytes << in.rdbuf();
    return image::for_model(bytes.str());
}

} // namespace

const CachedPicture *PictureCache::remember(const std::string &sha1, const std::optional<image::Picture> &picture, bool validated) {
    // A failed local copy says nothing about other files with the same hash.
    if (!picture || (validated && picture->media_type != "image/png" && picture->media_type != "image/jpeg")) return nullptr;
    constexpr usize budget = 88 * 1024 * 1024;
    CachedPicture entry{
        .media_type = picture->media_type,
        .base64 = net::base64_encode(picture->bytes),
        .animation_note = image::animation_note(*picture),
        .animated = picture->animated,
    };
    const usize incoming = entry.base64.size();
    if (incoming > budget) return nullptr;
    auto &cache = validated ? validated_by_sha1 : by_sha1;
    cache.erase(sha1);
    usize retained = 0;
    for (const auto *entries : {&by_sha1, &validated_by_sha1})
        for (const auto &[hash, value] : *entries) retained += value.base64.size();
    if (retained > budget - incoming || by_sha1.size() + validated_by_sha1.size() >= 256) {
        by_sha1.clear();
        validated_by_sha1.clear();
    }
    return &cache.emplace(sha1, std::move(entry)).first->second;
}

void PictureCache::remember_chat_failure(const std::filesystem::path &path) {
    const auto &key = path.native();
    const auto inserted_at = now();
    std::erase_if(chat_failures, [inserted_at](const auto &entry) { return entry.second <= inserted_at; });
    if (chat_failures.size() >= 256 && !chat_failures.contains(key)) {
        const auto oldest = std::ranges::min_element(chat_failures, {}, [](const auto &entry) { return entry.second; });
        chat_failures.erase(oldest);
    }
    chat_failures.insert_or_assign(key, inserted_at + std::chrono::minutes(1));
}

constexpr usize k_metadata_cache_cap = 512;

void PictureCache::remember_resolution(const std::string &sha1, std::string resolution) {
    if (sha1.empty() || resolution.empty()) return;
    if (const auto it = resolution_by_sha1.find(sha1); it != resolution_by_sha1.end()) {
        it->second = std::move(resolution);
        return;
    }
    while (resolution_by_sha1.size() >= k_metadata_cache_cap && !resolution_order.empty()) {
        resolution_by_sha1.erase(resolution_order.front());
        resolution_order.pop_front();
    }
    if (resolution_by_sha1.size() >= k_metadata_cache_cap) resolution_by_sha1.clear();
    resolution_by_sha1.emplace(sha1, std::move(resolution));
    resolution_order.push_back(sha1);
}

std::optional<std::string> PictureCache::resolution_of(const std::string &sha1) const {
    if (const auto it = resolution_by_sha1.find(sha1); it != resolution_by_sha1.end()) return it->second;
    return std::nullopt;
}

void PictureCache::mark_decision_blocked(const std::string &sha1) {
    if (sha1.empty() || decision_blocked_by_sha1.contains(sha1)) return;
    while (decision_blocked_by_sha1.size() >= k_metadata_cache_cap && !decision_blocked_order.empty()) {
        decision_blocked_by_sha1.erase(decision_blocked_order.front());
        decision_blocked_order.pop_front();
    }
    if (decision_blocked_by_sha1.size() >= k_metadata_cache_cap) decision_blocked_by_sha1.clear();
    decision_blocked_by_sha1.insert(sha1);
    decision_blocked_order.push_back(sha1);
}

bool PictureCache::is_decision_blocked(const std::string &sha1) const { return !sha1.empty() && decision_blocked_by_sha1.contains(sha1); }

bool is_shown_chat_media(const store::MediaRecord &record) {
    if (record.status != "stored" || record.sha1.empty()) return false;
    return record.kind == "image" || (record.kind == "sticker" && record.description.empty());
}

Pictures pictures_of_media(const std::filesystem::path &data_dir, const std::vector<store::StoredMessage> &rows,
                           const std::map<i64, std::vector<store::MediaRecord>> &media_by_message, PictureCache &cache, i64 after_row) {
    Pictures out;
    const auto now = cache.now();
    std::erase_if(cache.chat_failures, [now](const auto &entry) { return entry.second <= now; });
    for (const auto &row : rows) {
        if (row.row_id <= after_row) continue;
        const auto media = media_by_message.find(row.message_id);
        if (media == media_by_message.end()) continue;
        for (const auto &record : media->second) {
            if (!is_shown_chat_media(record)) continue;
            const CachedPicture *cached = nullptr;
            std::optional<CachedPicture> uncached;
            if (const auto found = cache.by_sha1.find(record.sha1); found != cache.by_sha1.end()) {
                cached = &found->second;
            } else {
                const auto path = data_dir / record.path;
                // Native string equality preserves UNC, drive-relative and
                // extended-length separator spellings, as well as symlink/..
                // semantics. Use the original path for I/O too.
                const auto &key = path.native();
                if (const auto failed = cache.chat_failures.find(key); failed != cache.chat_failures.end()) {
                    if (failed->second > cache.now()) continue;
                    cache.chat_failures.erase(failed);
                }
                const auto picture = load(path);
                if (!picture) {
                    cache.remember_chat_failure(path);
                    continue;
                }
                cache.chat_failures.erase(key);
                cached = cache.remember(record.sha1, picture);
                if (!cached) {
                    uncached = CachedPicture{
                        .media_type = picture->media_type,
                        .base64 = net::base64_encode(picture->bytes),
                        .animation_note = image::animation_note(*picture),
                        .animated = picture->animated,
                    };
                    cached = &*uncached;
                }
            }
            auto &shown = out[row.row_id];
            shown.parts.push_back(provider::ImagePart{.media_type = cached->media_type, .data = cached->base64});
            shown.notes.push_back(cached->animation_note);
            shown.sha1s.push_back(record.sha1);
        }
    }
    return out;
}

Pictures pictures_of(store::Store &store, const std::filesystem::path &data_dir, const std::vector<store::StoredMessage> &rows,
                     PictureCache &cache) {
    if (rows.empty()) return {};
    std::map<store::ChatKey, std::vector<i64>> ids_by_chat;
    for (const auto &row : rows) ids_by_chat[row.chat].push_back(row.message_id);
    if (ids_by_chat.size() == 1) {
        const auto &[chat, ids] = *ids_by_chat.begin();
        auto media = store.messages_media(chat, ids);
        if (!media.has_value()) return {};
        return pictures_of_media(data_dir, rows, *media, cache);
    }
    Pictures out;
    for (const auto &[chat, ids] : ids_by_chat) {
        auto media = store.messages_media(chat, ids);
        if (!media.has_value()) continue;
        std::vector<store::StoredMessage> chat_rows;
        for (const auto &row : rows) {
            if (row.chat == chat) chat_rows.push_back(row);
        }
        auto partial = pictures_of_media(data_dir, chat_rows, *media, cache);
        for (auto &[row_id, attachment] : partial) out.emplace(row_id, std::move(attachment));
    }
    return out;
}

} // namespace lilia::chat
