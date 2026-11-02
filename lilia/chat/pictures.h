#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <lilia/chat/session.h>
#include <lilia/image/preview.h>
#include <lilia/provider/history.h>
#include <lilia/store/store.h>

namespace lilia::chat {

// Models see the pictures of a chat themselves (2026-10-19): a photo is not
// described in advance (one sentence about a picture seen once says little),
// it goes to the model as an image beside its line. Stickers the collection
// has learned read as their description instead; one it has not learned yet
// goes as a picture too.

/// Successful pictures read from the media archive, shared by content hash.
/// Chat failures use the original native path spelling; viewers do not consult them.
struct PictureCache {
    using Clock = std::chrono::steady_clock;
    std::copyable_function<Clock::time_point()> now = &Clock::now;
    std::unordered_map<std::string, std::optional<image::Picture>> by_sha1;
    /// Viewer previews always contain re-encoded pixels, unlike passthrough pictures.
    std::unordered_map<std::string, std::optional<image::Picture>> validated_by_sha1;
    /// At most 256 chat failures, expiring after one minute to allow repairs.
    std::unordered_map<std::filesystem::path::string_type, Clock::time_point> chat_failures;

    /// Both success caches share a 64 MiB payload budget and a 256-entry limit.
    /// Validated entries must be usable viewer previews (PNG/JPEG only).
    void remember(const std::string &sha1, const std::optional<image::Picture> &picture, bool validated = false);
    void remember_chat_failure(const std::filesystem::path &path);
};

/// The pictures of `rows` models should be shown, by row: the stored photos,
/// and stickers stored without a description (hers have none: what she
/// sends is not archived, but a replay may give her lines with pictures). Read
/// from the archive under `data_dir`, sized by image::for_model.
Pictures pictures_of(store::Store &store, const std::filesystem::path &data_dir, const std::vector<store::StoredMessage> &rows,
                     PictureCache &cache);

} // namespace lilia::chat
