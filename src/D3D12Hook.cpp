#include <thread>
#include <future>
#include <atomic>
#include <unordered_set>
#include <stacktrace>
#include <algorithm>
#include <optional>
#include <array>
#include <string>
#include <windows.h>
#include <wrl/client.h>

#include <spdlog/spdlog.h>
#include <utility/Thread.hpp>
#include <utility/Module.hpp>
#include <utility/String.hpp>
#include <utility/RTTI.hpp>
#include <utility/Scan.hpp>
#include <utility/ScopeGuard.hpp>

#include "REFramework.hpp"

#include "WindowFilter.hpp"

#include "D3D12Hook.hpp"
#include "compatibility/d3d12/D3D12FactoryTransition.hpp"
#include "compatibility/d3d12/D3D12PresentDiagnostics.hpp"
#include "compatibility/xefg/XeFGCompatibility.hpp"
#include "compatibility/xefg/XeFGCandidateHandoff.hpp"
#include "compatibility/xefg/XeFGDiscovery.hpp"

static D3D12Hook* g_d3d12_hook = nullptr;
thread_local bool g_inside_d3d12_hook = false;

namespace {

compatibility::d3d12::FactoryTransitionState g_d3d12_factory_transition{};
std::atomic<uint64_t> g_d3d12_hook_lifecycle_generation{};

void log_xefg_rebind(std::string_view stage, const char* reason, uint64_t generation, IDXGISwapChain3* old_swapchain, IDXGISwapChain3* new_swapchain, ID3D12CommandQueue* old_queue, ID3D12CommandQueue* new_queue, bool old_observe_only, bool new_observe_only) {
    if (stage == "failed") {
        spdlog::warn("[XeFG][Rebind] stage = failed, reason = {}, generation = {}", reason, generation);
        if (!XeFGCompatibility::is_debug_log_enabled()) {
            return;
        }
    } else if (!XeFGCompatibility::is_debug_log_enabled()) {
        spdlog::info("[XeFG][Rebind] stage = {}, reason = {}, generation = {}", stage, reason, generation);
        return;
    }
    spdlog::info("[XeFG][Rebind] stage = {}, reason = {}, generation = {}, old_swapchain = 0x{:x}, new_swapchain = 0x{:x}, old_queue = 0x{:x}, new_queue = 0x{:x}, old_observe_only = {}, new_observe_only = {}",
        stage,
        reason,
        generation,
        reinterpret_cast<uintptr_t>(old_swapchain),
        reinterpret_cast<uintptr_t>(new_swapchain),
        reinterpret_cast<uintptr_t>(old_queue),
        reinterpret_cast<uintptr_t>(new_queue),
        old_observe_only,
        new_observe_only);
}

struct SwapchainVtableSnapshot {
    void* object{};
    void** vtable{};
    void* present{};
    void* resize_buffers{};
    void* resize_target{};
    void* present1{};
    void* resize_buffers1{};
};

bool is_readable(const void* address, size_t size) {
    if (address == nullptr || size == 0) {
        return false;
    }

    auto current = reinterpret_cast<uintptr_t>(address);
    const auto end = current + size;
    if (end < current) {
        return false;
    }

    while (current < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(current), &mbi, sizeof(mbi)) != sizeof(mbi)
            || mbi.State != MEM_COMMIT
            || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
            return false;
        }

        const auto region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (region_end <= current) {
            return false;
        }

        current = (std::min)(region_end, end);
    }

    return true;
}

void* read_vtable_slot(void** vtable, size_t slot) {
    if (vtable == nullptr || !is_readable(vtable, (slot + 1) * sizeof(void*))) {
        return nullptr;
    }

    return vtable[slot];
}

template <typename Fn>
Fn resolve_late_swapchain_target(IUnknown* swapchain, size_t slot, Fn self) noexcept {
    if (swapchain == nullptr || !is_readable(swapchain, sizeof(void*))) {
        return nullptr;
    }

    auto** vtable = *reinterpret_cast<void***>(swapchain);
    const auto target = read_vtable_slot(vtable, slot);
    if (target == nullptr || target == reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(self))) {
        return nullptr;
    }

    return reinterpret_cast<Fn>(target);
}

std::string describe_address(void* address);

void log_late_callback(std::string_view kind, IUnknown* swapchain, size_t slot, void* target, const char* action,
    const char* reason = nullptr, std::optional<HRESULT> result = std::nullopt) {
    if (!XeFGCompatibility::is_debug_log_enabled() && g_d3d12_factory_transition.in_flight == 0) {
        return;
    }

    constexpr uint32_t max_late_callback_logs = 64;
    static std::atomic<uint32_t> logged_late_callbacks{0};
    const auto log_index = logged_late_callbacks.fetch_add(1, std::memory_order_relaxed);
    if (log_index >= max_late_callback_logs) {
        if (log_index == max_late_callback_logs) {
            spdlog::warn("[D3D12][LateCallback] further records suppressed after {} entries", max_late_callback_logs);
        }
        return;
    }

    const auto context = compatibility::d3d12::diagnostics::current_context();
    spdlog::info("[D3D12][LateCallback] kind = {}, action = {}, swapchain = 0x{:x}, slot = {}, target = 0x{:x}, owner = {}, reason = {}, factory_sequence = {}, hook_generation = {}, present_call = {}, thread_id = {}, result = {}",
        kind,
        action,
        reinterpret_cast<uintptr_t>(swapchain),
        slot,
        reinterpret_cast<uintptr_t>(target),
        describe_address(target),
        reason != nullptr ? reason : "none",
        context.factory_sequence,
        context.hook_generation,
        context.present_call,
        GetCurrentThreadId(),
        result.has_value() ? fmt::format("0x{:08x}", static_cast<uint32_t>(*result)) : "pending");
}

std::string describe_address(void* address) {
    if (address == nullptr) {
        return "unknown";
    }

    try {
        const auto module = utility::get_module_within(address);
        if (!module) {
            return "unknown";
        }

        const auto path = utility::get_module_pathw(*module);
        if (!path) {
            return fmt::format("0x{:x}", reinterpret_cast<uintptr_t>(*module));
        }

        return fmt::format("0x{:x} [{}]", reinterpret_cast<uintptr_t>(*module), utility::narrow(*path));
    } catch (...) {
        return "unknown";
    }
}

const char* resize_kind_name(D3D12Hook::XefgResizeEventKind kind) {
    switch (kind) {
    case D3D12Hook::XefgResizeEventKind::ResizeTarget: return "ResizeTarget";
    case D3D12Hook::XefgResizeEventKind::ResizeBuffers: return "ResizeBuffers";
    case D3D12Hook::XefgResizeEventKind::ResizeBuffers1: return "ResizeBuffers1";
    default: return "None";
    }
}

std::optional<SwapchainVtableSnapshot> snapshot_swapchain(IUnknown* object) {
    if (object == nullptr) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IDXGISwapChain4> swapchain;
    if (FAILED(object->QueryInterface(IID_PPV_ARGS(&swapchain))) || swapchain == nullptr) {
        return std::nullopt;
    }

    if (!is_readable(swapchain.Get(), sizeof(void*))) {
        return std::nullopt;
    }

    auto vtable = *reinterpret_cast<void***>(swapchain.Get());
    if (!is_readable(vtable, sizeof(void*))) {
        return std::nullopt;
    }

    return SwapchainVtableSnapshot{
        .object = swapchain.Get(),
        .vtable = vtable,
        .present = read_vtable_slot(vtable, 8),
        .resize_buffers = read_vtable_slot(vtable, 13),
        .resize_target = read_vtable_slot(vtable, 14),
        .present1 = read_vtable_slot(vtable, 22),
        .resize_buffers1 = read_vtable_slot(vtable, 39),
    };
}

std::optional<SwapchainVtableSnapshot> snapshot_swapchain_vtable(IUnknown* object) {
    if (object == nullptr || !is_readable(object, sizeof(void*))) {
        return std::nullopt;
    }

    auto vtable = *reinterpret_cast<void***>(object);
    if (!is_readable(vtable, sizeof(void*))) {
        return std::nullopt;
    }

    return SwapchainVtableSnapshot{
        .object = object,
        .vtable = vtable,
        .present = read_vtable_slot(vtable, 8),
        .resize_buffers = read_vtable_slot(vtable, 13),
        .resize_target = read_vtable_slot(vtable, 14),
        .present1 = read_vtable_slot(vtable, 22),
        .resize_buffers1 = read_vtable_slot(vtable, 39),
    };
}

void log_swapchain_vtable(std::string_view prefix, const SwapchainVtableSnapshot& snapshot) {
    spdlog::info("{} object = 0x{:x}, vtable = 0x{:x}", prefix, reinterpret_cast<uintptr_t>(snapshot.object), reinterpret_cast<uintptr_t>(snapshot.vtable));
    spdlog::info("{} Present[8] = 0x{:x}, owner = {}", prefix, reinterpret_cast<uintptr_t>(snapshot.present), describe_address(snapshot.present));
    spdlog::info("{} ResizeBuffers[13] = 0x{:x}, owner = {}", prefix, reinterpret_cast<uintptr_t>(snapshot.resize_buffers), describe_address(snapshot.resize_buffers));
    spdlog::info("{} ResizeTarget[14] = 0x{:x}, owner = {}", prefix, reinterpret_cast<uintptr_t>(snapshot.resize_target), describe_address(snapshot.resize_target));
    spdlog::info("{} Present1[22] = 0x{:x}, owner = {}", prefix, reinterpret_cast<uintptr_t>(snapshot.present1), describe_address(snapshot.present1));
    spdlog::info("{} ResizeBuffers1[39] = 0x{:x}, owner = {}", prefix, reinterpret_cast<uintptr_t>(snapshot.resize_buffers1), describe_address(snapshot.resize_buffers1));
}

const char* format_name(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
    default: return "unknown";
    }
}

const char* swap_effect_name(DXGI_SWAP_EFFECT effect) {
    switch (effect) {
    case DXGI_SWAP_EFFECT_DISCARD: return "DISCARD";
    case DXGI_SWAP_EFFECT_SEQUENTIAL: return "SEQUENTIAL";
    case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return "FLIP_SEQUENTIAL";
    case DXGI_SWAP_EFFECT_FLIP_DISCARD: return "FLIP_DISCARD";
    default: return "unknown";
    }
}

void log_discovery_snapshot(IUnknown* dummy_swapchain, void** swapchain_vtable, IDXGIFactory4* factory, void** factory_vtable, ID3D12CommandQueue* command_queue) {
    if (!XeFGCompatibility::is_debug_log_enabled()) {
        return;
    }
    spdlog::info("[D3D12][Discovery] dummy_swapchain = 0x{:x}, dummy_vtable = 0x{:x}, factory = 0x{:x}, factory_vtable = 0x{:x}, command_queue = 0x{:x}, command_queue_offset = 0x{:x}",
        reinterpret_cast<uintptr_t>(dummy_swapchain),
        reinterpret_cast<uintptr_t>(swapchain_vtable),
        reinterpret_cast<uintptr_t>(factory),
        reinterpret_cast<uintptr_t>(factory_vtable),
        reinterpret_cast<uintptr_t>(command_queue),
        D3D12Hook::get_command_queue_offset_for_diagnostics());

    if (dummy_swapchain != nullptr) {
        if (const auto snapshot = snapshot_swapchain(dummy_swapchain)) {
            log_swapchain_vtable("[D3D12][Discovery]", *snapshot);
        } else {
            spdlog::info("[D3D12][Discovery] swapchain interface = unavailable");
        }
    } else if (swapchain_vtable != nullptr) {
        spdlog::info("[D3D12][Discovery] Present[8] = 0x{:x}, owner = {}", reinterpret_cast<uintptr_t>(read_vtable_slot(swapchain_vtable, 8)), describe_address(read_vtable_slot(swapchain_vtable, 8)));
        spdlog::info("[D3D12][Discovery] ResizeBuffers[13] = 0x{:x}, owner = {}", reinterpret_cast<uintptr_t>(read_vtable_slot(swapchain_vtable, 13)), describe_address(read_vtable_slot(swapchain_vtable, 13)));
        spdlog::info("[D3D12][Discovery] ResizeTarget[14] = 0x{:x}, owner = {}", reinterpret_cast<uintptr_t>(read_vtable_slot(swapchain_vtable, 14)), describe_address(read_vtable_slot(swapchain_vtable, 14)));
        spdlog::info("[D3D12][Discovery] Present1[22] = 0x{:x}, owner = {}", reinterpret_cast<uintptr_t>(read_vtable_slot(swapchain_vtable, 22)), describe_address(read_vtable_slot(swapchain_vtable, 22)));
        spdlog::info("[D3D12][Discovery] ResizeBuffers1[39] = 0x{:x}, owner = {}", reinterpret_cast<uintptr_t>(read_vtable_slot(swapchain_vtable, 39)), describe_address(read_vtable_slot(swapchain_vtable, 39)));
    }

    if (factory_vtable != nullptr) {
        const auto create_swapchain = read_vtable_slot(factory_vtable, 15);
        spdlog::info("[D3D12][Discovery] CreateSwapChainForHwnd[15] = 0x{:x}, owner = {}", reinterpret_cast<uintptr_t>(create_swapchain), describe_address(create_swapchain));
    }
}

} // namespace

D3D12Hook::~D3D12Hook() {
    unhook();
}

D3D12Hook* D3D12Hook::current_xefg_handoff_target() noexcept {
    return g_d3d12_hook;
}

XeFGPresentationSession::PhysicalBindingView D3D12Hook::get_xefg_physical_binding_view() const noexcept {
    return {
        m_hooked,
        m_is_phase_1,
        is_xefg_source(),
        m_swapchain_hook != nullptr,
        m_swap_chain,
        m_command_queue,
        m_device,
        m_swapchain_hook != nullptr ? m_swapchain_hook->get_instance().ptr() : nullptr,
    };
}

XeFGPresentationSession::MonitorEvaluation D3D12Hook::evaluate_xefg_monitor_timeout(
    bool runtime_transition_active) noexcept {
    return m_xefg_session.evaluate_monitor_timeout(
        get_xefg_physical_binding_view(),
        runtime_transition_active,
        m_present_entry_count.load(std::memory_order_relaxed),
        get_last_present_age_ms());
}

bool D3D12Hook::detach_xefg_binding_for_runtime_transition(
    size_t runtime_slot,
    void* context,
    HWND hwnd,
    bool allow_same_hwnd_match,
    const char* reason) {
    const auto evaluation = m_xefg_session.evaluate_runtime_detach(
        runtime_slot,
        context,
        hwnd,
        allow_same_hwnd_match,
        is_xefg_source());
    const char* match = evaluation.match == XeFGPresentationSession::RuntimeDetachMatch::ExactRuntime
        ? "exact_runtime"
        : (evaluation.match == XeFGPresentationSession::RuntimeDetachMatch::SameHwnd ? "same_hwnd" : "none");

    if (XeFGCompatibility::is_debug_log_enabled()) {
        spdlog::info("[XeFG][LifecycleDetach] stage = evaluate, reason = {}, match = {}, runtime_slot = {}, context = 0x{:x}, hwnd = 0x{:x}, binding_generation = {}, binding_context = 0x{:x}, binding_hwnd = 0x{:x}, swapchain = 0x{:x}",
            reason != nullptr ? reason : "unknown",
            match,
            runtime_slot == XeFGBinding::kInvalidRuntimeSlot ? -1 : static_cast<int64_t>(runtime_slot),
            reinterpret_cast<uintptr_t>(context),
            reinterpret_cast<uintptr_t>(hwnd),
            evaluation.binding.generation,
            reinterpret_cast<uintptr_t>(evaluation.binding.runtime.context),
            reinterpret_cast<uintptr_t>(evaluation.binding.runtime.hwnd),
            reinterpret_cast<uintptr_t>(evaluation.binding.swapchain));
    }

    if (!evaluation.accepted) {
        return false;
    }

    m_xefg_session.begin_runtime_detach(evaluation, reason);

    // The active binding is borrowed. Keep the proxy alive only through the
    // renderer reset and instance-hook removal below.
    Microsoft::WRL::ComPtr<IDXGISwapChain3> old_keepalive = evaluation.binding.swapchain;
    if (XeFGCompatibility::is_debug_log_enabled()) {
        spdlog::info("[XeFG][LifecycleDetach] stage = begin, reason = {}, match = {}, generation = {}, swapchain = 0x{:x}",
            reason != nullptr ? reason : "unknown", match, evaluation.binding.generation,
            reinterpret_cast<uintptr_t>(evaluation.binding.swapchain));
    }

    if (g_framework != nullptr) {
        g_framework->on_reset();
    }
    clear_xefg_resize_transition_hold("runtime_transition");
    m_present_hook.reset();
    m_swapchain_hook.reset();
    if (XeFGCompatibility::is_debug_log_enabled()) {
        spdlog::info("[XeFG][LifecycleDetach] stage = hook_removed, reason = {}, match = {}, generation = {}",
            reason != nullptr ? reason : "unknown", match, evaluation.binding.generation);
    }

    if (m_swap_chain == evaluation.binding.swapchain) {
        m_swap_chain = nullptr;
    }
    if (m_command_queue == evaluation.binding.queue) {
        m_command_queue = nullptr;
    }
    if (m_device == evaluation.binding.device) {
        m_device = nullptr;
    }
    m_xefg_session.complete_runtime_detach();
    if (XeFGCompatibility::is_debug_log_enabled()) {
        spdlog::info("[XeFG][LifecycleDetach] stage = complete, reason = {}, match = {}, generation = {}",
            reason != nullptr ? reason : "unknown", match, evaluation.binding.generation);
    }
    return true;
}

void D3D12Hook::note_xefg_destroy_result(size_t runtime_slot, void* context, int32_t result) noexcept {
    const auto reconciliation = m_xefg_session.evaluate_destroy_result(runtime_slot, context, result);
    if (!reconciliation.accepted) {
        return;
    }

    if (XeFGCompatibility::is_debug_log_enabled()) {
        spdlog::info("[XeFG][HookMonitor] action = clear_detached, reason = destroy_success, generation = {}, runtime_slot = {}, context = 0x{:x}",
            reconciliation.previous_generation,
            runtime_slot == XeFGBinding::kInvalidRuntimeSlot ? -1 : static_cast<int64_t>(runtime_slot),
            reinterpret_cast<uintptr_t>(context));
    }
    m_xefg_session.commit_destroy_reconciliation(reconciliation);
    m_swapchain_source = SwapchainSource::Native;
    m_hooked = false;
    m_is_phase_1 = true;
    m_swap_chain = nullptr;
    m_command_queue = nullptr;
    m_device = nullptr;
}

