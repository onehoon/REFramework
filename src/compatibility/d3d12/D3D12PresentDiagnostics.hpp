#pragma once

#include <atomic>
#include <cstdint>
#include <exception>
#include <string>
#include <string_view>
#include <utility>

#include <windows.h>
#include <spdlog/spdlog.h>

namespace compatibility::d3d12::diagnostics {

struct Context {
    uint64_t factory_sequence{};
    uint64_t hook_generation{};
    uint64_t window_generation{};
    uint64_t present_call{};
    uintptr_t swapchain{};
    DWORD thread_id{};
    bool bounded_window{};
};

inline std::atomic<uint64_t> s_factory_sequence{};
inline std::atomic<uint64_t> s_hook_generation{};
inline std::atomic<uint64_t> s_window_generation{};
inline std::atomic<uint64_t> s_present_call{};
inline std::atomic<uint64_t> s_present_window_end{};
inline std::atomic<uintptr_t> s_swapchain{};
inline std::atomic<uint64_t> s_renderer_reset_count{};
inline std::atomic<uint64_t> s_renderer_init_count{};
inline std::atomic<bool> s_game_side_frame_after_reinit{};

inline thread_local Context s_thread_context{};
inline thread_local bool s_has_thread_context{};

inline Context current_context() noexcept {
    if (s_has_thread_context) {
        return s_thread_context;
    }

    return {
        s_factory_sequence.load(std::memory_order_acquire),
        s_hook_generation.load(std::memory_order_acquire),
        s_window_generation.load(std::memory_order_acquire),
        0,
        s_swapchain.load(std::memory_order_acquire),
        GetCurrentThreadId(),
        false,
    };
}

inline void log_event(std::string_view area, std::string_view operation, std::string_view stage, std::string_view detail = {}) {
    const auto context = current_context();
    spdlog::info(
        "[D3D12][CrashTrace] area={} operation={} stage={} factory_sequence={} hook_generation={} window_generation={} present_call={} swapchain=0x{:x} thread_id={} detail={}",
        area,
        operation,
        stage,
        context.factory_sequence,
        context.hook_generation,
        context.window_generation,
        context.present_call,
        context.swapchain,
        context.thread_id,
        detail);
}

template <typename... Args>
inline void log_event(std::string_view area, std::string_view operation, std::string_view stage,
    fmt::format_string<Args...> detail_format, Args&&... args) {
    log_event(area, operation, stage, fmt::format(detail_format, std::forward<Args>(args)...));
}

inline void log_bounded_event(std::string_view area, std::string_view operation, std::string_view stage, std::string_view detail = {}) {
    if (current_context().bounded_window) {
        log_event(area, operation, stage, detail);
    }
}

template <typename... Args>
inline void log_bounded_event(std::string_view area, std::string_view operation, std::string_view stage,
    fmt::format_string<Args...> detail_format, Args&&... args) {
    if (current_context().bounded_window) {
        log_event(area, operation, stage, fmt::format(detail_format, std::forward<Args>(args)...));
    }
}

class Boundary {
public:
    Boundary(std::string_view area, std::string_view operation, bool force = false, std::string_view detail = {})
        : m_area{area}, m_operation{operation}, m_uncaught_on_entry{std::uncaught_exceptions()},
          m_enabled{force || current_context().bounded_window} {
        if (m_enabled) {
            log_event(m_area, m_operation, "enter", detail);
        }
    }

    template <typename... Args>
        requires(sizeof...(Args) > 0)
    Boundary(std::string_view area, std::string_view operation, bool force,
        fmt::format_string<Args...> detail_format, Args&&... args)
        : m_area{area}, m_operation{operation}, m_uncaught_on_entry{std::uncaught_exceptions()},
          m_enabled{force || current_context().bounded_window} {
        if (m_enabled) {
            log_event(m_area, m_operation, "enter", fmt::format(detail_format, std::forward<Args>(args)...));
        }
    }

    ~Boundary() {
        if (m_enabled) {
            const auto outcome = std::uncaught_exceptions() > m_uncaught_on_entry && m_outcome == "returned"
                ? std::string_view{"stack_unwinding"}
                : std::string_view{m_outcome};
            log_event(m_area, m_operation, "return", fmt::format("outcome={}", outcome));
        }
    }

    Boundary(const Boundary&) = delete;
    Boundary& operator=(const Boundary&) = delete;

    void set_outcome(std::string_view outcome) {
        m_outcome.assign(outcome);
    }

    template <typename... Args>
    void set_outcome(fmt::format_string<Args...> format, Args&&... args) {
        m_outcome = fmt::format(format, std::forward<Args>(args)...);
    }

    void event(std::string_view stage, std::string_view detail = {}) const {
        if (m_enabled) {
            log_event(m_area, m_operation, stage, detail);
        }
    }

