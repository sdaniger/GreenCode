#include "internal.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <vector>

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

// ---- Providers tab: harness CLIs + API keys ---------------------------------
// Hit rects are recorded while rendering and consumed by the next click, so
// render and hit-testing cannot drift apart.
struct Hit {
    Rect rect;
    std::function<void(AppState&)> action;
};
std::vector<Hit> g_hits;
float g_scroll = 0.f;
float g_content_h = 0.f;
std::string g_edit_provider;  // API provider whose key field is focused
std::string g_edit_buffer;
std::map<std::string, AuthStatus> g_auth;  // cached: Keychain lookups are too slow per frame

const AuthStatus& cached_status(const std::string& prov, const Config& cfg) {
    auto it = g_auth.find(prov);
    if (it == g_auth.end()) it = g_auth.emplace(prov, AuthStore::status(prov, cfg)).first;
    return it->second;
}

// Opens Terminal.app running `cmd` in a login shell (so the user's PATH applies).
void run_in_terminal(const std::string& name, const std::string& cmd) {
    auto path = std::filesystem::temp_directory_path() / ("greencode-" + name + ".command");
    {
        std::ofstream f(path, std::ios::trunc);
        f << "#!/bin/zsh -l\n" << cmd << "\necho\necho 'Done - close this window and press Rescan in GreenCode.'\n";
    }
    std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
    std::string open_cmd = "open -a Terminal '" + path.string() + "'";
    (void)std::system(open_cmd.c_str());
}

Rect hit_button(IRenderer& r, float right, float cy, std::string_view label, bool primary,
                std::function<void(AppState&)> action) {
    auto& th = r.theme();
    Size ts = r.measure_text(label, metrics::TEXT_UI_SM, FontStyle::UiMedium);
    Rect btn = {right - ts.w - 20.f, cy - 13.f, ts.w + 20.f, 26.f};
    r.push_quad(btn, primary ? th.btn_primary_bg : th.btn_secondary_bg, metrics::RADIUS_SM);
    r.push_clipped_text(label, btn, metrics::TEXT_UI_SM,
                        primary ? th.btn_primary_fg : th.foreground, FontStyle::UiMedium, true);
    g_hits.push_back({btn, std::move(action)});
    return btn;
}

void draw_badge(IRenderer& r, Point at, std::string_view text, Color c) {
    Size bs = r.measure_text(text, metrics::TEXT_UI_2XS, FontStyle::Ui);
    Rect badge = {at.x, at.y, bs.w + 14.f, 18.f};
    r.push_quad(badge, c.with_alpha(0.15f), metrics::RADIUS_SM);
    r.push_clipped_text(text, badge, metrics::TEXT_UI_2XS, c, FontStyle::Ui, true);
}

void save_key(AppState& st) {
    auto res = AuthStore::set_secret(g_edit_provider, g_edit_buffer);
    if (res.ok) st.push_toast("API key saved", g_edit_provider);
    else st.push_toast("Save failed", res.err, true);
    g_auth.erase(g_edit_provider);
    g_edit_provider.clear();
    g_edit_buffer.clear();
}