bool D3D12Hook::external_binding_matches(IDXGISwapChain3* swapchain, ID3D12CommandQueue* command_queue, SwapchainSource source, bool xefg_observe_only) const {
    const auto normalized_observe_only = source == SwapchainSource::XeFGInternal && xefg_observe_only;

    if (!m_hooked
        || m_swapchain_hook == nullptr
        || m_swapchain_source != source
        || m_swap_chain != swapchain
        || m_command_queue != command_queue) {
        return false;
    }

    return source != SwapchainSource::XeFGInternal || m_xefg_session.binding().observe_only() == normalized_observe_only;
}

void D3D12Hook::sync_xefg_binding_aliases() noexcept {
    m_swap_chain = m_xefg_session.binding().swapchain();
    m_command_queue = m_xefg_session.binding().queue();
    m_device = m_xefg_session.binding().device();
}

D3D12Hook::XeFGHookPreparation D3D12Hook::prepare_xefg_instance_hook(IDXGISwapChain3* swapchain) {
    XeFGHookPreparation result{};
    if (swapchain == nullptr) {
        result.failure_reason = "candidate_swapchain_null";
        return result;
    }

    try {
        auto hook = std::make_unique<VtableHook>(Address{swapchain});
        const auto present_ok = hook->hook_method(8, Address{reinterpret_cast<void*>(&D3D12Hook::present)});
        const auto present1_ok = hook->hook_method(22, Address{reinterpret_cast<void*>(&D3D12Hook::present1)});
        const auto resize_buffers_ok = hook->hook_method(13, Address{reinterpret_cast<void*>(&D3D12Hook::resize_buffers)});
        const auto resize_target_ok = hook->hook_method(14, Address{reinterpret_cast<void*>(&D3D12Hook::resize_target)});
        const auto resize_buffers1_ok = hook->hook_method(39, Address{reinterpret_cast<void*>(&D3D12Hook::resize_buffers1)});
        if (!(present_ok && present1_ok && resize_buffers_ok && resize_target_ok && resize_buffers1_ok)) {
            result.failure_reason = "new_hook_method_failed";
            return result;
        }

        result.hook = std::move(hook);
    } catch (...) {
        result.failure_reason = "new_hook_create_failed";
    }
    return result;
}

bool D3D12Hook::promote_existing_native_instance_hook() noexcept {
    if (m_swapchain_hook == nullptr) {
        return false;
    }

    const auto present_ok = m_swapchain_hook->hook_method(8, Address{reinterpret_cast<void*>(&D3D12Hook::present)});
    const auto present1_ok = m_swapchain_hook->hook_method(22, Address{reinterpret_cast<void*>(&D3D12Hook::present1)});
    const auto resize_buffers_ok = m_swapchain_hook->hook_method(13, Address{reinterpret_cast<void*>(&D3D12Hook::resize_buffers)});
    const auto resize_target_ok = m_swapchain_hook->hook_method(14, Address{reinterpret_cast<void*>(&D3D12Hook::resize_target)});
    const auto resize_buffers1_ok = m_swapchain_hook->hook_method(39, Address{reinterpret_cast<void*>(&D3D12Hook::resize_buffers1)});
    return present_ok && present1_ok && resize_buffers_ok && resize_target_ok && resize_buffers1_ok;
}

bool D3D12Hook::attach_native_instance_hook(IDXGISwapChain3* swap_chain, bool require_all_methods) {
    if (swap_chain == nullptr) {
        return false;
    }

    m_present_hook.reset();
    if (!require_all_methods
        || m_native_reattach_attempt_count <= 3
        || m_native_reattach_attempt_count % 64 == 0) {
        compatibility::d3d12::diagnostics::log_event("lifecycle", "instance_attach", "begin",
            "source=native swapchain=0x{:x} phase=phase1", reinterpret_cast<uintptr_t>(swap_chain));
    }

    std::unique_ptr<VtableHook> hook;
    bool methods_installed{};
    try {
        hook = std::make_unique<VtableHook>(Address{swap_chain});
        const auto present_ok = hook->hook_method(8, Address{reinterpret_cast<void*>(&D3D12Hook::present)});
        const auto present1_ok = hook->hook_method(22, Address{reinterpret_cast<void*>(&D3D12Hook::present1)});
        const auto resize_buffers_ok = hook->hook_method(13, Address{reinterpret_cast<void*>(&D3D12Hook::resize_buffers)});
        const auto resize_target_ok = hook->hook_method(14, Address{reinterpret_cast<void*>(&D3D12Hook::resize_target)});
        methods_installed = present_ok && present1_ok && resize_buffers_ok && resize_target_ok;
        if (require_all_methods && !methods_installed) {
            if (m_native_reattach_attempt_count <= 3 || m_native_reattach_attempt_count % 64 == 0) {
                spdlog::error("[D3D12][NativeReattach] stage = instance_attach_failed, reason = hook_method_failed, swapchain = 0x{:x}, Present = {}, Present1 = {}, ResizeBuffers = {}, ResizeTarget = {}",
                    reinterpret_cast<uintptr_t>(swap_chain), present_ok, present1_ok, resize_buffers_ok, resize_target_ok);
            }
            return false;
        }
    } catch (const std::exception& e) {
        if (!require_all_methods) {
            throw;
        }
        if (m_native_reattach_attempt_count <= 3 || m_native_reattach_attempt_count % 64 == 0) {
            spdlog::error("[D3D12][NativeReattach] stage = instance_attach_failed, reason = exception, swapchain = 0x{:x}, what = {}",
                reinterpret_cast<uintptr_t>(swap_chain), e.what());
        }
        return false;
    } catch (...) {
        if (!require_all_methods) {
            throw;
        }
        if (m_native_reattach_attempt_count <= 3 || m_native_reattach_attempt_count % 64 == 0) {
            spdlog::error("[D3D12][NativeReattach] stage = instance_attach_failed, reason = unknown_exception, swapchain = 0x{:x}",
                reinterpret_cast<uintptr_t>(swap_chain));
        }
        return false;
    }

    m_swapchain_hook = std::move(hook);
    compatibility::d3d12::diagnostics::note_instance_attached(swap_chain);

    void* instance_vtable = nullptr;
    const auto instance_snapshot = require_all_methods
        ? snapshot_swapchain_vtable(swap_chain)
        : snapshot_swapchain(swap_chain);
    if (instance_snapshot.has_value()) {
        const auto& snapshot = *instance_snapshot;
        instance_vtable = snapshot.vtable;
        const auto instance_present_original = m_swapchain_hook->get_method<decltype(D3D12Hook::present)*>(8);
        if (XeFGCompatibility::is_debug_log_enabled()) spdlog::info("[D3D12][HookInstall] phase = instance, swapchain = 0x{:x}, vtable = 0x{:x}, Present[8].original = 0x{:x}, Present[8].owner = {}, ResizeBuffers[13] = 0x{:x}, ResizeTarget[14] = 0x{:x}",
            reinterpret_cast<uintptr_t>(swap_chain),
            reinterpret_cast<uintptr_t>(snapshot.vtable),
            reinterpret_cast<uintptr_t>(instance_present_original),
            describe_address(reinterpret_cast<void*>(instance_present_original)),
            reinterpret_cast<uintptr_t>(snapshot.resize_buffers),
            reinterpret_cast<uintptr_t>(snapshot.resize_target));
    }

    m_is_phase_1 = false;
    m_hooked = true;

    if (XeFGCompatibility::is_debug_log_enabled()) spdlog::info("[D3D12][PhaseTransition] phase1 -> instance, swapchain = 0x{:x}, vtable = 0x{:x}, xefg_module_loaded = {}",
        reinterpret_cast<uintptr_t>(swap_chain),
        reinterpret_cast<uintptr_t>(instance_vtable),
        XeFGCompatibility::is_module_loaded());

    return methods_installed;
}

bool D3D12Hook::restore_native_phase1_present_hook(const char* reason) noexcept {
    if (m_present_hook != nullptr) {
        return true;
    }
    if (s_swapchain_vtable == nullptr || s_swapchain_vtable[8] == reinterpret_cast<void*>(&D3D12Hook::present)) {
        spdlog::error("[D3D12][NativeReattach] stage = discovery_restore_failed, reason = {}, global_present_slot = 0x{:x}",
            reason != nullptr ? reason : "unknown",
            reinterpret_cast<uintptr_t>(s_swapchain_vtable != nullptr ? s_swapchain_vtable[8] : nullptr));
        return false;
    }

    try {
        m_present_hook = std::make_unique<PointerHook>(&s_swapchain_vtable[8], reinterpret_cast<void*>(&D3D12Hook::present));
        if (s_swapchain_vtable[8] != reinterpret_cast<void*>(&D3D12Hook::present)) {
            m_present_hook.reset();
            spdlog::error("[D3D12][NativeReattach] stage = discovery_restore_failed, reason = {}, global_present_slot_changed = true",
                reason != nullptr ? reason : "unknown");
            return false;
        }

        m_is_phase_1 = true;
        m_hooked = true;
        if (m_native_reattach_attempt_count <= 3 || m_native_reattach_attempt_count % 64 == 0) {
            spdlog::info("[D3D12][NativeReattach] stage = discovery_restored, factory_sequence = {}, hook_generation = {}, reason = {}, global_present_slot = 0x{:x}, thread_id = {}",
                m_native_reattach_factory_sequence,
                m_hook_lifecycle_generation,
                reason != nullptr ? reason : "unknown",
                reinterpret_cast<uintptr_t>(s_swapchain_vtable[8]),
                GetCurrentThreadId());
        }
        return true;
    } catch (const std::exception& e) {
        spdlog::error("[D3D12][NativeReattach] stage = discovery_restore_failed, reason = {}, what = {}",
            reason != nullptr ? reason : "unknown", e.what());
    } catch (...) {
        spdlog::error("[D3D12][NativeReattach] stage = discovery_restore_failed, reason = {}, exception = unknown",
            reason != nullptr ? reason : "unknown");
    }

    m_present_hook.reset();
    return false;
}

bool D3D12Hook::is_current_native_reattach(uint64_t hook_generation, uint64_t factory_sequence) const noexcept {
    return g_d3d12_hook == this
        && m_hook_lifecycle_generation == hook_generation
        && m_native_reattach_factory_sequence == factory_sequence
        && m_pending_native_reattach
        && m_is_phase_1
        && m_swapchain_source == SwapchainSource::Native;
}

void D3D12Hook::clear_native_reattach_policy() noexcept {
    m_pending_native_reattach = false;
    m_native_reattach_resume_pending = false;
    m_native_reattach_factory_sequence = 0;
    m_native_reattach_attempt_count = 0;
    m_native_reattach_test_logged = false;
}

bool D3D12Hook::apply_xefg_binding_request(
    IDXGISwapChain3* swapchain,
    ID3D12CommandQueue* command_queue,
    bool observe_only,
    XeFGBinding::RuntimeIdentity runtime) {
    const auto plan = m_xefg_session.plan_candidate(
        get_xefg_physical_binding_view(),
        swapchain,
        command_queue,
        observe_only);

    if (plan.disposition == XeFGPresentationSession::CandidateDisposition::Reject) {
        return false;
    }

    if (plan.disposition == XeFGPresentationSession::CandidateDisposition::Identical) {
        const auto commit = m_xefg_session.commit_identical_candidate(plan, runtime);
        if (commit.committed) {
            clear_native_reattach_policy();
        }
        return commit.committed;
    }

    const bool candidate_matches_current_hook_target =
        m_swapchain_hook != nullptr
        && m_swapchain_hook->get_instance().ptr() == swapchain;
    const bool reuse_existing_native_instance_hook =
        plan.disposition == XeFGPresentationSession::CandidateDisposition::NoActiveBinding
        && m_hooked
        && !m_is_phase_1
        && m_swapchain_source != SwapchainSource::XeFGInternal
        && m_swap_chain == swapchain
        && candidate_matches_current_hook_target;
    const bool requires_new_hook =
        plan.disposition == XeFGPresentationSession::CandidateDisposition::NoActiveBinding
        || plan.disposition == XeFGPresentationSession::CandidateDisposition::ChangedSwapchainReplacement;
    if (requires_new_hook && candidate_matches_current_hook_target && !reuse_existing_native_instance_hook) {
        spdlog::warn(
            "[XeFG][Bind] accepted = false, reason = existing_hook_target_collision, swapchain = 0x{:x}",
            reinterpret_cast<uintptr_t>(swapchain));
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGISwapChain3> next_swapchain = swapchain;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> next_queue = command_queue;
    Microsoft::WRL::ComPtr<ID3D12Device4> next_device;
    if (FAILED(next_swapchain->GetDevice(IID_PPV_ARGS(&next_device)))) {
        if (plan.disposition != XeFGPresentationSession::CandidateDisposition::NoActiveBinding) {
            log_xefg_rebind("failed", "new_device_unavailable", plan.previous.generation,
                m_swap_chain, swapchain, m_command_queue, command_queue,
                plan.previous.observe_only, observe_only);
        }
        return false;
    }

    if (reuse_existing_native_instance_hook && !promote_existing_native_instance_hook()) {
        spdlog::warn(
            "[XeFG][Bind] accepted = false, reason = native_instance_hook_promotion_failed, swapchain = 0x{:x}",
            reinterpret_cast<uintptr_t>(swapchain));
        return false;
    }

    XeFGHookPreparation prepared{};
    if (requires_new_hook && !reuse_existing_native_instance_hook) {
        prepared = prepare_xefg_instance_hook(next_swapchain.Get());
        if (!prepared.ready()) {
            if (plan.disposition == XeFGPresentationSession::CandidateDisposition::NoActiveBinding) {
                spdlog::warn(
                    "[XeFG][Bind] initial hook preparation failed; active binding left unchanged, reason = {}",
                    prepared.failure_reason != nullptr ? prepared.failure_reason : "unknown");
            } else {
                log_xefg_rebind("failed", prepared.failure_reason, plan.previous.generation,
                    m_swap_chain, swapchain, m_command_queue, command_queue,
                    plan.previous.observe_only, observe_only);
            }
            return false;
        }
    }

    if (plan.disposition == XeFGPresentationSession::CandidateDisposition::NoActiveBinding) {
        const bool replacing_active_non_xefg =
            m_hooked
            && m_swap_chain != nullptr
            && m_swapchain_source != SwapchainSource::XeFGInternal;
        Microsoft::WRL::ComPtr<IDXGISwapChain3> old_keepalive;
        if (plan.previous.active && plan.previous.swapchain != nullptr) {
            old_keepalive = plan.previous.swapchain;
        }
        if (plan.previous.active && g_framework != nullptr) {
            spdlog::info("[XeFG][Bind] stage = old_renderer_reset, reason = xefg_replacement");
            g_framework->on_reset();
        }
        if (replacing_active_non_xefg && g_framework != nullptr) {
            spdlog::info("[XeFG][Bind] stage = old_renderer_reset, reason = non_xefg_to_xefg");
            g_framework->on_reset();
        }
        m_present_hook.reset();
        if (!reuse_existing_native_instance_hook) {
            m_swapchain_hook.reset();
        }

        const auto commit = m_xefg_session.commit_prepared_candidate(
            plan, swapchain, std::move(next_queue), std::move(next_device), observe_only, runtime);
        if (!commit.committed) {
            return false;
        }

        clear_native_reattach_policy();
        sync_xefg_binding_aliases();
        if (!reuse_existing_native_instance_hook) {
            compatibility::d3d12::diagnostics::log_event("lifecycle", "instance_attach", "begin",
                "source=xefg_internal swapchain=0x{:x} queue=0x{:x} binding_generation={}",
                reinterpret_cast<uintptr_t>(swapchain), reinterpret_cast<uintptr_t>(command_queue), commit.generation);
            m_swapchain_hook = std::move(prepared.hook);
            compatibility::d3d12::diagnostics::note_instance_attached(swapchain);
        } else {
            spdlog::info(
                "[XeFG][Bind] physical hook decision = native_instance_hook_promoted, swapchain = 0x{:x}",
                reinterpret_cast<uintptr_t>(swapchain));
        }
        m_swapchain_source = SwapchainSource::XeFGInternal;
        m_is_phase_1 = false;
        m_hooked = true;
        if (commit.clear_resize_hold) {
            clear_xefg_resize_transition_hold(commit.resize_hold_reason);
        }
        spdlog::info("[D3D12][ExternalBind] source = xefg_internal, generation = {}, mode = {}",
            commit.generation, observe_only ? "observe_only" : "render");
        if (XeFGCompatibility::is_debug_log_enabled()) {
            spdlog::info("[D3D12][ExternalBind] swapchain = 0x{:x}, queue = 0x{:x}, device = 0x{:x}",
                reinterpret_cast<uintptr_t>(swapchain), reinterpret_cast<uintptr_t>(command_queue),
                reinterpret_cast<uintptr_t>(m_device));
        }
        return true;
    }

    auto* const old_swapchain = m_swap_chain;
    auto* const old_queue = m_command_queue;
    const auto old_observe_only = plan.previous.observe_only;
    log_xefg_rebind("begin", plan.reason, plan.previous.generation,
        old_swapchain, swapchain, old_queue, command_queue,
        old_observe_only, observe_only);

    if (plan.disposition == XeFGPresentationSession::CandidateDisposition::SameSwapchainUpdate) {
        Microsoft::WRL::ComPtr<IDXGISwapChain3> old_keepalive;
        if (plan.previous.active && old_swapchain != nullptr) {
            old_keepalive = old_swapchain;
        }
        spdlog::info("[XeFG][Rebind] stage = old_renderer_reset, reason = {}, generation = {}",
            plan.reason, plan.previous.generation);
        g_framework->on_reset();

        const auto commit = m_xefg_session.commit_prepared_candidate(
            plan, swapchain, std::move(next_queue), std::move(next_device), observe_only, runtime);
        if (!commit.committed) {
            return false;
        }
        clear_native_reattach_policy();
        sync_xefg_binding_aliases();
        if (commit.clear_resize_hold) {
            clear_xefg_resize_transition_hold(commit.resize_hold_reason);
        }
        log_xefg_rebind("same_object_updated", plan.reason, commit.generation,
            old_swapchain, m_swap_chain, old_queue, m_command_queue,
            old_observe_only, m_xefg_session.binding().observe_only());
        return true;
    }

    Microsoft::WRL::ComPtr<IDXGISwapChain3> old_keepalive;
    if (plan.previous.active && old_swapchain != nullptr) {
        old_keepalive = old_swapchain;
    }
    log_xefg_rebind("new_hook_prepared", plan.reason, plan.previous.generation,
        old_swapchain, swapchain, old_queue, command_queue,
        old_observe_only, observe_only);
    spdlog::info("[XeFG][Rebind] stage = old_renderer_reset, reason = {}, generation = {}",
        plan.reason, plan.previous.generation);
    g_framework->on_reset();

    m_present_hook.reset();
    m_swapchain_hook.reset();
    log_xefg_rebind("old_hook_removed", plan.reason, plan.previous.generation,
        old_swapchain, swapchain, old_queue, command_queue,
        old_observe_only, observe_only);

    const auto commit = m_xefg_session.commit_prepared_candidate(
        plan, swapchain, std::move(next_queue), std::move(next_device), observe_only, runtime);
    if (!commit.committed) {
        return false;
    }
    clear_native_reattach_policy();
    sync_xefg_binding_aliases();
    compatibility::d3d12::diagnostics::log_event("lifecycle", "instance_attach", "begin",
        "source=xefg_internal swapchain=0x{:x} queue=0x{:x} binding_generation={}",
        reinterpret_cast<uintptr_t>(swapchain), reinterpret_cast<uintptr_t>(command_queue), commit.generation);
    m_swapchain_hook = std::move(prepared.hook);
    compatibility::d3d12::diagnostics::note_instance_attached(swapchain);
    m_swapchain_source = SwapchainSource::XeFGInternal;
    m_is_phase_1 = false;
    m_hooked = true;
    if (commit.clear_resize_hold) {
        clear_xefg_resize_transition_hold(commit.resize_hold_reason);
    }
    log_xefg_rebind("new_binding_committed", plan.reason, commit.generation,
        old_swapchain, m_swap_chain, old_queue, m_command_queue,
        old_observe_only, m_xefg_session.binding().observe_only());
    return true;
}

bool D3D12Hook::bind_external_swapchain(IDXGISwapChain3* swapchain, ID3D12CommandQueue* command_queue, SwapchainSource source, bool xefg_p21_observe_only, XeFGBinding::RuntimeIdentity runtime) {
    if (swapchain == nullptr || command_queue == nullptr) {
        return false;
    }

    if (source == SwapchainSource::XeFGInternal) {
        return apply_xefg_binding_request(swapchain, command_queue, xefg_p21_observe_only, runtime);
    }

    if (external_binding_matches(swapchain, command_queue, source, xefg_p21_observe_only)) {
        return true;
    }

    Microsoft::WRL::ComPtr<ID3D12Device4> device;
    if (FAILED(swapchain->GetDevice(IID_PPV_ARGS(&device)))) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGISwapChain3> old_keepalive;
    if (m_xefg_session.binding().active()) {
        old_keepalive = m_xefg_session.binding().swapchain();
    }
    if (m_xefg_session.binding().active() && g_framework != nullptr) {
        g_framework->on_reset();
    }
    m_present_hook.reset();
    m_swapchain_hook.reset();
    m_xefg_session.binding().clear();
    clear_native_reattach_policy();

    m_swap_chain = swapchain;
    m_command_queue = command_queue;
    m_device = device.Get();
    m_swapchain_source = source;
    m_xefg_session.set_render_boundary_logged(false);
    m_is_phase_1 = false;

    compatibility::d3d12::diagnostics::log_event("lifecycle", "instance_attach", "begin",
        "source=native swapchain=0x{:x} queue=0x{:x} device=0x{:x}",
        reinterpret_cast<uintptr_t>(swapchain), reinterpret_cast<uintptr_t>(command_queue), reinterpret_cast<uintptr_t>(m_device));
    m_swapchain_hook = std::make_unique<VtableHook>(Address{swapchain});
    m_swapchain_hook->hook_method(8, Address{reinterpret_cast<void*>(&D3D12Hook::present)});
    m_swapchain_hook->hook_method(22, Address{reinterpret_cast<void*>(&D3D12Hook::present1)});
    m_swapchain_hook->hook_method(13, Address{reinterpret_cast<void*>(&D3D12Hook::resize_buffers)});
    m_swapchain_hook->hook_method(14, Address{reinterpret_cast<void*>(&D3D12Hook::resize_target)});

    m_hooked = true;
    compatibility::d3d12::diagnostics::note_instance_attached(swapchain);
    clear_xefg_resize_transition_hold("external_bind");

    if (XeFGCompatibility::is_debug_log_enabled()) spdlog::info("[D3D12][ExternalBind] source = {}, swapchain = 0x{:x}, queue = 0x{:x}, device = 0x{:x}, Present[8].original = 0x{:x}, Present1[22].original = 0x{:x}, ResizeBuffers1[39].original = 0x{:x}",
        "native",
        reinterpret_cast<uintptr_t>(swapchain),
        reinterpret_cast<uintptr_t>(command_queue),
        reinterpret_cast<uintptr_t>(m_device),
        reinterpret_cast<uintptr_t>(m_swapchain_hook->get_method(8).ptr()),
        reinterpret_cast<uintptr_t>(m_swapchain_hook->get_method(22).ptr()),
        static_cast<uintptr_t>(0));

    return true;
}

bool D3D12Hook::apply_xefg_candidate(const XeFGBindingCandidate& candidate) {
    if (candidate.swapchain == nullptr || candidate.selected_queue == nullptr) {
        return false;
    }

    return apply_xefg_binding_request(
        candidate.swapchain.Get(),
        candidate.selected_queue.Get(),
        candidate.observe_only,
        candidate.runtime);
}

int64_t D3D12Hook::get_last_present_age_ms() const noexcept {
    const auto ticks = m_last_present_entry_ticks.load(std::memory_order_acquire);
    if (ticks == 0) {
        return -1;
    }

    const auto last = std::chrono::steady_clock::time_point{
        std::chrono::steady_clock::duration{ticks}};
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - last).count();
}

