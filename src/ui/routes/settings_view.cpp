#include "internal.hpp"

#include <algorithm>

#include "greencode/core/auth.hpp"
#include "greencode/ui/app.hpp"

namespace greencode::ui {

namespace {

constexpr float kTabBarHeight = 40.f;
constexpr float kRowHeight = 40.f;
constexpr float kSectionGap = 24.f;
constexpr float kCardPadding = 16.f;
constexpr float kLabelWidth = 180.f;

// Rough text width approximation for hit-testing (avoids needing IRenderer in events).
float approx_text_width(std::string_view s, float font_size) {
    return static_cast<float>(s.size()) * font_size * 0.55f;
}

const char* settings_tab_label(SettingsTab tab) {
    switch (tab) {
        case SettingsTab::General: return "General";
        case SettingsTab::Providers: return "Providers";
        case SettingsTab::Models: return "Models";
        case SettingsTab::Permissions: return "Permissions";
        case SettingsTab::Appearance: return "Appearance";
        case SettingsTab::Backends: return "Backends";
    }
    return "";
}

// Simple toggle switch rendering. Returns the toggle rect for hit-testing.
Rect draw_toggle(IRenderer& r, Rect bounds, bool on, const Theme& th) {
    float w = 36.f, h = 20.f;
    Rect toggle = {bounds.right() - w - 8.f,
                   bounds.y + (bounds.h - h) * 0.5f, w, h};
    Color bg = on ? th.accent : th.border_heavy;
    r.push_quad(toggle, bg, h * 0.5f);
    float knob_x = on ? toggle.right() - h + 2.f : toggle.x + 2.f;
    r.push_quad({knob_x, toggle.y + 2.f, h - 4.f, h - 4.f},
                Color::rgba(1, 1, 1, 1), (h - 4.f) * 0.5f);
    return toggle;
}

Rect draw_button(IRenderer& r, Rect bounds, std::string_view label,
                 bool primary, const Theme& th) {
    Size ts = r.measure_text(label, metrics::TEXT_UI_SM, FontStyle::UiMedium);
    float w = ts.w + 24.f;
    Rect btn = {bounds.right() - w - 8.f,
                bounds.y + (bounds.h - 26.f) * 0.5f, w, 26.f};
    r.push_quad(btn, primary ? th.btn_primary_bg : th.btn_secondary_bg,
                metrics::RADIUS_SM);
    r.push_clipped_text(label, btn, metrics::TEXT_UI_SM,
                        primary ? th.btn_primary_fg : th.foreground,
                        FontStyle::UiMedium, true);
    return btn;
}

void draw_section_header(IRenderer& r, float& y, Rect bounds,
                         std::string_view title, const Theme& th) {
    r.push_text(title, {bounds.x + kCardPadding, y}, metrics::TEXT_UI_SM,
                th.text_tertiary, FontStyle::UiSemiBold);
    y += 24.f;
}

void draw_row_label(IRenderer& r, Rect row, std::string_view label,
                    std::string_view detail, const Theme& th) {
    r.push_clipped_text(label,
                        {row.x + kCardPadding, row.y, kLabelWidth, row.h * 0.5f},
                        metrics::TEXT_UI_SM, th.foreground, FontStyle::Ui, true);
    if (!detail.empty()) {
        r.push_clipped_text(detail,
                            {row.x + kCardPadding, row.y + row.h * 0.5f,
                             row.w - kCardPadding * 2.f, row.h * 0.5f},
                            metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::Ui, true);
    }
}

// ---- Per-tab renderers ---------------------------------------------------

void render_general(IRenderer& r, Rect bounds, AppState& state, float& y) {
    auto& th = r.theme();
    auto& cfg = state.cfg;
    Rect content = bounds.inset(kCardPadding, 0.f);

    draw_section_header(r, y, content, "Model", th);

    // Active model.
    Rect row = {content.x, y, content.w, kRowHeight};
    r.push_quad(row, th.card_bg, metrics::RADIUS_MD);
    draw_row_label(r, row, "Active model", cfg.model, th);
    y += kRowHeight + 8.f;

    // Subagent model.
    row = {content.x, y, content.w, kRowHeight};
    r.push_quad(row, th.card_bg, metrics::RADIUS_MD);
    draw_row_label(r, row, "Subagent model",
                   cfg.subagent_model.value_or("(same as active)"), th);
    y += kRowHeight + kSectionGap;

    draw_section_header(r, y, content, "Context", th);

    // Compact threshold.
    row = {content.x, y, content.w, kRowHeight};
    r.push_quad(row, th.card_bg, metrics::RADIUS_MD);
    draw_row_label(r, row, "Compact threshold",
                   std::to_string(cfg.compact_at) + " tokens", th);
    y += kRowHeight + 8.f;

    // Sandbox toggle.
    row = {content.x, y, content.w, kRowHeight};
    r.push_quad(row, th.card_bg, metrics::RADIUS_MD);
    draw_row_label(r, row, "Shell sandbox",
                   "Restrict bash tool to workspace", th);
    draw_toggle(r, row, cfg.sandbox, th);
    y += kRowHeight + kSectionGap;

    draw_section_header(r, y, content, "Updates", th);

    row = {content.x, y, content.w, kRowHeight};
    r.push_quad(row, th.card_bg, metrics::RADIUS_MD);
    draw_row_label(r, row, "Update repository",
                   cfg.update_repo.value_or("(disabled)"), th);
    y += kRowHeight + kSectionGap;

    // Save button.
    Rect save_row = {content.x, y, content.w, kRowHeight};
    draw_button(r, save_row, "Save Changes", true, th);
    y += kRowHeight;
}

void render_providers(IRenderer& r, Rect bounds, AppState& state, float& y) {
    auto& th = r.theme();
    Rect content = bounds.inset(kCardPadding, 0.f);

    static const char* kProviders[] = {
        "anthropic", "openai", "mistral", "google", "openrouter", "ollama",
    };

    draw_section_header(r, y, content, "API Keys", th);

    for (const char* prov : kProviders) {
        AuthStatus st = AuthStore::status(prov, state.cfg);
        Rect row = {content.x, y, content.w, 56.f};
        r.push_quad(row, th.card_bg, metrics::RADIUS_MD);

        // Provider name.
        r.push_text(prov, {row.x + kCardPadding, row.y + 8.f},
                    metrics::TEXT_UI_SM, th.foreground, FontStyle::UiSemiBold);

        // Status badge.
        Color badge_color = st.signed_in ? th.success : th.text_tertiary;
        std::string badge_text = st.signed_in ? ("via " + st.source) : "not configured";
        Size bs = r.measure_text(badge_text, metrics::TEXT_UI_2XS, FontStyle::Ui);
        Rect badge = {row.x + kCardPadding, row.y + 28.f, bs.w + 16.f, 18.f};
        r.push_quad(badge, badge_color.with_alpha(0.15f), metrics::RADIUS_SM);
        r.push_clipped_text(badge_text, badge, metrics::TEXT_UI_2XS,
                            badge_color, FontStyle::Ui, true);

        // Save / Clear buttons.
        Rect clear_btn = draw_button(r, row, "Clear", false, th);
        Rect save_btn = {clear_btn.x - 56.f, clear_btn.y, 52.f, clear_btn.h};
        r.push_quad(save_btn, th.btn_secondary_bg, metrics::RADIUS_SM);
        r.push_clipped_text("Save", save_btn, metrics::TEXT_UI_SM,
                            th.foreground, FontStyle::UiMedium, true);

        y += 56.f + 8.f;
    }

    y += kSectionGap;

    // Import CLI logins button.
    Rect import_row = {content.x, y, content.w, kRowHeight};
    draw_button(r, import_row, "Import Claude/Codex CLI Logins", false, th);
    y += kRowHeight;
}

void render_models(IRenderer& r, Rect bounds, AppState& state, float& y) {
    auto& th = r.theme();
    auto& cfg = state.cfg;
    Rect content = bounds.inset(kCardPadding, 0.f);

    draw_section_header(r, y, content, "Default Model", th);

    Rect row = {content.x, y, content.w, kRowHeight};
    r.push_quad(row, th.card_bg, metrics::RADIUS_MD);
    draw_row_label(r, row, "Model", cfg.model, th);
    y += kRowHeight + kSectionGap;

    draw_section_header(r, y, content, "Reasoning Effort", th);

    static const char* kEfforts[] = {"low", "medium", "high", "max"};
    std::string current = cfg.effort.value_or("medium");
    for (const char* effort : kEfforts) {
        Rect erow = {content.x, y, content.w, 36.f};
        bool selected = (current == effort);
        r.push_quad(erow, selected ? th.list_active : th.card_bg,
                    metrics::RADIUS_MD);
        r.draw_icon(selected ? IconId::Check : IconId::MoreDots,
                    {erow.x + 10.f, erow.y + 10.f, 16.f, 16.f},
                    selected ? th.accent : th.text_tertiary);
        r.push_clipped_text(effort, {erow.x + 34.f, erow.y, erow.w - 40.f, erow.h},
                            metrics::TEXT_UI_SM,
                            selected ? th.foreground : th.text_secondary,
                            FontStyle::Ui, true);
        y += 36.f + 4.f;
    }
    y += kSectionGap;

    draw_section_header(r, y, content, "Model Catalog", th);

    auto models = cfg.all_picker_models();
    size_t max_show = std::min<size_t>(models.size(), 12);
    for (size_t i = 0; i < max_show; ++i) {
        Rect mrow = {content.x, y, content.w, 30.f};
        r.push_quad(mrow, th.card_bg, metrics::RADIUS_SM);
        r.push_clipped_text(models[i], mrow.inset(10.f, 0.f),
                            metrics::TEXT_UI_SM, th.text_secondary,
                            FontStyle::Mono, true);
        y += 30.f + 2.f;
    }
    if (models.size() > max_show) {
        r.push_text("... and " + std::to_string(models.size() - max_show) + " more",
                    {content.x + 10.f, y}, metrics::TEXT_UI_XS, th.text_tertiary);
        y += 20.f;
    }
}

void render_permissions(IRenderer& r, Rect bounds, AppState& state, float& y) {
    auto& th = r.theme();
    auto& cfg = state.cfg;
    Rect content = bounds.inset(kCardPadding, 0.f);

    draw_section_header(r, y, content, "Permission Mode", th);

    struct ModeCard {
        PermissionMode mode;
        const char* label;
        const char* detail;
    };
    static const ModeCard kModes[] = {
        {PermissionMode::Ask, "Ask", "Prompt before each tool execution"},
        {PermissionMode::Full, "Full", "Auto-approve all tool calls"},
        {PermissionMode::Plan, "Plan", "Read-only with plan approval"},
        {PermissionMode::ReadOnly, "Read Only", "Block all write operations"},
    };

    for (const auto& mc : kModes) {
        Rect row = {content.x, y, content.w, 52.f};
        bool selected = (cfg.mode == mc.mode);
        r.push_quad(row, selected ? th.list_active : th.card_bg,
                    metrics::RADIUS_MD, selected ? 1.5f : 0.f,
                    selected ? th.accent : Color{});
        r.draw_icon(selected ? IconId::Check : IconId::Shield,
                    {row.x + 12.f, row.y + 16.f, 20.f, 20.f},
                    selected ? th.accent : th.text_tertiary);
        r.push_text(mc.label, {row.x + 40.f, row.y + 8.f},
                    metrics::TEXT_UI_SM,
                    selected ? th.foreground : th.text_secondary,
                    FontStyle::UiSemiBold);
        r.push_text(mc.detail, {row.x + 40.f, row.y + 26.f},
                    metrics::TEXT_UI_XS, th.text_tertiary);
        y += 52.f + 6.f;
    }

    y += kSectionGap;

    draw_section_header(r, y, content, "Sandbox", th);
    Rect row = {content.x, y, content.w, kRowHeight};
    r.push_quad(row, th.card_bg, metrics::RADIUS_MD);
    draw_row_label(r, row, "Shell sandbox",
                   "Restrict bash to workspace directory", th);
    draw_toggle(r, row, cfg.sandbox, th);
    y += kRowHeight;
}

void render_appearance(IRenderer& r, Rect bounds, AppState& state, float& y) {
    auto& th = r.theme();
    Rect content = bounds.inset(kCardPadding, 0.f);

    draw_section_header(r, y, content, "Theme", th);

    struct ThemeCard {
        ThemeVariant variant;
        const char* label;
    };
    static const ThemeCard kThemes[] = {
        {ThemeVariant::Dark, "Dark"},
        {ThemeVariant::Light, "Light"},
    };

    float card_w = (content.w - 12.f) * 0.5f;
    float cx = content.x;
    for (const auto& tc : kThemes) {
        Rect card = {cx, y, card_w, 80.f};
        bool selected = (state.theme_variant == tc.variant);
        Theme preview_th = Theme::for_variant(tc.variant);

        r.push_quad(card, preview_th.content_bg, metrics::RADIUS_LG,
                    selected ? 2.f : 1.f,
                    selected ? th.accent : th.border);

        // Mini preview bars.
        r.push_quad({card.x + 8.f, card.y + 8.f, card.w - 16.f, 12.f},
                    preview_th.card_bg, metrics::RADIUS_SM);
        r.push_quad({card.x + 8.f, card.y + 24.f, (card.w - 16.f) * 0.6f, 8.f},
                    preview_th.accent, metrics::RADIUS_SM);
        r.push_quad({card.x + 8.f, card.y + 36.f, card.w - 16.f, 8.f},
                    preview_th.border, metrics::RADIUS_SM);

        r.push_clipped_text(tc.label,
                            {card.x, card.y + 52.f, card.w, 20.f},
                            metrics::TEXT_UI_SM,
                            selected ? th.foreground : th.text_secondary,
                            FontStyle::UiMedium, true);

        cx = card.right() + 12.f;
    }
    y += 80.f + kSectionGap;

    // Toggle button.
    Rect toggle_row = {content.x, y, content.w, kRowHeight};
    draw_button(r, toggle_row, "Toggle Theme", true, th);
    y += kRowHeight;
}

void render_backends(IRenderer& r, Rect bounds, AppState& state, float& y) {
    auto& th = r.theme();
    auto& cfg = state.cfg;
    Rect content = bounds.inset(kCardPadding, 0.f);

    draw_section_header(r, y, content, "External CLI Backends", th);

    static const char* kBackendNames[] = {
        "claude", "codex", "vibe", "opencode", "pi", "hermes",
    };

    for (const char* name : kBackendNames) {
        // Find in cfg.backends or check availability.
        bool available = false;
        bool enabled = false;
        for (const auto& b : cfg.backends) {
            if (b.name == name) {
                available = b.available;
                enabled = b.enabled;
                break;
            }
        }
        if (!available) {
            available = Config::find_executable(name).has_value();
        }

        Rect row = {content.x, y, content.w, 44.f};
        r.push_quad(row, th.card_bg, metrics::RADIUS_MD);

        Color dot = available ? th.success : th.text_tertiary;
        r.push_quad({row.x + 12.f, row.y + 18.f, 8.f, 8.f}, dot, 4.f);

        r.push_text(name, {row.x + 28.f, row.y + 10.f},
                    metrics::TEXT_UI_SM, th.foreground, FontStyle::UiMedium);

        std::string status = available
            ? (enabled ? "installed" : "installed (disabled)")
            : "not installed";
        r.push_text(status, {row.x + 28.f, row.y + 26.f},
                    metrics::TEXT_UI_XS, th.text_tertiary);

        y += 44.f + 6.f;
    }

    y += kSectionGap;

    draw_section_header(r, y, content, "Default Backend", th);
    Rect row = {content.x, y, content.w, kRowHeight};
    r.push_quad(row, th.card_bg, metrics::RADIUS_MD);
    draw_row_label(r, row, "Backend", "native", th);
    y += kRowHeight;
}

}  // namespace

void render_settings_page(IRenderer& r, Rect bounds, AppState& state) {
    if (bounds.empty()) return;
    auto& th = r.theme();

    // Tab bar across the top.
    Rect tab_bar = {bounds.x, bounds.y, bounds.w, kTabBarHeight};
    r.push_quad(tab_bar, th.content_bg);

    static constexpr SettingsTab kTabs[] = {
        SettingsTab::General, SettingsTab::Providers, SettingsTab::Models,
        SettingsTab::Permissions, SettingsTab::Appearance, SettingsTab::Backends,
    };

    float tx = tab_bar.x + 16.f;
    for (SettingsTab tab : kTabs) {
        const char* label = settings_tab_label(tab);
        Size ls = r.measure_text(label, metrics::TEXT_UI_SM, FontStyle::UiMedium);
        Rect tab_rect = {tx, tab_bar.y + 4.f, ls.w + 20.f, kTabBarHeight - 8.f};
        bool active = (state.settings_tab == tab);
        if (active) {
            r.push_quad(tab_rect, th.card_bg, metrics::RADIUS_SM);
        }
        r.push_clipped_text(label, tab_rect, metrics::TEXT_UI_SM,
                            active ? th.foreground : th.text_tertiary,
                            active ? FontStyle::UiSemiBold : FontStyle::Ui, true);
        tx = tab_rect.right() + 4.f;
    }

    Rect sep = {bounds.x, tab_bar.bottom(), bounds.w, 1.f};
    r.push_quad(sep, th.border);

    // Content area.
    Rect content = {bounds.x, sep.bottom(), bounds.w, bounds.bottom() - sep.bottom()};
    if (content.empty()) return;

    r.push_clip(content);

    float y = content.y + kCardPadding;
    Rect scroll_content = {content.x, content.y, content.w, content.h};

    switch (state.settings_tab) {
        case SettingsTab::General:
            render_general(r, scroll_content, state, y);
            break;
        case SettingsTab::Providers:
            render_providers(r, scroll_content, state, y);
            break;
        case SettingsTab::Models:
            render_models(r, scroll_content, state, y);
            break;
        case SettingsTab::Permissions:
            render_permissions(r, scroll_content, state, y);
            break;
        case SettingsTab::Appearance:
            render_appearance(r, scroll_content, state, y);
            break;
        case SettingsTab::Backends:
            render_backends(r, scroll_content, state, y);
            break;
    }

    r.pop_clip();
}

bool handle_settings_event(const InputEvent& ev, Rect bounds, AppState& state) {
    if (bounds.empty()) return false;

    Rect tab_bar = {bounds.x, bounds.y, bounds.w, kTabBarHeight};

    if (ev.type == InputEvent::Type::MouseDown && tab_bar.contains(ev.pos)) {
        static constexpr SettingsTab kTabs[] = {
            SettingsTab::General, SettingsTab::Providers, SettingsTab::Models,
            SettingsTab::Permissions, SettingsTab::Appearance, SettingsTab::Backends,
        };
        // Approximate tab hit-testing (matches render layout).
        float tx = tab_bar.x + 16.f;
        for (SettingsTab tab : kTabs) {
            const char* label = settings_tab_label(tab);
            float approx_w = static_cast<float>(std::char_traits<char>::length(label)) * 7.f + 20.f;
            Rect tab_rect = {tx, tab_bar.y + 4.f, approx_w, kTabBarHeight - 8.f};
            if (tab_rect.contains(ev.pos)) {
                state.settings_tab = tab;
                return true;
            }
            tx = tab_rect.right() + 4.f;
        }
        return true;
    }

    Rect sep = {bounds.x, tab_bar.bottom(), bounds.w, 1.f};
    Rect content = {bounds.x, sep.bottom(), bounds.w, bounds.bottom() - sep.bottom()};

    if (ev.type == InputEvent::Type::MouseDown && content.contains(ev.pos)) {
        float y = content.y + kCardPadding;
        Rect inner = content.inset(kCardPadding, 0.f);

        switch (state.settings_tab) {
            case SettingsTab::General: {
                // Skip to save button (approximate position).
                y += 24.f + kRowHeight + 8.f + kRowHeight + kSectionGap;  // Model section
                y += 24.f + kRowHeight + 8.f + kRowHeight + kSectionGap;  // Context section
                y += 24.f + kRowHeight + kSectionGap;                      // Updates section
                Rect save_row = {inner.x, y, inner.w, kRowHeight};
                float ts = approx_text_width("Save Changes", metrics::TEXT_UI_SM);
                Rect btn = {save_row.right() - ts - 8.f,
                            save_row.y + (kRowHeight - 26.f) * 0.5f, ts, 26.f};
                if (btn.contains(ev.pos)) {
                    auto result = state.cfg.save();
                    if (result.ok) {
                        state.push_toast("Settings saved");
                    } else {
                        state.push_toast("Save failed", result.err, true);
                    }
                    return true;
                }
                // Sandbox toggle.
                y = content.y + kCardPadding + 24.f + kRowHeight + 8.f + kRowHeight + kSectionGap + 24.f + kRowHeight + 8.f;
                Rect sandbox_row = {inner.x, y, inner.w, kRowHeight};
                Rect toggle = {sandbox_row.right() - 44.f,
                               sandbox_row.y + (kRowHeight - 20.f) * 0.5f, 36.f, 20.f};
                if (toggle.contains(ev.pos)) {
                    state.cfg.sandbox = !state.cfg.sandbox;
                    return true;
                }
                break;
            }
            case SettingsTab::Appearance: {
                // Theme cards.
                y += 24.f;
                float card_w = (inner.w - 12.f) * 0.5f;
                Rect dark_card = {inner.x, y, card_w, 80.f};
                Rect light_card = {inner.x + card_w + 12.f, y, card_w, 80.f};
                if (dark_card.contains(ev.pos)) {
                    if (state.theme_variant != ThemeVariant::Dark) state.toggle_theme();
                    return true;
                }
                if (light_card.contains(ev.pos)) {
                    if (state.theme_variant != ThemeVariant::Light) state.toggle_theme();
                    return true;
                }
                // Toggle button below.
                y += 80.f + kSectionGap;
                Rect toggle_row = {inner.x, y, inner.w, kRowHeight};
                float ts = approx_text_width("Toggle Theme", metrics::TEXT_UI_SM);
                Rect btn = {toggle_row.right() - ts - 8.f,
                            toggle_row.y + (kRowHeight - 26.f) * 0.5f, ts, 26.f};
                if (btn.contains(ev.pos)) {
                    state.toggle_theme();
                    return true;
                }
                break;
            }
            case SettingsTab::Permissions: {
                y += 24.f;
                static constexpr PermissionMode kModes[] = {
                    PermissionMode::Ask, PermissionMode::Full,
                    PermissionMode::Plan, PermissionMode::ReadOnly,
                };
                for (PermissionMode m : kModes) {
                    Rect row = {inner.x, y, inner.w, 52.f};
                    if (row.contains(ev.pos)) {
                        state.set_active_mode(m);
                        return true;
                    }
                    y += 52.f + 6.f;
                }
                break;
            }
            case SettingsTab::Models: {
                y += 24.f + kRowHeight + kSectionGap + 24.f;
                static const char* kEfforts[] = {"low", "medium", "high", "max"};
                for (const char* effort : kEfforts) {
                    Rect row = {inner.x, y, inner.w, 36.f};
                    if (row.contains(ev.pos)) {
                        state.set_active_effort(effort);
                        return true;
                    }
                    y += 36.f + 4.f;
                }
                break;
            }
            case SettingsTab::Providers: {
                y += 24.f;
                // Import button at the bottom.
                float import_y = y + 6.f * 64.f + kSectionGap;
                Rect import_row = {inner.x, import_y, inner.w, kRowHeight};
                float ts = approx_text_width("Import Claude/Codex CLI Logins", metrics::TEXT_UI_SM);
                Rect btn = {import_row.right() - ts - 8.f,
                            import_row.y + (kRowHeight - 26.f) * 0.5f, ts, 26.f};
                if (btn.contains(ev.pos)) {
                    auto result = AuthStore::import_cli_logins();
                    if (result.ok) {
                        state.push_toast("CLI logins imported");
                    } else {
                        state.push_toast("Import failed", result.err, true);
                    }
                    return true;
                }
                break;
            }
            case SettingsTab::Backends:
                break;
        }
        return false;
    }

    return false;
}

}  // namespace greencode::ui
