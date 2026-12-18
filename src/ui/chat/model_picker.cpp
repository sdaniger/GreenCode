#include "internal.hpp"

#include <algorithm>
#include <cctype>

namespace greencode::ui::chat {
namespace {

constexpr float kPickerW = 400.f;
constexpr float kTabBarH = 42.f;
constexpr float kSearchH = 38.f;
constexpr float kRowH = 34.f;
constexpr float kListPadY = 6.f;
constexpr float kMaxListH = 340.f;
constexpr float kEffortHeaderH = 28.f;
constexpr float kSliderRowH = 34.f;
constexpr float kCompactRowH = 36.f;
constexpr float kCompactDrawerH = 38.f;
constexpr float kPad = 8.f;

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string resolve_active_harness(const ChatCtx& ctx, std::string_view tab) {
    if (!tab.empty() && tab != "all" && tab != "favorites") {
        return std::string(tab);
    }
    std::string b = current_backend(ctx);
    if (!b.empty() && b != "native") return b;
    std::string prov = model_provider(current_model_spec(ctx));
    if (prov == "anthropic") return "claude";
    if (prov == "openai") return "codex";
    if (prov == "google" || prov == "gemini") return "google";
    if (prov == "xai") return "grok";
    if (prov == "mistral") return "vibe";
    return "native";
}

std::string badge_key_for_tab(std::string_view tab) {
    if (tab == "claude") return "anthropic";
    if (tab == "codex") return "openai";
    if (tab == "vibe") return "mistral";
    if (tab == "grok") return "xai";
    return std::string(tab);  // "antigravity", "google", "opencode", "pi", "omp", "hermes", etc.
}

Color tab_accent_color(std::string_view tab, const Theme& tk) {
    if (tab == "claude" || tab == "anthropic") return Color::hex(0xE87848);
    if (tab == "codex" || tab == "openai") return Color::hex(0x10A37F);
    if (tab == "antigravity") return Color::hex(0x4285F4);
    if (tab == "google" || tab == "gemini") return Color::hex(0x6366F1);
    if (tab == "vibe" || tab == "mistral") return Color::hex(0xF59E0B);
    if (tab == "cursor") return Color::hex(0xC8C8CC);
    if (tab == "opencode") return Color::hex(0xE8E8EA);
    if (tab == "pi") return Color::hex(0xA855F7);
    if (tab == "omp") return Color::hex(0x2DD4BF);
    if (tab == "hermes") return Color::hex(0xF97316);
    return tk.accent;
}

std::string pretty_effort_name(std::string_view v) {
    std::string lo = to_lower_ascii(v);
    if (lo == "off") return "Off";
    if (lo == "minimal") return "Minimal";
    if (lo == "low") return "Low";
    if (lo == "medium") return "Medium";
    if (lo == "high") return "High";
    if (lo == "xhigh" || lo == "very_high") return "XHigh";
    if (lo == "max") return "Max";
    return "High";
}

bool is_favorite_model(const Config& cfg, std::string_view spec) {
    return std::find(cfg.favorite_models.begin(), cfg.favorite_models.end(), spec) !=
           cfg.favorite_models.end();
}

const BackendCfg* find_enabled_backend(const Config& cfg, std::string_view name) {
    for (const auto& b : cfg.backends) {
        if (b.name == name && b.available && b.enabled) return &b;
    }
    return nullptr;
}

// Parse a picker entry spec into (backend_prefix, sub_model, is_bare_backend).
struct ParsedSpec {
    const BackendCfg* backend = nullptr;
    std::string backend_name;
    std::string sub_model;
    bool bare_backend = false;
};

ParsedSpec parse_picker_spec(const Config& cfg, std::string_view spec) {
    ParsedSpec out;
    auto slash = spec.find('/');
    if (slash == std::string_view::npos) {
        out.backend = find_enabled_backend(cfg, spec);
        if (out.backend) {
            out.backend_name = std::string(spec);
            out.bare_backend = true;
        }
        return out;
    }
    std::string_view prefix = spec.substr(0, slash);
    out.backend = find_enabled_backend(cfg, prefix);
    if (out.backend) {
        out.backend_name = std::string(prefix);
        out.sub_model = std::string(spec.substr(slash + 1));
    }
    return out;
}

std::string short_harness_tag(std::string_view id) {
    if (id == "claude") return "Claude";
    if (id == "codex") return "Codex";
    if (id == "antigravity") return "Agy";
    if (id == "opencode") return "OpenCode";
    if (id == "hermes") return "Hermes";
    if (id == "vibe") return "Vibe";
    if (id == "gemini") return "Gemini";
    if (id == "omp") return "OMP";
    if (id == "pi") return "Pi";
    if (id == "cursor") return "Cursor";
    return std::string(id);
}

std::vector<std::string> build_dynamic_tabs(const Config& cfg) {
    std::vector<std::string> tabs = {"favorites", "all"};
    auto add_tab = [&](const std::string& id) {
        if (std::find(tabs.begin(), tabs.end(), id) == tabs.end()) tabs.push_back(id);
    };

    auto has_provider_models = [&](std::string_view pname) {
        auto it = cfg.providers.find(std::string(pname));
        return it != cfg.providers.end() && it->second.enabled && !it->second.models.empty();
    };
    auto has_backend = [&](std::string_view bname) {
        for (const auto& b : cfg.backends) {
            if (b.name == bname && b.available && b.enabled) return true;
        }
        return false;
    };

    // Preferred ordering of configured/installed harnesses & providers (deduplicated)
    if (has_backend("codex") || has_provider_models("openai")) add_tab("codex");
    if (has_backend("claude") || has_provider_models("anthropic")) add_tab("claude");
    if (has_backend("antigravity")) add_tab("antigravity");
    if (has_backend("gemini")) add_tab("gemini");
    else if (has_provider_models("google")) add_tab("google");
    if (has_backend("vibe") || has_provider_models("mistral")) add_tab("vibe");

    // Append any remaining installed & enabled backends (opencode, pi, omp, hermes, cursor, etc.)
    for (const auto& b : cfg.backends) {
        if (b.available && b.enabled) add_tab(b.name);
    }
    // Append any remaining enabled providers with configured models (ollama, deepseek, etc.)
    for (const auto& [pname, p] : cfg.providers) {
        if (!p.enabled || p.models.empty()) continue;
        if (pname == "anthropic" || pname == "openai" || pname == "google" || pname == "mistral") continue;
        add_tab(pname);
    }
    return tabs;
}

Color mode_color(const Theme& tk, PermissionMode m) {
    switch (m) {
        case PermissionMode::Full: return tk.full_access;
        case PermissionMode::Ask: return tk.text_secondary;
        case PermissionMode::Plan: return tk.purple;
        case PermissionMode::ReadOnly: return tk.text_tertiary;
    }
    return tk.text_secondary;
}

const char* mode_label(PermissionMode m) {
    switch (m) {
        case PermissionMode::Full: return "Full access";
        case PermissionMode::Ask: return "Ask before edits";
        case PermissionMode::Plan: return "Plan mode";
        case PermissionMode::ReadOnly: return "Read-only";
    }
    return "Ask before edits";
}

}  // namespace

void render_model_picker(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    const Theme& tk = r.theme();
    AppState& st = ctx.state;
    ModelPickerState& mp = ctx.model_picker;

    const Color synara_orange = Color::hex(0xE87848);
    const Color track_bg = tk.variant == ThemeVariant::Dark ? Color::hex(0x2B2B2E) : Color::hex(0xDCDCE0);
    const Color pill_bg = tk.variant == ThemeVariant::Dark ? Color::hex(0x28282B) : Color::hex(0xE4E4E8);
    const Color hairline = tk.border.with_alpha(0.65f);

    std::vector<std::string> tabs = build_dynamic_tabs(st.cfg);
    if (mp.active_tab.empty() ||
        std::find(tabs.begin(), tabs.end(), mp.active_tab) == tabs.end()) {
        // Default to "all" so every configured model and installed harness is immediately visible
        mp.active_tab = "all";
    }

    const std::string active_harness = resolve_active_harness(ctx, mp.active_tab);
    const auto levels = Config::harness_effort_levels(active_harness);
    const bool show_effort_slider = !levels.empty();

    // --- Filter models for active tab + search query ---
    std::vector<std::string> raw_models = st.cfg.models_for_harness(mp.active_tab);
    std::string q_lo = to_lower_ascii(mp.search_query);
    std::vector<std::string> filtered;
    for (const std::string& m : raw_models) {
        if (q_lo.empty()) {
            filtered.push_back(m);
            continue;
        }
        std::string raw_lo = to_lower_ascii(m);
        std::string hum_lo = to_lower_ascii(humanize_model(m));
        std::string disp_lo = to_lower_ascii(Config::harness_display_name(m));
        ParsedSpec ps = parse_picker_spec(st.cfg, m);
        std::string opt_lo = ps.backend
            ? to_lower_ascii(st.cfg.model_display_name(ps.backend_name, ps.sub_model))
            : std::string{};
        if (raw_lo.find(q_lo) != std::string::npos ||
            hum_lo.find(q_lo) != std::string::npos ||
            disp_lo.find(q_lo) != std::string::npos ||
            (!opt_lo.empty() && opt_lo.find(q_lo) != std::string::npos)) {
            filtered.push_back(m);
        }
    }
    mp.visible_models = filtered;

    // --- Compute popover geometry (strictly clamped within viewport bounds) ---
    const float list_content_h =
        2.f * kListPadY + std::max(1.f, static_cast<float>(filtered.size())) * kRowH;
    const float list_h = std::min(list_content_h, kMaxListH);
    const float effort_h = show_effort_slider ? (kEffortHeaderH + kSliderRowH + 10.f) : 0.f;
    const float footer_h = effort_h + kCompactRowH + (mp.compact_drawer_open ? kCompactDrawerH : 0.f) + 2.f;
    const float bottom = ctx.tray_rect.y - 8.f;
    const float avail_above = std::max(240.f, bottom - (bounds.y + 8.f));
    const float max_total_h = std::min(avail_above, std::max(260.f, bounds.h - 40.f));
    const float actual_list_h = std::max(84.f, std::min(list_h, max_total_h - kTabBarH - kSearchH - footer_h));
    const float pop_h = kTabBarH + kSearchH + actual_list_h + footer_h;

    float x = ctx.model_button_rect.x;
    if (x + kPickerW > bounds.x + bounds.w - 8.f) x = bounds.x + bounds.w - 8.f - kPickerW;
    if (x < bounds.x + 8.f) x = bounds.x + 8.f;
    float pop_y = std::max(bounds.y + 8.f, bottom - pop_h);
    Rect pop{x, pop_y, kPickerW, pop_h};
    ctx.model_picker_rect = pop;

    const float max_scroll = std::max(0.f, list_content_h - actual_list_h);
    mp.scroll = clampf(mp.scroll, 0.f, max_scroll);

    // Popover frame
    r.push_quad(pop, tk.popover_bg, 14.f, 1.f, tk.popover_border, 24.f);

    // =========================================================================
    // 1. Dynamic Top Harness Icon Tab Bar (★ + All + configured/installed harnesses + '+')
    // =========================================================================
    const float plus_w = 32.f;
    const float tabs_avail_w = pop.w - plus_w - 10.f;
    const float tab_w = std::min(38.f, tabs_avail_w / static_cast<float>(std::max<size_t>(1, tabs.size())));
    float tx = pop.x + 6.f;
    for (const std::string& tab : tabs) {
        Rect trect{tx, pop.y + 2.f, tab_w, kTabBarH - 2.f};
        const bool active = (tab == mp.active_tab);
        const float cx = trect.x + trect.w * 0.5f;
        const float cy = trect.y + trect.h * 0.5f - 1.f;
        if (tab == "favorites") {
            const Color sc = active ? synara_orange : tk.text_tertiary;
            const float fsz = 14.5f;
            const float sw = text_width(r, "★", fsz, FontStyle::Ui);
            draw_text(r, "★", cx - sw * 0.5f, cy - nat_line_h(r, fsz, FontStyle::Ui) * 0.5f, fsz, sc,
                      FontStyle::Ui);
        } else if (tab == "all") {
            const Color sc = active ? tk.foreground : tk.text_tertiary;
            r.draw_icon(IconId::Grid, Rect{cx - 7.5f, cy - 7.5f, 15.f, 15.f}, sc);
        } else {
            const Color ic = active ? tab_accent_color(tab, tk) : tk.text_secondary;
            r.draw_provider_badge(badge_key_for_tab(tab), Rect{cx - 8.5f, cy - 8.5f, 17.f, 17.f}, ic);
        }
        if (active) {
            const float uw = std::min(20.f, tab_w - 8.f);
            Rect underline{cx - uw * 0.5f, pop.y + kTabBarH - 3.f, uw, 2.5f};
            r.push_quad(underline, synara_orange, 1.25f);
        }
        ctx.add_hit(trect, HitKind::PickerTabSelect, 0, tab);
        tx += tab_w;
    }

    // Far-right '+' button
    Rect plus_rect{pop.x + pop.w - plus_w, pop.y + 4.f, plus_w - 4.f, kTabBarH - 8.f};
    r.draw_icon(IconId::Plus,
                Rect{plus_rect.x + (plus_rect.w - 14.f) * 0.5f, plus_rect.y + (plus_rect.h - 14.f) * 0.5f,
                     14.f, 14.f},
                tk.text_tertiary);
    ctx.add_hit(plus_rect, HitKind::PickerAddHarness);

    // Tab bar bottom divider
    r.push_line(Point{pop.x + 1.f, pop.y + kTabBarH}, Point{pop.x + pop.w - 1.f, pop.y + kTabBarH}, 1.f,
                hairline);

    // =========================================================================
    // 2. Search Bar ("Search models...")
    // =========================================================================
    Rect search_rect{pop.x, pop.y + kTabBarH, pop.w, kSearchH};
    const float scy = search_rect.y + search_rect.h * 0.5f;
    r.draw_icon(IconId::Search, Rect{search_rect.x + 14.f, scy - 7.f, 14.f, 14.f}, tk.text_tertiary);
    const float search_text_x = search_rect.x + 36.f;
    const float search_fs = metrics::TEXT_UI_SM;
    const float search_lh = nat_line_h(r, search_fs, FontStyle::Ui);
    if (mp.search_query.empty()) {
        std::string ph = (mp.active_tab == "all")
            ? "Search all models & harnesses..."
            : ("Search " + Config::harness_display_name(mp.active_tab) + "...");
        draw_text(r, ph, search_text_x, scy - search_lh * 0.5f, search_fs, tk.text_tertiary, FontStyle::Ui);
    } else {
        draw_text(r, mp.search_query, search_text_x, scy - search_lh * 0.5f, search_fs, tk.foreground,
                  FontStyle::Ui);
    }
    if (mp.search_focused && std::fmod(ctx.anim_t, 1.06f) < 0.53f) {
        float caret_x = search_text_x + text_width(r, mp.search_query, search_fs, FontStyle::Ui);
        r.push_quad(Rect{caret_x + 1.f, scy - search_lh * 0.45f, 1.5f, search_lh * 0.9f}, synara_orange, 0.5f);
    }
    ctx.add_hit(search_rect, HitKind::PickerSearchFocus);

    // Search bar bottom divider
    r.push_line(Point{pop.x + 1.f, search_rect.y + kSearchH},
                Point{pop.x + pop.w - 1.f, search_rect.y + kSearchH}, 1.f, hairline);

    // =========================================================================
    // 3. Scrollable Model & Harness List
    // =========================================================================
    Rect list_rect{pop.x + 1.f, search_rect.y + kSearchH, pop.w - 2.f, actual_list_h};
    r.push_clip(list_rect);

    const std::string cur_model = current_model_spec(ctx);
    const std::string cur_backend = current_backend(ctx);
    const float row_fs = metrics::TEXT_UI_SM;
    const float row_lh = nat_line_h(r, row_fs, FontStyle::Ui);

    if (filtered.empty()) {
        const char* empty_msg =
            (mp.active_tab == "favorites") ? "No favorite models yet (click ☆)" : "No matching models";
        draw_text(r, empty_msg, list_rect.x + 14.f,
                  list_rect.y + kListPadY + (kRowH - row_lh) * 0.5f, row_fs, tk.text_tertiary, FontStyle::Ui);
    } else {
        float y = list_rect.y + kListPadY - mp.scroll;
        const bool show_harness_pill = (mp.active_tab == "all" || mp.active_tab == "favorites");
        for (size_t i = 0; i < filtered.size(); ++i) {
            const std::string& spec = filtered[i];
            if (y + kRowH >= list_rect.y && y <= list_rect.y + list_rect.h) {
                Rect row_rect{list_rect.x + 6.f, y, list_rect.w - 14.f, kRowH};
                ParsedSpec ps = parse_picker_spec(st.cfg, spec);
                bool selected = false;
                if (ps.bare_backend) {
                    selected = (cur_backend == ps.backend_name && cur_model.empty());
                } else if (ps.backend) {
                    selected = (cur_backend == ps.backend_name && cur_model == ps.sub_model);
                } else {
                    selected = (cur_backend == "native" && cur_model == spec);
                }
                if (selected) {
                    r.push_quad(row_rect, tk.list_active, 8.f);
                }
                const float cy = y + kRowH * 0.5f;

                // Left provider/harness icon badge
                std::string badge_id = ps.backend ? ps.backend_name : model_provider(spec);
                r.draw_provider_badge(badge_id, Rect{row_rect.x + 8.f, cy - 7.5f, 15.f, 15.f},
                                      tab_accent_color(badge_id, tk));

                // Right-side star button (favorite toggle)
                Rect star_rect{row_rect.x + row_rect.w - 28.f, y + 3.f, 24.f, kRowH - 6.f};
                const bool fav = is_favorite_model(st.cfg, spec);
                const char* star_glyph = fav ? "★" : "☆";
                const Color star_col = fav ? synara_orange : tk.text_tertiary;
                const float sfs = 13.5f;
                const float sw = text_width(r, star_glyph, sfs, FontStyle::Ui);
                draw_text(r, star_glyph, star_rect.x + (star_rect.w - sw) * 0.5f,
                          cy - nat_line_h(r, sfs, FontStyle::Ui) * 0.5f, sfs, star_col, FontStyle::Ui);

                // Shortcut pill (⌘1 .. ⌘9)
                float right_edge = star_rect.x - 6.f;
                if (i < 9) {
                    std::string shortcut = "⌘" + std::to_string(i + 1);
                    const float pfs = metrics::TEXT_UI_2XS;
                    const float pw = std::max(34.f, text_width(r, shortcut, pfs, FontStyle::UiMedium) + 14.f);
                    const float ph = 20.f;
                    Rect pill{right_edge - pw, cy - ph * 0.5f, pw, ph};
                    r.push_quad(pill, pill_bg, ph * 0.5f);
                    const float stw = text_width(r, shortcut, pfs, FontStyle::UiMedium);
                    draw_text(r, shortcut, pill.x + (pill.w - stw) * 0.5f,
                              pill.y + (pill.h - nat_line_h(r, pfs, FontStyle::UiMedium)) * 0.5f, pfs,
                              tk.text_tertiary, FontStyle::UiMedium);
                    right_edge = pill.x - 8.f;
                }

                // Harness source pill in "All" / "Favorites" views
                if (show_harness_pill) {
                    std::string htag = ps.backend ? short_harness_tag(ps.backend_name) : "API";
                    const float tfs = 10.f;
                    const float tw = text_width(r, htag, tfs, FontStyle::UiMedium) + 10.f;
                    const float th = 18.f;
                    Rect tpill{right_edge - tw, cy - th * 0.5f, tw, th};
                    r.push_quad(tpill, pill_bg, 5.f, 1.f, tk.border.with_alpha(0.45f));
                    draw_text(r, htag, tpill.x + 5.f,
                              tpill.y + (th - nat_line_h(r, tfs, FontStyle::UiMedium)) * 0.5f, tfs,
                              tk.text_tertiary, FontStyle::UiMedium);
                    right_edge = tpill.x - 6.f;
                }

                // Model or Harness label
                const float label_x = row_rect.x + 30.f;
                const float max_label_w = std::max(60.f, right_edge - label_x);
                std::string label;
                if (ps.bare_backend) {
                    label = Config::harness_display_name(ps.backend_name);
                } else if (ps.backend) {
                    label = st.cfg.model_display_name(ps.backend_name, ps.sub_model);
                    if (label.empty()) label = humanize_model(ps.sub_model);
                } else {
                    label = humanize_model(spec);
                }
                label = truncate_to_width(r, label, row_fs, selected ? FontStyle::UiSemiBold : FontStyle::Ui,
                                          max_label_w);
                draw_text(r, label, label_x, cy - row_lh * 0.5f, row_fs,
                          selected ? tk.foreground : tk.text_secondary,
                          selected ? FontStyle::UiSemiBold : FontStyle::Ui);

                // Click hits (set_active_model handles bare backends, backend/model, and native models)
                Rect select_rect{row_rect.x, row_rect.y, star_rect.x - row_rect.x, row_rect.h};
                ctx.add_hit_clipped(select_rect, list_rect, HitKind::ModelSelect, 0, spec);
                ctx.add_hit_clipped(star_rect, list_rect, HitKind::PickerFavoriteToggle, 0, spec);
            }
            y += kRowH;
        }
        // Subtle scrollbar thumb when list overflows
        if (max_scroll > 0.f && list_content_h > 0.f) {
            const float track_h = std::max(1.f, list_rect.h - 8.f);
            const float thumb_h = std::max(24.f, track_h * (actual_list_h / list_content_h));
            const float thumb_y = list_rect.y + 4.f + (track_h - thumb_h) * (mp.scroll / max_scroll);
            r.push_quad(Rect{list_rect.x + list_rect.w - 5.f, thumb_y, 3.f, thumb_h},
                        tk.text_tertiary.with_alpha(0.35f), 1.5f);
        }
    }
    r.pop_clip();

    // =========================================================================
    // 4. Harness-Compliant Bottom Footer
    //    - Effort slider ONLY when this harness natively supports effort levels
    //    - Auto-compact row scoped to the active harness's own token limits
    // =========================================================================
    float fy = list_rect.y + list_rect.h;
    if (show_effort_slider) {
        r.push_line(Point{pop.x + 1.f, fy}, Point{pop.x + pop.w - 1.f, fy}, 1.f, hairline);
        fy += 6.f;

        std::string cur_eff = to_lower_ascii(st.cfg.effective_effort(active_harness).value_or("high"));
        size_t active_idx = levels.size() > 1 ? levels.size() / 2 : 0;
        for (size_t i = 0; i < levels.size(); ++i) {
            if (to_lower_ascii(levels[i]) == cur_eff) {
                active_idx = i;
                break;
            }
        }

        // Effort header: bolt left, orange level label center, reset icon right
        Rect eff_hdr{pop.x + 12.f, fy, pop.w - 24.f, kEffortHeaderH};
        const float eh_cy = eff_hdr.y + eff_hdr.h * 0.5f;
        draw_text(r, "⚡", eff_hdr.x, eh_cy - nat_line_h(r, 13.f, FontStyle::Ui) * 0.5f, 13.f,
                  tk.text_tertiary, FontStyle::Ui);

        std::string eff_text = pretty_effort_name(levels[active_idx]);
        const float efs = metrics::TEXT_UI_SM;
        const float etw = text_width(r, eff_text, efs, FontStyle::UiSemiBold);
        draw_text(r, eff_text, eff_hdr.x + (eff_hdr.w - etw) * 0.5f,
                  eh_cy - nat_line_h(r, efs, FontStyle::UiSemiBold) * 0.5f, efs, synara_orange,
                  FontStyle::UiSemiBold);

        Rect reset_rect{eff_hdr.x + eff_hdr.w - 22.f, eff_hdr.y + 3.f, 22.f, eff_hdr.h - 6.f};
        r.draw_icon(IconId::Refresh,
                    Rect{reset_rect.x + 4.f, reset_rect.y + (reset_rect.h - 13.f) * 0.5f, 13.f, 13.f},
                    tk.text_tertiary);
        ctx.add_hit(reset_rect, HitKind::PickerEffortReset, 0, active_harness);
        fy += kEffortHeaderH;

        // N-step segmented pill slider matching this harness's exact effort count
        const float slider_h = 24.f;
        Rect track{pop.x + 12.f, fy + (kSliderRowH - slider_h) * 0.5f, pop.w - 24.f, slider_h};
        r.push_quad(track, track_bg, slider_h * 0.5f);

        const size_t n_steps = std::max<size_t>(2, levels.size());
        const float step_margin = slider_h * 0.5f;
        const float usable_w = std::max(1.f, track.w - 2.f * step_margin);
        auto dot_x = [&](size_t idx) -> float {
            return track.x + step_margin + usable_w * (static_cast<float>(idx) / static_cast<float>(n_steps - 1));
        };

        const float thumb_cx = dot_x(active_idx);
        const float fill_w = std::max(slider_h, (thumb_cx - track.x) + slider_h * 0.5f);
        Rect fill_rect{track.x, track.y, std::min(track.w, fill_w), slider_h};
        r.push_quad(fill_rect, synara_orange, slider_h * 0.5f);

        const float dot_r = 2.5f;
        const float track_cy = track.y + track.h * 0.5f;
        for (size_t i = 0; i < n_steps; ++i) {
            const float dx = dot_x(i);
            if (i != active_idx) {
                Color dc = (i < active_idx) ? Color::rgba(1.f, 1.f, 1.f, 0.78f) : tk.text_tertiary.with_alpha(0.65f);
                r.push_quad(Rect{dx - dot_r, track_cy - dot_r, dot_r * 2.f, dot_r * 2.f}, dc, dot_r);
            }
            const float seg_w = track.w / static_cast<float>(n_steps);
            Rect seg{track.x + static_cast<float>(i) * seg_w, fy, seg_w, kSliderRowH};
            ctx.add_hit(seg, HitKind::EffortSelect, static_cast<uint32_t>(i),
                        active_harness + ":" + levels[i]);
        }

        const float thumb_d = slider_h + 2.f;
        Rect thumb{thumb_cx - thumb_d * 0.5f, track_cy - thumb_d * 0.5f, thumb_d, thumb_d};
        r.push_quad(thumb, Color::hex(0xFFFFFF), thumb_d * 0.5f, 0.f, Color{}, 6.f);
        fy += kSliderRowH + 4.f;
    }

    // Inline Auto-compact threshold preset drawer (Synara-style: Auto / 200K / 400K / 1M / Off)
    if (mp.compact_drawer_open) {
        r.push_line(Point{pop.x + 1.f, fy}, Point{pop.x + pop.w - 1.f, fy}, 1.f, hairline);
        static const char* kPresets[] = {"Auto", "200K", "400K", "1M", "Off"};
        static const uint64_t kVals[] = {0, 200000, 400000, 1000000, 0};
        const HarnessSettings hs = st.cfg.effective_harness(active_harness);
        const float gap = 6.f;
        const float inner_w = pop.w - 24.f;
        const float pw = (inner_w - 4.f * gap) / 5.f;
        const float ph = 24.f;
        const float py = fy + (kCompactDrawerH - ph) * 0.5f;
        for (int i = 0; i < 5; ++i) {
            Rect p{pop.x + 12.f + static_cast<float>(i) * (pw + gap), py, pw, ph};
            bool sel = false;
            if (i == 0) sel = hs.compaction_enabled && hs.auto_compact_mode;
            else if (i == 4) sel = !hs.compaction_enabled;
            else sel = hs.compaction_enabled && !hs.auto_compact_mode && hs.compact_at == kVals[i];
            r.push_quad(p, sel ? Color::mix(synara_orange, tk.popover_bg, 0.25f) : pill_bg, 6.f,
                        sel ? 1.f : 0.f, sel ? synara_orange : Color{});
            const float pfs = 10.5f;
            const float tw = text_width(r, kPresets[i], pfs, FontStyle::UiMedium);
            draw_text(r, kPresets[i], p.x + (p.w - tw) * 0.5f,
                      p.y + (p.h - nat_line_h(r, pfs, FontStyle::UiMedium)) * 0.5f, pfs,
                      sel ? tk.foreground : tk.text_secondary, FontStyle::UiMedium);
            ctx.add_hit(p, HitKind::PickerCompactPreset, static_cast<uint32_t>(i), active_harness);
        }
        fy += kCompactDrawerH;
    }

    // Auto-compact footer row: "Auto-compact" left, "Auto (<Harness Name>) >" right
    r.push_line(Point{pop.x + 1.f, fy}, Point{pop.x + pop.w - 1.f, fy}, 1.f, hairline);
    Rect compact_row{pop.x + 4.f, fy + 1.f, pop.w - 8.f, kCompactRowH};
    const float ccy = compact_row.y + compact_row.h * 0.5f;
    const float cfs = metrics::TEXT_UI_SM;
    const float clh = nat_line_h(r, cfs, FontStyle::Ui);

    draw_text(r, "Auto-compact", compact_row.x + 8.f, ccy - clh * 0.5f, cfs, tk.foreground, FontStyle::Ui);

    const HarnessSettings hs = st.cfg.effective_harness(active_harness);
    const std::string hname = Config::harness_display_name(active_harness);
    std::string status_str;
    if (!hs.compaction_enabled) {
        status_str = "Off (" + hname + ")";
    } else if (hs.auto_compact_mode) {
        status_str = "Auto (" + hname + ")";
    } else {
        status_str = format_count(hs.compact_at) + " (" + hname + ")";
    }
    const float chev_w = 12.f;
    const float st_w = text_width(r, status_str, cfs, FontStyle::Ui);
    const float right_x = compact_row.x + compact_row.w - 8.f;
    draw_text(r, status_str, right_x - chev_w - 4.f - st_w, ccy - clh * 0.5f, cfs, tk.text_tertiary,
              FontStyle::Ui);
    r.draw_icon(mp.compact_drawer_open ? IconId::ChevronDown : IconId::ChevronRightSm,
                Rect{right_x - chev_w, ccy - 6.f, 12.f, 12.f}, tk.text_tertiary);
    ctx.add_hit(compact_row, HitKind::PickerCompactRow, 0, active_harness);
}

void render_mode_menu(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    const Theme& tk = r.theme();
    static const PermissionMode kModes[] = {
        PermissionMode::Full,
        PermissionMode::Ask,
        PermissionMode::Plan,
        PermissionMode::ReadOnly,
    };
    const PermissionMode cur = current_mode(ctx);

    const float w = 230.f;
    const float row_h = 30.f;
    const float h = 2.f * kPad + 4.f * row_h;
    float x = ctx.mode_button_rect.x;
    if (x + w > bounds.x + bounds.w - 8.f) x = bounds.x + bounds.w - 8.f - w;
    if (x < bounds.x + 8.f) x = bounds.x + 8.f;
    const float bottom = ctx.tray_rect.y - 8.f;
    Rect pop{x, bottom - h, w, h};
    ctx.mode_menu_rect = pop;

    r.push_quad(pop, tk.popover_bg, 12.f, 1.f, tk.popover_border, 20.f);
    const float size = metrics::TEXT_UI_SM;
    for (size_t i = 0; i < 4; ++i) {
        Rect row{pop.x + 4.f, pop.y + kPad + static_cast<float>(i) * row_h, w - 8.f, row_h};
        const bool sel = (kModes[i] == cur);
        if (sel) r.push_quad(row, tk.list_active, 7.f);
        const float cy = row.y + row_h * 0.5f;
        Color col = mode_color(tk, kModes[i]);
        r.draw_icon(IconId::Shield, Rect{row.x + 8.f, cy - 6.5f, 13.f, 13.f}, col);
        draw_text(r, mode_label(kModes[i]), row.x + 27.f,
                  cy - nat_line_h(r, size, FontStyle::Ui) * 0.5f, size,
                  sel ? tk.foreground : tk.text_secondary,
                  sel ? FontStyle::UiSemiBold : FontStyle::Ui);
        if (sel) {
            r.draw_icon(IconId::Check, Rect{row.x + row.w - 20.f, cy - 6.f, 12.f, 12.f}, tk.success);
        }
        ctx.add_hit(row, HitKind::ModeSelect, static_cast<uint32_t>(i));
    }
}

}  // namespace greencode::ui::chat