void D3D12Hook::log_hook_monitor_snapshot(std::string_view event) const {
    if (!XeFGCompatibility::is_debug_log_enabled()) {
        return;
    }
    const auto binding = m_xefg_session.binding().lifecycle_snapshot();
    const auto hook_target = m_swapchain_hook != nullptr ? m_swapchain_hook->get_instance().ptr() : nullptr;
    spdlog::info("[D3D12][HookMonitor] event = {}, is_hooked = {}, is_phase_1 = {}, inside_present = {}, active_swapchain = 0x{:x}, active_device = 0x{:x}, active_command_queue = 0x{:x}, semantic_swapchain = 0x{:x}, hook_target = 0x{:x}, aliases_match = {}, physical_target_match = {}, binding_generation = {}, runtime_slot = {}, runtime_context = 0x{:x}, present_entry_count = {}, xefg_module_loaded = {}, last_present_entry_age_ms = {}, detached_uncertain = {}, transition_depth = {}",
        event,
        m_hooked,
        m_is_phase_1,
        m_inside_present,
        reinterpret_cast<uintptr_t>(m_swap_chain),
        reinterpret_cast<uintptr_t>(m_device),
        reinterpret_cast<uintptr_t>(m_command_queue),
        reinterpret_cast<uintptr_t>(binding.swapchain),
        reinterpret_cast<uintptr_t>(hook_target),
        m_xefg_session.binding().aliases_match(m_swap_chain, m_command_queue, m_device),
        hook_target == binding.swapchain,
        binding.generation,
        binding.runtime.slot == XeFGBinding::kInvalidRuntimeSlot ? -1 : static_cast<int64_t>(binding.runtime.slot),
        reinterpret_cast<uintptr_t>(binding.runtime.context),
        m_present_entry_count.load(std::memory_order_relaxed),
        XeFGCompatibility::is_module_loaded(),
        get_last_present_age_ms(),
        m_xefg_session.detached_state().active,
        XeFGCompatibility::is_runtime_transition_active() ? 1 : 0);
}

void* D3D12Hook::Streamline::link_swapchain_to_cmd_queue(void* rcx, void* rdx, void* r8, void* r9) {
    if (g_inside_d3d12_hook) {
        spdlog::info("[Streamline] linkSwapchainToCmdQueue: {:x} (inside D3D12 hook)", (uintptr_t)_ReturnAddress());

        auto& hook = D3D12Hook::s_streamline.link_swapchain_to_cmd_queue_hook;
        return hook->get_original<decltype(link_swapchain_to_cmd_queue)>()(rcx, rdx, r8, r9);
    }

    while (g_framework == nullptr) {
        std::this_thread::yield();
    }

    std::scoped_lock _{g_framework->get_hook_monitor_mutex()};

    spdlog::info("[Streamline] linkSwapchainToCmdQueue: {:x}", (uintptr_t)_ReturnAddress());

    bool hook_was_nullptr = g_d3d12_hook == nullptr;

    if (g_d3d12_hook != nullptr) {
        g_framework->on_reset(); // Needed to prevent a crash due to resources hanging around
        g_d3d12_hook->unhook(); // Removes all vtable hooks
    }

    auto& hook = D3D12Hook::s_streamline.link_swapchain_to_cmd_queue_hook;
    const auto result = hook->get_original<decltype(link_swapchain_to_cmd_queue)>()(rcx, rdx, r8, r9);

    // Re-hooks present after the above function creates the swapchain
    // This allows the hook to immediately still function
    // rather than waiting on the hook monitor to notice the hook isn't working
    if (!hook_was_nullptr) {
        g_framework->hook_d3d12();
    }

    return result;
}

HRESULT WINAPI D3D12Hook::create_swapchain(IDXGIFactory4* factory, IUnknown* device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* p_fullscreen_desc, IDXGIOutput* p_restrict_to_output, IDXGISwapChain1** swap_chain) {
    auto create_swap_chain_fn = s_create_swapchain_hook->get_original<decltype(D3D12Hook::create_swapchain)*>();

    if (g_inside_d3d12_hook) {
        spdlog::info("create_swapchain (inside D3D12 hook)");
        return create_swap_chain_fn(factory, device, hwnd, desc, p_fullscreen_desc, p_restrict_to_output, swap_chain);
    }

    spdlog::info("create_swapchain called");

    while (g_framework == nullptr) {
        std::this_thread::yield();
    }

    auto do_not_hook = g_framework->acquire_do_not_hook_d3d();
    std::unique_lock lifecycle_lock{g_framework->get_hook_monitor_mutex()};

    auto* current_hook = g_d3d12_hook;
    const bool hook_was_nullptr = current_hook == nullptr;
    const auto previous_hook_generation = current_hook != nullptr
        ? current_hook->m_hook_lifecycle_generation
        : 0;
    const bool has_existing_ref_hook = current_hook != nullptr && g_framework->get_d3d12_hook() != nullptr;
    const bool active_xefg = current_hook != nullptr
        && current_hook->get_xefg_lifecycle_snapshot().active;
    const bool native_ref_hook_reset = has_existing_ref_hook
        && !active_xefg
        && current_hook->m_hooked
        && current_hook->m_swapchain_source == SwapchainSource::Native;
    const auto transition = compatibility::d3d12::begin_factory_transition(
        g_d3d12_factory_transition, has_existing_ref_hook, active_xefg, native_ref_hook_reset);
    const bool split_factory_transition = transition.split;
    if (split_factory_transition) {
        compatibility::d3d12::diagnostics::note_factory_transition(transition.sequence);
        spdlog::info("[D3D12][FactoryTransition] sequence = {}, stage = begin, split_reason = {}, existing_ref_hook = {}, active_xefg = {}, in_flight = {}, thread_id = {}",
            transition.sequence,
            compatibility::d3d12::factory_transition_split_reason_name(transition.reason),
            has_existing_ref_hook,
            active_xefg,
            transition.in_flight,
            GetCurrentThreadId());
    }

    if (current_hook != nullptr && has_existing_ref_hook) {
        if (split_factory_transition) {
            g_d3d12_factory_transition.rehook_required = true;
        }

        spdlog::info("[D3D12][HookLifecycle] action = unhook, reason = swapchain_reset_recreate");
        g_framework->on_reset(); // Needed to prevent a crash due to resources hanging around
        current_hook->unhook(); // Removes all vtable hooks
    }

    if (split_factory_transition) {
        spdlog::info("[D3D12][FactoryTransition] sequence = {}, stage = downstream_enter, split_reason = {}, monitor_released = true, in_flight = {}, thread_id = {}",
            transition.sequence,
            compatibility::d3d12::factory_transition_split_reason_name(transition.reason),
            g_d3d12_factory_transition.in_flight,
            GetCurrentThreadId());
        // This releases create_swapchain's recursive-mutex level; an outer caller may still own another level.
        lifecycle_lock.unlock();
    }

    const auto result = create_swap_chain_fn(factory, device, hwnd, desc, p_fullscreen_desc, p_restrict_to_output, swap_chain);

    if (split_factory_transition) {
        lifecycle_lock.lock();
        spdlog::info("[D3D12][FactoryTransition] sequence = {}, stage = downstream_return, split_reason = {}, result = 0x{:08x}, in_flight = {}, thread_id = {}",
            transition.sequence,
            compatibility::d3d12::factory_transition_split_reason_name(transition.reason),
            static_cast<uint32_t>(result),
            g_d3d12_factory_transition.in_flight,
            GetCurrentThreadId());
    }

    if (XeFGCompatibility::is_debug_log_enabled() && SUCCEEDED(result) && swap_chain != nullptr && *swap_chain != nullptr) {
        static std::atomic<uint64_t> candidate_sequence{0};
        const auto sequence = candidate_sequence.fetch_add(1, std::memory_order_relaxed) + 1;

        std::string type_name = "unknown";
        try {
            const auto type_info = utility::rtti::get_type_info(*swap_chain);
            if (type_info != nullptr && type_info->name() != nullptr) {
                type_name = type_info->name();
            }
        } catch (...) {
            type_name = "unknown";
        }

        spdlog::info("[D3D12][SwapchainCandidate] sequence = {}, swapchain = 0x{:x}, factory = 0x{:x}, device_or_queue_arg = 0x{:x}, hwnd = 0x{:x}, width = {}, height = {}, format = {} ({}), buffer_count = {}, swap_effect = {} ({}), flags = 0x{:x}, type_name = {}, xefg_module_loaded = {}",
            sequence,
            reinterpret_cast<uintptr_t>(*swap_chain),
            reinterpret_cast<uintptr_t>(factory),
            reinterpret_cast<uintptr_t>(device),
            reinterpret_cast<uintptr_t>(hwnd),
            desc != nullptr ? desc->Width : 0,
            desc != nullptr ? desc->Height : 0,
            desc != nullptr ? desc->Format : DXGI_FORMAT_UNKNOWN,
            desc != nullptr ? format_name(desc->Format) : "unknown",
            desc != nullptr ? desc->BufferCount : 0,
            desc != nullptr ? desc->SwapEffect : DXGI_SWAP_EFFECT_DISCARD,
            desc != nullptr ? swap_effect_name(desc->SwapEffect) : "unknown",
            desc != nullptr ? desc->Flags : 0,
            type_name,
            XeFGCompatibility::is_module_loaded());

        if (const auto snapshot = snapshot_swapchain(*swap_chain)) {
            log_swapchain_vtable("[D3D12][SwapchainCandidate]", *snapshot);
        } else {
            spdlog::info("[D3D12][SwapchainCandidate] swapchain interface = unavailable");
        }

        if (type_name.find("interposer::DXGISwapChain") != std::string::npos) {
            spdlog::info("[D3D12][SwapchainCandidate] classification = streamline_interposer");
        } else if (type_name.find("FrameInterpolationSwapChain") != std::string::npos) {
            spdlog::info("[D3D12][SwapchainCandidate] classification = frame_interpolation_swapchain");
        } else {
            spdlog::info("[D3D12][SwapchainCandidate] classification = unclassified");
        }
    }

    if (split_factory_transition) {
        const auto completion = compatibility::d3d12::complete_factory_transition(g_d3d12_factory_transition);
        if (!completion.valid) {
            spdlog::error("[D3D12][FactoryTransition] sequence = {}, stage = invalid_exit, split_reason = {}, reason = in_flight_underflow, thread_id = {}",
                transition.sequence,
                compatibility::d3d12::factory_transition_split_reason_name(transition.reason),
                GetCurrentThreadId());
        } else if (completion.request_rehook) {
            bool hook_result{};
            if (g_d3d12_hook == nullptr && g_framework->get_d3d12_hook() != nullptr) {
                hook_result = g_framework->hook_d3d12();
                spdlog::info("[D3D12][FactoryTransition] sequence = {}, stage = rehook, split_reason = {}, result = {}, thread_id = {}",
                    transition.sequence,
                    compatibility::d3d12::factory_transition_split_reason_name(transition.reason),
                    hook_result,
                    GetCurrentThreadId());
            } else {
                const auto skip_reason = g_d3d12_hook != nullptr
                    ? "current_hook_already_present"
                    : "framework_hook_unavailable";
                spdlog::info("[D3D12][FactoryTransition] sequence = {}, stage = rehook_skipped, split_reason = {}, reason = {}, thread_id = {}",
                    transition.sequence,
                    compatibility::d3d12::factory_transition_split_reason_name(transition.reason),
                    skip_reason,
                    GetCurrentThreadId());
            }

            if (completion.native_reattach_required) {
                auto* const rehooked = g_d3d12_hook;
                if (SUCCEEDED(result)
                    && hook_result
                    && rehooked != nullptr
                    && rehooked->m_hooked
                    && rehooked->m_hook_lifecycle_generation != previous_hook_generation
                    && rehooked->m_is_phase_1
                    && rehooked->m_swapchain_source == SwapchainSource::Native
                    && rehooked->m_present_hook != nullptr) {
                    rehooked->m_pending_native_reattach = true;
                    rehooked->m_native_reattach_factory_sequence = g_d3d12_factory_transition.sequence;
                    rehooked->m_native_reattach_attempt_count = 0;
                    rehooked->m_native_reattach_test_logged = false;
                    spdlog::info("[D3D12][NativeReattach] stage = armed, factory_sequence = {}, hook_generation = {}, hook = 0x{:x}, thread_id = {}",
                        rehooked->m_native_reattach_factory_sequence,
                        rehooked->m_hook_lifecycle_generation,
                        reinterpret_cast<uintptr_t>(rehooked),
                        GetCurrentThreadId());
                } else {
                    const auto reason = FAILED(result) ? "factory_failed"
                        : !hook_result ? "rehook_failed_or_skipped"
                        : rehooked == nullptr ? "rehook_missing"
                        : rehooked->m_hook_lifecycle_generation == previous_hook_generation ? "hook_lifecycle_not_replaced"
                        : rehooked->m_swapchain_source != SwapchainSource::Native ? "native_binding_not_active"
                        : !rehooked->m_is_phase_1 || rehooked->m_present_hook == nullptr ? "phase1_discovery_not_ready"
                        : "hook_not_active";
                    spdlog::info("[D3D12][NativeReattach] stage = not_armed, factory_sequence = {}, reason = {}, factory_result = 0x{:08x}, rehook_result = {}, thread_id = {}",
                        g_d3d12_factory_transition.sequence, reason, static_cast<uint32_t>(result), hook_result, GetCurrentThreadId());
                }
            }
        } else {
            spdlog::info("[D3D12][FactoryTransition] sequence = {}, stage = exit, split_reason = {}, in_flight = {}, rehook_required = false, thread_id = {}",
                transition.sequence,
                compatibility::d3d12::factory_transition_split_reason_name(transition.reason),
                completion.in_flight,
                GetCurrentThreadId());
        }
    } else if (!hook_was_nullptr) {
        // Preserve the legacy non-XeFG path.
        g_framework->hook_d3d12();
    }

    return result;
}

