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
    bool native_reattach_required{};
    std::uint64_t sequence{};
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
    bool native_reattach_required{};
    std::uint32_t in_flight{};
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
    bool active_native_xefg,
    bool native_ref_hook_reset = false) noexcept {
    if (state.in_flight == 0) {
        state.native_reattach_required = false;
    }

    const bool nested = state.in_flight != 0;
    if (!has_existing_ref_hook && !active_native_xefg && !nested) {
        return {};
    }

    const auto reason = has_existing_ref_hook
        ? FactoryTransitionSplitReason::existing_ref_hook
        : active_native_xefg
            ? FactoryTransitionSplitReason::active_native_xefg
            : FactoryTransitionSplitReason::nested_transition;

    ++state.sequence;
    ++state.in_flight;
    if (native_ref_hook_reset && has_existing_ref_hook && !active_native_xefg) {
        state.native_reattach_required = true;
    }
    return {true, state.sequence, state.in_flight, reason};
}

constexpr FactoryTransitionCompletion complete_factory_transition(FactoryTransitionState& state) noexcept {
    if (state.in_flight == 0) {
        state.rehook_required = false;
        state.native_reattach_required = false;
        return {};
    }

    --state.in_flight;
    const bool request_rehook = state.in_flight == 0 && state.rehook_required;
    const bool native_reattach_required = request_rehook && state.native_reattach_required;
    if (request_rehook) {
        state.rehook_required = false;
        state.native_reattach_required = false;
    }

    return {true, request_rehook, native_reattach_required, state.in_flight};
}

} // namespace compatibility::d3d12
