#include "pictures.h"

#include <format>
#include <fstream>
#include <sstream>

#include <lilia/image/preview.h>
#include <lilia/net/codec.h>

namespace lilia::chat {

namespace {

/// Pictures kept in memory at most; past it the cache starts over.
constexpr usize k_cached_pictures = 256;

std::optional<image::Picture> load(const std::filesystem::path &file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::nullopt;
    std::ostringstream bytes;
    bytes << in.rdbuf();
    return image::for_model(bytes.str());
}

} // namespace

Pictures pictures_of(store::Store &store, const std::filesystem::path &data_dir, const std::vector<store::StoredMessage> &rows,
                     PictureCache &cache, usize max_rows, PictureBudget *budget) {
    PictureBudget local;
    auto &limits = budget ? *budget : local;
    Pictures out;
    for (usize scanned = 0;
         scanned < rows.size() && scanned < max_rows && limits.images < limits.max_images && limits.attempts < limits.max_attempts;
         ++scanned) {
        const auto &row = rows[scanned];
        auto media = store.message_media(row.chat, row.message_id);
        if (!media.has_value()) continue;
        for (const auto &record : *media) {
            if (limits.images >= limits.max_images) break;
            if (record.status != "stored" || record.sha1.empty()) continue;
            if (record.kind != "image" && !(record.kind == "sticker" && record.description.empty())) continue;
            auto found = cache.by_sha1.find(record.sha1);
            if (found == cache.by_sha1.end()) {
                if (limits.attempts >= limits.max_attempts) break;
                ++limits.attempts;
                if (cache.by_sha1.size() >= k_cached_pictures) cache.by_sha1.clear();
                found = cache.by_sha1.emplace(record.sha1, load(data_dir / record.path)).first;
            }
            if (!found->second) continue;
            auto &shown = out[row.row_id];
            shown.parts.push_back(
                provider::ImagePart{.media_type = found->second->media_type, .data = net::base64_encode(found->second->bytes)});
            shown.notes.push_back(
                found->second->animated ?
                    std::format("（这是动图，共 {} 帧，已取帧拼成一张图，按从左到右、从上到下排列）", found->second->frame_count) :
                    std::string());
            ++limits.images;
        }
    }
    return out;
}

} // namespace lilia::chat