void D3D12Hook::hook_streamline(HMODULE dlssg_module) try {
    if (D3D12Hook::s_streamline.setup) {
        return;
    }

    std::scoped_lock _{D3D12Hook::s_streamline.hook_mutex};

    if (D3D12Hook::s_streamline.setup) {
        return;
    }

    spdlog::info("[Streamline] Hooking Streamline");

    if (dlssg_module == nullptr) {
        dlssg_module = GetModuleHandleW(L"sl.dlss_g.dll");
    }

    if (dlssg_module == nullptr) {
        spdlog::error("[Streamline] Failed to get sl.dlss_g.dll module handle");
        return;
    }

    const auto str = utility::scan_string(dlssg_module, "linkSwapchainToCmdQueue");

    if (!str) {
        spdlog::error("[Streamline] Failed to find linkSwapchainToCmdQueue");
        return;
    }

    const auto str_ref = utility::scan_displacement_reference(dlssg_module, *str);

    if (!str_ref) {
        spdlog::error("[Streamline] Failed to find linkSwapchainToCmdQueue reference");
        return;
    }

    const auto fn = utility::find_function_start_with_call(*str_ref);

    if (!fn) {
        spdlog::error("[Streamline] Failed to find linkSwapchainToCmdQueue function");
        return;
    }

    D3D12Hook::s_streamline.link_swapchain_to_cmd_queue_hook = std::make_unique<FunctionHook>(*fn, (uintptr_t)&Streamline::link_swapchain_to_cmd_queue);

    if (D3D12Hook::s_streamline.link_swapchain_to_cmd_queue_hook->create()) {
        spdlog::info("[Streamline] Hooked linkSwapchainToCmdQueue");
    } else {
        spdlog::error("[Streamline] Failed to hook linkSwapchainToCmdQueue");
    }

    D3D12Hook::s_streamline.setup = true;
} catch(...) {
    spdlog::error("[Streamline] Failed to hook Streamline");
}

bool D3D12Hook::hook() {
    m_hook_lifecycle_generation = g_d3d12_hook_lifecycle_generation.fetch_add(1, std::memory_order_relaxed) + 1;
    clear_native_reattach_policy();
    spdlog::info("Hooking D3D12");
    spdlog::info("[D3D12][HookLifecycle] action = hook, reason = initial_or_reinitialize, hook_generation = {}", m_hook_lifecycle_generation);

    XeFGCompatibility::install_already_loaded_runtimes();

    g_d3d12_hook = this;
    g_inside_d3d12_hook = true;

    utility::ScopeGuard guard{[]() {
        g_inside_d3d12_hook = false;
    }};

    if (XeFGCandidateHandoff::consume_pending(*this)) {
        spdlog::info("Hooked DirectX 12 through pending XeFG binding");
        return true;
    }

    if (s_command_queue_offset != 0 && s_swapchain_vtable != nullptr && s_factory_vtable != nullptr) {
        spdlog::info("Reinitializing D3D12Hook via known pointers");

        try {
            hook_impl();
        } catch (const std::exception& e) {
            spdlog::error("Failed to initialize hooks: {}", e.what());
            m_hooked = false;
        }

        return m_hooked;
    }

    IDXGISwapChain1* swap_chain1{ nullptr };
    IDXGISwapChain3* swap_chain{ nullptr };
    ID3D12Device* device{ nullptr };

    D3D_FEATURE_LEVEL feature_level = D3D_FEATURE_LEVEL_11_0;
    DXGI_SWAP_CHAIN_DESC1 swap_chain_desc1;

    ZeroMemory(&swap_chain_desc1, sizeof(swap_chain_desc1));

    swap_chain_desc1.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    swap_chain_desc1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swap_chain_desc1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    swap_chain_desc1.BufferCount = 2;
    swap_chain_desc1.SampleDesc.Count = 1;
    swap_chain_desc1.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    swap_chain_desc1.Width = 1;
    swap_chain_desc1.Height = 1;

    // Manually get D3D12CreateDevice export because the user may be running Windows 7
    const auto d3d12_module = LoadLibraryA("d3d12.dll");
    if (d3d12_module == nullptr) {
        spdlog::error("Failed to load d3d12.dll");
        return false;
    }

    auto d3d12_create_device = (decltype(D3D12CreateDevice)*)GetProcAddress(d3d12_module, "D3D12CreateDevice");
    if (d3d12_create_device == nullptr) {
        spdlog::error("Failed to get D3D12CreateDevice export");
        return false;
    }

    spdlog::info("Creating dummy device");

    // Get the original on-disk bytes of the D3D12CreateDevice export
    const auto original_bytes = utility::get_original_bytes(d3d12_create_device);

    // Temporarily unhook D3D12CreateDevice
    // it allows compatibility with ReShade and other overlays that hook it
    // this is just a dummy device anyways, we don't want the other overlays to be able to use it
    if (original_bytes) {
        spdlog::info("D3D12CreateDevice appears to be hooked, temporarily unhooking");

        std::vector<uint8_t> hooked_bytes(original_bytes->size());
        memcpy(hooked_bytes.data(), d3d12_create_device, original_bytes->size());

        ProtectionOverride protection_override{ d3d12_create_device, original_bytes->size(), PAGE_EXECUTE_READWRITE };
        memcpy(d3d12_create_device, original_bytes->data(), original_bytes->size());
        
        if (FAILED(d3d12_create_device(nullptr, feature_level, IID_PPV_ARGS(&device)))) {
            spdlog::error("Failed to create D3D12 Dummy device");
            memcpy(d3d12_create_device, hooked_bytes.data(), hooked_bytes.size());
            return false;
        }

        spdlog::info("Restoring hooked bytes for D3D12CreateDevice");
        memcpy(d3d12_create_device, hooked_bytes.data(), hooked_bytes.size());
    } else { // D3D12CreateDevice is not hooked
        if (FAILED(d3d12_create_device(nullptr, feature_level, IID_PPV_ARGS(&device)))) {
            spdlog::error("Failed to create D3D12 Dummy device");
            return false;
        }
    }

    spdlog::info("Dummy device: {:x}", (uintptr_t)device);

    // Manually get CreateDXGIFactory export because the user may be running Windows 7
    const auto dxgi_module = LoadLibraryA("dxgi.dll");
    if (dxgi_module == nullptr) {
        spdlog::error("Failed to load dxgi.dll");
        return false;
    }

    auto create_dxgi_factory = (decltype(CreateDXGIFactory)*)GetProcAddress(dxgi_module, "CreateDXGIFactory");

    if (create_dxgi_factory == nullptr) {
        spdlog::error("Failed to get CreateDXGIFactory export");
        return false;
    }

    spdlog::info("Creating dummy DXGI factory");

    IDXGIFactory4* factory{ nullptr };
    if (FAILED(create_dxgi_factory(IID_PPV_ARGS(&factory)))) {
        spdlog::error("Failed to create D3D12 Dummy DXGI Factory");
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queue_desc.Priority = 0;
    queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    queue_desc.NodeMask = 0;

    spdlog::info("Creating dummy command queue");

    ID3D12CommandQueue* command_queue{ nullptr };
    if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&command_queue)))) {
        spdlog::error("Failed to create D3D12 Dummy Command Queue");
        return false;
    }

    spdlog::info("Creating dummy swapchain");

    // used in CreateSwapChainForHwnd fallback
    HWND hwnd = 0;
    WNDCLASSEX wc{};

    auto init_dummy_window = [&]() {
        // fallback to CreateSwapChainForHwnd
        wc.cbSize = sizeof(WNDCLASSEX);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = DefWindowProc;
        wc.cbClsExtra = 0;
        wc.cbWndExtra = 0;
        wc.hInstance = GetModuleHandle(NULL);
        wc.hIcon = NULL;
        wc.hCursor = NULL;
        wc.hbrBackground = NULL;
        wc.lpszMenuName = NULL;
        wc.lpszClassName = TEXT("REFRAMEWORK_DX12_DUMMY");
        wc.hIconSm = NULL;

        ::RegisterClassEx(&wc);

        hwnd = ::CreateWindow(wc.lpszClassName, TEXT("REF DX Dummy Window"), WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, NULL, NULL, wc.hInstance, NULL);

        swap_chain_desc1.BufferCount = 3;
        swap_chain_desc1.Width = 0;
        swap_chain_desc1.Height = 0;
        swap_chain_desc1.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        swap_chain_desc1.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        swap_chain_desc1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        swap_chain_desc1.SampleDesc.Count = 1;
        swap_chain_desc1.SampleDesc.Quality = 0;
        swap_chain_desc1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        swap_chain_desc1.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
        swap_chain_desc1.Scaling = DXGI_SCALING_STRETCH;
        swap_chain_desc1.Stereo = FALSE;
    };

    std::vector<std::function<bool ()>> swapchain_attempts{
        // we call CreateSwapChainForComposition instead of CreateSwapChainForHwnd
        // because some overlays will have hooks on CreateSwapChainForHwnd
        // and all we're doing is creating a dummy swapchain
        // we don't want to screw up the overlay
        [&]() {
            return !FAILED(factory->CreateSwapChainForComposition(command_queue, &swap_chain_desc1, nullptr, &swap_chain1));
        },
        [&]() {
            init_dummy_window();

            return !FAILED(factory->CreateSwapChainForHwnd(command_queue, hwnd, &swap_chain_desc1, nullptr, nullptr, &swap_chain1));
        },
        [&]() {
            return !FAILED(factory->CreateSwapChainForHwnd(command_queue, GetDesktopWindow(), &swap_chain_desc1, nullptr, nullptr, &swap_chain1));
        },
    };

    bool any_succeed = false;

    for (auto i = 0; i < swapchain_attempts.size(); i++) {
        auto& attempt = swapchain_attempts[i];
        
        try {
            spdlog::info("Trying swapchain attempt {}", i);

            if (attempt()) {
                spdlog::info("Created dummy swapchain on attempt {}", i);
                any_succeed = true;
                break;
            }
        } catch (std::exception& e) {
            spdlog::error("Failed to create dummy swapchain on attempt {}: {}", i, e.what());
        } catch(...) {
            spdlog::error("Failed to create dummy swapchain on attempt {}: unknown exception", i);
        }

        spdlog::error("Attempt {} failed", i);
    }

    if (!any_succeed) {
        spdlog::error("Failed to create D3D12 Dummy Swap Chain");

        if (hwnd) {
            ::DestroyWindow(hwnd);
        }

        if (wc.lpszClassName != nullptr) {
            ::UnregisterClass(wc.lpszClassName, wc.hInstance);
        }

        return false;
    }

    spdlog::info("Querying dummy swapchain");

    if (FAILED(swap_chain1->QueryInterface(IID_PPV_ARGS(&swap_chain)))) {
        spdlog::error("Failed to retrieve D3D12 DXGI SwapChain");
        return false;
    }

    try {
        const auto ti = utility::rtti::get_type_info(swap_chain1);
        const auto swapchain_classname = ti != nullptr && ti->name() != nullptr ? std::string_view{ti->name()} : "unknown";
        const auto raw_name = ti != nullptr && ti->raw_name() != nullptr ? std::string_view{ti->raw_name()} : "unknown";

        spdlog::info("Swapchain type info: {}", swapchain_classname);
        spdlog::info("Swapchain raw type info: {}", raw_name);
        
        if (swapchain_classname.contains("interposer::DXGISwapChain")) { // DLSS3
            spdlog::info("Found Streamline (DLSSFG) swapchain during dummy initialization: {:x}", (uintptr_t)swap_chain1);
            m_using_frame_generation_swapchain = true;
        } else if (swapchain_classname.contains("FrameInterpolationSwapChain")) { // FSR3
            spdlog::info("Found FSR3 swapchain during dummy initialization: {:x}", (uintptr_t)swap_chain1);
            m_using_frame_generation_swapchain = true;
        }
    } catch (const std::exception& e) {
        spdlog::error("Failed to get type info: {}", e.what());
    } catch (...) {
        spdlog::error("Failed to get type info: unknown exception");
    }


    spdlog::info("Finding command queue offset");

    s_command_queue_offset = 0;

    // Find the command queue offset in the swapchain
    for (auto i = 0; i < 512 * sizeof(void*); i += sizeof(void*)) {
        const auto base = (uintptr_t)swap_chain1 + i;

        // reached the end
        if (IsBadReadPtr((void*)base, sizeof(void*))) {
            break;
        }

        auto data = *(ID3D12CommandQueue**)base;

        if (data == command_queue) {
            s_command_queue_offset = i;
            spdlog::info("Found command queue offset: {:x}", i);
            break;
        }
    }

    auto target_swapchain = swap_chain;

    // Scan throughout the swapchain for a valid pointer to scan through
    // this is usually only necessary for Proton
    if (s_command_queue_offset == 0) {
        bool should_break = false;

        for (auto base = 0; base < 512 * sizeof(void*); base += sizeof(void*)) {
            const auto pre_scan_base = (uintptr_t)swap_chain1 + base;

            // reached the end
            if (IsBadReadPtr((void*)pre_scan_base, sizeof(void*))) {
                break;
            }

            const auto scan_base = *(uintptr_t*)pre_scan_base;

            if (scan_base == 0 || IsBadReadPtr((void*)scan_base, sizeof(void*))) {
                continue;
            }

            for (auto i = 0; i < 512 * sizeof(void*); i += sizeof(void*)) {
                const auto pre_data = scan_base + i;

                if (IsBadReadPtr((void*)pre_data, sizeof(void*))) {
                    break;
                }

                auto data = *(ID3D12CommandQueue**)pre_data;

                if (data == command_queue) {
                    // If we hook Streamline's Swapchain, the menu fails to render correctly/flickers
                    // So we switch out the swapchain with the internal one owned by Streamline
                    // Side note: Even though we are scanning for Proton here,
                    // this doubles as an offset scanner for the real swapchain inside Streamline (or FSR3)
                    if (m_using_frame_generation_swapchain) {
                        target_swapchain = (IDXGISwapChain3*)scan_base;
                    }

                    if (!m_using_frame_generation_swapchain) {
                        m_using_proton_swapchain = true;
                    }

                    s_command_queue_offset = i;
                    s_proton_swapchain_offset = base;
                    should_break = true;

                    spdlog::info("Proton potentially detected");
                    spdlog::info("Found command queue offset: {:x}", i);
                    break;
                }
            }

            if (m_using_proton_swapchain || should_break) {
                break;
            }
        }
    }

    if (s_command_queue_offset == 0) {
        spdlog::error("Failed to find command queue offset");
        return false;
    }

    //utility::ThreadSuspender suspender{};

    try {
        s_swapchain_vtable = *(void***)target_swapchain;
        s_factory_vtable = *(void***)factory;

        log_discovery_snapshot(target_swapchain, s_swapchain_vtable, factory, s_factory_vtable, command_queue);

        hook_impl();
    } catch (const std::exception& e) {
        spdlog::error("Failed to initialize hooks: {}", e.what());
        m_hooked = false;
    }

    //suspender.resume();

    command_queue->Release();
    swap_chain1->Release();
    swap_chain->Release();
    device->Release();
    factory->Release();

    if (hwnd) {
        ::DestroyWindow(hwnd);
    }

    if (wc.lpszClassName != nullptr) {
        ::UnregisterClass(wc.lpszClassName, wc.hInstance);
    }

    return m_hooked;
}

void D3D12Hook::hook_impl() {
    spdlog::info("Initializing hooks");

    hook_streamline();

    m_present_hook.reset();
    m_swapchain_hook.reset();

    m_is_phase_1 = true;

    auto& present_fn = s_swapchain_vtable[8]; // Present
    m_present_hook = std::make_unique<PointerHook>(&present_fn, &D3D12Hook::present);

    const auto original_present = m_present_hook->get_original<decltype(D3D12Hook::present)*>();

    if (XeFGCompatibility::is_debug_log_enabled()) {
        spdlog::info("[D3D12][HookInstall] phase = phase1, slot = Present[8], target = 0x{:x}, target_owner = {}, destination = D3D12Hook::present",
            reinterpret_cast<uintptr_t>(original_present), describe_address(reinterpret_cast<void*>(original_present)));
    }

    if (s_create_swapchain_hook == nullptr) {
        auto& create_swapchain_fn = s_factory_vtable[15]; // CreateSwapChainForHwnd
        s_create_swapchain_hook = std::make_unique<PointerHook>(&create_swapchain_fn, &D3D12Hook::create_swapchain);
    }

    m_hooked = true;
}

