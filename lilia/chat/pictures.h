#pragma once

#include <chrono>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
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

/// A model-ready picture encoded once as base64, shared by content hash.
struct CachedPicture {
    std::string media_type;
    std::string base64;
    std::string animation_note;
    bool animated = false;
};

/// Successful pictures read from the media archive, shared by content hash.
/// Chat failures use the original native path spelling; viewers do not consult them.
struct PictureCache {
    using Clock = std::chrono::steady_clock;
    std::copyable_function<Clock::time_point()> now = &Clock::now;
    std::unordered_map<std::string, CachedPicture> by_sha1;
    /// Viewer previews always contain re-encoded pixels, unlike passthrough pictures.
    std::unordered_map<std::string, CachedPicture> validated_by_sha1;
    /// At most 256 chat failures, expiring after one minute to allow repairs.
    std::unordered_map<std::filesystem::path::string_type, Clock::time_point> chat_failures;
    /// Cached per-image resolution decision ("high" / "medium") keyed by SHA-1,
    /// kept separately from base64 payload eviction so resolution stays stable.
    std::unordered_map<std::string, std::string> resolution_by_sha1;
    std::deque<std::string> resolution_order;
    /// Negative cache of image SHA-1s rejected by decision content-policy blocks
    /// (e.g. HTTP 400 prohibited_content), so they are never re-submitted to decision models.
    std::unordered_set<std::string> decision_blocked_by_sha1;
    std::deque<std::string> decision_blocked_order;

    /// Both success caches share an 88 MiB base64 payload budget (~64 MiB raw) and a 256-entry limit.
    /// Validated entries must be usable viewer previews (PNG/JPEG only).
    /// Returns the cached entry on success, or nullptr if rejected/not cached.
    const CachedPicture *remember(const std::string &sha1, const std::optional<image::Picture> &picture, bool validated = false);
    void remember_chat_failure(const std::filesystem::path &path);
    void remember_resolution(const std::string &sha1, std::string resolution);
    std::optional<std::string> resolution_of(const std::string &sha1) const;
    void mark_decision_blocked(const std::string &sha1);
    bool is_decision_blocked(const std::string &sha1) const;
};

/// Whether a stored media record is shown inline as a chat picture.
bool is_shown_chat_media(const store::MediaRecord &record);

/// Loads inline chat pictures for `rows` (only rows with `row_id > after_row`)
/// from pre-fetched media records grouped by `message_id`.
Pictures pictures_of_media(const std::filesystem::path &data_dir, const std::vector<store::StoredMessage> &rows,
                           const std::map<i64, std::vector<store::MediaRecord>> &media_by_message, PictureCache &cache, i64 after_row = 0);

/// The pictures of `rows` models should be shown, by row: the stored photos,
/// and stickers stored without a description (hers have none: what she
/// sends is not archived, but a replay may give her lines with pictures). Read
/// from the archive under `data_dir`, sized by image::for_model.
Pictures pictures_of(store::Store &store, const std::filesystem::path &data_dir, const std::vector<store::StoredMessage> &rows,
                     PictureCache &cache);

} // namespace lilia::chat