void render_providers(IRenderer& r, Rect bounds, AppState& state, float& y) {
    auto& th = r.theme();
    Rect content = bounds.inset(kCardPadding, 0.f);
    const float right = content.right() - 12.f;

    // --- Coding agents (harness CLIs) ---
    draw_section_header(r, y, content, "Coding agents (CLI harnesses)", th);
    r.push_text("1. Install the CLI   2. Sign in (opens Terminal)   3. Pick it in the composer's model picker",
                {content.x + kCardPadding, y - 4.f}, metrics::TEXT_UI_XS, th.text_tertiary);
    hit_button(r, right, y - 18.f, "Rescan", false, [](AppState& st) {
        st.cfg.detect_installed_backends();
        g_auth.clear();
        st.push_toast("Harnesses rescanned");
    });
    y += 20.f;

    for (const HarnessDef& h : harness_defs()) {
        const BackendCfg* b = nullptr;
        for (const auto& c : state.cfg.backends)
            if (c.name == h.name) b = &c;
        const bool installed = b && b->available;
        Rect row = {content.x, y, content.w, 52.f};
        r.push_quad(row, th.card_bg, metrics::RADIUS_MD);
        r.push_text(h.label, {row.x + kCardPadding, row.y + 8.f}, metrics::TEXT_UI_SM,
                    th.foreground, FontStyle::UiSemiBold);

        std::string badge = installed ? "installed" : "not installed";
        Color bc = installed ? th.success : th.text_tertiary;
        // Only Claude/Codex logins are readable without spawning the CLI.
        if (installed && (h.name == std::string_view("claude") || h.name == std::string_view("codex"))) {
            const auto& as = cached_status(h.name[1] == 'l' ? "anthropic" : "openai", state.cfg);
            if (as.signed_in && (as.source == "claude-cli" || as.source == "codex-cli"))
                badge = "signed in";
        }
        draw_badge(r, {row.x + kCardPadding, row.y + 28.f}, badge, bc);
        Size ls = r.measure_text(h.label, metrics::TEXT_UI_SM, FontStyle::UiSemiBold);
        r.push_text(std::string("$ ") + h.login, {row.x + kCardPadding + ls.w + 12.f, row.y + 10.f},
                    metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::Mono);

        const float cy = row.y + row.h * 0.5f;
        if (installed) {
            std::string name = h.name, login = h.login;
            hit_button(r, right, cy, "Sign in", true,
                       [name, login](AppState&) { run_in_terminal(name, login); });
        } else {
            std::string url = h.docs_url;
            hit_button(r, right, cy, "Install guide", false,
                       [url](AppState& st) { st.open_link(url); });
        }
        y += 52.f + 6.f;
    }

    y += kSectionGap;

    // --- API keys ---
    draw_section_header(r, y, content, "API keys (direct providers)", th);
    for (const ApiProviderDef& p : api_provider_defs()) {
        const std::string name = p.name;
        const bool editing = g_edit_provider == name;
        Rect row = {content.x, y, content.w, 52.f};
        r.push_quad(row, th.card_bg, metrics::RADIUS_MD, editing ? 1.f : 0.f,
                    editing ? th.border_focus : Color{});
        r.push_text(p.label, {row.x + kCardPadding, row.y + 8.f}, metrics::TEXT_UI_SM,
                    th.foreground, FontStyle::UiSemiBold);
        const float cy = row.y + row.h * 0.5f;

        if (*p.env == '\0') {
            draw_badge(r, {row.x + kCardPadding, row.y + 28.f}, "no key needed", th.text_tertiary);
            std::string url = p.key_url;
            hit_button(r, right, cy, "Download", false, [url](AppState& st) { st.open_link(url); });
            y += 52.f + 6.f;
            continue;
        }

        if (editing) {
            Rect field = {row.x + 170.f, row.y + 12.f, row.w - 170.f - 150.f, 28.f};
            r.push_quad(field, th.content_bg, metrics::RADIUS_SM, 1.f, th.border);
            std::string shown = g_edit_buffer.empty()
                ? std::string("Paste key (") + p.env + ")  -  Enter to save, Esc to cancel"
                : std::string(std::min<size_t>(g_edit_buffer.size(), 48), '*');
            r.push_clipped_text(shown, field.inset(8.f, 0.f), metrics::TEXT_UI_SM,
                                g_edit_buffer.empty() ? th.text_tertiary : th.foreground,
                                FontStyle::Mono, false);
            Rect cancel = hit_button(r, right, cy, "Cancel", false, [](AppState&) {
                g_edit_provider.clear();
                g_edit_buffer.clear();
            });
            hit_button(r, cancel.x - 6.f, cy, "Save", true, [](AppState& st) {
                if (!g_edit_buffer.empty()) save_key(st);
            });
            g_hits.push_back({row, [](AppState&) {}});  // clicks inside the row keep focus
            y += 52.f + 6.f;
            continue;
        }

        const AuthStatus& st = cached_status(name, state.cfg);
        draw_badge(r, {row.x + kCardPadding, row.y + 28.f},
                   st.signed_in ? "connected via " + st.label : std::string("not configured"),
                   st.signed_in ? th.success : th.text_tertiary);

        Rect set = hit_button(r, right, cy, st.signed_in ? "Change key" : "Add key", !st.signed_in,
                              [name](AppState&) {
                                  g_edit_provider = name;
                                  g_edit_buffer.clear();
                              });
        std::string url = p.key_url;
        Rect get = hit_button(r, set.x - 6.f, cy, "Get key", false,
                              [url](AppState& s) { s.open_link(url); });
        if (st.signed_in && (st.source == "keychain" || st.source == "auth.json")) {
            hit_button(r, get.x - 6.f, cy, "Remove", false, [name](AppState& s) {
                auto res = AuthStore::clear_secret(name);
                if (!res.ok) s.push_toast("Remove failed", res.err, true);
                g_auth.erase(name);
            });
        }
        y += 52.f + 6.f;
    }

    y += kSectionGap;
    Rect import_row = {content.x, y, content.w, kRowHeight};
    hit_button(r, right, import_row.y + kRowHeight * 0.5f, "Import Claude/Codex CLI logins", false,
               [](AppState& st) {
                   auto result = AuthStore::import_cli_logins();
                   g_auth.clear();
                   if (result.ok) st.push_toast("CLI logins imported");
                   else st.push_toast("Import failed", result.err, true);
               });
    y += kRowHeight + kCardPadding;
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

}  // namespace