    template <typename... Args>
    void event(std::string_view stage, fmt::format_string<Args...> format, Args&&... args) const {
        if (m_enabled) {
            log_event(m_area, m_operation, stage, fmt::format(format, std::forward<Args>(args)...));
        }
    }

    bool enabled() const noexcept {
        return m_enabled;
    }

private:
    std::string_view m_area;
    std::string_view m_operation;
    int m_uncaught_on_entry{};
    std::string m_outcome{"returned"};
    bool m_enabled{};
};

class PresentCall {
public:
    explicit PresentCall(void* swapchain) noexcept
        : m_previous_context{s_thread_context}, m_previous_active{s_has_thread_context} {
        const auto generation = s_hook_generation.load(std::memory_order_acquire);
        const auto ordinal = generation != 0
            ? s_present_call.fetch_add(1, std::memory_order_relaxed) + 1
            : 0;
        s_thread_context = {
            s_factory_sequence.load(std::memory_order_acquire),
            generation,
            s_window_generation.load(std::memory_order_acquire),
            ordinal,
            reinterpret_cast<uintptr_t>(swapchain),
            GetCurrentThreadId(),
            generation != 0 && ordinal != 0
                && ordinal <= s_present_window_end.load(std::memory_order_acquire),
        };
        s_has_thread_context = true;
    }

    ~PresentCall() {
        s_thread_context = m_previous_context;
        s_has_thread_context = m_previous_active;
    }

    PresentCall(const PresentCall&) = delete;
    PresentCall& operator=(const PresentCall&) = delete;

private:
    Context m_previous_context{};
    bool m_previous_active{};
};

inline void note_factory_transition(uint64_t sequence) noexcept {
    s_factory_sequence.store(sequence, std::memory_order_release);
    if (s_has_thread_context && s_thread_context.thread_id == GetCurrentThreadId()) {
        s_thread_context.factory_sequence = sequence;
    }
}

inline uint64_t note_instance_attached(void* swapchain) {
    const auto generation = s_hook_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    const bool inside_present = s_has_thread_context && s_thread_context.thread_id == GetCurrentThreadId();
    uint64_t ordinal{};
    if (inside_present) {
        ordinal = s_thread_context.present_call;
        if (ordinal == 0) {
            ordinal = s_present_call.fetch_add(1, std::memory_order_relaxed) + 1;
        }
    }
    const auto window_generation = s_window_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    const auto window_end = ordinal != 0
        ? ordinal + 7
        : s_present_call.load(std::memory_order_acquire) + 8;
    s_present_window_end.store(window_end, std::memory_order_release);
    s_swapchain.store(reinterpret_cast<uintptr_t>(swapchain), std::memory_order_release);

    if (inside_present) {
        s_thread_context = {
            s_factory_sequence.load(std::memory_order_acquire),
            generation,
            window_generation,
            ordinal,
            reinterpret_cast<uintptr_t>(swapchain),
            GetCurrentThreadId(),
            ordinal != 0 && ordinal <= window_end,
        };
    }

    log_event("lifecycle", "instance_attach", "complete", "first_present_window=8");
    return generation;
}

inline uint64_t note_renderer_reset() noexcept {
    const auto reset_generation = s_renderer_reset_count.fetch_add(1, std::memory_order_relaxed) + 1;
    const auto window_generation = s_window_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    const bool inside_present = s_has_thread_context && s_thread_context.thread_id == GetCurrentThreadId();
    const auto present_call = inside_present ? s_thread_context.present_call : 0;
    const auto window_end = present_call != 0
        ? present_call + 7
        : s_present_call.load(std::memory_order_acquire) + 8;
    s_present_window_end.store(window_end, std::memory_order_release);
    if (inside_present) {
        s_thread_context.window_generation = window_generation;
        s_thread_context.bounded_window = present_call != 0 && present_call <= window_end;
    }
    return reset_generation;
}

inline bool note_renderer_initialized() noexcept {
    s_renderer_init_count.fetch_add(1, std::memory_order_relaxed);
    const bool reinitialized = s_renderer_reset_count.load(std::memory_order_acquire) != 0;
    if (reinitialized) {
        s_game_side_frame_after_reinit.store(true, std::memory_order_release);
    }
    return reinitialized;
}

inline uint64_t renderer_init_count() noexcept {
    return s_renderer_init_count.load(std::memory_order_acquire);
}

inline bool consume_game_side_frame_after_reinit() noexcept {
    return s_game_side_frame_after_reinit.exchange(false, std::memory_order_acq_rel);
}

inline bool game_side_frame_after_reinit_pending() noexcept {
    return s_game_side_frame_after_reinit.load(std::memory_order_acquire);
}

} // namespace compatibility::d3d12::diagnostics
