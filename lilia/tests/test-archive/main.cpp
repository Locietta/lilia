#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstring>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <lighter/async/io/loop.h>
#include <lighter/async/runtime/task_group.h>

#include <lilia/archive/archiver.h>
#include <lilia/image/preview.h>
#include <lilia/net/codec.h>
#include <lilia/onebot/message.h>
#include <lilia/tests/support/fake_ws_peer.h>

namespace {

using namespace lilia;
using archive::MediaKind;
using lilia::test::require;

onebot::Segment segment(std::string type, std::initializer_list<std::pair<const char *, std::string>> fields) {
    onebot::Segment out{.type = std::move(type)};
    out.data = glz::generic_i64::object_t{};
    for (const auto &[key, value] : fields) out.data[key] = value;
    return out;
}

using Rgb = std::array<u8, 3>;

struct GifFrame {
    std::vector<u8> pixels;
    u8 disposal = 0;
    bool transparent = false;
    u8 transparent_index = 0;
    int left = 0;
    int top = 0;
    int width = 0;  ///< Zero means the canvas width.
    int height = 0; ///< Zero means the canvas height.
    bool local_palette = false;
    bool has_gce = true;
};

/// GIF frames of palette indices, LZW "uncompressed" (a clear code every 250
/// pixels keeps codes at 9 bits).
std::string make_gif(int width, int height, const std::vector<GifFrame> &frames, const std::array<Rgb, 256> &palette) {
    std::string out = "GIF89a";
    const auto u16 = [&out](int value) {
        out.push_back(static_cast<char>(value & 0xff));
        out.push_back(static_cast<char>(value >> 8 & 0xff));
    };
    u16(width);
    u16(height);
    out.append("\xf7\x00\x00", 3);
    for (const auto &colour : palette) out.append(reinterpret_cast<const char *>(colour.data()), 3);
    for (const auto &frame : frames) {
        if (frame.has_gce) {
            out.append("\x21\xf9\x04", 3);
            out.push_back(static_cast<char>((frame.disposal << 2) | (frame.transparent ? 1 : 0)));
            out.append("\x0a\x00", 2);
            out.push_back(static_cast<char>(frame.transparent_index));
            out.push_back('\0');
        }
        out.push_back('\x2c');
        u16(frame.left);
        u16(frame.top);
        u16(frame.width ? frame.width : width);
        u16(frame.height ? frame.height : height);
        out.push_back(frame.local_palette ? static_cast<char>(0x87) : '\0');
        if (frame.local_palette) {
            for (const auto &colour : palette) out.append(reinterpret_cast<const char *>(colour.data()), 3);
        }
        out.push_back('\x08');
        std::string data;
        u32 bits = 0;
        int count = 0;
        const auto emit = [&](u32 code) {
            bits |= code << count;
            count += 9;
            while (count >= 8) {
                data.push_back(static_cast<char>(bits & 0xff));
                bits >>= 8;
                count -= 8;
            }
        };
        for (usize i = 0; i < frame.pixels.size(); ++i) {
            if (i % 250 == 0) emit(256);
            emit(frame.pixels[i]);
        }
        emit(257);
        if (count > 0) data.push_back(static_cast<char>(bits & 0xff));
        for (usize at = 0; at < data.size(); at += 255) {
            const auto length = std::min<usize>(255, data.size() - at);
            out.push_back(static_cast<char>(length));
            out.append(data, at, length);
        }
        out.push_back('\0');
    }
    out.push_back('\x3b');
    return out;
}

std::string make_gif(int width, int height, const std::vector<u8> &pixels, const std::array<Rgb, 256> &palette) {
    return make_gif(width, height, std::vector<GifFrame>{{.pixels = pixels}}, palette);
}

std::optional<std::pair<int, int>> jpeg_size(std::string_view bytes) {
    if (!bytes.starts_with("\xFF\xD8")) return std::nullopt;
    const auto byte = [&bytes](usize index) { return static_cast<u8>(bytes[index]); };
    usize at = 2;
    while (bytes.size() - at >= 4 && byte(at) == 0xff) {
        const auto marker = byte(at + 1);
        const usize length = (usize(byte(at + 2)) << 8) | byte(at + 3);
        at += 2;
        if (length < 2 || length > bytes.size() - at) return std::nullopt;
        if (marker == 0xc0 && length >= 7) {
            const int height = (int(byte(at + 3)) << 8) | byte(at + 4);
            const int width = (int(byte(at + 5)) << 8) | byte(at + 6);
            return std::pair(width, height);
        }
        at += length;
    }
    return std::nullopt;
}

/// End the supplied bytes exactly at a no-access page: an unchecked palette
/// lookup must fault even without ASan (ordinary strings have spare capacity).
void check_guarded_palette(std::string_view bytes) {
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    const usize page = info.dwPageSize;
    auto *memory = static_cast<char *>(VirtualAlloc(nullptr, page * 2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    require(memory != nullptr, "allocate guarded GIF");
    DWORD old = 0;
    require(VirtualProtect(memory + page, page, PAGE_NOACCESS, &old), "protect GIF guard page");
#else
    const usize page = static_cast<usize>(sysconf(_SC_PAGESIZE));
    auto *memory = static_cast<char *>(mmap(nullptr, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    require(memory != MAP_FAILED, "allocate guarded GIF");
    require(mprotect(memory + page, page, PROT_NONE) == 0, "protect GIF guard page");
#endif
    require(bytes.size() < page, "fixture fits guarded page");
    auto *start = memory + page - bytes.size();
    std::memcpy(start, bytes.data(), bytes.size());
    const auto result = image::for_model(std::string_view(start, bytes.size()), 1024, 400 * 1024, true);
#ifdef _WIN32
    VirtualFree(memory, 0, MEM_RELEASE);
#else
    munmap(memory, page * 2);
#endif
    require(!result, "truncated palette is rejected at a guard page");
}

void test_preview() {
    std::array<Rgb, 256> palette{};
    for (int i = 0; i < 256; ++i) palette[static_cast<usize>(i)] = {static_cast<u8>(i), static_cast<u8>(255 - i), static_cast<u8>(i * 7)};
    const auto small = make_gif(32, 16, std::vector<u8>(32 * 16, 3), palette);
    const auto kept = image::for_model(small);
    require(kept && kept->media_type == "image/gif" && kept->bytes == small && !kept->animated && kept->frame_count == 1,
            "a small one-frame GIF goes as it is");
    auto truncated_palette = small.substr(0, 13);
    truncated_palette[11] = static_cast<char>(255);
    require(!image::for_model(truncated_palette, 1024, 400 * 1024, true),
            "a truncated global palette is rejected before its background is read");
    for (const auto flags : {0x80, 0x87}) {
        for (const auto background : {1, 255}) {
            auto truncated = truncated_palette;
            truncated[10] = static_cast<char>(flags);
            truncated[11] = static_cast<char>(background);
            check_guarded_palette(truncated);
            if (flags == 0x80 && background == 255) {
                truncated.append(6, '\0'); // A complete two-colour table with an invalid background index.
                check_guarded_palette(truncated);
            }
        }
    }
    auto local = make_gif(1, 1, std::vector<GifFrame>{{.pixels = {1}, .local_palette = true}}, palette);
    // Header + global table + GCE + descriptor, but no local table.
    local.resize(13 + 768 + 8 + 10);
    for (const auto background : {1, 255}) {
        local[11] = static_cast<char>(background);
        check_guarded_palette(local);
    }
    require(!image::for_model(small, 1024, 400 * 1024, true, 1), "validation uses the explicit fifth-argument pixel budget");
    const auto validated = image::for_model(small, 1024, 400 * 1024, true);
    require(validated && validated->media_type == "image/jpeg" && validated->bytes != small, "viewer re-encodes small opaque images");
    auto corrupt_jpeg = validated->bytes;
    corrupt_jpeg.resize(corrupt_jpeg.size() - 2);
    auto corrupt_png = *net::base64_decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aX1sAAAAASUVORK5CYII=");
    // The IDAT payload is 11 bytes; damage its CRC rather than compressed pixels.
    corrupt_png[corrupt_png.find("IDAT") + 4 + 11] ^= 1;
    auto empty_gif = make_gif(1, 1, std::vector<u8>{}, palette);
    for (const auto &corrupt : {corrupt_jpeg, corrupt_png, empty_gif}) {
        const auto clean = image::for_model(corrupt, 1024, 400 * 1024, true);
        require(!clean || (clean->bytes != corrupt && (clean->media_type == "image/jpeg" || clean->media_type == "image/png") &&
                           image::for_model(clean->bytes, 1024, 400 * 1024, true)),
                "corrupt JPEG, PNG and empty GIF are rejected or replaced with a decodable clean encoding");
    }
    auto alpha_gif = make_gif(1, 1, std::vector<GifFrame>{{.pixels = {0}, .transparent = true}}, palette);
    const auto alpha = image::for_model(alpha_gif, 1024, 400 * 1024, true);
    require(alpha && alpha->media_type == "image/png", "viewer preserves alpha in PNG");
    auto partial_still =
        make_gif(2, 1, std::vector<GifFrame>{{.pixels = {10}, .transparent = true, .transparent_index = 20, .width = 1}}, palette);
    partial_still[11] = 20;
    const auto partial_clean = image::for_model(partial_still, 1024, 400 * 1024, true);
    const auto coalesced =
        image::for_model(make_gif(2, 1, std::vector<GifFrame>{{.pixels = {10, 20}, .transparent = true, .transparent_index = 20}}, palette),
                         1024, 400 * 1024, true);
    require(partial_clean && coalesced && partial_clean->media_type == "image/png" && partial_clean->bytes == coalesced->bytes,
            "a partial still GIF preserves its transparent canvas like a coalesced decode");
    partial_still[11] = 10;
    const auto different_background = image::for_model(partial_still, 1024, 400 * 1024, true);
    require(different_background && different_background->bytes == coalesced->bytes,
            "a transparent partial still starts transparent even when its background index differs");
    auto zero_transparent =
        make_gif(2, 1, std::vector<GifFrame>{{.pixels = {1}, .transparent = true, .transparent_index = 0, .width = 1}}, palette);
    zero_transparent[11] = 1;
    const auto zero_clean = image::for_model(zero_transparent, 1024, 400 * 1024, true);
    const auto zero_coalesced =
        image::for_model(make_gif(2, 1, std::vector<GifFrame>{{.pixels = {1, 0}, .transparent = true, .transparent_index = 0}}, palette),
                         1024, 400 * 1024, true);
    require(zero_clean && zero_coalesced && zero_clean->media_type == "image/png" && zero_clean->bytes == zero_coalesced->bytes,
            "a 2x1 still with a 1x1 opaque frame, transparent index 0 and background index 1 preserves its transparent canvas");
    auto million = *net::base64_decode("R0lGODlhAQABAIAAAAAAAP///ywAAAAAAQABAAACAUwAOw==");
    // Complete three-bit clear/pixel/end codes: 4, 1, 5 -> 0x4c, 0x01.
    // Each valid frame block is 15 bytes, so the source is about 15 MB.
    auto block = million.substr(19, 10);
    block.append("\x02\x02\x4c\x01\x00", 5);
    million.resize(19);
    million.reserve(19 + 1'000'000 * block.size() + 1);
    for (int i = 0; i < 1'000'000; ++i) million += block;
    million += ';';
    const auto started = std::chrono::steady_clock::now();
    require(!image::for_model(million, 1024, 400 * 1024, true), "one million tiny frames exceed the work cap");
    require(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(200), "tiny-frame rejection fails fast");
    const auto wide = make_gif(2400, 30, std::vector<u8>(2400 * 30, 7), palette);
    const auto scaled = image::for_model(wide);
    require(scaled && scaled->media_type == "image/jpeg" && !scaled->animated && scaled->frame_count == 1 &&
                scaled->bytes.starts_with("\xFF\xD8\xFF") && scaled->bytes.size() < wide.size(),
            "a large one is scaled down to a JPEG");
    require(image::for_model(wide, 4096, 1'000'000) && image::for_model(wide, 4096, 1'000'000)->media_type == "image/gif",
            "within both limits it stays");
    const std::string webp = std::string("RIFF\x10\x00\x00\x00WEBPVP8 ", 16) + std::string(20, 'x');
    require(image::for_model(webp) && image::for_model(webp)->media_type == "image/webp", "a small WebP goes as it is");
    require(!image::for_model("not a picture") && !image::for_model("GIF89a") && !image::for_model(""), "nothing else");
    for (usize length = 0; length < wide.size(); length += 997) std::ignore = image::for_model(wide.substr(0, length));

    std::vector<GifFrame> frames;
    for (u8 i = 1; i <= 8; ++i) frames.push_back({.pixels = std::vector<u8>(32 * 16, i)});
    const auto animation = make_gif(32, 16, std::vector<GifFrame>(frames.begin(), frames.begin() + 2), palette);
    const auto sheet = image::for_model(animation);
    require(sheet && sheet->media_type == "image/jpeg" && sheet->animated && sheet->frame_count == 2 &&
                sheet->bytes.starts_with("\xFF\xD8\xFF") && !sheet->bytes.empty(),
            "a small animated GIF becomes a JPEG contact sheet");
    require(jpeg_size(sheet->bytes) == std::pair(68, 18), "two frames are side by side with borders");
    const auto kept_jpeg = image::for_model(sheet->bytes);
    require(kept_jpeg && kept_jpeg->bytes == sheet->bytes && !kept_jpeg->animated && kept_jpeg->frame_count == 1,
            "a small JPEG still goes as it is");

    for (const int count : {3, 4, 5, 6, 8}) {
        const auto gif = make_gif(32, 16, std::vector<GifFrame>(frames.begin(), frames.begin() + count), palette);
        const auto result = image::for_model(gif);
        require(result && result->animated && result->frame_count == static_cast<u32>(count), "the source frame count is retained");
        const auto dimensions = jpeg_size(result->bytes);
        require(dimensions == (count <= 4 ? std::pair(68, 36) : std::pair(102, 36)), "frames use the expected grid");
        const auto limited = image::for_model(gif, 24);
        const auto limited_size = limited ? jpeg_size(limited->bytes) : std::nullopt;
        require(limited_size && limited_size->first <= 24 && limited_size->second <= 24, "the whole sheet fits the side limit");
    }
    const auto many = image::for_model(make_gif(32, 16, frames, palette));
    auto changed = frames;
    changed.front().pixels.assign(32 * 16, 220);
    const auto changed_first = image::for_model(make_gif(32, 16, changed, palette));
    changed = frames;
    changed.back().pixels.assign(32 * 16, 220);
    const auto changed_last = image::for_model(make_gif(32, 16, changed, palette));
    require(many && changed_first && changed_last && many->bytes != changed_first->bytes && many->bytes != changed_last->bytes,
            "sampling includes the first and last frame of a longer animation");
    require(!image::for_model(animation, 0), "a zero-size sheet cannot be made");
    const auto smallest_sheet = image::for_model(animation, 2);
    require(smallest_sheet && jpeg_size(smallest_sheet->bytes) == std::pair(2, 1), "the sheet respects even a very small side limit");
    const auto tiny = image::for_model(make_gif(1, 1, std::vector<GifFrame>(2, GifFrame{.pixels = {1}}), palette));
    require(tiny && jpeg_size(tiny->bytes) == std::pair(6, 3), "even tiny frames have a border when space permits");

    palette[255] = {255, 255, 255};
    const std::vector<GifFrame> transparent(2, GifFrame{.pixels = std::vector<u8>(8 * 8, 0), .transparent = true});
    const std::vector<GifFrame> white(2, GifFrame{.pixels = std::vector<u8>(8 * 8, 255)});
    const auto transparent_sheet = image::for_model(make_gif(8, 8, transparent, palette));
    const auto white_sheet = image::for_model(make_gif(8, 8, white, palette));
    require(transparent_sheet && white_sheet && transparent_sheet->bytes == white_sheet->bytes, "transparent pixels flatten over white");

    palette[10] = {255, 0, 0};
    palette[20] = {0, 0, 255};
    palette[30] = {0, 255, 0};
    std::vector<u8> second(8 * 8, 0);
    std::vector<u8> third(8 * 8, 0);
    std::vector<u8> expected_second(8 * 8, 10);
    std::vector<u8> expected_third(8 * 8, 10);
    for (usize y = 0; y < 8; ++y) {
        for (usize x = 0; x < 8; ++x) {
            if (x < 4)
                second[y * 8 + x] = expected_second[y * 8 + x] = 20;
            else
                third[y * 8 + x] = expected_third[y * 8 + x] = 30;
        }
    }
    const std::vector<GifFrame> restored{{.pixels = std::vector<u8>(8 * 8, 10)},
                                         {.pixels = second, .disposal = 3, .transparent = true},
                                         {.pixels = third, .transparent = true}};
    const std::vector<GifFrame> expected{{.pixels = std::vector<u8>(8 * 8, 10)}, {.pixels = expected_second}, {.pixels = expected_third}};
    const auto restored_sheet = image::for_model(make_gif(8, 8, restored, palette));
    const auto expected_sheet = image::for_model(make_gif(8, 8, expected, palette));
    require(restored_sheet && expected_sheet && restored_sheet->bytes == expected_sheet->bytes, "restore-to-previous preserves the canvas");

    // Frame 2 uses a partial local-palette rectangle with transparent pixels.
    // Frame 3 leaves that area untouched, exposing each disposal's result.
    constexpr int canvas_side = 32;
    constexpr int rect_side = 16;
    std::vector<u8> patch(rect_side * rect_side, 0);
    std::vector<u8> drawn(canvas_side * canvas_side, 10);
    std::vector<u8> cleared = drawn;
    for (int y = 8; y < 24; ++y) {
        for (int x = 8; x < 24; ++x) {
            if (x < 16) {
                patch[static_cast<usize>(y - 8) * rect_side + x - 8] = 20;
                drawn[static_cast<usize>(y) * canvas_side + x] = 20;
            }
            cleared[static_cast<usize>(y) * canvas_side + x] = 255;
        }
    }
    const std::vector<u8> red(canvas_side * canvas_side, 10);
    const std::vector<u8> invisible(canvas_side * canvas_side, 0);
    for (const u8 disposal : {u8{0}, u8{1}, u8{2}, u8{3}}) {
        const std::vector<GifFrame> actual{{.pixels = red, .transparent = true},
                                           {.pixels = patch,
                                            .disposal = disposal,
                                            .transparent = true,
                                            .left = 8,
                                            .top = 8,
                                            .width = rect_side,
                                            .height = rect_side,
                                            .local_palette = true},
                                           {.pixels = invisible, .transparent = true}};
        const std::vector<GifFrame> reference{{.pixels = red},
                                              {.pixels = drawn},
                                              {.pixels = disposal == 2 ? cleared :
                                                         disposal == 3 ? red :
                                                                         drawn}};
        auto gif = make_gif(canvas_side, canvas_side, actual, palette);
        // The patch must use its local blue, not the altered global palette.
        gif[13 + 20 * 3 + 1] = static_cast<char>(255);
        gif[13 + 20 * 3 + 2] = 0;
        const auto result = image::for_model(gif);
        const auto composed = image::for_model(make_gif(canvas_side, canvas_side, reference, palette));
        require(result && composed && result->bytes == composed->bytes,
                "partial-frame disposal " + std::to_string(disposal) + " matches the composed reference");
    }

    // Unequal offsets and a non-square rectangle expose canvas/source stride
    // confusion. Touch the right and bottom edges, with different rows.
    constexpr int patch_width = 7;
    constexpr int patch_height = 3;
    std::vector<u8> edge_patch(patch_width * patch_height);
    auto edge_composed = red;
    for (int y = 0; y < patch_height; ++y) {
        for (int x = 0; x < patch_width; ++x) {
            const u8 colour = static_cast<u8>(10 + y * 10 + x);
            edge_patch[static_cast<usize>(y) * patch_width + x] = colour;
            edge_composed[static_cast<usize>(29 + y) * canvas_side + 25 + x] = colour;
        }
    }
    const std::vector<GifFrame> edge_frames{{.pixels = red},
                                            {.pixels = edge_patch, .left = 25, .top = 29, .width = patch_width, .height = patch_height}};
    const auto edge_sheet = image::for_model(make_gif(canvas_side, canvas_side, edge_frames, palette));
    const auto edge_expected =
        image::for_model(make_gif(canvas_side, canvas_side, std::vector<GifFrame>{{.pixels = red}, {.pixels = edge_composed}}, palette));
    require(edge_sheet && edge_expected && edge_sheet->bytes == edge_expected->bytes,
            "offset non-square partial frames use the decoded row stride");
    auto outside = edge_frames;
    outside.back().left = 26;
    require(!image::for_model(make_gif(canvas_side, canvas_side, outside, palette)), "out-of-canvas rectangles are rejected");

    // With eight frames, frame 3 is not sampled, but its disposal still
    // affects sampled frames 4, 5 and 7.
    std::vector<GifFrame> unsampled(8, GifFrame{.pixels = invisible, .transparent = true});
    unsampled[0] = {.pixels = red, .transparent = true};
    unsampled[3] = {.pixels = patch, .disposal = 2, .transparent = true, .left = 8, .top = 8, .width = rect_side, .height = rect_side};
    std::vector<GifFrame> composed_frames(8, GifFrame{.pixels = red});
    for (usize i = 4; i < composed_frames.size(); ++i) composed_frames[i].pixels = cleared;
    const auto unsampled_sheet = image::for_model(make_gif(canvas_side, canvas_side, unsampled, palette));
    const auto composed_sheet = image::for_model(make_gif(canvas_side, canvas_side, composed_frames, palette));
    require(unsampled_sheet && composed_sheet && unsampled_sheet->bytes == composed_sheet->bytes,
            "an unsampled frame's disposal still affects later sampled frames");

    // A graphic control extension belongs only to the next image.
    std::vector<u8> green_patch(rect_side * rect_side, 30);
    auto green_on_red = red;
    for (int y = 8; y < 24; ++y) {
        for (int x = 8; x < 24; ++x) green_on_red[static_cast<usize>(y) * canvas_side + x] = 30;
    }
    const std::vector<GifFrame> no_control{
        {.pixels = red},
        {.pixels = patch, .disposal = 3, .transparent = true, .left = 8, .top = 8, .width = rect_side, .height = rect_side},
        {.pixels = green_patch, .left = 8, .top = 8, .width = rect_side, .height = rect_side, .has_gce = false},
        {.pixels = invisible, .transparent = true}};
    const std::vector<GifFrame> no_control_reference{
        {.pixels = red}, {.pixels = drawn}, {.pixels = green_on_red}, {.pixels = green_on_red}};
    const auto no_control_sheet = image::for_model(make_gif(canvas_side, canvas_side, no_control, palette));
    const auto no_control_expected = image::for_model(make_gif(canvas_side, canvas_side, no_control_reference, palette));
    require(no_control_sheet && no_control_expected && no_control_sheet->bytes == no_control_expected->bytes,
            "a frame without a graphic control extension does not inherit disposal");

    auto nonzero_patch = patch;
    std::replace(nonzero_patch.begin(), nonzero_patch.end(), u8{0}, u8{7});
    const std::vector<GifFrame> nonzero_transparency{{.pixels = red},
                                                     {.pixels = nonzero_patch,
                                                      .disposal = 1,
                                                      .transparent = true,
                                                      .transparent_index = 7,
                                                      .left = 8,
                                                      .top = 8,
                                                      .width = rect_side,
                                                      .height = rect_side},
                                                     {.pixels = invisible, .transparent = true}};
    const std::vector<GifFrame> nonzero_reference{{.pixels = red}, {.pixels = drawn}, {.pixels = drawn}};
    const auto nonzero_sheet = image::for_model(make_gif(canvas_side, canvas_side, nonzero_transparency, palette));
    const auto nonzero_expected = image::for_model(make_gif(canvas_side, canvas_side, nonzero_reference, palette));
    require(nonzero_sheet && nonzero_expected && nonzero_sheet->bytes == nonzero_expected->bytes,
            "the graphic control extension selects the transparent palette index");

    // A transparent partial first frame starts transparent even when its
    // transparent index (0) differs from the red logical background (10).
    std::vector<u8> white_with_patch(canvas_side * canvas_side, 255);
    for (int y = 8; y < 24; ++y) {
        for (int x = 8; x < 16; ++x) white_with_patch[static_cast<usize>(y) * canvas_side + x] = 20;
    }
    const std::vector<GifFrame> partial_first{
        {.pixels = patch, .transparent = true, .left = 8, .top = 8, .width = rect_side, .height = rect_side},
        {.pixels = invisible, .transparent = true}};
    auto background_gif = make_gif(canvas_side, canvas_side, partial_first, palette);
    background_gif[11] = 10;
    const std::vector<GifFrame> background_reference(2, GifFrame{.pixels = white_with_patch});
    const auto background_sheet = image::for_model(background_gif);
    const auto background_expected = image::for_model(make_gif(canvas_side, canvas_side, background_reference, palette));
    require(background_sheet && background_expected && background_sheet->bytes == background_expected->bytes,
            "a transparent partial first frame flattens its surroundings and transparent pixels to white");

    // The same policy applies to transparent pixels inside a full-canvas
    // first frame, rather than only to the area outside a partial rectangle.
    auto full_first = white_with_patch;
    std::replace(full_first.begin(), full_first.end(), u8{255}, u8{0});
    const std::vector<GifFrame> transparent_first{{.pixels = full_first, .transparent = true, .transparent_index = 0},
                                                  {.pixels = invisible, .transparent = true}};
    auto red_background_gif = make_gif(canvas_side, canvas_side, transparent_first, palette);
    red_background_gif[11] = 10;
    const auto red_background_sheet = image::for_model(red_background_gif);
    require(red_background_sheet && background_expected && red_background_sheet->bytes == background_expected->bytes,
            "background index 10 does not fill transparent index 0 in the first frame");

    // Disposal follows the disposed frame's transparency, even when it
    // differs from the first frame. Transparent disposal flattens to white;
    // opaque disposal restores the palette background.
    for (const bool transparent_disposal : {true, false}) {
        const auto disposed_patch = transparent_disposal ? patch : std::vector<u8>(rect_side * rect_side, 20);
        auto visible_patch = red;
        auto disposed = red;
        for (int y = 8; y < 24; ++y) {
            for (int x = 8; x < 24; ++x) {
                const usize pixel = static_cast<usize>(y) * canvas_side + x;
                if (!transparent_disposal || x < 16) visible_patch[pixel] = 20;
                disposed[pixel] = transparent_disposal ? 255 : 0;
            }
        }
        const std::vector<GifFrame> changing_transparency{{.pixels = red, .transparent = !transparent_disposal},
                                                          {.pixels = disposed_patch,
                                                           .disposal = 2,
                                                           .transparent = transparent_disposal,
                                                           .left = 8,
                                                           .top = 8,
                                                           .width = rect_side,
                                                           .height = rect_side},
                                                          {.pixels = invisible, .transparent = true}};
        auto gif = make_gif(canvas_side, canvas_side, changing_transparency, palette);
        // Begin with an opaque red background for the transparent disposal,
        // and a transparent background for the opaque disposal.
        gif[11] = transparent_disposal ? 10 : 0;
        const auto sheet = image::for_model(gif);
        const std::vector<GifFrame> reference{{.pixels = red}, {.pixels = visible_patch}, {.pixels = disposed}};
        const auto composed = image::for_model(make_gif(canvas_side, canvas_side, reference, palette));
        require(sheet && composed && sheet->bytes == composed->bytes, transparent_disposal ?
                                                                          "disposal 2 becomes transparent after an opaque first frame" :
                                                                          "disposal 2 becomes opaque after a transparent first frame");
    }

    auto too_many_pixels = make_gif(1, 1, std::vector<GifFrame>(2, GifFrame{.pixels = {1}}), palette);
    for (const usize at : {usize{6}, usize{8}}) {
        too_many_pixels[at] = static_cast<char>(5000 & 0xff);
        too_many_pixels[at + 1] = static_cast<char>(5000 >> 8);
    }
    require(!image::for_model(too_many_pixels), "the pixel limit applies to all animation frames together");
    const auto override_sheet = image::for_model(too_many_pixels, 24, 400 * 1024, false, 50'000'000);
    require(override_sheet && override_sheet->animated && override_sheet->frame_count == 2,
            "an explicit pixel budget permits a GIF above the default cap");
    require(!image::for_model(too_many_pixels, 24, 400 * 1024, false, 49'999'999), "the override still caps total canvas pixels");
    require(!image::for_model(animation, 1024, 400 * 1024, false, 0), "a zero pixel budget rejects animation decoding");
    auto large_static = make_gif(1, 1, std::vector<u8>{1}, palette);
    for (const usize at : {usize{6}, usize{8}}) {
        large_static[at] = static_cast<char>(7000 & 0xff);
        large_static[at + 1] = static_cast<char>(7000 >> 8);
    }
    const auto large_kept = image::for_model(large_static, 7000);
    require(large_kept && large_kept->bytes == large_static && !large_kept->animated,
            "small one-frame GIFs still pass through without decoding");
    require(!image::for_model(large_static, 6999), "a large one-frame GIF is not decoded beyond the pixel limit");
}

void test_collect() {
    auto sticker = segment("image", {{"file", "a.gif"}, {"url", "https://example.invalid/a.gif"}});
    sticker.data["sub_type"] = int64_t{1};
    const onebot::Message message{
        onebot::text_segment("看"),
        segment("image", {{"file", "b.jpg"}, {"url", "https://example.invalid/b.jpg"}}),
        sticker,
        segment("mface", {{"url", "https://gxh.vip.qq.com/raw300.gif"}, {"summary", "[开心]"}}),
        segment("record", {{"file", "v.amr"}, {"path", "/app/.config/QQ/x/v.amr"}}),
        segment("file", {{"file", "doc.pdf"}, {"file_id", "/abc"}}),
        onebot::at_segment(1),
    };
    const auto refs = archive::collect_media(message);
    require(refs.size() == 5, "text and at are not media");
    require(refs[0].segment_index == 1 && refs[0].kind == MediaKind::IMAGE && refs[0].url.ends_with("b.jpg"), "image");
    require(refs[1].kind == MediaKind::STICKER, "image sub_type 1 is a sticker");
    require(refs[2].kind == MediaKind::STICKER && refs[2].file.empty(), "mface is a sticker fetched by url");
    require(refs[3].kind == MediaKind::VOICE && refs[3].path == "/app/.config/QQ/x/v.amr", "voice keeps its container path");
    require(refs[4].kind == MediaKind::FILE && refs[4].file_id == "/abc" && refs[4].name == "doc.pdf", "group file");
}

void test_extensions() {
    require(archive::detect_extension("\x89PNG\r\n", MediaKind::IMAGE, "x.jpg") == ".png", "magic bytes win over the name");
    require(archive::detect_extension("\xFF\xD8\xFF\xE0", MediaKind::IMAGE, "") == ".jpg", "jpeg");
    require(archive::detect_extension("GIF89a", MediaKind::STICKER, "") == ".gif", "gif");
    require(archive::detect_extension(std::string("RIFF\0\0\0\0WEBPVP8", 15), MediaKind::IMAGE, "") == ".webp", "webp");
    require(archive::detect_extension(std::string("\0\0\0\x18"
                                                  "ftypmp42",
                                                  12),
                                      MediaKind::VIDEO, "") == ".mp4",
            "mp4");
    require(archive::detect_extension("\x02#!SILK_V3", MediaKind::VOICE, "") == ".silk", "silk voice");
    require(archive::detect_extension("plain", MediaKind::FILE, "Report.PDF") == ".pdf", "name extension, lower-cased");
    require(archive::detect_extension("plain", MediaKind::FILE, "evil.p/df") == ".bin", "odd extensions fall back");
    require(archive::detect_extension("plain", MediaKind::VOICE, "") == ".audio", "per-kind default");
}

void test_paths() {
    ArchiveConfig config{.container_qq_dir = "/app/.config/QQ/", .host_qq_dir = "/home/loia/services/napcat/qq"};
    const auto mapped = archive::map_container_path("/app/.config/QQ/nt_qq_1/nt_data/Ptt/a.amr", config);
    require(mapped && mapped->generic_string() == "/home/loia/services/napcat/qq/nt_qq_1/nt_data/Ptt/a.amr", "path is mapped");
    require(!archive::map_container_path("/app/napcat/temp/a.mp3", config), "paths outside the mount are refused");
    require(!archive::map_container_path("/app/.config/QQ2/a", config), "a sibling prefix is not the mount");
    require(!archive::map_container_path("/app/.config/QQ/../../etc/passwd", config), "parent traversal is refused");
}

void test_descriptions() {
    require(archive::image_media_type(".png") == "image/png" && archive::image_media_type(".jpg") == "image/jpeg" &&
                archive::image_media_type(".gif") == "image/gif" && archive::image_media_type(".webp") == "image/webp",
            "image media types");
    require(archive::image_media_type(".amr").empty() && archive::image_media_type(".mp4").empty(), "non-images have none");

    auto sticker = segment("image", {{"file", "a.gif"}});
    sticker.data["sub_type"] = int64_t{1};
    const onebot::Message message{onebot::text_segment("看"), segment("image", {{"file", "b.jpg"}}), sticker,
                                  segment("mface", {{"summary", "[开心]"}}), segment("record", {})};
    require(onebot::render_plain(message, {{1, "一只猫"}, {2, "狗头"}, {3, "开心地转圈"}, {4, "不会用到"}}) ==
                "看[图片: 一只猫][表情: 狗头][表情: 开心地转圈][语音]",
            "described images and stickers render their descriptions; other segments ignore them");
    require(onebot::render_plain(message) == "看[图片][表情][表情: 开心][语音]", "without descriptions nothing changes");

    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    const store::ChatKey chat{.type = "group", .id = 7};
    require(db->add_media({.chat = chat, .message_id = 1, .kind = "image", .status = "stored", .sha1 = "abc", .description = "一只猫"})
                .has_value(),
            "media with a description");
    require(db->add_message({.chat = chat, .message_id = 1, .text = "[图片]"}).has_value(), "message");
    require(db->update_message_text(chat, 1, "[图片: 一只猫]").has_value(), "update");
    require(db->recent_messages(chat, 1)->front().text == "[图片: 一只猫]", "the message text is replaced");
}

void test_media_rows() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    const store::ChatKey chat{.type = "group", .id = 7};
    require(
        db->add_media({.chat = chat, .message_id = 5, .segment_index = 2, .kind = "voice", .status = "failed", .error = "x"}).has_value(),
        "failed row");
    require(db->add_media({.chat = chat,
                           .message_id = 5,
                           .segment_index = 2,
                           .kind = "voice",
                           .status = "stored",
                           .sha1 = "ab",
                           .path = "media/ab/ab.amr",
                           .bytes = 3})
                .has_value(),
            "a retry replaces the failed row");
    require(db->add_media({.chat = chat, .message_id = 5, .segment_index = 1, .kind = "image", .status = "too_large"}).has_value(), "row");
    auto rows = db->message_media(chat, 5);
    require(rows.has_value() && rows->size() == 2, "one row per segment");
    require((*rows)[0].segment_index == 1 && (*rows)[1].status == "stored" && (*rows)[1].path == "media/ab/ab.amr", "rows in order");
}

/// The same picture in two messages at once (a sticker sent again, a replay
/// of one): both are stored, as one file. Large enough that the writes
/// interleave a chunk at a time.
lighter::Task<> test_same_picture_twice() {
    const auto root = std::filesystem::temp_directory_path() /
                      std::format("lilia-archive-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(root / "qq");
    const std::string bytes = "GIF89a" + std::string(3 << 20, 'x');
    std::ofstream(root / "qq" / "same.gif", std::ios::binary) << bytes;
    const ArchiveConfig config{.container_qq_dir = "/qq", .host_qq_dir = (root / "qq").string()};
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    archive::Archiver archiver(config, root / "data", *db);
    const store::ChatKey chat{.type = "group", .id = 7};
    {
        lighter::TaskGroup<> tasks(lighter::EventLoop::current());
        for (const i64 id : {1, 2}) {
            const store::StoredMessage message{.chat = chat, .message_id = id, .text = "[图片]"};
            require(db->add_message(message).has_value(), "message");
            archiver.track(chat, id);
            tasks.spawn(archiver.archive({}, message, {segment("image", {{"file", "same.gif"}, {"path", "/qq/same.gif"}})}));
        }
        co_await tasks.join();
    }
    std::string path;
    for (const i64 id : {1, 2}) {
        const auto rows = db->message_media(chat, id);
        require(rows.has_value() && rows->size() == 1 && rows->front().status == "stored", "both copies are stored");
        require(path.empty() || rows->front().path == path, "as one file");
        path = rows->front().path;
    }
    usize files = 0;
    for (const auto &entry : std::filesystem::recursive_directory_iterator(root / "data" / "media")) files += entry.is_regular_file();
    require(files == 1, "no temporary file left");
    {
        std::ifstream stored(root / "data" / path, std::ios::binary);
        require(std::string(std::istreambuf_iterator<char>(stored), {}) == bytes, "the bytes intact");
    }
    std::filesystem::remove_all(root);
}

lighter::Task<> archive_and_signal(archive::Archiver &archiver, store::StoredMessage message, onebot::Message segments,
                                   lighter::Event &done) {
    co_await archiver.archive({}, std::move(message), std::move(segments));
    done.set();
}

/// Fast lane (images/stickers, 4 slots) and bulk lane (video/file/voice, 2 slots)
/// never block each other, and mixed-media messages archive fast items first.
lighter::Task<> test_dual_lane_concurrency() {
    const auto root = std::filesystem::temp_directory_path() /
                      std::format("lilia-archive-lanes-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(root / "qq");
    const std::string png = "\x89PNG\r\n\x1a\n" + std::string(16, 'p');
    const std::string gif = "GIF89a" + std::string(16, 'g');
    const std::string silk = "#!SILK_V3" + std::string(16, 'a');
    const std::string mp4 = std::string("\0\0\0\x18"
                                        "ftypmp42",
                                        12) +
                            std::string(16, 'v');
    std::ofstream(root / "qq" / "photo.png", std::ios::binary) << png;
    std::ofstream(root / "qq" / "sticker.gif", std::ios::binary) << gif;
    std::ofstream(root / "qq" / "voice.amr", std::ios::binary) << silk;
    std::ofstream(root / "qq" / "clip.mp4", std::ios::binary) << mp4;

    const ArchiveConfig config{.container_qq_dir = "/qq", .host_qq_dir = (root / "qq").string()};
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    archive::Archiver archiver(config, root / "data", *db);
    const store::ChatKey chat{.type = "group", .id = 77};

    // 1. Saturate bulk_slots (2 slots): image and sticker still archive immediately on fast_slots.
    co_await archiver.bulk_slots.acquire();
    co_await archiver.bulk_slots.acquire();
    require(!archiver.bulk_slots.try_acquire(), "bulk_slots has 2 slots");
    {
        const store::StoredMessage img_msg{.chat = chat, .message_id = 1, .text = "[图片]"};
        require(db->add_message(img_msg).has_value(), "add img msg");
        archiver.track(chat, 1);
        co_await archiver.archive({}, img_msg, {segment("image", {{"file", "photo.png"}, {"path", "/qq/photo.png"}})});
        const auto rows = db->message_media(chat, 1);
        require(rows.has_value() && rows->size() == 1 && rows->front().status == "stored" && rows->front().kind == "image",
                "image archives immediately while bulk_slots are saturated");

        auto sticker_seg = segment("image", {{"file", "sticker.gif"}, {"path", "/qq/sticker.gif"}});
        sticker_seg.data["sub_type"] = i64{1};
        const store::StoredMessage sticker_msg{.chat = chat, .message_id = 2, .text = "[表情]"};
        require(db->add_message(sticker_msg).has_value(), "add sticker msg");
        archiver.track(chat, 2);
        co_await archiver.archive({}, sticker_msg, {sticker_seg});
        const auto srows = db->message_media(chat, 2);
        require(srows.has_value() && srows->size() == 1 && srows->front().status == "stored" && srows->front().kind == "sticker",
                "sticker archives immediately while bulk_slots are saturated");
    }

    // 2. Mixed-media message (video at seg 0 + image at seg 1) while bulk_slots remain saturated:
    //    image archives immediately on fast_slots; video waits until a bulk_slot frees up.
    {
        const store::StoredMessage mixed_msg{.chat = chat, .message_id = 3, .text = "[视频][图片]"};
        require(db->add_message(mixed_msg).has_value(), "add mixed msg");
        archiver.track(chat, 3);
        lighter::Event mixed_done;
        lighter::TaskGroup<> tasks(lighter::EventLoop::current());
        tasks.spawn(archive_and_signal(archiver, mixed_msg,
                                       {segment("video", {{"file", "clip.mp4"}, {"path", "/qq/clip.mp4"}}),
                                        segment("image", {{"file", "photo.png"}, {"path", "/qq/photo.png"}})},
                                       mixed_done));

        const auto mid_rows = db->message_media(chat, 3);
        require(mid_rows.has_value() && mid_rows->size() == 1 && mid_rows->front().segment_index == 1 &&
                    mid_rows->front().kind == "image" && mid_rows->front().status == "stored" && !mixed_done.is_set(),
                "mixed message stores image on fast lane while video waits on saturated bulk lane");

        archiver.bulk_slots.release();
        co_await mixed_done.wait();
        co_await tasks.join();

        const auto final_rows = db->message_media(chat, 3);
        require(final_rows.has_value() && final_rows->size() == 2 && (*final_rows)[0].segment_index == 0 &&
                    (*final_rows)[0].kind == "video" && (*final_rows)[0].status == "stored" && (*final_rows)[1].segment_index == 1 &&
                    (*final_rows)[1].kind == "image",
                "video finishes after bulk release and preserves segment_index order");
    }
    archiver.bulk_slots.release();

    // 3. Saturate fast_slots (4 slots): bulk voice archives immediately on bulk_slots.
    for (int i = 0; i < 4; ++i) co_await archiver.fast_slots.acquire();
    require(!archiver.fast_slots.try_acquire(), "fast_slots has 4 slots");
    {
        const store::StoredMessage voice_msg{.chat = chat, .message_id = 4, .text = "[语音]"};
        require(db->add_message(voice_msg).has_value(), "add voice msg");
        archiver.track(chat, 4);
        co_await archiver.archive({}, voice_msg, {segment("record", {{"file", "voice.amr"}, {"path", "/qq/voice.amr"}})});
        const auto rows = db->message_media(chat, 4);
        require(rows.has_value() && rows->size() == 1 && rows->front().status == "stored" && rows->front().kind == "voice",
                "voice archives immediately while fast_slots are saturated");
    }
    archiver.fast_slots.release(4);

    std::filesystem::remove_all(root);
}

} // namespace

int main() {
    try {
        test_collect();
        test_preview();
        test_extensions();
        test_paths();
        test_media_rows();
        test_descriptions();
        lighter::EventLoop loop;
        auto task = test_same_picture_twice();
        loop.schedule(task);
        loop.run();
        std::ignore = task.value();
        auto lanes = test_dual_lane_concurrency();
        loop.schedule(lanes);
        loop.run();
        std::ignore = lanes.value();
        return 0;
    } catch (const std::exception &e) {
        std::fputs(e.what(), stderr);
        std::fputc('\n', stderr);
        return 1;
    }
}