void render_settings_page(IRenderer& r, Rect bounds, AppState& state) {
    if (bounds.empty()) return;
    auto& th = r.theme();

    // Tab bar across the top.
    Rect tab_bar = {bounds.x, bounds.y, bounds.w, kTabBarHeight};
    r.push_quad(tab_bar, th.content_bg);

    static constexpr SettingsTab kTabs[] = {
        SettingsTab::General, SettingsTab::Providers, SettingsTab::Models,
        SettingsTab::Permissions, SettingsTab::Appearance,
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

    g_hits.clear();
    if (state.settings_tab != SettingsTab::Providers) g_scroll = 0.f;  // other tabs hit-test unscrolled
    float y = content.y + kCardPadding - g_scroll;
    const float y0 = y;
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
    }

    g_content_h = y - y0 + kCardPadding;
    r.pop_clip();
}

bool handle_settings_event(const InputEvent& ev, Rect bounds, AppState& state) {
    if (bounds.empty()) return false;

    Rect tab_bar = {bounds.x, bounds.y, bounds.w, kTabBarHeight};

    if (ev.type == InputEvent::Type::MouseDown && tab_bar.contains(ev.pos)) {
        static constexpr SettingsTab kTabs[] = {
            SettingsTab::General, SettingsTab::Providers, SettingsTab::Models,
            SettingsTab::Permissions, SettingsTab::Appearance,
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

    if (state.settings_tab == SettingsTab::Providers) {
        if (ev.type == InputEvent::Type::Scroll && content.contains(ev.pos)) {
            g_scroll = std::clamp(g_scroll - ev.delta.y, 0.f, std::max(0.f, g_content_h - content.h));
            return true;
        }
        if (!g_edit_provider.empty() && ev.type == InputEvent::Type::TextInput) {
            g_edit_buffer += ev.text;
            return true;
        }
        if (!g_edit_provider.empty() && ev.type == InputEvent::Type::KeyDown) {
            if (ev.key == KeyCode::Escape) {
                g_edit_provider.clear();
                g_edit_buffer.clear();
            } else if (ev.key == KeyCode::Enter) {
                if (!g_edit_buffer.empty()) save_key(state);
            } else if (ev.key == KeyCode::Backspace) {
                if (!g_edit_buffer.empty()) g_edit_buffer.pop_back();  // keys are ASCII
            } else if (ev.mods.cmd && ev.key == KeyCode::Char && ev.codepoint == 'v' && state.window) {
                std::string clip = state.window->clipboard_get();
                std::erase_if(clip, [](unsigned char c) { return std::isspace(c); });
                g_edit_buffer += clip;
            }
            return true;
        }
    }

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
            case SettingsTab::Providers:
                for (auto it = g_hits.begin(); it != g_hits.end(); ++it) {
                    if (it->rect.contains(ev.pos)) {
                        auto action = it->action;  // the action may clear g_hits via re-render
                        action(state);
                        return true;
                    }
                }
                g_edit_provider.clear();
                g_edit_buffer.clear();
                return true;
        }
        return false;
    }

    return false;
}

}  // namespace greencode::ui
