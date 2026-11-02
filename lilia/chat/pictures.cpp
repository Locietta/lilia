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

void PictureCache::remember(const std::string &sha1, const std::optional<image::Picture> &picture, bool validated) {
    // A failed local copy says nothing about other files with the same hash.
    if (!picture || (validated && picture->media_type != "image/png" && picture->media_type != "image/jpeg")) return;
    constexpr usize budget = 64 * 1024 * 1024;
    const usize incoming = picture->bytes.size();
    if (incoming > budget) return;
    auto &cache = validated ? validated_by_sha1 : by_sha1;
    cache.erase(sha1);
    usize retained = 0;
    for (const auto *entries : {&by_sha1, &validated_by_sha1})
        for (const auto &[hash, value] : *entries)
            if (value) retained += value->bytes.size();
    if (retained > budget - incoming || by_sha1.size() + validated_by_sha1.size() >= 256) {
        by_sha1.clear();
        validated_by_sha1.clear();
    }
    cache.emplace(sha1, picture);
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

Pictures pictures_of(store::Store &store, const std::filesystem::path &data_dir, const std::vector<store::StoredMessage> &rows,
                     PictureCache &cache) {
    Pictures out;
    const auto now = cache.now();
    std::erase_if(cache.chat_failures, [now](const auto &entry) { return entry.second <= now; });
    for (const auto &row : rows) {
        auto media = store.message_media(row.chat, row.message_id);
        if (!media.has_value()) continue;
        for (const auto &record : *media) {
            if (record.status != "stored" || record.sha1.empty()) continue;
            if (record.kind != "image" && !(record.kind == "sticker" && record.description.empty())) continue;
            const auto found = cache.by_sha1.find(record.sha1);
            std::optional<image::Picture> picture;
            if (found != cache.by_sha1.end()) {
                picture = found->second;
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
                picture = load(path);
                if (!picture) {
                    cache.remember_chat_failure(path);
                    continue;
                }
                cache.chat_failures.erase(key);
                cache.remember(record.sha1, picture);
            }
            if (!picture) continue;
            auto &shown = out[row.row_id];
            shown.parts.push_back(provider::ImagePart{.media_type = picture->media_type, .data = net::base64_encode(picture->bytes)});
            shown.notes.push_back(image::animation_note(*picture));
        }
    }
    return out;
}

} // namespace lilia::chat
