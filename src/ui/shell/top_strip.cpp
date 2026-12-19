// ShellView orchestration (construction, render_frame, render_overlays,
// handle_event) plus the TopStrip chrome: 3-zone Synara layout with leading
// nav cluster (Zone A), thread tab pills + trailing toolbar (Zone B), and
// right-dock tabs (Zone C). The flush unified container frame lives here too.
//
// ShellView's own methods live here because render_frame composes the whole
// frame; the per-section render/event methods are defined in rail.cpp,
// sidebar.cpp, palette.cpp, toasts.cpp, and shortcuts_modal.cpp.

#include "internal.hpp"

#include <algorithm>
#include <mutex>
#include <vector>

namespace greencode::ui {
namespace {

// Last mods seen on a pointer event + when (ms). Guards: g_pointer_mods_mu.
std::mutex g_pointer_mods_mu;
Modifiers g_pointer_mods;
uint64_t g_pointer_mods_ms = 0;

void draw_chrome_button(IRenderer& r, const Theme& tk, Rect rc, IconId icon, bool hovered,
                        Color fg, bool fill_active, float icon_size = 15.f) {
    if (fill_active) {
        r.push_quad(rc, tk.list_active, metrics::RADIUS_SM, 0.5f, tk.rail_inset_border);
    } else if (hovered) {
        r.push_quad(rc, tk.list_hover, metrics::RADIUS_SM);
    }
    r.draw_icon(icon, shell::centered_rect(rc, icon_size, icon_size), fg);
}

void toggle_right_tab(AppState& st, RightTab tab) {
    if (st.right_dock_open && st.right_tab == tab) {
        st.right_dock_open = false;
    } else {
        st.right_tab = tab;
        st.right_dock_open = true;
    }
}

// Draw a 1px vertical hairline of `height` px centered vertically in the strip.
void draw_strip_divider(IRenderer& r, float x, const Rect& strip, float height, Color color) {
    const float y = strip.y + (strip.h - height) * 0.5f;
    r.push_quad({x, y, 1.f, height}, color);
}

}  // namespace

namespace shell {

// Thread-tab strip geometry — declared in internal.hpp. Pure layout: no
// drawing, no hit registration; render_top_strip consumes the entries, and
// the headless harness verifies the narrow-width behavior directly.
std::vector<TabStripEntry> layout_thread_tabs(const AppState& st, IRenderer& r,
                                              float tabs_left, float tabs_right,
                                              float strip_y, float strip_h) {
    std::vector<TabStripEntry> out;
    const size_t n = st.tabs.size();
    if (n == 0) return out;

    const float pill_y = strip_y + (strip_h - kTabHeight) * 0.5f;
    const float limit = tabs_right - kTabStripTrailingWidth;  // pills must end here
    const float avail = std::max(0.f, limit - tabs_left);

    const auto is_active = [&](size_t i) {
        return st.route == RouteKind::Thread && st.active_session_id == st.tabs[i].session_id;
    };

    // Desired widths (the wide-layout sizes).
    std::vector<float> widths(n);
    float total = 0.f;
    for (size_t i = 0; i < n; ++i) {
        const TabItem& tab = st.tabs[i];
        const std::string title = tab.title.empty() ? "New thread" : tab.title;
        const float title_w = r.measure_text(title, metrics::TEXT_UI_SM, FontStyle::Ui).w;
        // badge(14) + gap(6) + title + gap(6) + close(16) + padding(14)
        const float w = 14.f + 14.f + 6.f + title_w + 6.f + 16.f + 8.f;
        widths[i] = std::clamp(w, kTabMinWidth, kTabMaxWidth);
        total += widths[i];
    }
    if (n > 1) total += kTabGap * static_cast<float>(n - 1);

    // Over budget: shrink widest-first. Inactive tabs yield down to
    // kTabNarrowMinWidth first; the active tab keeps kTabActiveMinWidth and
    // yields last so it always stays clearly labeled.
    if (total > avail) {
        for (int iter = 0; iter < 512 && total > avail; ++iter) {
            size_t widest = n;  // n == "none"
            for (size_t i = 0; i < n; ++i) {
                if (is_active(i) || widths[i] <= kTabNarrowMinWidth + 0.01f) continue;
                if (widest == n || widths[i] > widths[widest]) widest = i;
            }
            if (widest == n) {
                for (size_t i = 0; i < n; ++i) {
                    if (!is_active(i) || widths[i] <= kTabActiveMinWidth + 0.01f) continue;
                    if (widest == n || widths[i] > widths[widest]) widest = i;
                }
            }
            if (widest == n) break;
            const float floor_w = is_active(widest) ? kTabActiveMinWidth : kTabNarrowMinWidth;
            const float delta = std::min(widths[widest] - floor_w, total - avail);
            widths[widest] -= delta;
            total -= delta;
        }
    }

    // Lay out left-to-right. Pills that no longer fit are hidden (reachable
    // via the overflow chevron / command palette) instead of collapsing into
    // unlabeled icons; the active tab is never hidden — it is clamped into
    // the remaining space.
    float tx = tabs_left;
    for (size_t i = 0; i < n; ++i) {
        const TabItem& tab = st.tabs[i];
        TabStripEntry e;
        e.index = i;
        e.session_id = tab.session_id;
        e.title = tab.title.empty() ? "New thread" : tab.title;
        e.active = is_active(i);
        float w = widths[i];
        if (tx + w > limit + 0.5f) {
            if (!e.active) {
                e.hidden = true;
                out.push_back(std::move(e));
                continue;
            }
            w = std::max(0.f, limit - tx);
            if (w < 24.f) {
                e.hidden = true;
                out.push_back(std::move(e));
                continue;
            }
        }
        e.compact = w < kTabCompactWidth;
        e.pill = {tx, pill_y, w, kTabHeight};
        e.close = {e.pill.right() - 20.f, e.pill.y + (e.pill.h - 14.f) * 0.5f, 14.f, 14.f};
        // Title area. Normal pills reserve badge(27) + close(24); compact
        // pills drop the badge and keep the same stable close reserve, so
        // hovering never re-clips the label.
        const float title_x = e.pill.x + (e.compact ? 8.f : 27.f);
        const float title_w = std::max(0.f, e.pill.right() - 24.f - title_x);
        if (title_w > 4.f) {
            e.shown_title = ellipsize(r, e.title, title_w, metrics::TEXT_UI_SM, FontStyle::Ui);
        }
        out.push_back(std::move(e));
        tx += w + kTabGap;
    }
    return out;
}

}  // namespace shell

// ---------------------------------------------------------------------------
// ShellView lifecycle
// ---------------------------------------------------------------------------

ShellView::ShellView(AppState& state) : impl_(std::make_unique<Impl>(state)) {}

ShellView::~ShellView() {
    if (impl_ && impl_->quota_cache) {
        impl_->quota_cache->destroyed.store(true, std::memory_order_release);
    }
}

// ---------------------------------------------------------------------------
// Frame composition — Synara flush unified container
// ---------------------------------------------------------------------------

void ShellView::render_frame(IRenderer& r, Size viewport, Rect& out_main_rect,
                             Rect& out_inspector_rect) {
    Impl& impl = *impl_;
    AppState& st = impl.state;
    const Theme& tk = r.theme();
    const shell::ChromeTokens chrome = shell::ChromeTokens::from(tk);

    impl.layout = shell::compute_layout(st, viewport);
    impl.hits = shell::ShellHits{};
    impl.tooltip_text.clear();
    impl.tooltip_anchor = Rect{};
    impl.hits.top_strip = impl.layout.top_strip;
    impl.hits.sidebar_panel = impl.layout.sidebar;
    impl.hits.sidebar_seam = impl.layout.sidebar_seam;
    impl.hits.inspector_seam = impl.layout.inspector_seam;

    const shell::FrameLayout& L = impl.layout;

    // Outer shell backdrop: translucent graphite behind everything.
    r.push_quad({0.f, 0.f, viewport.w, viewport.h}, chrome.rail_shell_bg);

    // Sidebar inset panel: rounded TL+BL only, flush against the rail.
    if (!L.sidebar.empty()) {
        r.push_quad_radii(L.sidebar, chrome.rail_panel_bg,
                          Radii{metrics::INSET_RADIUS, 0.f, 0.f, metrics::INSET_RADIUS}, 0.5f,
                          tk.rail_inset_border);
    }

    // Unified main+inspector card: rounded TR+BR when sidebar open (flush seam
    // on the left), all four corners when the sidebar is closed.
    if (!L.card.empty()) {
        const Radii card_radii = st.sidebar_open
                                     ? Radii{0.f, metrics::INSET_RADIUS, metrics::INSET_RADIUS, 0.f}
                                     : Radii::all(metrics::INSET_RADIUS);
        r.push_quad_radii(L.card, chrome.chat_surface_bg, card_radii, 0.5f,
                          tk.rail_inset_border);
    }

    // Crisp 1px vertical hairline along the sidebar/card flush seam.
    if (st.sidebar_open && !L.card.empty()) {
        r.push_quad({L.card.x, L.card.y, 1.f, L.card.h}, chrome.surface_divider);
    }

    // Crisp 1px vertical hairline along the main/inspector split (zero gap).
    if (!L.inspector.empty()) {
        r.push_quad({L.inspector.x, L.card.y, 1.f, L.card.h}, chrome.surface_divider);
    }

    impl.render_top_strip(r);
    impl.render_rail(r);
    if (st.sidebar_open) impl.render_sidebar(r);

    // Resize seam affordances (visible while dragging or hovering).
    if (!L.sidebar.empty() &&
        (impl.dragging_sidebar || impl.hits.sidebar_seam.contains(impl.mouse))) {
        const Rect s = L.sidebar;
        r.push_quad({s.right() - 1.f, s.y + 10.f, 2.f, std::max(0.f, s.h - 20.f)},
                    tk.border_focus.with_alpha(0.6f), 1.f);
    }
    if (!L.inspector.empty() &&
        (impl.dragging_inspector || impl.hits.inspector_seam.contains(impl.mouse))) {
        const Rect i = L.inspector;
        r.push_quad({i.x - 1.f, i.y + 10.f, 2.f, std::max(0.f, i.h - 20.f)},
                    tk.border_focus.with_alpha(0.6f), 1.f);
    }

    out_main_rect = L.main;
    out_inspector_rect = L.inspector;
}

void ShellView::render_overlays(IRenderer& r, Size viewport) {
    Impl& impl = *impl_;
    impl.layout.viewport = viewport;
    impl.render_toasts(r);
    if (!impl.menu_thread_id.empty()) {
        impl.render_thread_menu(r);
    } else {
        impl.close_thread_menu();  // also resets the snooze drill-in state
        impl.hits.thread_menu_card = Rect{};
        impl.hits.thread_menu_items.clear();
        impl.hits.thread_menu_custom_field = Rect{};
    }
    if (!impl.open_usage_provider.empty()) {
        impl.render_usage_popover(r);
    } else {
        impl.hits.usage_popover_card = Rect{};
        impl.hits.usage_popover_settings = Rect{};
        impl.hits.usage_popover_refresh = Rect{};
    }
    if (impl.state.command_palette_open) {
        impl.render_palette(r);
    } else {
        impl.palette_was_open = false;
    }
    if (impl.state.shortcuts_modal_open) {
        impl.render_shortcuts_modal(r);
    } else {
        impl.shortcuts_was_open = false;
    }
    impl.render_tooltip(r);
}

// ---------------------------------------------------------------------------
// Hover tooltip (full thread title on truncated tabs, full question text on
// "Needs you" rows). Drawn last so it floats above the frame.
// ---------------------------------------------------------------------------

void ShellView::Impl::render_tooltip(IRenderer& r) {
    if (tooltip_text.empty()) return;
    AppState& st = state;
    // Never over modal overlays or open menus/popovers.
    if (st.command_palette_open || st.shortcuts_modal_open || !menu_thread_id.empty() ||
        !open_usage_provider.empty()) {
        return;
    }
    const Theme& tk = r.theme();
    const Size vp = layout.viewport;
    if (vp.w <= 0.f || vp.h <= 0.f) return;

    const float pad_x = 10.f;
    const float pad_y = 7.f;
    const float max_box_w = std::min(420.f, vp.w - 16.f);
    const float text_w = std::max(40.f, max_box_w - 2.f * pad_x);
    const auto lines = r.wrap_text(tooltip_text, text_w, metrics::TEXT_UI_SM, FontStyle::Ui);
    const float lh = r.line_height(metrics::TEXT_UI_SM, FontStyle::Ui);
    const size_t line_count = std::min(lines.size(), static_cast<size_t>(8));
    if (line_count == 0) return;

    float box_w = 48.f;
    for (size_t i = 0; i < line_count; ++i) {
        const std::string_view seg(tooltip_text.data() + lines[i].start,
                                   lines[i].end - lines[i].start);
        box_w = std::max(
            box_w, r.measure_text(seg, metrics::TEXT_UI_SM, FontStyle::Ui).w + 2.f * pad_x);
    }
    box_w = std::min(box_w, max_box_w);
    const float box_h = static_cast<float>(line_count) * lh + 2.f * pad_y;

    float x = std::clamp(tooltip_anchor.x, 8.f, std::max(8.f, vp.w - box_w - 8.f));
    float y = tooltip_anchor.bottom() + 6.f;
    if (y + box_h > vp.h - 8.f) y = tooltip_anchor.y - box_h - 6.f;  // flip above the anchor
    if (y < 8.f) y = 8.f;

    const Rect box{x, y, box_w, box_h};
    r.push_quad_radii(box, tk.editor_bg, Radii::all(8.f), 1.f, tk.border);
    for (size_t i = 0; i < line_count; ++i) {
        const std::string_view seg(tooltip_text.data() + lines[i].start,
                                   lines[i].end - lines[i].start);
        r.push_text(seg, {x + pad_x, y + pad_y + static_cast<float>(i) * lh},
                    metrics::TEXT_UI_SM, tk.foreground, FontStyle::Ui);
    }
}

// ---------------------------------------------------------------------------
// Event dispatch
// ---------------------------------------------------------------------------

Modifiers last_pointer_mods(uint64_t* out_ms) {
    std::lock_guard<std::mutex> lk(g_pointer_mods_mu);
    if (out_ms) *out_ms = g_pointer_mods_ms;
    return g_pointer_mods;
}

bool ShellView::handle_event(const InputEvent& ev, Size viewport) {
    Impl& impl = *impl_;
    AppState& st = impl.state;

    // Remember the mods of the latest pointer event. The model picker's
    // shift-click fan-out reads this (see last_pointer_mods): the frozen chat
    // dispatch drops a click's own mods, and synthetic input (UI automation,
    // accessibility tools) posts modifier flags that never reach the
    // window-server modifier state a live poll would read.
    if (ev.type == InputEvent::Type::MouseMove || ev.type == InputEvent::Type::MouseDown ||
        ev.type == InputEvent::Type::MouseUp) {
        std::lock_guard<std::mutex> lk(g_pointer_mods_mu);
        g_pointer_mods = ev.mods;
        g_pointer_mods_ms = unix_time_ms();
    }

    if (ev.type == InputEvent::Type::MouseMove) impl.mouse = ev.pos;
    if (ev.type == InputEvent::Type::Resize) impl.layout.viewport = ev.size;
    (void)viewport;

    // Modal overlays capture everything first.
    if (st.command_palette_open) {
        const bool handled = impl.event_palette(ev);
        if (!handled && ev.type == InputEvent::Type::MouseDown && ev.button == 0 &&
            !impl.hits.palette_card.contains(ev.pos)) {
            st.command_palette_open = false;
        }
        impl.update_cursor();
        return true;
    }
    if (st.shortcuts_modal_open) {
        const bool handled = impl.event_shortcuts(ev);
        if (!handled && ev.type == InputEvent::Type::MouseDown && ev.button == 0 &&
            !impl.hits.shortcuts_card.contains(ev.pos)) {
            st.shortcuts_modal_open = false;
        }
        impl.update_cursor();
        return true;
    }

    // Sidebar thread menu and inline rename capture input while open.
    if (!impl.menu_thread_id.empty() && impl.event_thread_menu(ev)) {
        impl.update_cursor();
        return true;
    }
    if (!impl.renaming_id.empty() &&
        (ev.type == InputEvent::Type::KeyDown || ev.type == InputEvent::Type::TextInput)) {
        return impl.event_sidebar(ev);
    }
    // Inline approval-reason input captures typing while open (same pattern).
    if (!impl.approval_reason_run_id.empty() &&
        (ev.type == InputEvent::Type::KeyDown || ev.type == InputEvent::Type::TextInput)) {
        return impl.event_sidebar(ev);
    }

    // Rail provider usage popover (dismisses on Escape or outside click).
    if (!impl.open_usage_provider.empty() && impl.event_usage_popover(ev)) {
        impl.update_cursor();
        return true;
    }

    // Global keyboard shortcuts.
    if (ev.type == InputEvent::Type::KeyDown) {
        if (ev.key == KeyCode::Escape) {
            if (st.search_focused) {
                st.search_focused = false;
                return true;
            }
            return false;  // let the focused view handle it
        }
        if (shell::is_cmd_key(ev, 'q')) {
            if (st.window) st.window->quit();
            return true;
        }
        if (shell::is_cmd_key(ev, 'k') || shell::is_cmd_key(ev, 'p')) {
            impl.open_usage_provider.clear();
            st.command_palette_open = !st.command_palette_open;
            return true;
        }
        if (shell::is_cmd_key(ev, 'n')) {
            (void)st.create_new_thread(st.active_cwd);
            return true;
        }
        if (shell::is_cmd_key(ev, 'b')) {
            st.sidebar_open = !st.sidebar_open;
            return true;
        }
        if (shell::is_cmd_key(ev, 'j')) {
            st.right_dock_open = !st.right_dock_open;
            return true;
        }
        if (shell::is_cmd_key(ev, '/')) {
            impl.open_usage_provider.clear();
            st.shortcuts_modal_open = !st.shortcuts_modal_open;
            return true;
        }
        if (shell::is_cmd_key(ev, 'w')) {
            if (st.route == RouteKind::Thread && !st.active_session_id.empty()) {
                st.close_tab(st.active_session_id);
            }
            return true;
        }
        if (shell::is_cmd_key(ev, ',')) {
            impl.open_usage_provider.clear();
            st.navigate(RouteKind::Settings);
            return true;
        }
        if (shell::is_cmd_key(ev, '[')) {
            st.go_back();
            return true;
        }
        if (shell::is_cmd_key(ev, ']')) {
            st.go_forward();
            return true;
        }
        if (ev.key == KeyCode::Char && ev.mods.cmd && !ev.mods.ctrl &&
            ev.codepoint >= static_cast<uint32_t>('1') &&
            ev.codepoint <= static_cast<uint32_t>('9')) {
            if (!st.tabs.empty()) {
                if (ev.codepoint == static_cast<uint32_t>('9')) {
                    st.open_thread(st.tabs.back().session_id);
                } else {
                    const size_t slot = static_cast<size_t>(ev.codepoint - static_cast<uint32_t>('1'));
                    if (slot < st.tabs.size()) st.open_thread(st.tabs[slot].session_id);
                }
            }
            return true;
        }
    }

    // Toast close buttons float above the frame.
    if (impl.event_toasts(ev)) return true;

    // Inspector resize seam (centered on the main/inspector split).
    if (ev.type == InputEvent::Type::MouseDown && ev.button == 0 &&
        impl.hits.inspector_seam.contains(ev.pos)) {
        if (ev.click_count >= 2) {
            st.right_dock_width = metrics::INSPECTOR_DEFAULT_WIDTH;
        } else {
            impl.dragging_inspector = true;
        }
        return true;
    }
    if (ev.type == InputEvent::Type::MouseMove && impl.dragging_inspector) {
        const float card_right = impl.layout.card.right();
        const float w = card_right - ev.pos.x;
        st.right_dock_width =
            std::clamp(w, metrics::INSPECTOR_MIN_WIDTH, metrics::INSPECTOR_MAX_WIDTH);
        return true;
    }
    if (ev.type == InputEvent::Type::MouseUp && impl.dragging_inspector) {
        impl.dragging_inspector = false;
        return true;
    }

    if (impl.event_top_strip(ev)) {
        impl.update_cursor();
        return true;
    }
    if (impl.event_rail(ev)) {
        impl.update_cursor();
        return true;
    }
    if (st.sidebar_open && impl.event_sidebar(ev)) {
        impl.update_cursor();
        return true;
    }

    if (ev.type == InputEvent::Type::MouseMove) {
        impl.update_cursor();
        const Point p = ev.pos;
        // Report shell-region hover so the app redraws hover affordances.
        if (impl.layout.top_strip.contains(p) || impl.layout.rail.contains(p) ||
            impl.layout.sidebar.contains(p) || impl.hits.sidebar_seam.contains(p) ||
            impl.hits.inspector_seam.contains(p)) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Cursor feedback
// ---------------------------------------------------------------------------

bool ShellView::Impl::over_shell_button(Point p) const {
    const shell::ShellHits& H = hits;
    if (H.sidebar_toggle.contains(p) || H.nav_back.contains(p) || H.nav_forward.contains(p) ||
        H.new_tab.contains(p) || H.tab_overflow.contains(p) || H.toolbar_git.contains(p) ||
        H.toolbar_diff.contains(p) || H.toolbar_terminal.contains(p) ||
        H.toolbar_split_pane.contains(p) || H.theme_toggle.contains(p) ||
        H.dock_tab_explorer.contains(p) || H.dock_tab_diff.contains(p) ||
        H.dock_tab_terminal.contains(p) || shell::hit_key(H.dock_file_tabs, p) ||
        H.dock_close.contains(p) || H.dock_overflow.contains(p) || H.top_help.contains(p) ||
        H.rail_help.contains(p) || H.rail_account.contains(p) || H.rail_palette.contains(p) ||
        H.sidebar_search.contains(p) || H.sidebar_add_folder.contains(p) ||
        H.sidebar_new_thread.contains(p) || H.sidebar_chats_header.contains(p) ||
        H.sidebar_header_chevron.contains(p) || H.settings_back.contains(p)) {
        return true;
    }
    for (const auto& t : H.tabs) {
        if (t.pill.contains(p) || t.close.contains(p)) return true;
    }
    for (const auto& h : H.rail_routes) {
        if (h.rect.contains(p)) return true;
    }
    for (const auto& h : H.usage_rings) {
        if (h.rect.contains(p)) return true;
    }
    if (!open_usage_provider.empty()) {
        if (H.usage_popover_settings.contains(p) || H.usage_popover_refresh.contains(p)) {
            return true;
        }
    }
    for (const auto& h : H.sidebar_projects) {
        if (h.rect.contains(p)) return true;
    }
    for (const auto& h : H.sidebar_threads) {
        if (h.rect.contains(p)) return true;
    }
    for (const auto& h : H.sidebar_show_more) {
        if (h.rect.contains(p)) return true;
    }
    for (const auto& h : H.sidebar_approval_choices) {
        if (h.rect.contains(p)) return true;
    }
    if (!H.sidebar_approval_reason_field.empty() &&
        H.sidebar_approval_reason_field.contains(p)) {
        return true;
    }
    for (const auto& h : H.settings_rows) {
        if (h.rect.contains(p)) return true;
    }
    for (const auto& t : H.toasts) {
        if (t.close.contains(p) || (!t.action.empty() && t.action.contains(p))) return true;
    }
    if (state.command_palette_open) {
        for (const auto& rc : H.palette_rows) {
            if (rc.contains(p)) return true;
        }
    }
    return false;
}

void ShellView::Impl::update_cursor() {
    AppState& st = state;
    if (!st.window) return;
    CursorStyle want = CursorStyle::Arrow;
    if (dragging_sidebar || dragging_inspector) {
        want = CursorStyle::ResizeLeftRight;
    } else if (hits.sidebar_seam.contains(mouse) || hits.inspector_seam.contains(mouse)) {
        want = CursorStyle::ResizeLeftRight;
    } else if ((st.command_palette_open && hits.palette_input.contains(mouse)) ||
               (st.shortcuts_modal_open && hits.shortcuts_input.contains(mouse)) ||
               (st.search_focused && hits.sidebar_filter.contains(mouse))) {
        want = CursorStyle::IBeam;
    } else if (over_shell_button(mouse)) {
        want = CursorStyle::PointingHand;
    }
    if (want != last_cursor) {
        last_cursor = want;
        st.window->set_cursor(want);
    }
}

// ---------------------------------------------------------------------------
// TopStrip — 3-zone Synara layout
// ---------------------------------------------------------------------------

void ShellView::Impl::render_top_strip(IRenderer& r) {
    AppState& st = state;
    const Theme& tk = r.theme();
    const shell::ChromeTokens chrome = shell::ChromeTokens::from(tk);
    shell::ShellHits& H = hits;
    const Rect strip = layout.top_strip;
    const float cy = strip.y + (strip.h - shell::kTopButtonSize) * 0.5f;
    const Point m = mouse;

    // Zone boundaries.
    const float zone_a_x = strip.x + metrics::TRAFFIC_LIGHT_GUTTER;
    float zone_b_x = 0.f;
    if (st.sidebar_open && !layout.sidebar.empty()) {
        zone_b_x = layout.sidebar.right();
    } else {
        // Sidebar closed: Zone B starts after the nav cluster.
        zone_b_x = zone_a_x + 3.f * shell::kTopButtonSize + 2.f * 2.f + 14.f;
    }
    const float zone_c_x =
        (st.right_dock_open && !layout.inspector.empty()) ? layout.inspector.x : strip.right();

    // ── Zone A: leading nav cluster ────────────────────────────────────────
    float x = zone_a_x;

    Rect toggle{x, cy, shell::kTopButtonSize, shell::kTopButtonSize};
    {
        const bool hovered = toggle.contains(m);
        const Color fg =
            hovered ? tk.foreground : (st.sidebar_open ? tk.text_secondary : tk.text_tertiary);
        draw_chrome_button(r, tk, toggle, IconId::SidebarToggle, hovered, fg, false);
        H.sidebar_toggle = toggle;
    }
    x += shell::kTopButtonSize + 2.f;

    Rect back{x, cy, shell::kTopButtonSize, shell::kTopButtonSize};
    {
        const bool enabled = st.can_go_back();
        const bool hovered = enabled && back.contains(m);
        const Color fg = !enabled ? tk.text_tertiary.with_alpha(0.35f)
                                  : (hovered ? tk.foreground : tk.text_secondary);
        draw_chrome_button(r, tk, back, IconId::ArrowLeft, hovered, fg, false);
        H.nav_back = back;
    }
    x += shell::kTopButtonSize + 2.f;

    Rect fwd{x, cy, shell::kTopButtonSize, shell::kTopButtonSize};
    {
        const bool enabled = st.can_go_forward();
        const bool hovered = enabled && fwd.contains(m);
        const Color fg = !enabled ? tk.text_tertiary.with_alpha(0.35f)
                                  : (hovered ? tk.foreground : tk.text_secondary);
        draw_chrome_button(r, tk, fwd, IconId::ArrowRight, hovered, fg, false);
        H.nav_forward = fwd;
    }

    // Divider at the sidebar's right edge when the sidebar is open.
    if (st.sidebar_open && !layout.sidebar.empty()) {
        draw_strip_divider(r, zone_b_x, strip, 20.f, chrome.chrome_divider);
    }

    // ── Zone C: right dock tabs (drawn first so Zone B can clamp to it) ────
    if (st.right_dock_open && !layout.inspector.empty()) {
        const float zx = layout.inspector.x;
        const float zw = strip.right() - metrics::INSET_GAP - zx;

        // Divider at the inspector's left edge.
        draw_strip_divider(r, zx, strip, 20.f, chrome.chrome_divider);

        const float tab_h = shell::kTabHeight;
        const float tab_y = strip.y + (strip.h - tab_h) * 0.5f;
        float tx = zx + 10.f;

        auto draw_dock_tab = [&](Rect rc, IconId icon, const char* label, RightTab tab,
                                 Rect& hit) {
            const bool active = st.right_tab == tab;
            const bool hovered = rc.contains(m);
            if (active) {
                r.push_quad(rc, chrome.tab_active_bg, shell::kTabRadius, 0.5f,
                            tk.rail_inset_border);
            } else if (hovered) {
                r.push_quad(rc, tk.list_hover, shell::kTabRadius);
            }
            const Color fg = active ? tk.foreground
                                    : (hovered ? tk.foreground : tk.text_secondary);
            const float icon_x = rc.x + 8.f;
            r.draw_icon(icon, {icon_x, rc.y + (rc.h - 13.f) * 0.5f, 13.f, 13.f}, fg);
            const float label_x = icon_x + 13.f + 5.f;
            const float label_w = rc.right() - 8.f - label_x;
            if (label_w > 4.f) {
                r.push_clipped_text(label, {label_x, rc.y, label_w, rc.h}, metrics::TEXT_UI_SM,
                                    fg, FontStyle::Ui, true);
            }
            hit = rc;
        };

        // Measure and lay out dock tabs left-to-right.
        struct DockTabDef {
            IconId icon;
            const char* label;
            RightTab tab;
        };
        const DockTabDef defs[] = {
            {IconId::Folder, "Explorer", RightTab::Explorer},
            {IconId::Diff, "Diff", RightTab::Diff},
            {IconId::Terminal, "Terminal", RightTab::Terminal},
        };
        Rect* hits_arr[] = {&H.dock_tab_explorer, &H.dock_tab_diff, &H.dock_tab_terminal};

        // Reserve trailing buttons: ChevronDown overflow + Close dock.
        const float close_w = shell::kTopButtonSize;
        const float overflow_w = 24.f;
        const float trailing_w = overflow_w + 2.f + close_w + 8.f;
        const float tabs_max_x = strip.right() - metrics::INSET_GAP - trailing_w;

        for (size_t i = 0; i < 3; ++i) {
            // Diff/Terminal live in the toolbar; only show them here while active
            // so file tabs get the room (Synara shows Explorer + file tabs).
            if (i > 0 && st.right_tab != defs[i].tab) continue;
            const float label_w =
                r.measure_text(defs[i].label, metrics::TEXT_UI_SM, FontStyle::Ui).w;
            const float w = 8.f + 13.f + 5.f + label_w + 8.f;
            if (tx + w > tabs_max_x) break;
            const Rect rc{tx, tab_y, w, tab_h};
            draw_dock_tab(rc, defs[i].icon, defs[i].label, defs[i].tab, *hits_arr[i]);
            tx += w + 2.f;
        }

        // One tab per opened file (Synara-style), each with its own close button.
        for (const auto& file : st.open_files) {
            const std::string name = shell::path_basename(file);
            const float label_w =
                r.measure_text(name, metrics::TEXT_UI_SM, FontStyle::Ui).w;
            const float w = std::min(8.f + 13.f + 5.f + label_w + 22.f + 8.f, 160.f);
            if (tx + w > tabs_max_x) break;
            const Rect rc{tx, tab_y, w, tab_h};
            const bool active = st.right_tab == RightTab::Preview && st.preview_file == file;
            const bool hovered = rc.contains(m);
            if (active) {
                r.push_quad(rc, chrome.tab_active_bg, shell::kTabRadius, 0.5f,
                            tk.rail_inset_border);
            } else if (hovered) {
                r.push_quad(rc, tk.list_hover, shell::kTabRadius);
            }
            const Color fg = active || hovered ? tk.foreground : tk.text_secondary;
            r.draw_icon(IconId::File, {rc.x + 8.f, rc.y + (rc.h - 13.f) * 0.5f, 13.f, 13.f}, fg);
            const float label_x = rc.x + 8.f + 13.f + 5.f;
            const float label_max = rc.right() - 24.f - label_x;
            if (label_max > 4.f) {
                const std::string shown = shell::ellipsize(r, name, label_max,
                                                           metrics::TEXT_UI_SM, FontStyle::Ui);
                r.push_clipped_text(shown, {label_x, rc.y, label_max, rc.h},
                                    metrics::TEXT_UI_SM, fg, FontStyle::Ui, true);
            }
            const Rect close_rc{rc.right() - 20.f, rc.y + (rc.h - 14.f) * 0.5f, 14.f, 14.f};
            if (active || hovered) {
                r.draw_icon(IconId::Close, close_rc.inset(2.f),
                            close_rc.contains(m) ? tk.foreground : tk.text_tertiary);
            }
            H.dock_file_tabs.push_back({rc, file.string()});
            H.dock_file_tab_close.push_back({close_rc, file.string()});
            tx += w + 2.f;
        }

        // Trailing: ChevronDown overflow + Close dock button.
        const float trail_x = strip.right() - metrics::INSET_GAP - trailing_w;
        Rect overflow{trail_x, cy, overflow_w, shell::kTopButtonSize};
        {
            const bool hovered = overflow.contains(m);
            draw_chrome_button(r, tk, overflow, IconId::ChevronDown, hovered,
                               hovered ? tk.foreground : tk.text_tertiary, false, 13.f);
            H.dock_overflow = overflow;
        }
        Rect close_btn{overflow.x + overflow_w + 2.f, cy, close_w, shell::kTopButtonSize};
        {
            const bool hovered = close_btn.contains(m);
            draw_chrome_button(r, tk, close_btn, IconId::Close, hovered,
                               hovered ? tk.foreground : tk.text_tertiary, false, 13.f);
            H.dock_close = close_btn;
        }
        (void)zw;
    }

    // ── Zone B: thread tabs + trailing toolbar ─────────────────────────────
    const float tabs_left = zone_b_x + 14.f;

    // Trailing toolbar, right-aligned before zone_c_x: Sun/Moon theme +
    // SplitPane (toggle dock) always stay reachable; GitBranch/Diff/Terminal
    // duplicate the dock tabs in Zone C, so they are dropped first when the
    // strip is too narrow — the thread tabs keep their room.
    float rx = zone_c_x - 8.f;

    Rect theme{rx - shell::kTopButtonSize, cy, shell::kTopButtonSize, shell::kTopButtonSize};
    {
        const bool hovered = theme.contains(m);
        const IconId icon = st.theme_variant == ThemeVariant::Dark ? IconId::Sun : IconId::Moon;
        draw_chrome_button(r, tk, theme, icon, hovered,
                           hovered ? tk.foreground : tk.text_tertiary, false);
        H.theme_toggle = theme;
    }
    rx = theme.x - 2.f;

    Rect split{rx - shell::kTopButtonSize, cy, shell::kTopButtonSize, shell::kTopButtonSize};
    {
        const bool hovered = split.contains(m);
        const Color fg = st.right_dock_open
                             ? (hovered ? tk.foreground : tk.text_secondary)
                             : (hovered ? tk.foreground : tk.text_tertiary);
        draw_chrome_button(r, tk, split, IconId::SplitPane, hovered, fg, st.right_dock_open);
        H.toolbar_split_pane = split;
    }
    rx = split.x - 2.f;

    // Optional toolbar buttons may only take space that still leaves the tab
    // strip room for the trailing buttons + a clearly-labeled active tab +
    // one labeled inactive tab (mirrors kTopStripZoneBMinWidth in
    // compute_layout's narrow-dock cap).
    const float min_tabs_zone = shell::kTabStripTrailingWidth + shell::kTabActiveMinWidth +
                                shell::kTabGap + shell::kTabNarrowMinWidth;
    auto place_optional = [&](IconId icon, Rect& hit, bool active) {
        if (rx - shell::kTopButtonSize < tabs_left + min_tabs_zone) {
            hit = Rect{};
            return;
        }
        const Rect btn{rx - shell::kTopButtonSize, cy, shell::kTopButtonSize,
                       shell::kTopButtonSize};
        const bool hovered = btn.contains(m);
        const Color fg =
            active ? tk.foreground : (hovered ? tk.foreground : tk.text_tertiary);
        draw_chrome_button(r, tk, btn, icon, hovered, fg, active);
        hit = btn;
        rx = btn.x - 2.f;
    };
    place_optional(IconId::Terminal, H.toolbar_terminal,
                   st.right_dock_open && st.right_tab == RightTab::Terminal);
    place_optional(IconId::Diff, H.toolbar_diff,
                   st.right_dock_open && st.right_tab == RightTab::Diff);
    place_optional(IconId::GitBranch, H.toolbar_git, false);
    const float toolbar_left = rx - 8.f;

    // Thread tab pills between tabs_left and toolbar_left. Geometry is
    // factored into shell::layout_thread_tabs (headlessly verifiable):
    // narrow strips keep ellipsized labels with sensible min widths instead
    // of collapsing into unlabeled diamond icons.
    const float tabs_right = toolbar_left;
    const std::vector<shell::TabStripEntry> tab_entries =
        shell::layout_thread_tabs(st, r, tabs_left, tabs_right, strip.y, strip.h);

    r.push_clip({tabs_left, strip.y, std::max(0.f, tabs_right - tabs_left), strip.h});
    float tx = tabs_left;
    bool prev_active = false;
    bool any_drawn = false;
    for (const auto& e : tab_entries) {
        if (e.hidden) continue;
        const TabItem& tab = st.tabs[e.index];

        // 1px x 18px divider between adjacent inactive tabs.
        if (any_drawn && !prev_active && !e.active) {
            const float div_x = e.pill.x - shell::kTabGap * 0.5f - 0.5f;
            const float div_y = strip.y + (strip.h - 18.f) * 0.5f;
            r.push_quad({div_x, div_y, 1.f, 18.f}, chrome.chrome_divider);
        }

        const Rect& pill = e.pill;
        const bool hovered = pill.contains(m);

        if (e.active) {
            r.push_quad(pill, chrome.tab_active_bg, shell::kTabRadius, 0.5f,
                        tk.rail_inset_border);
        } else if (hovered) {
            r.push_quad(pill, tk.list_hover, shell::kTabRadius);
        }

        // Provider badge (14x14) or spinner while running. Compact pills drop
        // the badge so the title label always has room.
        if (!e.compact) {
            const Rect badge_rc{pill.x + 7.f, pill.y + (pill.h - 14.f) * 0.5f, 14.f, 14.f};
            if (tab.running) {
                r.draw_icon(IconId::Spinner, badge_rc, tk.accent, r.animation_time() * 1.6f);
            } else {
                const Color accent = shell::provider_accent_color(tab.provider_hint, tk);
                r.draw_provider_badge(tab.provider_hint, badge_rc, accent);
            }
        }

        // Trailing affordance: close on hover/active, unread dot otherwise.
        const Rect& close_rc = e.close;
        if (hovered || e.active) {
            const bool close_hovered = close_rc.contains(m);
            r.draw_icon(IconId::Close, close_rc.inset(2.f),
                        close_hovered ? tk.foreground : tk.text_tertiary);
        } else if (tab.unread) {
            r.push_quad({pill.right() - 13.f, pill.y + pill.h * 0.5f - 3.f, 6.f, 6.f}, tk.accent,
                        3.f);
        }

        // Ellipsized title — drawn whenever it fits, so narrow tabs stay
        // distinguishable instead of collapsing to unlabeled icons.
        if (!e.shown_title.empty()) {
            const float title_x = pill.x + (e.compact ? 8.f : 27.f);
            const float title_w = std::max(0.f, pill.right() - 24.f - title_x);
            const Color title_fg = e.active ? tk.foreground : tk.text_secondary;
            r.push_clipped_text(e.shown_title, {title_x, pill.y, title_w, pill.h},
                                metrics::TEXT_UI_SM, title_fg, FontStyle::Ui, true);
        }

        // Hover tooltip with the full thread title whenever the label is
        // truncated (narrow strips).
        if (hovered && e.shown_title != e.title) {
            tooltip_text = e.title;
            tooltip_anchor = pill;
        }

        H.tabs.push_back({pill, close_rc, e.index, e.session_id});
        tx = pill.right() + shell::kTabGap;
        prev_active = e.active;
        any_drawn = true;
    }
    r.pop_clip();

    // Overflow chevron + new-tab button after the pills.
    const float after_tabs_x = std::min(tx, tabs_right - shell::kTabStripTrailingWidth);

    Rect overflow{after_tabs_x, cy, 24.f, shell::kTopButtonSize};
    if (after_tabs_x >= tabs_left - 0.5f && overflow.x + 24.f <= tabs_right + 0.5f) {
        const bool hovered = overflow.contains(m);
        draw_chrome_button(r, tk, overflow, IconId::ChevronDown, hovered,
                           hovered ? tk.foreground : tk.text_tertiary, false, 13.f);
        H.tab_overflow = overflow;
    }

    Rect new_tab{overflow.x + 24.f + 2.f, cy, shell::kTopButtonSize, shell::kTopButtonSize};
    if (st.tabs.empty()) new_tab.x = tabs_left;
    if (new_tab.x + shell::kTopButtonSize > tabs_right) {
        new_tab.x = std::max(tabs_left, tabs_right - shell::kTopButtonSize);
    }
    if (new_tab.x >= tabs_left - 0.5f &&
        new_tab.x + shell::kTopButtonSize <= tabs_right + 0.5f) {
        const bool hovered = new_tab.contains(m);
        draw_chrome_button(r, tk, new_tab, IconId::Plus, hovered,
                           hovered ? tk.foreground : tk.text_tertiary, false);
        H.new_tab = new_tab;
    }
}

bool ShellView::Impl::event_top_strip(const InputEvent& ev) {
    AppState& st = state;
    shell::ShellHits& H = hits;

    if (ev.type != InputEvent::Type::MouseDown) return false;
    const Point p = ev.pos;

    if (ev.button == 0) {
        // Zone A: nav cluster.
        if (H.sidebar_toggle.contains(p)) {
            st.sidebar_open = !st.sidebar_open;
            return true;
        }
        if (H.nav_back.contains(p)) {
            if (st.can_go_back()) st.go_back();
            return true;
        }
        if (H.nav_forward.contains(p)) {
            if (st.can_go_forward()) st.go_forward();
            return true;
        }
        // Zone B: thread tabs.
        for (const auto& t : H.tabs) {
            if (t.close.contains(p)) {
                st.close_tab(t.session_id);
                return true;
            }
            if (t.pill.contains(p)) {
                st.open_thread(t.session_id);
                return true;
            }
        }
        if (H.new_tab.contains(p)) {
            (void)st.create_new_thread(st.active_cwd);
            return true;
        }
        if (H.tab_overflow.contains(p)) {
            st.command_palette_open = true;
            return true;
        }
        // Zone B: trailing toolbar.
        if (H.toolbar_git.contains(p)) {
            toggle_right_tab(st, RightTab::Explorer);
            return true;
        }
        if (H.toolbar_diff.contains(p)) {
            toggle_right_tab(st, RightTab::Diff);
            return true;
        }
        if (H.toolbar_terminal.contains(p)) {
            toggle_right_tab(st, RightTab::Terminal);
            return true;
        }
        if (H.toolbar_split_pane.contains(p)) {
            st.right_dock_open = !st.right_dock_open;
            return true;
        }
        if (H.theme_toggle.contains(p)) {
            st.toggle_theme();
            return true;
        }
        // Zone C: right dock tabs.
        if (H.dock_tab_explorer.contains(p)) {
            toggle_right_tab(st, RightTab::Explorer);
            return true;
        }
        if (H.dock_tab_diff.contains(p)) {
            toggle_right_tab(st, RightTab::Diff);
            return true;
        }
        if (H.dock_tab_terminal.contains(p)) {
            toggle_right_tab(st, RightTab::Terminal);
            return true;
        }
        // Close buttons first: they sit inside their tab's rect.
        if (const auto* key = shell::hit_key(H.dock_file_tab_close, p)) {
            st.close_preview_file(*key);
            return true;
        }
        if (const auto* key = shell::hit_key(H.dock_file_tabs, p)) {
            st.preview_file = std::filesystem::path(*key);
            st.right_tab = RightTab::Preview;
            st.right_dock_open = true;
            return true;
        }
        if (H.dock_close.contains(p)) {
            st.right_dock_open = false;
            return true;
        }
        if (H.dock_overflow.contains(p)) {
            st.command_palette_open = true;
            return true;
        }
        if (H.top_help.contains(p)) {
            st.shortcuts_modal_open = true;
            return true;
        }
        if (H.top_strip.contains(p)) {
            // Empty chrome gap: drag the whole window.
            if (st.window) st.window->begin_window_drag();
            return true;
        }
    } else if (ev.button == 2) {
        // Middle-click a tab pill to close it.
        for (const auto& t : H.tabs) {
            if (t.pill.contains(p)) {
                st.close_tab(t.session_id);
                return true;
            }
        }
    }
    return false;
}

}  // namespace greencode::ui
