#pragma once

#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <lilia/chat/addressee.h>
#include <lilia/chat/context.h>
#include <lilia/chat/pictures.h>
#include <lilia/chat/session.h>
#include <lilia/config.h>
#include <lilia/provider/decision.h>
#include <lilia/store/store.h>

namespace lilia::chat {

enum struct GateAction {
    PASS,   ///< proceed to the main chat model
    SILENT, ///< skip waking the main chat model and end the turn silently
    WAIT,   ///< speaker appears mid-burst; pause briefly once and re-check
    REACT,  ///< drop a quick QQ emoji reaction without waking the main chat model
    REPEAT, ///< join an active 2+-person repeat chain without waking the main chat model
};

struct GateVerdict {
    GateAction action = GateAction::PASS;
    double should_engage = 1.0;
    double to_lilia = 0.0;
    double mid_burst = 0.0;
    std::string addressee;
    std::string reason;
    std::string react_emoji;
    std::optional<bool> need_stickers;
    std::optional<bool> inline_jargon;
};

struct GateOptions {
    bool fast_actions = false;
    bool has_repeat_chain = false;
    bool tail_gating = false;
    bool tail_gating_stickers = true;
    bool has_jargon_matches = false;
    std::string jargon_terms;
    /// Optional cache for skipping already-cached image resolutions and decision-blocked images.
    const PictureCache *picture_cache = nullptr;
    /// Optional per-chat/row ambient cache for skipping already-classified ambient images.
    const std::map<std::pair<i64, std::string>, bool> *ambient_by_row = nullptr;
    /// Optional output list of SHA-1s for images actually attached to `request.input`.
    std::vector<std::string> *attached_sha1s = nullptr;
};

struct TailGateVerdict {
    std::optional<bool> need_stickers;
    std::optional<bool> inline_jargon;
};

struct GateImageSlot {
    i64 row_id = 0;
    usize part_index = 0;
    std::string sha1;
    std::string question_id;
    std::string skip_question_id;
    /// Additional skip-eligible rows in the same batch sharing this deduplicated image.
    std::vector<i64> skip_row_ids;
};

struct ImageResolutionVerdict {
    std::string level; ///< "high" or "medium"
    double high_probability = 0.0;
};

struct ImageSkipVerdict {
    bool skip = false;
    double skip_probability = 0.0;
};

/// Whether a MIME type can be sent to the Gemini Decisions / SystemOne image input.
bool decision_supported_image(std::string_view media_type);

/// Whether a stored human message carries only `[图片...]` placeholders (no
/// accompanying text, no @s, and no quote reply), making its static images
/// eligible for ambient-image filtering.
bool is_image_only_row(const store::StoredMessage &row, const LineEdges *edge = nullptr);

/// Whether a stored human message is a standalone sticker/face with no
/// accompanying text, no @s, and no quote reply.
bool is_sticker_only_row(const store::StoredMessage &row, const LineEdges *edge = nullptr);

/// Whether a stored human message explicitly @s or quotes another person
/// without addressing or naming lilia (or @all).
bool targets_other_only_row(const store::StoredMessage &row, const LineEdges *edge);

/// Builds the multimodal Gemini Decisions request for an unaddressed,
/// non-active-window group turn. Includes optional bounded persona summary,
/// recent context lines (marking lines from `first_new_row` onward as [NEW]),
/// optional rhythm/facts summary, and archived images belonging to new lines
/// when `include_images` is true. When `image_slots` is non-null, piggybacks
/// per-image resolution (`include_resolution`) and/or ambient-skip
/// (`skip_eligible_rows`) questions onto the same shared-prefill decision call.
provider::DecisionRequest build_speaking_gate_request(const ChatInfo &info, const std::vector<store::StoredMessage> &rows,
                                                      const std::vector<LineEdges> &edges, i64 first_new_row, i32 utc_offset_minutes,
                                                      std::string_view rhythm, const std::vector<std::string> &facts,
                                                      const Pictures &pictures, bool include_images,
                                                      std::vector<GateImageSlot> *image_slots = nullptr, std::string_view persona = {},
                                                      bool include_resolution = true, const std::set<i64> *skip_eligible_rows = nullptr,
                                                      const GateOptions &options = {});

/// Applies calibrated thresholds to the decision result.
/// Returns nullopt when required question answers are missing.
std::optional<GateVerdict> evaluate_speaking_gate(const provider::DecisionResult &result, const DecisionConfig &config, bool allow_wait);

/// Builds a lightweight standalone Decisions request for Round-0 tail gating
/// (`need_stickers` and/or `inline_jargon`) when `speaking_gate` did not run.
provider::DecisionRequest build_tail_gate_request(const ChatInfo &info, const std::vector<store::StoredMessage> &rows,
                                                  const std::vector<LineEdges> &edges, i64 first_new_row, i32 utc_offset_minutes,
                                                  bool want_sticker_check, bool want_jargon_check, std::string_view jargon_terms = {});

/// Applies configured tail-gating thresholds to a standalone tail-gate result.
TailGateVerdict evaluate_tail_gate(const provider::DecisionResult &result, const DecisionConfig &config);

/// Builds a standalone Gemini Decisions request that classifies one chat image
/// for resolution (`needs_high_resolution`) and/or ambient art/beauty skipping
/// (`skip_ambient_image`) in a single shared-prefill call.
provider::DecisionRequest build_image_resolution_request(std::string_view media_type, std::string_view data, bool include_resolution = true,
                                                         bool include_skip = false, std::string_view context = {});

/// Parses a `needs_high_resolution` (or piggybacked `img_res_*`) answer into "high" or "medium".
std::optional<ImageResolutionVerdict> evaluate_image_resolution(const provider::DecisionResult &result, double high_threshold,
                                                                std::string_view question_id = "needs_high_resolution");

/// Parses a `skip_ambient_image` (or piggybacked `img_skip_*`) answer into skip/keep.
std::optional<ImageSkipVerdict> evaluate_image_skip(const provider::DecisionResult &result, double skip_threshold,
                                                    std::string_view question_id = "skip_ambient_image");

} // namespace lilia::chat