bool D3D12Hook::unhook() {
    while (g_framework == nullptr) {
        std::this_thread::yield();
    }

    std::scoped_lock _{g_framework->get_hook_monitor_mutex()};

    // Invalidate before the early return so no XeFG transaction can retain a
    // hook object while hook-monitor recovery destroys or replaces it.
    if (g_d3d12_hook == this) {
        g_d3d12_hook = nullptr;
    }

    clear_xefg_resize_transition_hold("unhook");
    m_xefg_session.detached_state() = {};
    m_xefg_session.clear_monitor_state();
    clear_native_reattach_policy();

    if (!m_hooked && !m_xefg_session.binding().complete()) {
        return true;
    }

    if (m_hooked) {
        spdlog::info("Unhooking D3D12");
    }

    auto* owned_swapchain = m_xefg_session.binding().swapchain();
    Microsoft::WRL::ComPtr<IDXGISwapChain3> old_keepalive;
    if (m_xefg_session.binding().active()) {
        old_keepalive = owned_swapchain;
    }
    const auto* owned_queue = m_xefg_session.binding().queue();
    const auto* owned_device = m_xefg_session.binding().device();

    m_present_hook.reset();
    m_swapchain_hook.reset();

    if (m_swap_chain == owned_swapchain) {
        m_swap_chain = nullptr;
    }
    if (m_command_queue == owned_queue) {
        m_command_queue = nullptr;
    }
    if (m_device == owned_device) {
        m_device = nullptr;
    }

    m_xefg_session.binding().clear();

    m_hooked = false;
    m_is_phase_1 = true;

    return true;
}

thread_local int32_t g_present_depth = 0;

HRESULT WINAPI D3D12Hook::present(IDXGISwapChain3* swap_chain, uint64_t sync_interval, uint64_t flags, void* r9) {
    while (g_framework == nullptr) {
        std::this_thread::yield();
    }

    std::scoped_lock _{g_framework->get_hook_monitor_mutex()};
    compatibility::d3d12::diagnostics::PresentCall present_trace{swap_chain};
    compatibility::d3d12::diagnostics::Boundary present_boundary{"hook", "Present"};
    const auto return_with_trace = [&](HRESULT result, const char* path) {
        present_boundary.set_outcome("path={} HRESULT=0x{:08x}", path, static_cast<uint32_t>(result));
        return result;
    };

    using PresentFn = decltype(D3D12Hook::present)*;
    const auto forward_late = [&](const char* reason = nullptr) -> HRESULT {
        const auto target = resolve_late_swapchain_target<PresentFn>(swap_chain, 8, &D3D12Hook::present);
        if (target != nullptr) {
            log_late_callback("Present", swap_chain, 8,
                reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(target)),
                "forward_enter", reason);
            const auto result = target(swap_chain, sync_interval, flags, r9);
            log_late_callback("Present", swap_chain, 8,
                reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(target)),
                "forward_return", reason, result);
            return result;
        }

        log_late_callback("Present", swap_chain, 8, nullptr, "blocked", reason != nullptr ? reason : "no_safe_target", E_FAIL);
        return E_FAIL;
    };

    auto d3d12 = g_d3d12_hook;
    if (d3d12 == nullptr || swap_chain == nullptr) {
        return return_with_trace(forward_late(), "late_forward");
    }

    const bool different_xefg_instance = !d3d12->m_is_phase_1
        && d3d12->m_swapchain_source == SwapchainSource::XeFGInternal
        && (d3d12->m_swapchain_hook == nullptr
            || swap_chain != d3d12->m_swapchain_hook->get_instance());

    if ((d3d12->m_is_phase_1 && d3d12->m_present_hook == nullptr)
        || (!d3d12->m_is_phase_1 && d3d12->m_swapchain_hook == nullptr)
        || different_xefg_instance) {
        return return_with_trace(forward_late(different_xefg_instance ? "different_xefg_instance" : nullptr), "late_forward");
    }

    // XeFG Present and Present1 share the direct-binding lifecycle. Keep the
    // established native phase-1/instance path below unchanged.
    if (d3d12 != nullptr && !d3d12->m_is_phase_1 && d3d12->m_swapchain_source == SwapchainSource::XeFGInternal && d3d12->m_swapchain_hook != nullptr) {
        const auto present_fn = d3d12->m_swapchain_hook->get_method<PresentFn>(8);
        const auto result = present_common(swap_chain, "Present", reinterpret_cast<void*>(present_fn), [swap_chain, sync_interval, flags, r9, present_fn]() {
            return present_fn(swap_chain, sync_interval, flags, r9);
        }, false);
        return return_with_trace(result, "present_common");
    }

    decltype(D3D12Hook::present)* present_fn{nullptr};

    if (d3d12->m_is_phase_1) {
        present_fn = d3d12->m_present_hook->get_original<decltype(D3D12Hook::present)*>();
    } else {
        present_fn = d3d12->m_swapchain_hook->get_method<decltype(D3D12Hook::present)*>(8);
    }

    HWND swapchain_wnd{nullptr};
    swap_chain->GetHwnd(&swapchain_wnd);

    const auto present_entry_time = std::chrono::steady_clock::now();
    const auto present_call = d3d12->m_present_entry_count.fetch_add(1, std::memory_order_relaxed) + 1;
    d3d12->m_last_present_entry_ticks.store(
        present_entry_time.time_since_epoch().count(), std::memory_order_release);

    const auto xefg_loaded = XeFGCompatibility::is_module_loaded();
    const auto should_log_present = present_call <= 10
        || d3d12->m_last_logged_present_swapchain != swap_chain
        || d3d12->m_last_logged_present_target != reinterpret_cast<void*>(present_fn)
        || d3d12->m_last_logged_present_phase_1 != d3d12->m_is_phase_1
        || d3d12->m_last_logged_present_xefg != xefg_loaded;

    if (should_log_present && XeFGCompatibility::is_debug_log_enabled()) {
        void* present_vtable = nullptr;
        if (const auto snapshot = snapshot_swapchain_vtable(swap_chain)) {
            present_vtable = snapshot->vtable;
        }

        spdlog::info("[D3D12][PresentEntry] call = {}, phase = {}, swapchain = 0x{:x}, vtable = 0x{:x}, hwnd = 0x{:x}, tracked_swapchain = 0x{:x}, original_present = 0x{:x}, original_owner = {}, thread_id = {}, xefg_module_loaded = {}",
            present_call,
            d3d12->m_is_phase_1 ? "phase1" : "instance",
            reinterpret_cast<uintptr_t>(swap_chain),
            reinterpret_cast<uintptr_t>(present_vtable),
            reinterpret_cast<uintptr_t>(swapchain_wnd),
            reinterpret_cast<uintptr_t>(d3d12->m_swap_chain),
            reinterpret_cast<uintptr_t>(present_fn),
            describe_address(reinterpret_cast<void*>(present_fn)),
            GetCurrentThreadId(),
            xefg_loaded);

        d3d12->m_last_logged_present_swapchain = swap_chain;
        d3d12->m_last_logged_present_target = reinterpret_cast<void*>(present_fn);
        d3d12->m_last_logged_present_phase_1 = d3d12->m_is_phase_1;
        d3d12->m_last_logged_present_xefg = xefg_loaded;
    }

    if (d3d12->m_is_phase_1 && WindowFilter::get().is_filtered(swapchain_wnd)) {
        //present_fn = d3d12->m_present_hook->get_original<decltype(D3D12Hook::present)*>();
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_present", "skipped", "reason=filtered_swapchain");
        compatibility::d3d12::diagnostics::Boundary original_boundary{"present", "filtered_original_present"};
        original_boundary.set_outcome("call_in_progress");
        const auto result = present_fn(swap_chain, sync_interval, flags, r9);
        original_boundary.set_outcome("HRESULT=0x{:08x}", static_cast<uint32_t>(result));
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_post_present", "skipped", "reason=filtered_swapchain");
        return return_with_trace(result, "filtered_original");
    }

    if (!d3d12->m_is_phase_1 && swap_chain != d3d12->m_swapchain_hook->get_instance()) {
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_present", "skipped", "reason=untracked_swapchain");
        compatibility::d3d12::diagnostics::Boundary original_boundary{"present", "untracked_original_present"};
        original_boundary.set_outcome("call_in_progress");
        const auto result = present_fn(swap_chain, sync_interval, flags, r9);
        original_boundary.set_outcome("HRESULT=0x{:08x}", static_cast<uint32_t>(result));
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_post_present", "skipped", "reason=untracked_swapchain");
        return return_with_trace(result, "untracked_original");
    }

    const auto call_original_without_renderer = [&]() {
        ++g_present_depth;
        utility::ScopeGuard depth_guard{[]() { --g_present_depth; }};
        return present_fn(swap_chain, sync_interval, flags, r9);
    };

    if (d3d12->m_pending_native_reattach
        && d3d12->m_is_phase_1
        && d3d12->m_swapchain_source == SwapchainSource::Native) {
        auto* const pending_hook = d3d12;
        const auto hook_generation = d3d12->m_hook_lifecycle_generation;
        const auto factory_sequence = d3d12->m_native_reattach_factory_sequence;
        const auto log_passthrough_once = [&](const char* reason, HRESULT result, bool original_called) {
            auto* const current = g_d3d12_hook;
            if (current != pending_hook || current->m_hook_lifecycle_generation != hook_generation) {
                spdlog::info("[D3D12][NativeReattach] stage = lifecycle_replaced, factory_sequence = {}, hook_generation = {}, reason = {}, result = 0x{:08x}, thread_id = {}",
                    factory_sequence, hook_generation, reason, static_cast<uint32_t>(result), GetCurrentThreadId());
                return;
            }
            if (!current->m_native_reattach_test_logged) {
                spdlog::info("[D3D12][NativeReattach] stage = passthrough, factory_sequence = {}, hook_generation = {}, reason = {}, original = 0x{:x}, actual_swapchain = 0x{:x}, flags = 0x{:x}, original_called = {}, result = 0x{:08x}, thread_id = {}",
                    factory_sequence, hook_generation, reason,
                    reinterpret_cast<uintptr_t>(present_fn), reinterpret_cast<uintptr_t>(swap_chain),
                    flags, original_called, static_cast<uint32_t>(result), GetCurrentThreadId());
                current->m_native_reattach_test_logged = true;
            }
        };

        if (pending_hook->m_ignore_next_present) {
            pending_hook->m_ignore_next_present = false;
            if (g_framework != nullptr) {
                g_framework->note_present_activity();
            }
            log_passthrough_once("ignore_next_present", S_OK, false);
            return return_with_trace(S_OK, "native_reattach_ignored");
        }

        if (g_present_depth > 0) {
            if (g_present_depth > 1 || present_fn == &D3D12Hook::present) {
                if (g_framework != nullptr) {
                    g_framework->note_present_activity();
                }
                log_passthrough_once("recursive_short_circuit", S_OK, false);
                return return_with_trace(S_OK, "native_reattach_recursion_guard");
            }

            const auto result = call_original_without_renderer();
            if (g_framework != nullptr) {
                g_framework->note_present_activity();
            }
            log_passthrough_once("nested_present", result, true);
            return return_with_trace(result, "native_reattach_nested_original");
        }

        if ((flags & DXGI_PRESENT_TEST) != 0) {
            if (present_fn == &D3D12Hook::present) {
                log_passthrough_once("test_present_has_no_safe_original", E_FAIL, false);
                return return_with_trace(E_FAIL, "native_reattach_test_no_original");
            }
            const auto result = call_original_without_renderer();
            if (g_framework != nullptr) {
                g_framework->note_present_activity();
            }
            log_passthrough_once("present_test", result, true);
            return return_with_trace(result, "native_reattach_test_original");
        }

        if (present_fn == &D3D12Hook::present || pending_hook->m_present_hook == nullptr) {
            log_passthrough_once("no_safe_phase1_original", E_FAIL, false);
            return return_with_trace(forward_late("native_reattach_no_safe_original"), "native_reattach_no_safe_original");
        }

        const auto attempt = ++pending_hook->m_native_reattach_attempt_count;
        const bool log_attempt = attempt <= 3 || attempt % 64 == 0;
        const auto swapchain_snapshot = snapshot_swapchain_vtable(swap_chain);
        const auto global_present_slot_before = s_swapchain_vtable != nullptr ? s_swapchain_vtable[8] : nullptr;
        const auto remove_result = pending_hook->m_present_hook->remove();
        const auto global_present_slot_after = s_swapchain_vtable != nullptr ? s_swapchain_vtable[8] : nullptr;
        const bool global_hook_removed = s_swapchain_vtable == nullptr
            ? remove_result
            : global_present_slot_after != reinterpret_cast<void*>(&D3D12Hook::present);

        if (!global_hook_removed) {
            if (log_attempt) {
                spdlog::warn("[D3D12][NativeReattach] stage = global_hook_remove_failed, factory_sequence = {}, hook_generation = {}, attempt = {}, original = 0x{:x}, actual_swapchain = 0x{:x}, global_present_slot = 0x{:x}, remove_result = {}, thread_id = {}",
                    factory_sequence, hook_generation, attempt,
                    reinterpret_cast<uintptr_t>(present_fn), reinterpret_cast<uintptr_t>(swap_chain),
                    reinterpret_cast<uintptr_t>(global_present_slot_after), remove_result, GetCurrentThreadId());
                spdlog::info("[D3D12][NativeReattach] stage = hooked_fallback_original_enter, factory_sequence = {}, hook_generation = {}, attempt = {}, original = 0x{:x}, physical_swapchain = 0x{:x}, flags = 0x{:x}, original_called = true, thread_id = {}",
                    factory_sequence, hook_generation, attempt,
                    reinterpret_cast<uintptr_t>(present_fn), reinterpret_cast<uintptr_t>(swap_chain), flags, GetCurrentThreadId());
            }
            const auto result = call_original_without_renderer();
            if (g_framework != nullptr) {
                g_framework->note_present_activity();
            }
            if (log_attempt) {
                spdlog::info("[D3D12][NativeReattach] stage = hooked_fallback_original_return, factory_sequence = {}, hook_generation = {}, attempt = {}, result = 0x{:08x}, thread_id = {}",
                    factory_sequence, hook_generation, attempt, static_cast<uint32_t>(result), GetCurrentThreadId());
            }
            return return_with_trace(result, "native_reattach_remove_failed_original");
        }

        pending_hook->m_present_hook.reset();
        pending_hook->m_hooked = false;
        pending_hook->m_inside_present = true;
        utility::ScopeGuard inside_present_guard{[pending_hook, hook_generation]() {
            auto* const current = g_d3d12_hook;
            if (current == pending_hook && current->m_hook_lifecycle_generation == hook_generation) {
                current->m_inside_present = false;
            }
        }};

        const auto physical_vtable = swapchain_snapshot.has_value() ? swapchain_snapshot->vtable : nullptr;
        const auto physical_present_slot = swapchain_snapshot.has_value() ? swapchain_snapshot->present : nullptr;
        if (log_attempt) {
            spdlog::info("[D3D12][NativeReattach] stage = global_hook_removed, factory_sequence = {}, hook_generation = {}, attempt = {}, hook = 0x{:x}, global_vtable = 0x{:x}, global_present_before = 0x{:x}, global_present_after = 0x{:x}, remove_result = {}, physical_swapchain = 0x{:x}, physical_vtable = 0x{:x}, physical_present_slot = 0x{:x}, thread_id = {}",
                factory_sequence, hook_generation, attempt,
                reinterpret_cast<uintptr_t>(pending_hook), reinterpret_cast<uintptr_t>(s_swapchain_vtable),
                reinterpret_cast<uintptr_t>(global_present_slot_before), reinterpret_cast<uintptr_t>(global_present_slot_after), remove_result,
                reinterpret_cast<uintptr_t>(swap_chain), reinterpret_cast<uintptr_t>(physical_vtable),
                reinterpret_cast<uintptr_t>(physical_present_slot), GetCurrentThreadId());
            spdlog::info("[D3D12][NativeReattach] stage = unhooked_original_enter, factory_sequence = {}, hook_generation = {}, attempt = {}, original = 0x{:x}, physical_swapchain = 0x{:x}, flags = 0x{:x}, original_called = true, thread_id = {}",
                factory_sequence, hook_generation, attempt,
                reinterpret_cast<uintptr_t>(present_fn), reinterpret_cast<uintptr_t>(swap_chain), flags, GetCurrentThreadId());
        }

        HRESULT result{};
        try {
            result = call_original_without_renderer();
        } catch (...) {
            auto* const current = g_d3d12_hook;
            if (current == pending_hook && current->is_current_native_reattach(hook_generation, factory_sequence)) {
                if (!current->restore_native_phase1_present_hook("original_present_exception")) {
                    current->clear_native_reattach_policy();
                    current->unhook();
                }
            }
            throw;
        }

        if (g_framework != nullptr) {
            g_framework->note_present_activity();
        }
        if (log_attempt) {
            spdlog::info("[D3D12][NativeReattach] stage = unhooked_original_return, factory_sequence = {}, hook_generation = {}, attempt = {}, original = 0x{:x}, physical_swapchain = 0x{:x}, flags = 0x{:x}, original_called = true, result = 0x{:08x}, thread_id = {}",
                factory_sequence, hook_generation, attempt,
                reinterpret_cast<uintptr_t>(present_fn), reinterpret_cast<uintptr_t>(swap_chain), flags,
                static_cast<uint32_t>(result), GetCurrentThreadId());
        }

        auto* const current = g_d3d12_hook;
        const bool same_lifecycle = current == pending_hook
            && current->is_current_native_reattach(hook_generation, factory_sequence);
        if (!same_lifecycle) {
            spdlog::info("[D3D12][NativeReattach] stage = lifecycle_replaced, factory_sequence = {}, hook_generation = {}, attempt = {}, current_hook = 0x{:x}, result = 0x{:08x}, thread_id = {}",
                factory_sequence, hook_generation, attempt,
                reinterpret_cast<uintptr_t>(current), static_cast<uint32_t>(result), GetCurrentThreadId());
            return return_with_trace(result, "native_reattach_lifecycle_replaced");
        }

        current->m_inside_present = false;
        if (result == S_OK) {
            if (log_attempt) {
                spdlog::info("[D3D12][NativeReattach] stage = instance_attach_begin, factory_sequence = {}, hook_generation = {}, attempt = {}, original = 0x{:x}, physical_swapchain = 0x{:x}, flags = 0x{:x}, original_called = true, original_result = 0x{:08x}, thread_id = {}",
                    factory_sequence, hook_generation, attempt,
                    reinterpret_cast<uintptr_t>(present_fn), reinterpret_cast<uintptr_t>(swap_chain), flags,
                    static_cast<uint32_t>(result), GetCurrentThreadId());
            }

            const bool attached = current->attach_native_instance_hook(swap_chain, true);
            if (attached) {
                current->m_swap_chain = swap_chain;
                current->m_pending_native_reattach = false;
                current->m_native_reattach_resume_pending = true;
                const auto attached_snapshot = snapshot_swapchain_vtable(swap_chain);
                const auto instance_original = current->m_swapchain_hook->get_method<PresentFn>(8);
                const auto instance_present = attached_snapshot.has_value() ? attached_snapshot->present : nullptr;
                spdlog::info("[D3D12][NativeReattach] stage = instance_attach_end, result = success, factory_sequence = {}, hook_generation = {}, attempt = {}, original = 0x{:x}, physical_swapchain = 0x{:x}, flags = 0x{:x}, original_called = true, original_result = 0x{:08x}, vtable = 0x{:x}, Present[8].current = 0x{:x}, Present[8].original = 0x{:x}, Present1[22].original = 0x{:x}, thread_id = {}",
                    factory_sequence, hook_generation, attempt,
                    reinterpret_cast<uintptr_t>(present_fn), reinterpret_cast<uintptr_t>(swap_chain), flags,
                    static_cast<uint32_t>(result),
                    reinterpret_cast<uintptr_t>(attached_snapshot.has_value() ? attached_snapshot->vtable : nullptr),
                    reinterpret_cast<uintptr_t>(instance_present), reinterpret_cast<uintptr_t>(instance_original),
                    reinterpret_cast<uintptr_t>(current->m_swapchain_hook->get_method<decltype(D3D12Hook::present1)*>(22)),
                    GetCurrentThreadId());
                spdlog::info("[D3D12][NativeReattach] stage = next_renderer_callback_pending, factory_sequence = {}, hook_generation = {}, swapchain = 0x{:x}",
                    factory_sequence, hook_generation, reinterpret_cast<uintptr_t>(swap_chain));
                return return_with_trace(result, "native_reattach_instance_attached");
            }

            current->m_is_phase_1 = true;
            current->m_hooked = false;
            if (!current->restore_native_phase1_present_hook("instance_attach_failed")) {
                current->clear_native_reattach_policy();
                current->unhook();
            }
            return return_with_trace(result, "native_reattach_instance_attach_failed");
        }

        if (!current->restore_native_phase1_present_hook("original_present_not_s_ok")) {
            current->clear_native_reattach_policy();
            current->unhook();
        }
        return return_with_trace(result, "native_reattach_discovery_restored");
    }

    if (d3d12->m_is_phase_1) {
        d3d12->attach_native_instance_hook(swap_chain, false);

        present_fn = d3d12->m_swapchain_hook->get_method<decltype(D3D12Hook::present)*>(8);
    }

    d3d12->m_inside_present = true;
    d3d12->m_swap_chain = swap_chain;

    compatibility::d3d12::diagnostics::log_bounded_event("present", "selected_original_target", "selected",
        "kind=Present original=0x{:x} actual_swapchain=0x{:x} tracked_swapchain=0x{:x}",
        reinterpret_cast<uintptr_t>(present_fn), reinterpret_cast<uintptr_t>(swap_chain),
        reinterpret_cast<uintptr_t>(d3d12->m_swapchain_hook != nullptr ? d3d12->m_swapchain_hook->get_instance().ptr() : nullptr));

    HRESULT device_acquire_result{};
    {
        Microsoft::WRL::ComPtr<ID3D12Device4> temp_device{};
        device_acquire_result = swap_chain->GetDevice(IID_PPV_ARGS(&temp_device));
        d3d12->m_device = temp_device.Get();
    }

    if (d3d12->m_swapchain_source != SwapchainSource::XeFGInternal) {
        if (d3d12->m_using_proton_swapchain) {
            const auto real_swapchain = *(uintptr_t*)((uintptr_t)swap_chain + d3d12->s_proton_swapchain_offset);
            d3d12->m_command_queue = *(ID3D12CommandQueue**)(real_swapchain + d3d12->s_command_queue_offset);
        } else {
            d3d12->m_command_queue = *(ID3D12CommandQueue**)((uintptr_t)swap_chain + d3d12->s_command_queue_offset);
        }
    }

    compatibility::d3d12::diagnostics::log_bounded_event("present", "context", "acquired",
        "kind=Present original=0x{:x} actual_swapchain=0x{:x} tracked_swapchain=0x{:x} device=0x{:x} queue=0x{:x} get_device_result=0x{:08x}",
        reinterpret_cast<uintptr_t>(present_fn), reinterpret_cast<uintptr_t>(swap_chain),
        reinterpret_cast<uintptr_t>(d3d12->m_swapchain_hook != nullptr ? d3d12->m_swapchain_hook->get_instance().ptr() : nullptr),
        reinterpret_cast<uintptr_t>(d3d12->m_device), reinterpret_cast<uintptr_t>(d3d12->m_command_queue),
        static_cast<uint32_t>(device_acquire_result));

    if (d3d12->m_swapchain_0 == nullptr) {
        d3d12->m_swapchain_0 = swap_chain;
    } else if (d3d12->m_swapchain_1 == nullptr && swap_chain != d3d12->m_swapchain_0) {
        d3d12->m_swapchain_1 = swap_chain;
    }
    
    // Restore the original bytes
    // if an infinite loop occurs, this will prevent the game from crashing
    // while keeping our hook intact
    if (g_present_depth > 0) {
        auto original_bytes = utility::get_original_bytes(Address{present_fn});

        if (original_bytes) {
            ProtectionOverride protection_override{present_fn, original_bytes->size(), PAGE_EXECUTE_READWRITE};

            memcpy(present_fn, original_bytes->data(), original_bytes->size());

            spdlog::info("Present fixed");
        }

        if ((uintptr_t)present_fn != (uintptr_t)D3D12Hook::present && g_present_depth == 1) {
            spdlog::info("Attempting to call real present function");

            ++g_present_depth;
            compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_present", "skipped", "reason=nested_present");
            compatibility::d3d12::diagnostics::Boundary original_boundary{"present", "nested_original_present"};
            original_boundary.set_outcome("call_in_progress");
            const auto result = present_fn(swap_chain, sync_interval, flags, r9);
            original_boundary.set_outcome("HRESULT=0x{:08x}", static_cast<uint32_t>(result));
            --g_present_depth;

            if (result != S_OK) {
                spdlog::error("Present failed: {:x}", result);
            }

            compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_post_present", "skipped", "reason=nested_present");
            return return_with_trace(result, "nested_original");
        }

        spdlog::info("Just returning S_OK");
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_present", "skipped", "reason=recursion_guard");
        compatibility::d3d12::diagnostics::log_bounded_event("present", "original_present", "skipped", "reason=recursion_guard");
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_post_present", "skipped", "reason=recursion_guard");
        return return_with_trace(S_OK, "recursion_guard");
    }

    const bool native_reattach_resume_callback = d3d12->m_native_reattach_resume_pending
        && d3d12->m_swapchain_source == SwapchainSource::Native;
    if (native_reattach_resume_callback) {
        spdlog::info("[D3D12][NativeReattach] stage = next_renderer_callback_enter, factory_sequence = {}, hook_generation = {}, kind = Present, swapchain = 0x{:x}, thread_id = {}",
            d3d12->m_native_reattach_factory_sequence, d3d12->m_hook_lifecycle_generation,
            reinterpret_cast<uintptr_t>(swap_chain), GetCurrentThreadId());
    }

    if (d3d12->m_on_present) {
        compatibility::d3d12::diagnostics::Boundary callback_boundary{"present", "m_on_present"};
        callback_boundary.set_outcome("callback_in_progress");
        d3d12->m_on_present(*d3d12);
        callback_boundary.set_outcome("callback_returned");
        if (native_reattach_resume_callback) {
            d3d12->m_native_reattach_resume_pending = false;
            spdlog::info("[D3D12][NativeReattach] stage = next_renderer_callback_return, factory_sequence = {}, hook_generation = {}, kind = Present, swapchain = 0x{:x}, thread_id = {}",
                d3d12->m_native_reattach_factory_sequence, d3d12->m_hook_lifecycle_generation,
                reinterpret_cast<uintptr_t>(swap_chain), GetCurrentThreadId());
        }
    } else {
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_present", "skipped", "reason=no_callback");
    }

    ++g_present_depth;

    auto result = S_OK;
    
    if (!d3d12->m_ignore_next_present) {
        compatibility::d3d12::diagnostics::Boundary original_boundary{"present", "original_present", false,
            "target=0x{:x}", reinterpret_cast<uintptr_t>(present_fn)};
        original_boundary.set_outcome("call_in_progress");
        result = present_fn(swap_chain, sync_interval, flags, r9);
        original_boundary.set_outcome("HRESULT=0x{:08x}", static_cast<uint32_t>(result));

        if (result != S_OK) {
            spdlog::error("Present failed: {:x}", result);
        }
    } else {
        d3d12->m_ignore_next_present = false;
        compatibility::d3d12::diagnostics::log_bounded_event("present", "original_present", "skipped", "reason=ignore_next_present");
    }

    --g_present_depth;

    if (d3d12->m_on_post_present) {
        compatibility::d3d12::diagnostics::Boundary post_boundary{"present", "m_on_post_present"};
        post_boundary.set_outcome("callback_in_progress");
        d3d12->m_on_post_present(*d3d12);
        post_boundary.set_outcome("callback_returned");
    } else {
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_post_present", "skipped", "reason=no_callback");
    }

    d3d12->m_inside_present = false;

    present_boundary.set_outcome("path=renderer_and_original HRESULT=0x{:08x}", static_cast<uint32_t>(result));
    
    return result;
}

