// ShellView orchestration (construction, render_frame, render_overlays,
// handle_event) plus the TopStrip chrome: leading nav cluster, thread tab
// pills, trailing inspector/theme/help cluster, and the empty-gap window drag.
//
// ShellView's own methods live here because render_frame composes the whole
// frame; the per-section render/event methods are defined in rail.cpp,
// sidebar.cpp, palette.cpp, toasts.cpp, and shortcuts_modal.cpp.

#include "internal.hpp"

#include <algorithm>
#include <vector>

namespace greencode::ui {
namespace {

void draw_chrome_button(IRenderer& r, const Theme& tk, Rect rc, IconId icon, bool hovered,
                        Color fg, bool fill_active, float icon_size = 15.f) {
    if (fill_active) {
        r.push_quad(rc, tk.list_active, metrics::RADIUS_SM, 1.f, tk.rail_inset_border);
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

}  // namespace

// ---------------------------------------------------------------------------
// ShellView lifecycle
// ---------------------------------------------------------------------------

ShellView::ShellView(AppState& state) : impl_(std::make_unique<Impl>(state)) {}

ShellView::~ShellView() = default;

// ---------------------------------------------------------------------------
// Frame composition
// ---------------------------------------------------------------------------

void ShellView::render_frame(IRenderer& r, Size viewport, Rect& out_main_rect,
                             Rect& out_inspector_rect) {
    Impl& impl = *impl_;
    AppState& st = impl.state;
    const Theme& tk = r.theme();

    impl.layout = shell::compute_layout(st, viewport);
    impl.hits = shell::ShellHits{};
    impl.hits.top_strip = impl.layout.top_strip;
    impl.hits.sidebar_panel = impl.layout.sidebar;
    impl.hits.sidebar_seam = impl.layout.sidebar_seam;
    impl.hits.inspector_seam = impl.layout.inspector_seam;

    // Outer shell background.
    r.push_quad({0.f, 0.f, viewport.w, viewport.h}, tk.shell_bg);

    impl.render_top_strip(r);
    impl.render_rail(r);
    if (st.sidebar_open) impl.render_sidebar(r);

    // Inset card backdrops for the main column and the inspector dock. The
    // shell owns these so routed views render straight into the output rects.
    if (!impl.layout.main.empty()) {
        r.push_quad(impl.layout.main, tk.content_bg, metrics::INSET_RADIUS, 1.f,
                    tk.rail_inset_border);
    }
    if (!impl.layout.inspector.empty()) {
        r.push_quad(impl.layout.inspector, tk.content_bg, metrics::INSET_RADIUS, 1.f,
                    tk.rail_inset_border);
    }

    // Resize seam affordances.
    if (!impl.layout.sidebar.empty() &&
        (impl.dragging_sidebar || impl.hits.sidebar_seam.contains(impl.mouse))) {
        const Rect s = impl.layout.sidebar;
        r.push_quad({s.right() - 1.5f, s.y + 10.f, 2.f, std::max(0.f, s.h - 20.f)},
                    tk.border_focus.with_alpha(0.6f), 1.f);
    }
    if (!impl.layout.inspector.empty() &&
        (impl.dragging_inspector || impl.hits.inspector_seam.contains(impl.mouse))) {
        const Rect i = impl.layout.inspector;
        r.push_quad({i.x - metrics::INSET_GAP - 0.5f, i.y + 10.f, 2.f, std::max(0.f, i.h - 20.f)},
                    tk.border_focus.with_alpha(0.6f), 1.f);
    }

    out_main_rect = impl.layout.main;
    out_inspector_rect = impl.layout.inspector;
}

void ShellView::render_overlays(IRenderer& r, Size viewport) {
    Impl& impl = *impl_;
    impl.layout.viewport = viewport;
    impl.render_toasts(r);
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
}

// ---------------------------------------------------------------------------
// Event dispatch
// ---------------------------------------------------------------------------

bool ShellView::handle_event(const InputEvent& ev, Size viewport) {
    Impl& impl = *impl_;
    AppState& st = impl.state;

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

    // Global keyboard shortcuts.
    if (ev.type == InputEvent::Type::KeyDown) {
        if (ev.key == KeyCode::Escape) {
            if (st.search_focused) {
                st.search_focused = false;
                return true;
            }
            return false;  // let the focused view handle it
        }
        if (shell::is_cmd_key(ev, 'k') || shell::is_cmd_key(ev, 'p')) {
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

    // Inspector resize seam.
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
        const float w = impl.layout.viewport.w - metrics::INSET_GAP - ev.pos.x;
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
        H.new_tab.contains(p) || H.inspector_explorer.contains(p) ||
        H.inspector_diff.contains(p) || H.inspector_terminal.contains(p) ||
        H.theme_toggle.contains(p) || H.top_help.contains(p) || H.rail_help.contains(p) ||
        H.rail_settings.contains(p) || H.sidebar_search.contains(p) ||
        H.sidebar_add_folder.contains(p) || H.sidebar_new_thread.contains(p) ||
        H.sidebar_chats_header.contains(p) || H.settings_back.contains(p)) {
        return true;
    }
    for (const auto& t : H.tabs) {
        if (t.pill.contains(p) || t.close.contains(p)) return true;
    }
    for (const auto& h : H.rail_routes) {
        if (h.rect.contains(p)) return true;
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
    for (const auto& h : H.settings_rows) {
        if (h.rect.contains(p)) return true;
    }
    for (const auto& t : H.toasts) {
        if (t.close.contains(p)) return true;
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
// TopStrip
// ---------------------------------------------------------------------------

void ShellView::Impl::render_top_strip(IRenderer& r) {
    AppState& st = state;
    const Theme& tk = r.theme();
    shell::ShellHits& H = hits;
    const Rect strip = layout.top_strip;
    const float cy = strip.y + (strip.h - shell::kTopButtonSize) * 0.5f;
    const Point m = mouse;

    // Leading cluster, after the traffic-light gutter.
    float x = strip.x + metrics::TRAFFIC_LIGHT_GUTTER;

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
        draw_chrome_button(r, tk, back, IconId::ChevronLeft, hovered, fg, false);
        H.nav_back = back;
    }
    x += shell::kTopButtonSize + 2.f;

    Rect fwd{x, cy, shell::kTopButtonSize, shell::kTopButtonSize};
    {
        const bool enabled = st.can_go_forward();
        const bool hovered = enabled && fwd.contains(m);
        const Color fg = !enabled ? tk.text_tertiary.with_alpha(0.35f)
                                  : (hovered ? tk.foreground : tk.text_secondary);
        draw_chrome_button(r, tk, fwd, IconId::ChevronRight, hovered, fg, false);
        H.nav_forward = fwd;
    }
    x += shell::kTopButtonSize + 10.f;

    // Trailing cluster, right-aligned: help, theme, inspector segmented control.
    float rx = strip.right() - shell::kTopStripPadRight;

    Rect help{rx - shell::kTopButtonSize, cy, shell::kTopButtonSize, shell::kTopButtonSize};
    {
        const bool hovered = help.contains(m);
        draw_chrome_button(r, tk, help, IconId::Help, hovered,
                           hovered ? tk.foreground : tk.text_tertiary, false);
        H.top_help = help;
    }
    rx = help.x - 2.f;

    Rect theme{rx - shell::kTopButtonSize, cy, shell::kTopButtonSize, shell::kTopButtonSize};
    {
        const bool hovered = theme.contains(m);
        const IconId icon = st.theme_variant == ThemeVariant::Dark ? IconId::Sun : IconId::Moon;
        draw_chrome_button(r, tk, theme, icon, hovered,
                           hovered ? tk.foreground : tk.text_tertiary, false);
        H.theme_toggle = theme;
    }
    rx = theme.x - 10.f;

    Rect term{rx - shell::kTopButtonSize, cy, shell::kTopButtonSize, shell::kTopButtonSize};
    Rect diff{term.x - 2.f - shell::kTopButtonSize, cy, shell::kTopButtonSize,
              shell::kTopButtonSize};
    Rect expl{diff.x - 2.f - shell::kTopButtonSize, cy, shell::kTopButtonSize,
              shell::kTopButtonSize};
    auto draw_inspector_btn = [&](Rect rc, IconId icon, RightTab tab, Rect& hit) {
        const bool active = st.right_dock_open && st.right_tab == tab;
        const bool hovered = rc.contains(m);
        const Color fg =
            active ? tk.foreground : (hovered ? tk.foreground : tk.text_tertiary);
        draw_chrome_button(r, tk, rc, icon, hovered, fg, active);
        hit = rc;
    };
    draw_inspector_btn(expl, IconId::Folder, RightTab::Explorer, H.inspector_explorer);
    draw_inspector_btn(diff, IconId::Diff, RightTab::Diff, H.inspector_diff);
    draw_inspector_btn(term, IconId::Terminal, RightTab::Terminal, H.inspector_terminal);
    rx = expl.x - 10.f;

    // Thread tab pills.
    const float tabs_left = x;
    const float tabs_right = rx;
    const size_t n = st.tabs.size();
    const float new_tab_w = shell::kTopButtonSize;
    const float avail = std::max(0.f, tabs_right - tabs_left - new_tab_w - 8.f);

    std::vector<float> widths(n);
    float total = 0.f;
    for (size_t i = 0; i < n; ++i) {
        const TabItem& tab = st.tabs[i];
        const std::string title = tab.title.empty() ? "New thread" : tab.title;
        const float title_w = r.measure_text(title, metrics::TEXT_UI, FontStyle::Ui).w;
        const float w = 9.f + 6.f + 6.f + title_w + 6.f + 18.f + 8.f;
        widths[i] = std::clamp(w, shell::kTabMinWidth, shell::kTabMaxWidth);
        total += widths[i];
    }
    if (n > 1) total += shell::kTabGap * static_cast<float>(n - 1);
    if (total > avail && n > 0) {
        // Shrink the widest pills first until the strip fits (down to a floor).
        const float floor_w = 46.f;
        for (int iter = 0; iter < 512 && total > avail; ++iter) {
            size_t widest = 0;
            for (size_t i = 1; i < n; ++i) {
                if (widths[i] > widths[widest]) widest = i;
            }
            if (widths[widest] <= floor_w) break;
            const float delta = std::min(widths[widest] - floor_w, total - avail);
            widths[widest] -= delta;
            total -= delta;
        }
    }

    r.push_clip({tabs_left, strip.y, std::max(0.f, tabs_right - tabs_left), strip.h});
    float tx = tabs_left;
    const float pill_y = strip.y + (strip.h - shell::kTabHeight) * 0.5f;
    for (size_t i = 0; i < n; ++i) {
        const TabItem& tab = st.tabs[i];
        const Rect pill{tx, pill_y, widths[i], shell::kTabHeight};
        const bool active =
            st.route == RouteKind::Thread && st.active_session_id == tab.session_id;
        const bool hovered = pill.contains(m);

        if (active) {
            r.push_quad(pill, tk.card_bg, shell::kTabRadius, 1.f, tk.border);
        } else if (hovered) {
            r.push_quad(pill, tk.list_hover, shell::kTabRadius);
        }

        // Provider dot on the left.
        const Color dot = shell::provider_accent_color(tab.provider_hint, tk);
        const float dot_cx = pill.x + 12.f;
        r.push_quad({dot_cx - 3.f, pill.y + pill.h * 0.5f - 3.f, 6.f, 6.f}, dot, 3.f);

        // Trailing affordance: spinner while running, close on hover/active,
        // unread dot otherwise.
        const Rect close_rc{pill.right() - 22.f, pill.y + (pill.h - 16.f) * 0.5f, 16.f, 16.f};
        if (tab.running && !hovered) {
            r.draw_icon(IconId::Spinner, close_rc, tk.accent, r.animation_time() * 1.6f);
        } else if (hovered || active) {
            const bool close_hovered = close_rc.contains(m);
            r.draw_icon(IconId::Close, close_rc.inset(2.f),
                        close_hovered ? tk.foreground : tk.text_tertiary);
        } else if (tab.unread) {
            r.push_quad({pill.right() - 14.f, pill.y + pill.h * 0.5f - 3.f, 6.f, 6.f}, tk.accent,
                        3.f);
        }

        // Truncated title.
        const float title_x = dot_cx + 9.f;
        const float title_w = std::max(0.f, close_rc.x - 4.f - title_x);
        if (title_w > 4.f) {
            const std::string title = tab.title.empty() ? "New thread" : tab.title;
            const std::string shown =
                shell::ellipsize(r, title, title_w, metrics::TEXT_UI, FontStyle::Ui);
            const Color title_fg = active ? tk.foreground : tk.text_secondary;
            r.push_clipped_text(shown, {title_x, pill.y, title_w, pill.h}, metrics::TEXT_UI,
                                title_fg, FontStyle::Ui, true);
        }

        H.tabs.push_back({pill, close_rc, i, tab.session_id});
        tx += widths[i] + shell::kTabGap;
    }
    r.pop_clip();

    // New tab button.
    Rect new_tab{tx, cy, new_tab_w, new_tab_w};
    if (n == 0) new_tab.x = tabs_left;
    if (new_tab.x + new_tab_w > tabs_right) {
        new_tab.x = std::max(tabs_left, tabs_right - new_tab_w);
    }
    {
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
        if (H.inspector_explorer.contains(p)) {
            toggle_right_tab(st, RightTab::Explorer);
            return true;
        }
        if (H.inspector_diff.contains(p)) {
            toggle_right_tab(st, RightTab::Diff);
            return true;
        }
        if (H.inspector_terminal.contains(p)) {
            toggle_right_tab(st, RightTab::Terminal);
            return true;
        }
        if (H.theme_toggle.contains(p)) {
            st.toggle_theme();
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
