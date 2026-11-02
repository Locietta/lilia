#include "pictures.h"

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
    if (!picture) return;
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

Pictures pictures_of(store::Store &store, const std::filesystem::path &data_dir, const std::vector<store::StoredMessage> &rows,
                     PictureCache &cache) {
    Pictures out;
    for (const auto &row : rows) {
        auto media = store.message_media(row.chat, row.message_id);
        if (!media.has_value()) continue;
        for (const auto &record : *media) {
            if (record.status != "stored" || record.sha1.empty()) continue;
            if (record.kind != "image" && !(record.kind == "sticker" && record.description.empty())) continue;
            const auto found = cache.by_sha1.find(record.sha1);
            auto picture = found != cache.by_sha1.end() ? found->second : load(data_dir / record.path);
            if (found == cache.by_sha1.end()) cache.remember(record.sha1, picture);
            if (!picture) continue;
            auto &shown = out[row.row_id];
            shown.parts.push_back(provider::ImagePart{.media_type = picture->media_type, .data = net::base64_encode(picture->bytes)});
            shown.notes.push_back(image::animation_note(*picture));
        }
    }
    return out;
}

} // namespace lilia::chat
