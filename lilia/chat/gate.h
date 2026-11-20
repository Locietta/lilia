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

/// Builds the multimodal Gemini Decisions request for an unaddressed,
/// non-active-window group turn. Includes recent context lines (marking lines
/// from `first_new_row` onward as [NEW]), optional rhythm/facts summary, and
/// archived images belonging to new lines when `include_images` is true.
provider::DecisionRequest build_speaking_gate_request(const ChatInfo &info, const std::vector<store::StoredMessage> &rows,
                                                      const std::vector<LineEdges> &edges, i64 first_new_row, i32 utc_offset_minutes,
                                                      std::string_view rhythm, const std::vector<std::string> &facts,
                                                      const Pictures &pictures, bool include_images);

/// Applies calibrated thresholds to the decision result.
/// Returns nullopt when required question answers are missing.
std::optional<GateVerdict> evaluate_speaking_gate(const provider::DecisionResult &result, const DecisionConfig &config, bool allow_wait);

} // namespace lilia::chat