HRESULT D3D12Hook::present_common(IDXGISwapChain3* swap_chain, const char* kind, void* original_present, std::function<HRESULT()> original_call, bool allow_phase_transition) {
    while (g_framework == nullptr) {
        std::this_thread::yield();
    }

    std::scoped_lock _{g_framework->get_hook_monitor_mutex()};
    compatibility::d3d12::diagnostics::Boundary common_boundary{"present", "present_common", false,
        "kind={} original=0x{:x} actual_swapchain=0x{:x}", kind,
        reinterpret_cast<uintptr_t>(original_present), reinterpret_cast<uintptr_t>(swap_chain)};
    auto d3d12 = g_d3d12_hook;
    if (d3d12 == nullptr || swap_chain == nullptr || !original_call) {
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_present", "skipped", "reason=invalid_input");
        compatibility::d3d12::diagnostics::log_bounded_event("present", "original_present", "skipped", "reason=invalid_input");
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_post_present", "skipped", "reason=invalid_input");
        common_boundary.set_outcome("HRESULT=0x{:08x} reason=invalid_input", static_cast<uint32_t>(E_FAIL));
        return E_FAIL;
    }

    if (allow_phase_transition && d3d12->m_is_phase_1) {
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_present", "skipped", "reason=phase_transition_policy");
        compatibility::d3d12::diagnostics::log_bounded_event("present", "original_present", "skipped", "reason=phase_transition_policy");
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_post_present", "skipped", "reason=phase_transition_policy");
        common_boundary.set_outcome("HRESULT=0x{:08x} reason=phase_transition_policy", static_cast<uint32_t>(E_FAIL));
        return E_FAIL;
    }

    if (!d3d12->m_is_phase_1 && (d3d12->m_swapchain_hook == nullptr || swap_chain != d3d12->m_swapchain_hook->get_instance())) {
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_present", "skipped", "reason=untracked_swapchain");
        compatibility::d3d12::diagnostics::Boundary original_boundary{"present", "untracked_original_present", false,
            "kind={} target=0x{:x}", kind, reinterpret_cast<uintptr_t>(original_present)};
        original_boundary.set_outcome("call_in_progress");
        const auto result = original_call();
        original_boundary.set_outcome("HRESULT=0x{:08x}", static_cast<uint32_t>(result));
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_post_present", "skipped", "reason=untracked_swapchain");
        common_boundary.set_outcome("untracked_original_HRESULT=0x{:08x}", static_cast<uint32_t>(result));
        return result;
    }

    HWND swapchain_wnd{nullptr};
    swap_chain->GetHwnd(&swapchain_wnd);
    const auto present_entry_time = std::chrono::steady_clock::now();
    const auto present_call = d3d12->m_present_entry_count.fetch_add(1, std::memory_order_relaxed) + 1;
    d3d12->m_last_present_entry_ticks.store(
        present_entry_time.time_since_epoch().count(), std::memory_order_release);

    const auto should_log_present = present_call <= 10
        || d3d12->m_last_logged_present_swapchain != swap_chain
        || d3d12->m_last_logged_present_target != original_present
        || d3d12->m_last_logged_present_phase_1 != d3d12->m_is_phase_1;

    if (should_log_present && XeFGCompatibility::is_debug_log_enabled()) {
        void* present_vtable = nullptr;
        if (const auto snapshot = snapshot_swapchain(swap_chain)) {
            present_vtable = snapshot->vtable;
        }

        spdlog::info("[D3D12][PresentEntry] call = {}, kind = {}, source = {}, phase = instance, swapchain = 0x{:x}, vtable = 0x{:x}, hwnd = 0x{:x}, tracked_swapchain = 0x{:x}, original_present = 0x{:x}, original_owner = {}, thread_id = {}",
            present_call,
            kind,
            d3d12->m_swapchain_source == SwapchainSource::XeFGInternal ? "xefg_internal" : "native",
            reinterpret_cast<uintptr_t>(swap_chain),
            reinterpret_cast<uintptr_t>(present_vtable),
            reinterpret_cast<uintptr_t>(swapchain_wnd),
            reinterpret_cast<uintptr_t>(d3d12->m_swap_chain),
            reinterpret_cast<uintptr_t>(original_present),
            describe_address(original_present),
            GetCurrentThreadId());

        d3d12->m_last_logged_present_swapchain = swap_chain;
        d3d12->m_last_logged_present_target = original_present;
        d3d12->m_last_logged_present_phase_1 = d3d12->m_is_phase_1;
    }

    d3d12->m_inside_present = true;
    d3d12->m_swap_chain = swap_chain;
    Microsoft::WRL::ComPtr<ID3D12Device4> temp_device{};
    const auto device_result = swap_chain->GetDevice(IID_PPV_ARGS(&temp_device));
    if (SUCCEEDED(device_result)) {
        d3d12->m_device = temp_device.Get();
    }

    if (d3d12->m_swapchain_source != SwapchainSource::XeFGInternal) {
        if (d3d12->m_using_proton_swapchain) {
            const auto real_swapchain = *(uintptr_t*)((uintptr_t)swap_chain + d3d12->s_proton_swapchain_offset);
            d3d12->m_command_queue = *(ID3D12CommandQueue**)(real_swapchain + d3d12->s_command_queue_offset);
        } else {
            d3d12->m_command_queue = *(ID3D12CommandQueue**)((uintptr_t)swap_chain + d3d12->s_command_queue_offset);
        }
    }

    compatibility::d3d12::diagnostics::log_bounded_event("present", "context", "acquired",
        "kind={} original=0x{:x} actual_swapchain=0x{:x} tracked_swapchain=0x{:x} device=0x{:x} queue=0x{:x} get_device_result=0x{:08x}",
        kind,
        reinterpret_cast<uintptr_t>(original_present),
        reinterpret_cast<uintptr_t>(swap_chain),
        reinterpret_cast<uintptr_t>(d3d12->m_swapchain_hook != nullptr ? d3d12->m_swapchain_hook->get_instance().ptr() : nullptr),
        reinterpret_cast<uintptr_t>(d3d12->m_device),
        reinterpret_cast<uintptr_t>(d3d12->m_command_queue),
        static_cast<uint32_t>(device_result));

    if (g_present_depth > 0) {
        ++g_present_depth;
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_present", "skipped", "reason=nested_present");
        compatibility::d3d12::diagnostics::Boundary original_boundary{"present", "nested_original_present", false,
            "kind={} target=0x{:x}", kind, reinterpret_cast<uintptr_t>(original_present)};
        original_boundary.set_outcome("call_in_progress");
        const auto result = original_call();
        original_boundary.set_outcome("HRESULT=0x{:08x}", static_cast<uint32_t>(result));
        --g_present_depth;
        if (g_framework != nullptr && d3d12->is_xefg_source()) {
            g_framework->note_present_activity();
        }
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_post_present", "skipped", "reason=nested_present");
        d3d12->m_inside_present = false;
        common_boundary.set_outcome("nested_original_HRESULT=0x{:08x}", static_cast<uint32_t>(result));
        return result;
    }

    const auto xefg_present = d3d12->m_xefg_session.evaluate_present_policy(
        d3d12->is_xefg_source(),
        static_cast<bool>(d3d12->m_on_present));
    const auto post_resize = d3d12->m_xefg_session.consume_post_resize_present(
        xefg_present,
        XeFGCompatibility::is_debug_log_enabled());
    d3d12->log_xefg_post_resize_present(post_resize, swap_chain, kind, original_present);

    if (xefg_present.log_first_render_boundary) {
        if (XeFGCompatibility::is_debug_log_enabled()) spdlog::info("[XeFG][P2.1Probe] render_callback = enter, present_call = {}", present_call);
    }

    if (xefg_present.resize_hold_active) {
        const auto suppressed_present = d3d12->m_xefg_session.note_suppressed_present(xefg_present);
        if (suppressed_present <= 3) {
            if (XeFGCompatibility::is_debug_log_enabled()) spdlog::info(
                "[XeFG][ResizeHold] action = suppress_present, trigger_event_id = {}, "
                "suppressed_present = {}, kind = {}, present_call = {}",
                xefg_present.hold_trigger_event_id,
                suppressed_present,
                kind,
                present_call);
        }
    }

    const bool native_reattach_resume_callback = d3d12->m_native_reattach_resume_pending
        && d3d12->m_swapchain_source == SwapchainSource::Native;
    if (!xefg_present.suppress_render_callbacks && d3d12->m_on_present) {
        if (post_resize.capture_renderer_snapshots && g_framework != nullptr) {
            g_framework->log_d3d12_resize_snapshot("present_pre_render_callback", xefg_present.resize_event_id);
        }
        if (native_reattach_resume_callback) {
            spdlog::info("[D3D12][NativeReattach] stage = next_renderer_callback_enter, factory_sequence = {}, hook_generation = {}, kind = {}, swapchain = 0x{:x}, thread_id = {}",
                d3d12->m_native_reattach_factory_sequence, d3d12->m_hook_lifecycle_generation,
                kind, reinterpret_cast<uintptr_t>(swap_chain), GetCurrentThreadId());
        }
        compatibility::d3d12::diagnostics::Boundary callback_boundary{"present", "m_on_present", false,
            "kind={} renderer_callback_skipped=false", kind};
        callback_boundary.set_outcome("callback_in_progress");
        d3d12->m_on_present(*d3d12);
        callback_boundary.set_outcome("callback_returned");
        if (native_reattach_resume_callback) {
            d3d12->m_native_reattach_resume_pending = false;
            spdlog::info("[D3D12][NativeReattach] stage = next_renderer_callback_return, factory_sequence = {}, hook_generation = {}, kind = {}, swapchain = 0x{:x}, thread_id = {}",
                d3d12->m_native_reattach_factory_sequence, d3d12->m_hook_lifecycle_generation,
                kind, reinterpret_cast<uintptr_t>(swap_chain), GetCurrentThreadId());
        }

        if (post_resize.capture_renderer_snapshots && g_framework != nullptr) {
            g_framework->log_d3d12_resize_snapshot("present_post_render_callback", xefg_present.resize_event_id);
        }

        if (xefg_present.log_first_render_boundary) {
            if (XeFGCompatibility::is_debug_log_enabled()) spdlog::info("[XeFG][P2.1Probe] render_callback = returned, present_call = {}", present_call);
            d3d12->m_xefg_session.mark_render_boundary_logged(xefg_present);
        }
    } else {
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_present", "skipped",
            "kind={} reason={}", kind, xefg_present.suppress_render_callbacks ? "xefg_policy" : "no_callback");
    }

    ++g_present_depth;
    HRESULT result = S_OK;
    if (!d3d12->m_ignore_next_present) {
        compatibility::d3d12::diagnostics::Boundary original_boundary{"present", "original_present", false,
            "kind={} target=0x{:x}", kind, reinterpret_cast<uintptr_t>(original_present)};
        original_boundary.set_outcome("call_in_progress");
        result = original_call();
        original_boundary.set_outcome("HRESULT=0x{:08x}", static_cast<uint32_t>(result));
        if (result != S_OK) {
            spdlog::error("{} failed: {:x}", kind, result);
        }
    } else {
        d3d12->m_ignore_next_present = false;
        compatibility::d3d12::diagnostics::log_bounded_event("present", "original_present", "skipped",
            "kind={} reason=ignore_next_present", kind);
    }
    --g_present_depth;

    if (d3d12->m_swapchain_source == SwapchainSource::XeFGInternal && result == DXGI_ERROR_DEVICE_REMOVED) {
        const auto device_removed_reason = d3d12->m_device != nullptr ? d3d12->m_device->GetDeviceRemovedReason() : E_FAIL;
        spdlog::error("[XeFG][P2.1Probe] present_result = 0x{:08x}, device_removed_reason = 0x{:08x}",
            static_cast<uint32_t>(result), static_cast<uint32_t>(device_removed_reason));
    }

    if (xefg_present.suppress_render_callbacks) {
        // present_common already holds hook_monitor_mutex. Keep the monitor
        // alive without running renderer, GPU commit, or mod callbacks.
        g_framework->note_present_activity();
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_post_present", "skipped",
            "kind={} reason=xefg_policy", kind);
    } else if (d3d12->m_on_post_present) {
        compatibility::d3d12::diagnostics::Boundary post_boundary{"present", "m_on_post_present", false,
            "kind={} renderer_callback_skipped=false", kind};
        post_boundary.set_outcome("callback_in_progress");
        d3d12->m_on_post_present(*d3d12);
        post_boundary.set_outcome("callback_returned");
    } else {
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_post_present", "skipped",
            "kind={} reason={}", kind, xefg_present.suppress_render_callbacks ? "xefg_policy" : "no_callback");
    }

    d3d12->m_inside_present = false;
    common_boundary.set_outcome("HRESULT=0x{:08x}", static_cast<uint32_t>(result));
    return result;
}

