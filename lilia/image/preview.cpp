#include "preview.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <memory>
#include <vector>

// Static, so nothing else that links stb can clash; only the formats QQ
// pictures come in, since these files come from strangers.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_GIF
#define STBI_NO_STDIO
#include <stb_image.h>
#define STB_IMAGE_RESIZE_STATIC
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include <stb_image_resize2.h>
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include <stb_image_write.h>

namespace lilia::image {

std::string animation_note(const Picture &picture, bool tagging) {
    if (!picture.animated) return {};
    if (tagging)
        return std::format("这是一张动图，共 {} 帧；图里已按时间取帧拼在一起（从左到右、从上到下），说清帧间的动作和变化。",
                           picture.frame_count);
    return std::format("（这是动图，共 {} 帧，已取帧拼成一张图，按从左到右、从上到下排列）", picture.frame_count);
}

namespace {

std::string_view media_type_of(std::string_view bytes) {
    if (bytes.starts_with("\x89PNG")) return "image/png";
    if (bytes.starts_with("\xFF\xD8\xFF")) return "image/jpeg";
    if (bytes.starts_with("GIF8")) return "image/gif";
    if (bytes.starts_with("RIFF") && bytes.size() >= 12 && bytes.substr(8, 4) == "WEBP") return "image/webp";
    return {};
}

struct GifControl {
    usize begin = 0;
    usize end = 0;
    u8 disposal = 0;
    bool transparent = false;
    u8 transparent_index = 0;
};

struct GifFrame {
    usize begin = 0;
    usize end = 0;
    GifControl control;
    u16 left = 0;
    u16 top = 0;
    u16 width = 0;
    u16 height = 0;
};

struct GifInfo {
    usize header_end = 0;
    std::array<u8, 4> background{};
    std::vector<GifFrame> frames;
};

/// Walk the blocks and cap total frame pixels before decoding. Retain only the
/// ranges needed to decode each image independently.
std::optional<GifInfo> gif_info(std::string_view bytes, u64 pixels_per_frame, u64 max_pixels) {
    if (bytes.size() < 13) return std::nullopt;
    usize at = 13;
    const auto byte = [&bytes](usize index) { return static_cast<u8>(bytes[index]); };
    const auto word = [&byte](usize index) { return static_cast<u16>(byte(index) | (u16(byte(index + 1)) << 8)); };
    const auto skip = [&bytes, &at](usize length) {
        if (length > bytes.size() - at) return false;
        at += length;
        return true;
    };
    const auto skip_blocks = [&]() {
        while (at < bytes.size()) {
            const auto length = byte(at++);
            if (length == 0) return true;
            if (!skip(length)) return false;
        }
        return false;
    };
    const u8 flags = byte(10);
    const u8 background_index = byte(11);
    std::array<u8, 4> background{};
    if (flags & 0x80) {
        const usize table_size = usize{2} << (flags & 7);
        if (!skip(3 * table_size)) return std::nullopt;
        if (background_index < table_size) {
            const usize colour = 13 + static_cast<usize>(background_index) * 3;
            background = {byte(colour), byte(colour + 1), byte(colour + 2), 255};
        }
    }

    GifInfo info{.header_end = at, .background = background};
    GifControl control;
    while (at < bytes.size()) {
        const usize begin = at;
        const auto tag = byte(at++);
        if (tag == 0x3b) {
            if (info.frames.empty()) return std::nullopt;
            return info;
        }
        if (tag == 0x21) {
            if (at == bytes.size()) return std::nullopt;
            const auto extension = byte(at++);
            const usize payload = at;
            if (!skip_blocks()) return std::nullopt;
            if (extension == 0xf9) {
                control = {.begin = begin, .end = at};
                if (byte(payload) == 4) {
                    control.disposal = (byte(payload + 1) >> 2) & 7;
                    control.transparent = (byte(payload + 1) & 1) != 0;
                    if (control.transparent) control.transparent_index = byte(payload + 4);
                }
            } else if (extension == 0x01) {
                // Plain text is a graphic rendering block too, so it consumes
                // the preceding graphic control extension.
                control = {};
            }
        } else if (tag == 0x2c) {
            if (bytes.size() - at < 9) return std::nullopt;
            GifFrame frame{
                .begin = begin, .control = control, .left = word(at), .top = word(at + 2), .width = word(at + 4), .height = word(at + 6)};
            const u8 local_flags = byte(at + 8);
            at += 9;
            const usize count = info.frames.size() + 1;
            if (count > 4096 || (count > 1 && pixels_per_frame > max_pixels / count)) return std::nullopt;
            if ((local_flags & 0x80) && !skip(3 * (usize{2} << (local_flags & 7)))) return std::nullopt;
            if (!skip(1) || !skip_blocks()) return std::nullopt;
            frame.end = at;
            info.frames.push_back(frame);
            control = {};
        } else {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::vector<u8> flatten(const stbi_uc *rgba, usize pixels) {
    std::vector<u8> rgb(pixels * 3);
    for (usize i = 0; i < pixels; ++i) {
        const u32 alpha = rgba[i * 4 + 3];
        for (usize c = 0; c < 3; ++c) rgb[i * 3 + c] = static_cast<u8>((rgba[i * 4 + c] * alpha + 255 * (255 - alpha) + 127) / 255);
    }
    return rgb;
}

std::optional<Picture> jpeg(const std::vector<u8> &rgb, int width, int height, u32 frame_count = 1) {
    Picture out{.media_type = "image/jpeg", .animated = frame_count > 1, .frame_count = frame_count};
    const auto append = [](void *context, void *chunk, int length) {
        static_cast<std::string *>(context)->append(static_cast<const char *>(chunk), static_cast<usize>(length));
    };
    if (!stbi_write_jpg_to_func(append, &out.bytes, width, height, 3, rgb.data(), 85)) return std::nullopt;
    return out;
}

std::optional<Picture> gif_contact_sheet(std::string_view bytes, const GifInfo &gif, int width, int height, u32 max_side) {
    const int count = static_cast<int>(gif.frames.size());
    const int shown = std::min(count, 6);
    const int columns = shown <= 4 ? 2 : 3;
    const int rows = shown == 2 ? 1 : 2;
    max_side = std::min(max_side, u32{65535}); // JPEG dimensions are 16-bit.
    if (max_side < static_cast<u32>(std::max(columns, rows))) return std::nullopt;

    const int natural_width = width + 2;
    const int natural_height = height + 2;
    const double scale = std::min(1.0, static_cast<double>(max_side) / std::max(natural_width * columns, natural_height * rows));
    const int cell_width = std::max(1, static_cast<int>(std::floor(natural_width * scale)));
    const int cell_height = std::max(1, static_cast<int>(std::floor(natural_height * scale)));
    const int out_width = cell_width * columns;
    const int out_height = cell_height * rows;
    std::vector<u8> sheet(static_cast<usize>(out_width) * static_cast<usize>(out_height) * 3, 255);
    const usize pixels = static_cast<usize>(width) * static_cast<usize>(height);
    std::vector<u8> canvas(pixels * 4);
    auto initial_background = gif.background;
    // The first frame controls only the initial canvas transparency.
    const auto &first = gif.frames.front().control;
    if (first.transparent) initial_background[3] = 0;
    for (usize i = 0; i < pixels; ++i) std::copy_n(initial_background.data(), 4, canvas.data() + i * 4);
    std::vector<u8> previous;

    int sampled = 0;
    for (usize index = 0; index < gif.frames.size(); ++index) {
        const auto &frame = gif.frames[index];
        if (frame.width == 0 || frame.height == 0 || frame.left + frame.width > width || frame.top + frame.height > height)
            return std::nullopt;

        std::string single(bytes.substr(0, gif.header_end));
        // stb fills untouched pixels with the logical background when its
        // index is nonzero. Each independent decode must start transparent.
        single[11] = 0;
        single.append(bytes.substr(frame.control.begin, frame.control.end - frame.control.begin));
        const usize descriptor = single.size();
        single.append(bytes.substr(frame.begin, frame.end - frame.begin));
        // Decode only the image rectangle. Its position belongs to our canvas,
        // not the independent one-frame GIF passed to stb.
        for (const usize at : {usize{6}, descriptor + 5}) {
            single[at] = static_cast<char>(frame.width & 0xff);
            single[at + 1] = static_cast<char>(frame.width >> 8);
            single[at + 2] = static_cast<char>(frame.height & 0xff);
            single[at + 3] = static_cast<char>(frame.height >> 8);
        }
        std::fill_n(single.data() + descriptor + 1, 4, '\0');
        single.push_back('\x3b');
        int decoded_width = 0;
        int decoded_height = 0;
        int channels = 0;
        std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> rgba(stbi_load_from_memory(reinterpret_cast<const stbi_uc *>(single.data()),
                                                                                        static_cast<int>(single.size()), &decoded_width,
                                                                                        &decoded_height, &channels, 4),
                                                                  &stbi_image_free);
        if (!rgba || decoded_width != frame.width || decoded_height != frame.height) return std::nullopt;

        if (frame.control.disposal == 3) previous = canvas;
        for (int y = frame.top; y < frame.top + frame.height; ++y) {
            for (int x = frame.left; x < frame.left + frame.width; ++x) {
                const usize pixel = (static_cast<usize>(y) * width + x) * 4;
                const usize source = (static_cast<usize>(y - frame.top) * decoded_width + x - frame.left) * 4;
                if (rgba.get()[source + 3] != 0) std::copy_n(rgba.get() + source, 4, canvas.data() + pixel);
            }
        }

        const usize next_sample = static_cast<usize>(sampled) * static_cast<usize>(count - 1) / static_cast<usize>(shown - 1);
        if (index == next_sample) {
            const int left = (sampled % columns) * cell_width;
            const int top = (sampled / columns) * cell_height;
            const int border = cell_width > 2 && cell_height > 2 ? 1 : 0;
            if (border) {
                for (int y = 0; y < cell_height; ++y) {
                    for (int x = 0; x < cell_width; ++x) {
                        if (x == 0 || y == 0 || x == cell_width - 1 || y == cell_height - 1) {
                            const usize pixel = (static_cast<usize>(top + y) * out_width + left + x) * 3;
                            std::fill_n(sheet.data() + pixel, 3, u8{192});
                        }
                    }
                }
            }
            const int available_width = cell_width - 2 * border;
            const int available_height = cell_height - 2 * border;
            const double frame_scale =
                std::min(static_cast<double>(available_width) / width, static_cast<double>(available_height) / height);
            const int frame_width = std::max(1, static_cast<int>(std::lround(width * frame_scale)));
            const int frame_height = std::max(1, static_cast<int>(std::lround(height * frame_scale)));
            const int x = left + (cell_width - frame_width) / 2;
            const int y = top + (cell_height - frame_height) / 2;
            const usize offset = (static_cast<usize>(y) * out_width + x) * 3;
            const auto rgb = flatten(canvas.data(), pixels);
            if (!stbir_resize_uint8_srgb(rgb.data(), width, height, width * 3, sheet.data() + offset, frame_width, frame_height,
                                         out_width * 3, STBIR_RGB))
                return std::nullopt;
            ++sampled;
        }

        if (frame.control.disposal == 2) {
            // Disposal covers the whole image rectangle, including pixels
            // which were transparent in this frame. Viewers clear transparent
            // frames to transparency, and opaque frames to the palette background.
            auto background = gif.background;
            if (frame.control.transparent) background[3] = 0;
            for (int y = frame.top; y < frame.top + frame.height; ++y) {
                for (int x = frame.left; x < frame.left + frame.width; ++x) {
                    const usize pixel = (static_cast<usize>(y) * width + x) * 4;
                    std::copy_n(background.data(), 4, canvas.data() + pixel);
                }
            }
        } else if (frame.control.disposal == 3) {
            canvas.swap(previous);
        }
    }
    return jpeg(sheet, out_width, out_height, static_cast<u32>(count));
}

} // namespace

std::optional<Picture> for_model(std::string_view bytes, u32 max_side, usize max_bytes, bool validate_small, u64 max_pixels) {
    const auto media_type = media_type_of(bytes);
    if (media_type.empty()) return std::nullopt;
    if (media_type == "image/webp") {
        if (bytes.size() > max_bytes) return std::nullopt;
        return Picture{.media_type = std::string(media_type), .bytes = std::string(bytes)};
    }
    const auto *data = reinterpret_cast<const stbi_uc *>(bytes.data());
    const int size = static_cast<int>(std::min<usize>(bytes.size(), 0x7fffffff));
    int width = 0;
    int height = 0;
    int channels = 0;
    if (!stbi_info_from_memory(data, size, &width, &height, &channels) || width <= 0 || height <= 0) return std::nullopt;
    const bool small = static_cast<u32>(std::max(width, height)) <= max_side && bytes.size() <= max_bytes;
    std::optional<GifInfo> gif;
    if (media_type == "image/gif") {
        gif = gif_info(bytes.substr(0, static_cast<usize>(size)), u64(width) * u64(height), max_pixels);
        if (!gif) return std::nullopt;
    }
    if (small && !validate_small && (!gif || gif->frames.size() == 1))
        return Picture{.media_type = std::string(media_type), .bytes = std::string(bytes)};
    if (u64(width) * u64(height) > max_pixels) return std::nullopt;

    if (gif && gif->frames.size() > 1) return gif_contact_sheet(bytes.substr(0, static_cast<usize>(size)), *gif, width, height, max_side);

    // Start the independent still decode transparent, then restore the logical
    // background outside its image rectangle ourselves (as for animations).
    std::string still;
    if (gif) {
        still = bytes.substr(0, static_cast<usize>(size));
        still[11] = 0;
        data = reinterpret_cast<const stbi_uc *>(still.data());
    }
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> rgba(stbi_load_from_memory(data, size, &width, &height, &channels, 4),
                                                              &stbi_image_free);
    if (!rgba) return std::nullopt;
    if (gif) {
        const auto &frame = gif->frames.front();
        if (frame.left + frame.width > width || frame.top + frame.height > height) return std::nullopt;
        auto background = gif->background;
        if (frame.control.transparent) background = {};
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                if (x < frame.left || x >= frame.left + frame.width || y < frame.top || y >= frame.top + frame.height)
                    std::copy_n(background.data(), 4, rgba.get() + (static_cast<usize>(y) * width + x) * 4);
            }
        }
    }
    const usize pixels = static_cast<usize>(width) * static_cast<usize>(height);
    if (validate_small) {
        bool alpha = false;
        for (usize i = 0; i < pixels; ++i) alpha |= rgba.get()[i * 4 + 3] != 255;
        if (alpha) {
            const double scale = std::min(1.0, static_cast<double>(max_side) / std::max(width, height));
            const int out_width = std::max(1, static_cast<int>(std::lround(width * scale)));
            const int out_height = std::max(1, static_cast<int>(std::lround(height * scale)));
            std::vector<u8> scaled(static_cast<usize>(out_width) * out_height * 4);
            if (!stbir_resize_uint8_srgb(rgba.get(), width, height, width * 4, scaled.data(), out_width, out_height, out_width * 4,
                                         STBIR_RGBA))
                return std::nullopt;
            Picture out{.media_type = "image/png"};
            const auto append = [](void *context, void *chunk, int length) {
                static_cast<std::string *>(context)->append(static_cast<const char *>(chunk), static_cast<usize>(length));
            };
            if (!stbi_write_png_to_func(append, &out.bytes, out_width, out_height, 4, scaled.data(), out_width * 4)) return std::nullopt;
            return out;
        }
        if (small) return jpeg(flatten(rgba.get(), pixels), width, height);
    }
    const auto rgb = flatten(rgba.get(), pixels);
    const double scale = std::min(1.0, static_cast<double>(max_side) / std::max(width, height));
    const int out_width = std::max(1, static_cast<int>(std::lround(width * scale)));
    const int out_height = std::max(1, static_cast<int>(std::lround(height * scale)));
    std::vector<u8> scaled(static_cast<usize>(out_width) * static_cast<usize>(out_height) * 3);
    if (!stbir_resize_uint8_srgb(rgb.data(), width, height, width * 3, scaled.data(), out_width, out_height, out_width * 3, STBIR_RGB))
        return std::nullopt;
    return jpeg(scaled, out_width, out_height);
}

} // namespace lilia::image
