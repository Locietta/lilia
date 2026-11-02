#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <lighter/types.hpp>

namespace lilia::image {

using namespace lighter::types;

// Pictures for vision models. A model reads a picture as at most ~1.5k pixels
// a side anyway, and the model's window sends its pictures with every
// round, so large ones go smaller.

struct Picture {
    std::string media_type; ///< "image/png", "image/jpeg", ...
    std::string bytes;
    bool animated = false;
    u32 frame_count = 1; ///< Total frames in the source GIF.
};

/// Default decode budget, counted across all GIF canvas frames.
inline constexpr u64 default_max_pixels = u64{40} << 20;

/// Empty for still pictures; tagging keeps its more specific motion instruction.
std::string animation_note(const Picture &picture, bool tagging = false);

/// Animated GIFs become a JPEG contact sheet of up to six frames. Other
/// pictures stay as they are when small (each side at most `max_side`, at most
/// `max_bytes`); otherwise PNG, JPEG and one-frame GIFs are decoded over white,
/// scaled to fit `max_side` and encoded as JPEG. A small WebP goes as it is
/// (it cannot be decoded here). nullopt when it is no picture, or too large to
/// decode.
/// `validate_small` returns a clean encoding of decoded pixels (PNG for alpha,
/// JPEG otherwise), including small pictures. `max_pixels` bounds decoded
/// pixels, counted across all canvas frames for animations. GIFs with more
/// than 4096 frames are rejected before decoding regardless of canvas size.
std::optional<Picture> for_model(std::string_view bytes, u32 max_side = 1024, usize max_bytes = 400 * 1024, bool validate_small = false,
                                 u64 max_pixels = default_max_pixels);

} // namespace lilia::image