bool D3D12Hook::is_tracked_xefg_instance(IDXGISwapChain3* swapchain) const noexcept {
    return swapchain != nullptr
        && is_xefg_source()
        && m_swapchain_hook != nullptr
        && swapchain == m_swapchain_hook->get_instance();
}

uint64_t D3D12Hook::begin_tracked_xefg_resize_event(IDXGISwapChain3* swapchain, XefgResizeEventKind kind, bool top_level) {
    const auto decision = m_xefg_session.begin_resize_event(
        is_xefg_source(),
        is_tracked_xefg_instance(swapchain),
        top_level,
        kind);
    return decision.event_id;
}

void D3D12Hook::arm_xefg_resize_transition_hold(uint64_t event_id, bool renderer_reset_performed) {
    const auto decision = m_xefg_session.evaluate_and_arm_resize_target_hold(
        is_xefg_source(),
        event_id,
        renderer_reset_performed);
    if (!decision.armed) {
        return;
    }

    spdlog::info(
        "[XeFG][ResizeHold] action = arm, trigger_event_id = {}, "
        "binding_generation = {}",
        decision.state.trigger_event_id,
        decision.state.binding_generation);
    if (XeFGCompatibility::is_debug_log_enabled()) {
        spdlog::info("[XeFG][ResizeHold] action = arm_debug, trigger_event_id = {}, swapchain = 0x{:x}",
            decision.state.trigger_event_id, reinterpret_cast<uintptr_t>(m_swap_chain));
    }
}

void D3D12Hook::complete_xefg_resize_transition_hold(uint64_t completion_event_id, XefgResizeEventKind completion_kind, HRESULT result) {
    const auto decision = m_xefg_session.complete_resize_hold(completion_event_id, completion_kind, result);
    if (decision.disposition == XeFGPresentationSession::ResizeHoldCompletionDisposition::NoActiveHold) {
        return;
    }

    if (decision.disposition == XeFGPresentationSession::ResizeHoldCompletionDisposition::KeepFailedCompletion) {
        spdlog::info(
            "[XeFG][ResizeHold] action = keep, reason = completion_failed, "
            "trigger_event_id = {}, completion_event_id = {}, completion_kind = {}, "
            "result = 0x{:08x}",
            decision.previous.trigger_event_id,
            decision.completion_event_id,
            resize_kind_name(decision.completion_kind),
            static_cast<uint32_t>(decision.result));
        return;
    }

    spdlog::info(
        "[XeFG][ResizeHold] action = complete, trigger_event_id = {}, "
        "completion_event_id = {}, completion_kind = {}, result = 0x{:08x}, "
        "suppressed_presents = {}, generation = {}",
        decision.previous.trigger_event_id,
        decision.completion_event_id,
        resize_kind_name(decision.completion_kind),
        static_cast<uint32_t>(decision.result),
        decision.previous.suppressed_present_count,
        decision.previous.binding_generation);
}

void D3D12Hook::clear_xefg_resize_transition_hold(const char* reason) {
    const auto decision = m_xefg_session.clear_resize_hold(reason);
    if (!decision.cleared) {
        return;
    }

    spdlog::info(
        "[XeFG][ResizeHold] action = clear, reason = {}, trigger_event_id = {}, "
        "suppressed_presents = {}, generation = {}",
        decision.reason,
        decision.previous.trigger_event_id,
        decision.previous.suppressed_present_count,
        decision.previous.binding_generation);
}

const char* D3D12Hook::get_xefg_last_resize_kind() const {
    return resize_kind_name(m_xefg_session.resize_diagnostic_snapshot().last_kind);
}

void D3D12Hook::log_xefg_resize_event(uint64_t event_id, XefgResizeEventKind kind, const char* stage,
    IDXGISwapChain3* swap_chain, void* original_fn, HRESULT result, bool has_result) const {
    if (!XeFGCompatibility::is_debug_log_enabled()) {
        return;
    }
    Microsoft::WRL::ComPtr<IUnknown> identity{};
    if (swap_chain != nullptr) {
        swap_chain->QueryInterface(IID_PPV_ARGS(&identity));
    }

    const auto hook_instance = m_swapchain_hook != nullptr ? m_swapchain_hook->get_instance().ptr() : nullptr;
    const auto semantic = m_xefg_session.resize_diagnostic_snapshot();
    const auto owner = describe_address(original_fn);
    if (has_result) {
        spdlog::info("[XeFG][ResizeLifecycle] event_id = {}, kind = {}, stage = {}, thread_id = {}, swapchain = 0x{:x}, swapchain_identity = 0x{:x}, tracked_swapchain = 0x{:x}, hook_instance = 0x{:x}, owned_swapchain = 0x{:x}, binding_generation = {}, command_queue = 0x{:x}, device = 0x{:x}, observe_only = {}, original_fn = 0x{:x}, original_owner = {}, result = 0x{:08x}",
            event_id, resize_kind_name(kind), stage, GetCurrentThreadId(),
            reinterpret_cast<uintptr_t>(swap_chain), reinterpret_cast<uintptr_t>(identity.Get()),
        reinterpret_cast<uintptr_t>(m_swap_chain), reinterpret_cast<uintptr_t>(hook_instance),
            reinterpret_cast<uintptr_t>(semantic.binding_swapchain), semantic.binding_generation,
            reinterpret_cast<uintptr_t>(m_command_queue), reinterpret_cast<uintptr_t>(m_device),
            semantic.observe_only, reinterpret_cast<uintptr_t>(original_fn), owner,
            static_cast<uint32_t>(result));
    } else {
        spdlog::info("[XeFG][ResizeLifecycle] event_id = {}, kind = {}, stage = {}, thread_id = {}, swapchain = 0x{:x}, swapchain_identity = 0x{:x}, tracked_swapchain = 0x{:x}, hook_instance = 0x{:x}, owned_swapchain = 0x{:x}, binding_generation = {}, command_queue = 0x{:x}, device = 0x{:x}, observe_only = {}, original_fn = 0x{:x}, original_owner = {}",
            event_id, resize_kind_name(kind), stage, GetCurrentThreadId(),
            reinterpret_cast<uintptr_t>(swap_chain), reinterpret_cast<uintptr_t>(identity.Get()),
        reinterpret_cast<uintptr_t>(m_swap_chain), reinterpret_cast<uintptr_t>(hook_instance),
            reinterpret_cast<uintptr_t>(semantic.binding_swapchain), semantic.binding_generation,
            reinterpret_cast<uintptr_t>(m_command_queue), reinterpret_cast<uintptr_t>(m_device),
            semantic.observe_only, reinterpret_cast<uintptr_t>(original_fn), owner);
    }
}

void D3D12Hook::log_xefg_post_resize_present(
    const XeFGPresentationSession::PostResizePresentDecision& decision,
    IDXGISwapChain3* swap_chain,
    const char* kind,
    void* original_fn) const {
    if (!decision.emit_present_after_resize_log || !decision.sample.has_value()) return;
    const auto& sample = *decision.sample;
    const auto semantic = m_xefg_session.resize_diagnostic_snapshot();
    spdlog::info("[XeFG][ResizeLifecycle] event_id = {}, kind = {}, stage = present_after_resize, present_ordinal = {}, elapsed_ms_since_resize = {}, thread_id = {}, swapchain = 0x{:x}, tracked_swapchain = 0x{:x}, hook_instance = 0x{:x}, owned_swapchain = 0x{:x}, binding_generation = {}, command_queue = 0x{:x}, device = 0x{:x}, original_fn = 0x{:x}, original_owner = {}",
        sample.event_id,
        kind,
        sample.ordinal,
        sample.elapsed.count(),
        GetCurrentThreadId(),
        reinterpret_cast<uintptr_t>(swap_chain),
        reinterpret_cast<uintptr_t>(m_swap_chain),
        reinterpret_cast<uintptr_t>(m_swapchain_hook != nullptr ? m_swapchain_hook->get_instance().ptr() : nullptr),
        reinterpret_cast<uintptr_t>(semantic.binding_swapchain),
        semantic.binding_generation,
        reinterpret_cast<uintptr_t>(m_command_queue),
        reinterpret_cast<uintptr_t>(m_device),
        reinterpret_cast<uintptr_t>(original_fn),
        describe_address(original_fn));
}

HRESULT WINAPI D3D12Hook::present1(IDXGISwapChain1* swap_chain, UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) {
    while (g_framework == nullptr) {
        std::this_thread::yield();
    }

    // Hook-monitor recovery and swapchain recreation reset or destroy the active
    // D3D12Hook under this mutex. Keep it while reading both the hook object and
    // its vtable hook, then let present_common re-enter it recursively.
    std::scoped_lock lifecycle_lock{g_framework->get_hook_monitor_mutex()};
    compatibility::d3d12::diagnostics::PresentCall present_trace{swap_chain};
    compatibility::d3d12::diagnostics::Boundary present1_boundary{"hook", "Present1"};
    const auto return_with_trace = [&](HRESULT result, const char* path) {
        present1_boundary.set_outcome("path={} HRESULT=0x{:08x}", path, static_cast<uint32_t>(result));
        return result;
    };

    using Present1Fn = decltype(D3D12Hook::present1)*;
    const auto forward_late = [&](const char* reason = nullptr) -> HRESULT {
        const auto target = resolve_late_swapchain_target<Present1Fn>(swap_chain, 22, &D3D12Hook::present1);
        if (target != nullptr) {
            log_late_callback("Present1", swap_chain, 22,
                reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(target)),
                "forward_enter", reason);
            const auto result = target(swap_chain, sync_interval, flags, parameters);
            log_late_callback("Present1", swap_chain, 22,
                reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(target)),
                "forward_return", reason, result);
            return result;
        }

        log_late_callback("Present1", swap_chain, 22, nullptr, "blocked", reason != nullptr ? reason : "no_safe_target", E_FAIL);
        return E_FAIL;
    };

    auto d3d12 = g_d3d12_hook;
    if (d3d12 == nullptr || d3d12->m_swapchain_hook == nullptr || swap_chain == nullptr) {
        return return_with_trace(forward_late(), "late_forward");
    }

    if (d3d12->m_swapchain_source == SwapchainSource::XeFGInternal
        && reinterpret_cast<void*>(swap_chain) != d3d12->m_swapchain_hook->get_instance().ptr()) {
        return return_with_trace(forward_late("different_xefg_instance"), "late_forward");
    }

    Microsoft::WRL::ComPtr<IDXGISwapChain3> swap_chain3;
    HRESULT query_result{};
    {
        compatibility::d3d12::diagnostics::Boundary query_boundary{"present", "Present1_QueryInterface"};
        query_boundary.set_outcome("call_in_progress");
        query_result = swap_chain->QueryInterface(IID_PPV_ARGS(&swap_chain3));
        query_boundary.set_outcome("HRESULT=0x{:08x}", static_cast<uint32_t>(query_result));
    }
    if (FAILED(query_result)) {
        const auto original = d3d12->m_swapchain_hook->get_method<Present1Fn>(22);
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_present", "skipped", "reason=present1_query_interface_failed");
        compatibility::d3d12::diagnostics::Boundary original_boundary{"present", "Present1_original_after_QI_failure", false,
            "target=0x{:x}", reinterpret_cast<uintptr_t>(original)};
        original_boundary.set_outcome("call_in_progress");
        const auto result = original(swap_chain, sync_interval, flags, parameters);
        original_boundary.set_outcome("HRESULT=0x{:08x}", static_cast<uint32_t>(result));
        compatibility::d3d12::diagnostics::log_bounded_event("present", "m_on_post_present", "skipped", "reason=present1_query_interface_failed");
        return return_with_trace(result, "query_interface_failed_original");
    }

    const auto original = d3d12->m_swapchain_hook->get_method<Present1Fn>(22);
    compatibility::d3d12::diagnostics::log_bounded_event("present", "selected_original_target", "selected",
        "kind=Present1 original=0x{:x} actual_swapchain=0x{:x} tracked_swapchain=0x{:x} device=0x{:x} queue=0x{:x}",
        reinterpret_cast<uintptr_t>(original), reinterpret_cast<uintptr_t>(swap_chain),
        reinterpret_cast<uintptr_t>(d3d12->m_swapchain_hook->get_instance().ptr()),
        reinterpret_cast<uintptr_t>(d3d12->get_device()), reinterpret_cast<uintptr_t>(d3d12->get_command_queue()));
    const auto result = present_common(swap_chain3.Get(), "Present1", reinterpret_cast<void*>(original), [swap_chain, sync_interval, flags, parameters, original]() {
        return original(swap_chain, sync_interval, flags, parameters);
    }, false);
    return return_with_trace(result, "present_common");
}

thread_local int32_t g_resize_buffers_depth = 0;

