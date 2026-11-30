#pragma once

#include <cstdint>

namespace compatibility::d3d12 {

enum class FactoryTransitionSplitReason : std::uint8_t {
    none,
    existing_ref_hook,
    active_native_xefg,
    nested_transition,
};

struct FactoryTransitionState {
    std::uint32_t in_flight{};
    bool rehook_required{};
    std::uint64_t sequence{};
    bool renderer_resume_gate_candidate{};
    bool renderer_resume_factory_succeeded{};
    std::uint64_t renderer_resume_factory_sequence{};
    std::int32_t renderer_resume_factory_result{};
};

struct FactoryTransitionTicket {
    bool split{};
    std::uint64_t sequence{};
    std::uint32_t in_flight{};
    FactoryTransitionSplitReason reason{FactoryTransitionSplitReason::none};
};

struct FactoryTransitionCompletion {
    bool valid{};
    bool request_rehook{};
    std::uint32_t in_flight{};
    bool renderer_resume_gate_eligible{};
    std::uint64_t renderer_resume_factory_sequence{};
    std::int32_t renderer_resume_factory_result{};
};

constexpr const char* factory_transition_split_reason_name(FactoryTransitionSplitReason reason) noexcept {
    switch (reason) {
    case FactoryTransitionSplitReason::existing_ref_hook: return "existing_ref_hook";
    case FactoryTransitionSplitReason::active_native_xefg: return "active_native_xefg";
    case FactoryTransitionSplitReason::nested_transition: return "nested_transition";
    default: return "none";
    }
}

// The caller serializes this bookkeeping with the existing hook-monitor mutex.
constexpr FactoryTransitionTicket begin_factory_transition(
    FactoryTransitionState& state,
    bool has_existing_ref_hook,
    bool active_native_xefg) noexcept {
    const bool nested = state.in_flight != 0;
    if (!has_existing_ref_hook && !active_native_xefg && !nested) {
        return {};
    }

    if (!nested) {
        state.renderer_resume_gate_candidate = false;
        state.renderer_resume_factory_succeeded = false;
        state.renderer_resume_factory_sequence = 0;
        state.renderer_resume_factory_result = 0;
    }

    const auto reason = has_existing_ref_hook
        ? FactoryTransitionSplitReason::existing_ref_hook
        : active_native_xefg
            ? FactoryTransitionSplitReason::active_native_xefg
            : FactoryTransitionSplitReason::nested_transition;

    ++state.sequence;
    ++state.in_flight;
    return {true, state.sequence, state.in_flight, reason};
}

constexpr void mark_renderer_resume_gate_candidate(FactoryTransitionState& state, std::uint64_t sequence) noexcept {
    if (!state.renderer_resume_gate_candidate) {
        state.renderer_resume_gate_candidate = true;
        state.renderer_resume_factory_sequence = sequence;
    }
}

constexpr void note_renderer_resume_factory_result(
    FactoryTransitionState& state,
    bool created_swapchain,
    std::int32_t result) noexcept {
    if (state.renderer_resume_gate_candidate && created_swapchain) {
        state.renderer_resume_factory_succeeded = true;
        state.renderer_resume_factory_result = result;
    }
}

constexpr FactoryTransitionCompletion complete_factory_transition(FactoryTransitionState& state) noexcept {
    if (state.in_flight == 0) {
        state.rehook_required = false;
        state.renderer_resume_gate_candidate = false;
        state.renderer_resume_factory_succeeded = false;
        state.renderer_resume_factory_sequence = 0;
        state.renderer_resume_factory_result = 0;
        return {};
    }

    --state.in_flight;
    const bool request_rehook = state.in_flight == 0 && state.rehook_required;
    if (request_rehook) {
        state.rehook_required = false;
    }

    const bool renderer_resume_gate_eligible = request_rehook
        && state.renderer_resume_gate_candidate
        && state.renderer_resume_factory_succeeded;
    const auto renderer_resume_factory_sequence = renderer_resume_gate_eligible
        ? state.renderer_resume_factory_sequence
        : 0;
    const auto renderer_resume_factory_result = renderer_resume_gate_eligible
        ? state.renderer_resume_factory_result
        : 0;

    if (state.in_flight == 0) {
        state.renderer_resume_gate_candidate = false;
        state.renderer_resume_factory_succeeded = false;
        state.renderer_resume_factory_sequence = 0;
        state.renderer_resume_factory_result = 0;
    }

    return {true, request_rehook, state.in_flight, renderer_resume_gate_eligible,
        renderer_resume_factory_sequence, renderer_resume_factory_result};
}

} // namespace compatibility::d3d12
