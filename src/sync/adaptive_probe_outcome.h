#pragma once

namespace sr {

enum class AdaptiveProbeOutcome {
    Complete,
    StoppedSuccessfully,
    Failed,
};

[[nodiscard]] constexpr AdaptiveProbeOutcome classify_adaptive_probe_outcome(
    bool pipeline_failed, bool intentionally_stopped_while_paused) noexcept {
    if (pipeline_failed) return AdaptiveProbeOutcome::Failed;
    if (intentionally_stopped_while_paused) return AdaptiveProbeOutcome::StoppedSuccessfully;
    return AdaptiveProbeOutcome::Complete;
}

[[nodiscard]] constexpr const wchar_t* adaptive_probe_outcome_name(
    AdaptiveProbeOutcome outcome) noexcept {
    switch (outcome) {
    case AdaptiveProbeOutcome::Complete: return L"complete";
    case AdaptiveProbeOutcome::StoppedSuccessfully: return L"stopped_successfully";
    case AdaptiveProbeOutcome::Failed: return L"failed";
    }
    return L"failed";
}

} // namespace sr