HRESULT WINAPI D3D12Hook::resize_buffers(IDXGISwapChain3* swap_chain, UINT buffer_count, UINT width, UINT height, DXGI_FORMAT new_format, UINT swap_chain_flags) {
    while (g_framework == nullptr) {
        std::this_thread::yield();
    }

    std::scoped_lock _{g_framework->get_hook_monitor_mutex()};

    using ResizeBuffersFn = decltype(D3D12Hook::resize_buffers)*;
    const auto forward_late = [&](const char* reason = nullptr) -> HRESULT {
        const auto target = resolve_late_swapchain_target<ResizeBuffersFn>(swap_chain, 13, &D3D12Hook::resize_buffers);
        if (target != nullptr) {
            log_late_callback("ResizeBuffers", swap_chain, 13,
                reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(target)),
                "forward_restored_vtable", reason);
            return target(swap_chain, buffer_count, width, height, new_format, swap_chain_flags);
        }

        log_late_callback("ResizeBuffers", swap_chain, 13, nullptr, "blocked", reason != nullptr ? reason : "no_safe_target");
        return E_FAIL;
    };

    auto d3d12 = g_d3d12_hook;
    if (d3d12 == nullptr || d3d12->m_swapchain_hook == nullptr || swap_chain == nullptr) {
        return forward_late();
    }

    if (d3d12->m_swapchain_source == SwapchainSource::XeFGInternal
        && swap_chain != d3d12->m_swapchain_hook->get_instance()) {
        return forward_late("different_xefg_instance");
    }

    spdlog::info("D3D12 resize buffers called");
    spdlog::info(" Parameters: buffer_count {} width {} height {} new_format {} swap_chain_flags {}", buffer_count, width, height, new_format, swap_chain_flags);

    // Walk the callstack and print out module names
    try {
        std::string callstack_str{};
        for (const auto& entry : std::stacktrace::current()) {
            //spdlog::info(" {}", entry.description());
            callstack_str += entry.description() + "\n";
        }

        spdlog::info("callstack: \n{}", callstack_str); // because this can be running on a different thread and get garbled in the middle of the log
    } catch (const std::exception& e) {
        spdlog::error("Failed to print callstack: {}", e.what());
    } catch(...) {
        spdlog::error("Failed to print callstack: unknown exception");
    }

    //auto& hook = d3d12->m_resize_buffers_hook;
    //auto resize_buffers_fn = hook->get_original<decltype(D3D12Hook::resize_buffers)*>();

    HWND swapchain_wnd{nullptr};
    swap_chain->GetHwnd(&swapchain_wnd);

    /*if (WindowFilter::get().is_filtered(swapchain_wnd)) {
        return resize_buffers_fn(swap_chain, buffer_count, width, height, new_format, swap_chain_flags);
    }*/

    auto resize_buffers_fn = d3d12->m_swapchain_hook->get_method<decltype(D3D12Hook::resize_buffers)*>(13);
    const auto resize_buffers_original = reinterpret_cast<void*>(resize_buffers_fn);

    const auto is_top_level = g_resize_buffers_depth == 0;
    const auto event_id = d3d12->begin_tracked_xefg_resize_event(
        swap_chain, D3D12Hook::XefgResizeEventKind::ResizeBuffers, is_top_level);
    if (event_id != 0) {
        d3d12->log_xefg_resize_event(event_id, D3D12Hook::XefgResizeEventKind::ResizeBuffers, "enter",
            swap_chain, resize_buffers_original);
        if (XeFGCompatibility::is_debug_log_enabled()) spdlog::info("[XeFG][ResizeLifecycle] event_id = {}, kind = ResizeBuffers, buffer_count = {}, width = {}, height = {}, format = {}, flags = 0x{:x}",
            event_id, buffer_count, width, height, static_cast<uint32_t>(new_format), swap_chain_flags);
    }

    d3d12->m_display_width = width;
    d3d12->m_display_height = height;

    if (g_resize_buffers_depth > 0) {
        auto original_bytes = utility::get_original_bytes(Address{resize_buffers_fn});

        if (original_bytes) {
            ProtectionOverride protection_override{resize_buffers_fn, original_bytes->size(), PAGE_EXECUTE_READWRITE};

            memcpy(resize_buffers_fn, original_bytes->data(), original_bytes->size());

            spdlog::info("Resize buffers fixed");
        }

        if ((uintptr_t)resize_buffers_fn != (uintptr_t)&D3D12Hook::resize_buffers && g_resize_buffers_depth == 1) {
            spdlog::info("Attempting to call the real resize buffers function");

            ++g_resize_buffers_depth;
            const auto result = resize_buffers_fn(swap_chain, buffer_count, width, height, new_format, swap_chain_flags);
            --g_resize_buffers_depth;

            if (result != S_OK) {
                spdlog::error("Resize buffers failed: {:x}", result);
            }

            return result;
        } else {
            spdlog::info("Just returning S_OK");
            return S_OK;
        }
    }

    if (d3d12->m_on_resize_buffers) {
        if (event_id != 0) {
            d3d12->log_xefg_resize_event(event_id, D3D12Hook::XefgResizeEventKind::ResizeBuffers, "pre_reset",
                swap_chain, resize_buffers_original);
            g_framework->log_d3d12_resize_snapshot("resize_buffers_pre_reset", event_id);
        }
        d3d12->m_on_resize_buffers(*d3d12);
        if (event_id != 0) {
            d3d12->log_xefg_resize_event(event_id, D3D12Hook::XefgResizeEventKind::ResizeBuffers, "post_reset",
                swap_chain, resize_buffers_original);
            g_framework->log_d3d12_resize_snapshot("resize_buffers_post_reset", event_id);
        }
    }

    ++g_resize_buffers_depth;

    const auto result = resize_buffers_fn(swap_chain, buffer_count, width, height, new_format, swap_chain_flags);
    
    if (result != S_OK) {
        spdlog::error("Resize buffers failed: {:x}", result);
    }

    --g_resize_buffers_depth;

    if (event_id != 0) {
        d3d12->log_xefg_resize_event(event_id, D3D12Hook::XefgResizeEventKind::ResizeBuffers, "original_return",
            swap_chain, resize_buffers_original, result, true);
        d3d12->complete_xefg_resize_transition_hold(event_id, D3D12Hook::XefgResizeEventKind::ResizeBuffers, result);
    }

    return result;
}

thread_local int32_t g_resize_buffers1_depth = 0;

HRESULT WINAPI D3D12Hook::resize_buffers1(IDXGISwapChain3* swap_chain, UINT buffer_count, UINT width, UINT height, DXGI_FORMAT new_format, UINT swap_chain_flags, const UINT* creation_node_mask, IUnknown* const* present_queues) {
    while (g_framework == nullptr) {
        std::this_thread::yield();
    }

    std::scoped_lock lifecycle_lock{g_framework->get_hook_monitor_mutex()};

    using ResizeBuffers1Fn = decltype(D3D12Hook::resize_buffers1)*;
    const auto forward_late = [&](const char* reason = nullptr) -> HRESULT {
        const auto target = resolve_late_swapchain_target<ResizeBuffers1Fn>(swap_chain, 39, &D3D12Hook::resize_buffers1);
        if (target != nullptr) {
            log_late_callback("ResizeBuffers1", swap_chain, 39,
                reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(target)),
                "forward_restored_vtable", reason);
            return target(swap_chain, buffer_count, width, height, new_format, swap_chain_flags, creation_node_mask, present_queues);
        }

        log_late_callback("ResizeBuffers1", swap_chain, 39, nullptr, "blocked", reason != nullptr ? reason : "no_safe_target");
        return E_FAIL;
    };

    auto* d3d12 = g_d3d12_hook;
    if (d3d12 == nullptr || d3d12->m_swapchain_hook == nullptr || swap_chain == nullptr) {
        return forward_late();
    }

    if (d3d12->m_swapchain_source == SwapchainSource::XeFGInternal
        && swap_chain != d3d12->m_swapchain_hook->get_instance()) {
        return forward_late("different_xefg_instance");
    }

    const auto original = d3d12->m_swapchain_hook->get_method<ResizeBuffers1Fn>(39);
    const auto resize_buffers1_original = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(original));
    if (!d3d12->is_tracked_xefg_instance(swap_chain)) {
        return original(swap_chain, buffer_count, width, height, new_format, swap_chain_flags, creation_node_mask, present_queues);
    }

    if (g_resize_buffers1_depth > 0) {
        ++g_resize_buffers1_depth;
        const auto nested_result = original(swap_chain, buffer_count, width, height, new_format, swap_chain_flags, creation_node_mask, present_queues);
        --g_resize_buffers1_depth;
        return nested_result;
    }

    const auto event_id = d3d12->begin_tracked_xefg_resize_event(
        swap_chain, D3D12Hook::XefgResizeEventKind::ResizeBuffers1, true);
    d3d12->log_xefg_resize_event(event_id, D3D12Hook::XefgResizeEventKind::ResizeBuffers1, "enter",
        swap_chain, resize_buffers1_original);
    if (XeFGCompatibility::is_debug_log_enabled()) spdlog::info("[XeFG][ResizeLifecycle] event_id = {}, kind = ResizeBuffers1, buffer_count = {}, width = {}, height = {}, format = {}, flags = 0x{:x}, creation_node_mask = 0x{:x}, present_queues = 0x{:x}",
        event_id, buffer_count, width, height, static_cast<uint32_t>(new_format), swap_chain_flags,
        creation_node_mask != nullptr ? *creation_node_mask : 0,
        reinterpret_cast<uintptr_t>(present_queues));

    d3d12->m_display_width = width;
    d3d12->m_display_height = height;

    const auto should_reset_renderer = d3d12->m_xefg_session.should_reset_renderer_for_resize_buffers1(
        static_cast<bool>(d3d12->m_on_resize_buffers));
    if (XeFGCompatibility::is_debug_log_enabled()) spdlog::info("[XeFG][ResizeBuffers1] stage = enter, swapchain = 0x{:x}, buffer_count = {}, width = {}, height = {}, format = {}, flags = 0x{:x}, creation_node_mask = 0x{:x}, present_queues = 0x{:x}, pre_reset = {}",
        reinterpret_cast<uintptr_t>(swap_chain),
        buffer_count,
        width,
        height,
        static_cast<uint32_t>(new_format),
        swap_chain_flags,
        reinterpret_cast<uintptr_t>(creation_node_mask),
        reinterpret_cast<uintptr_t>(present_queues),
        should_reset_renderer);

    if (should_reset_renderer) {
        if (XeFGCompatibility::is_debug_log_enabled()) spdlog::info("[XeFG][ResizeBuffers1] stage = pre_reset_begin");
        d3d12->log_xefg_resize_event(event_id, D3D12Hook::XefgResizeEventKind::ResizeBuffers1, "pre_reset",
            swap_chain, resize_buffers1_original);
        g_framework->log_d3d12_resize_snapshot("resize_buffers1_pre_reset", event_id);
        d3d12->m_on_resize_buffers(*d3d12);
        if (XeFGCompatibility::is_debug_log_enabled()) spdlog::info("[XeFG][ResizeBuffers1] stage = pre_reset_end");
        d3d12->log_xefg_resize_event(event_id, D3D12Hook::XefgResizeEventKind::ResizeBuffers1, "post_reset",
            swap_chain, reinterpret_cast<void*>(original));
        g_framework->log_d3d12_resize_snapshot("resize_buffers1_post_reset", event_id);
    }

    ++g_resize_buffers1_depth;
    const auto result = original(swap_chain, buffer_count, width, height, new_format, swap_chain_flags, creation_node_mask, present_queues);
    --g_resize_buffers1_depth;

    if (FAILED(result)) {
        spdlog::error("[XeFG][ResizeBuffers1] failed, result = 0x{:08x}", static_cast<uint32_t>(result));
    } else if (XeFGCompatibility::is_debug_log_enabled()) {
        spdlog::info("[XeFG][ResizeBuffers1] stage = original_return, result = 0x{:08x}", static_cast<uint32_t>(result));
    }
    d3d12->log_xefg_resize_event(event_id, D3D12Hook::XefgResizeEventKind::ResizeBuffers1, "original_return",
            swap_chain, resize_buffers1_original, result, true);
    d3d12->complete_xefg_resize_transition_hold(event_id, D3D12Hook::XefgResizeEventKind::ResizeBuffers1, result);
    return result;
}

thread_local int32_t g_resize_target_depth = 0;

HRESULT WINAPI D3D12Hook::resize_target(IDXGISwapChain3* swap_chain, const DXGI_MODE_DESC* new_target_parameters) {
    while (g_framework == nullptr) {
        std::this_thread::yield();
    }

    std::scoped_lock _{g_framework->get_hook_monitor_mutex()};

    using ResizeTargetFn = decltype(D3D12Hook::resize_target)*;
    const auto forward_late = [&](const char* reason = nullptr) -> HRESULT {
        const auto target = resolve_late_swapchain_target<ResizeTargetFn>(swap_chain, 14, &D3D12Hook::resize_target);
        if (target != nullptr) {
            log_late_callback("ResizeTarget", swap_chain, 14,
                reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(target)),
                "forward_restored_vtable", reason);
            return target(swap_chain, new_target_parameters);
        }

        log_late_callback("ResizeTarget", swap_chain, 14, nullptr, "blocked", reason != nullptr ? reason : "no_safe_target");
        return E_FAIL;
    };

    auto d3d12 = g_d3d12_hook;
    if (d3d12 == nullptr || d3d12->m_swapchain_hook == nullptr || swap_chain == nullptr) {
        return forward_late();
    }

    if (d3d12->m_swapchain_source == SwapchainSource::XeFGInternal
        && swap_chain != d3d12->m_swapchain_hook->get_instance()) {
        return forward_late("different_xefg_instance");
    }

    spdlog::info("D3D12 resize target called");
    spdlog::info(" Parameters: new_target_parameters {:x}", (uintptr_t)new_target_parameters);

    // Walk the callstack and print out module names
    try {
        std::string callstack_str{};
        for (const auto& entry : std::stacktrace::current()) {
            //spdlog::info(" {}", entry.description());
            callstack_str += entry.description() + "\n";
        }

        spdlog::info("callstack: \n{}", callstack_str); // because this can be running on a different thread and get garbled in the middle of the log
    } catch (const std::exception& e) {
        spdlog::error("Failed to print callstack: {}", e.what());
    } catch(...) {
        spdlog::error("Failed to print callstack: unknown exception");
    }

    //auto resize_target_fn = d3d12->m_resize_target_hook->get_original<decltype(D3D12Hook::resize_target)*>();

    HWND swapchain_wnd{nullptr};
    swap_chain->GetHwnd(&swapchain_wnd);

    /*if (WindowFilter::get().is_filtered(swapchain_wnd)) {
        return resize_target_fn(swap_chain, new_target_parameters);
    }*/

    auto resize_target_fn = d3d12->m_swapchain_hook->get_method<decltype(D3D12Hook::resize_target)*>(14);
    const auto resize_target_original = reinterpret_cast<void*>(resize_target_fn);

    const auto is_top_level = g_resize_target_depth == 0;
    const auto event_id = d3d12->begin_tracked_xefg_resize_event(
        swap_chain, D3D12Hook::XefgResizeEventKind::ResizeTarget, is_top_level);

    if (new_target_parameters != nullptr) {
        d3d12->m_render_width = new_target_parameters->Width;
        d3d12->m_render_height = new_target_parameters->Height;
    }

    if (event_id != 0) {
        d3d12->log_xefg_resize_event(event_id, D3D12Hook::XefgResizeEventKind::ResizeTarget, "enter",
            swap_chain, resize_target_original);
        if (XeFGCompatibility::is_debug_log_enabled()) spdlog::info("[XeFG][ResizeLifecycle] event_id = {}, kind = ResizeTarget, dimensions = {}x{}, refresh = {}/{}, format = {}, scanline_ordering = {}, scaling = {}, target_parameters = 0x{:x}",
            event_id,
            new_target_parameters != nullptr ? new_target_parameters->Width : 0,
            new_target_parameters != nullptr ? new_target_parameters->Height : 0,
            new_target_parameters != nullptr ? new_target_parameters->RefreshRate.Numerator : 0,
            new_target_parameters != nullptr ? new_target_parameters->RefreshRate.Denominator : 0,
            new_target_parameters != nullptr ? static_cast<uint32_t>(new_target_parameters->Format) : 0,
            new_target_parameters != nullptr ? static_cast<uint32_t>(new_target_parameters->ScanlineOrdering) : 0,
            new_target_parameters != nullptr ? static_cast<uint32_t>(new_target_parameters->Scaling) : 0,
            reinterpret_cast<uintptr_t>(new_target_parameters));
    }

    // Restore the original code to the resize_buffers function.
    if (g_resize_target_depth > 0) {
        auto original_bytes = utility::get_original_bytes(Address{resize_target_fn});

        if (original_bytes) {
            ProtectionOverride protection_override{resize_target_fn, original_bytes->size(), PAGE_EXECUTE_READWRITE};

            memcpy(resize_target_fn, original_bytes->data(), original_bytes->size());

            spdlog::info("Resize target fixed");
        }

        if ((uintptr_t)resize_target_fn != (uintptr_t)&D3D12Hook::resize_target && g_resize_target_depth == 1) {
            spdlog::info("Attempting to call the real resize target function");

            ++g_resize_target_depth;
            const auto result = resize_target_fn(swap_chain, new_target_parameters);
            --g_resize_target_depth;

            if (result != S_OK) {
                spdlog::error("Resize target failed: {:x}", result);
            }

            return result;
        } else {
            spdlog::info("Just returning S_OK");
            return S_OK;
        }
    }

    bool renderer_reset_performed = false;
    if (d3d12->m_on_resize_target) {
        if (event_id != 0) {
            d3d12->log_xefg_resize_event(event_id, D3D12Hook::XefgResizeEventKind::ResizeTarget, "pre_reset",
                swap_chain, resize_target_original);
            g_framework->log_d3d12_resize_snapshot("resize_target_pre_reset", event_id);
        }
        d3d12->m_on_resize_target(*d3d12);
        renderer_reset_performed = true;
        if (event_id != 0) {
            d3d12->log_xefg_resize_event(event_id, D3D12Hook::XefgResizeEventKind::ResizeTarget, "post_reset",
                swap_chain, resize_target_original);
            g_framework->log_d3d12_resize_snapshot("resize_target_post_reset", event_id);
        }
    }

    d3d12->arm_xefg_resize_transition_hold(event_id, renderer_reset_performed);

    ++g_resize_target_depth;

    const auto result = resize_target_fn(swap_chain, new_target_parameters);
    
    if (result != S_OK) {
        spdlog::error("Resize target failed: {:x}", result);
    }

    --g_resize_target_depth;

    if (event_id != 0 && FAILED(result)) {
        d3d12->clear_xefg_resize_transition_hold("resize_target_failed");
    }

    if (event_id != 0) {
        d3d12->log_xefg_resize_event(event_id, D3D12Hook::XefgResizeEventKind::ResizeTarget, "original_return",
            swap_chain, resize_target_original, result, true);
    }

    return result;
}
