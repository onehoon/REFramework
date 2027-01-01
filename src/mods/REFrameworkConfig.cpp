#include "../REFramework.hpp"
#include "utility/String.hpp"

#include "REFrameworkConfig.hpp"
#include "../compatibility/xefg/XeFGCompatibility.hpp"

namespace {
constexpr auto STARTUP_MENU_AUTO_HIDE_DELAY = std::chrono::seconds{3};
}

std::shared_ptr<REFrameworkConfig>& REFrameworkConfig::get() {
     static std::shared_ptr<REFrameworkConfig> instance{std::make_shared<REFrameworkConfig>()};
     return instance;
}

void REFrameworkConfig::bootstrap_xefg_debug_log() noexcept {
    bool enabled = false;

    try {
        const utility::Config config{
            (REFramework::get_persistent_dir() / REFRAMEWORK_CONFIG_NAME).string()
        };
        enabled = config.get<bool>(std::string{DEBUG_LOG_CONFIG_NAME}).value_or(false);
    } catch (...) {
        // Diagnostic configuration must never prevent REFramework startup.
    }

    XeFGCompatibility::set_debug_log_enabled(enabled);
}

std::optional<std::string> REFrameworkConfig::on_initialize() {
    namespace fs = std::filesystem;
    fonts.clear();
    fonts.push_back("DEFAULT");

    const auto fonts_path = REFramework::get_persistent_dir() / "reframework" / "fonts";
    fs::create_directories(fonts_path);

    for (const auto& entry : fs::directory_iterator(fonts_path)) {
        if (fs::is_regular_file(entry)) {
            const auto ext = entry.path().extension();
            if (ext == ".otf" || ext == ".ttf") {
                // Fonts are listed, saved and loaded by their ANSI code page names; path::string() throws for a name
                // that has no mapping there, which stopped REFramework's initialization (#1916). Skip such a font.
                try {
                    fonts.push_back(entry.path().filename().string());
                } catch (const std::system_error&) {
                    spdlog::error("[REFrameworkConfig] Skipping font {}: its name has characters the ANSI code page can't represent", utility::narrow(entry.path().wstring()));
                }
            }
        }
    }

    m_font_file = ModComboString::create(generate_name("FontFile"), fonts, "DEFAULT");

    g_framework->set_font(m_font_file->value());

    m_options.push_back(*m_font_file);

    return Mod::on_initialize();
}

void REFrameworkConfig::on_draw_ui() {
    if (!ImGui::CollapsingHeader("Configuration")) {
        return;
    }

    ImGui::TreePush("Configuration");

    bool changed = false;

    changed |= m_menu_key->draw("Menu Key");
    changed |= m_show_cursor_key->draw("Show Cursor Key");
    changed |= m_remember_menu_state->draw("Remember Menu Open/Closed State");
    if (m_debug_log->draw("Debug Log")) {
        XeFGCompatibility::set_debug_log_enabled(m_debug_log->value());
        changed = true;
    }
    changed |= m_always_show_cursor->draw("Draw Cursor With Menu Open");

    if (m_font_file->draw("Font")) {
        g_framework->set_font(m_font_file->value());
        changed = true;
    }

    if (m_font_size->draw("Font Size")) {
        g_framework->set_font_size(m_font_size->value());

        const auto display_size = g_framework->get_main_window_display_size();
        if (display_size.x > 0.0f && display_size.y > 0.0f) {
            set_ui_layout_state(
                static_cast<int32_t>(display_size.x),
                static_cast<int32_t>(display_size.y),
                g_framework->get_font_size());
        }

        changed = true;
    }

    if (changed) {
        g_framework->request_save_config();
    }

    ImGui::TreePop();
}

void REFrameworkConfig::on_frame() {
    if (m_show_cursor_key->is_key_down_once()) {
        m_always_show_cursor->toggle();
    }

    if (m_startup_menu_auto_hide_done) {
        return;
    }

    if (m_remember_menu_state->value() || !g_framework->is_drawing_ui()) {
        m_startup_menu_auto_hide_done = true;
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (m_startup_menu_open_time == std::chrono::steady_clock::time_point{}) {
        m_startup_menu_open_time = now;
        return;
    }

    if (now - m_startup_menu_open_time >= STARTUP_MENU_AUTO_HIDE_DELAY) {
        m_startup_menu_auto_hide_done = true;
        g_framework->set_draw_ui(false, false);
    }
}

void REFrameworkConfig::on_config_load(const utility::Config& cfg) {
    for (IModValue& option : m_options) {
        option.config_load(cfg);
    }

    XeFGCompatibility::set_debug_log_enabled(m_debug_log->value());

    if (m_remember_menu_state->value()) {
        g_framework->set_draw_ui(m_menu_open->value(), false);
    }
    
    g_framework->set_font(m_font_file->value());
    const auto saved_font_size = m_ui_font_size->value() > 0.0f
        ? m_ui_font_size->value()
        : static_cast<float>(m_font_size->value());
    g_framework->set_font_size_for_display(saved_font_size, static_cast<float>(m_ui_monitor_height->value()));
}

void REFrameworkConfig::on_config_save(utility::Config& cfg) {
    for (IModValue& option : m_options) {
        option.config_save(cfg);
    }
}
