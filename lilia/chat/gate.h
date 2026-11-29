#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <lilia/chat/addressee.h>
#include <lilia/chat/context.h>
#include <lilia/chat/session.h>
#include <lilia/config.h>
#include <lilia/provider/decision.h>
#include <lilia/store/store.h>

namespace lilia::chat {

enum struct GateAction {
    PASS,   ///< proceed to the main chat model
    SILENT, ///< skip waking the main chat model and end the turn silently
    WAIT,   ///< speaker appears mid-burst; pause briefly once and re-check
};

struct GateVerdict {
    GateAction action = GateAction::PASS;
    double should_engage = 1.0;
    double to_lilia = 0.0;
    double mid_burst = 0.0;
    std::string addressee;
    std::string reason;
};

struct GateImageSlot {
    i64 row_id = 0;
    usize part_index = 0;
    std::string sha1;
    std::string question_id;
};

struct ImageResolutionVerdict {
    std::string level; ///< "high" or "medium"
    double high_probability = 0.0;
};

/// Whether a MIME type can be sent to the Gemini Decisions / SystemOne image input.
bool decision_supported_image(std::string_view media_type);

/// Builds the multimodal Gemini Decisions request for an unaddressed,
/// non-active-window group turn. Includes optional bounded persona summary,
/// recent context lines (marking lines from `first_new_row` onward as [NEW]),
/// optional rhythm/facts summary, and archived images belonging to new lines
/// when `include_images` is true. When `image_slots` is non-null, piggybacks
/// per-image resolution questions for attached still images onto the same
/// shared-prefill decision call.
provider::DecisionRequest build_speaking_gate_request(const ChatInfo &info, const std::vector<store::StoredMessage> &rows,
                                                      const std::vector<LineEdges> &edges, i64 first_new_row, i32 utc_offset_minutes,
                                                      std::string_view rhythm, const std::vector<std::string> &facts,
                                                      const Pictures &pictures, bool include_images,
                                                      std::vector<GateImageSlot> *image_slots = nullptr, std::string_view persona = {});

/// Applies calibrated thresholds to the decision result.
/// Returns nullopt when required question answers are missing.
std::optional<GateVerdict> evaluate_speaking_gate(const provider::DecisionResult &result, const DecisionConfig &config, bool allow_wait);

/// Builds a standalone Gemini Decisions request that classifies whether one
/// chat image needs high resolution (dense/small text or fine critical detail)
/// or can safely use medium resolution (photos, memes with no or large clear text).
provider::DecisionRequest build_image_resolution_request(std::string_view media_type, std::string_view data);

/// Parses a `needs_high_resolution` (or piggybacked `img_res_*`) answer into "high" or "medium".
std::optional<ImageResolutionVerdict> evaluate_image_resolution(const provider::DecisionResult &result, double high_threshold,
                                                                std::string_view question_id = "needs_high_resolution");

} // namespace lilia::chat
