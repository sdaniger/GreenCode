// Collapsible sidebar: workspace navigation (header, new thread, quick filter,
// project groups with thread rows, Chats section) and the Settings navigation
// list. Rendered as a flush inset Synara panel with rounded left corners only.

#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace greencode::ui {
namespace {

struct ProjectGroup {
    std::filesystem::path path;
    std::string key;
    std::vector<const SessionMeta*> threads;
};

// Assign each session to the first project whose path contains its cwd;
// everything else lands in the unassigned ("Chats") bucket.
void group_sessions(const AppState& st, std::vector<ProjectGroup>& groups,
                    std::vector<const SessionMeta*>& unassigned) {
    groups.clear();
    unassigned.clear();
    for (const auto& p : st.projects) {
        groups.push_back(ProjectGroup{p, shell::path_key(p), {}});
    }
    for (const auto& meta : st.sessions) {
        bool placed = false;
        for (auto& g : groups) {
            if (shell::path_within(meta.cwd, g.path)) {
                g.threads.push_back(&meta);
                placed = true;
                break;
            }
        }
        if (!placed) unassigned.push_back(&meta);
    }
}

constexpr const char* kChatsKey = "__chats__";

}  // namespace

// ---------------------------------------------------------------------------
// Sidebar frame
// ---------------------------------------------------------------------------

void ShellView::Impl::render_sidebar(IRenderer& r) {
    AppState& st = state;
    shell::ShellHits& H = hits;
    const Rect panel = layout.sidebar;
    if (panel.empty()) return;

    // The panel backdrop is drawn by render_frame (flush inset card with
    // rounded TL+BL corners). Here we only clip and render the content.
    r.push_clip(panel);
    const float x = panel.x + shell::kSidebarPadX;
    const float w = panel.w - 2.f * shell::kSidebarPadX;
    float y = panel.y + 8.f - sidebar_scroll;

    if (st.route == RouteKind::Settings) {
        render_sidebar_settings(r, x, y, w);
    } else {
        render_sidebar_workspace(r, x, y, w);
    }
    H.sidebar_content_height = std::max(0.f, y + sidebar_scroll - panel.y);
    r.pop_clip();

    const float max_scroll = std::max(0.f, H.sidebar_content_height - panel.h);
    if (sidebar_scroll > max_scroll) sidebar_scroll = max_scroll;
}

// ---------------------------------------------------------------------------
// Workspace navigation
// ---------------------------------------------------------------------------

void ShellView::Impl::render_sidebar_workspace(IRenderer& r, float x, float& y, float w) {
    AppState& st = state;
    const Theme& tk = r.theme();
    shell::ShellHits& H = hits;
    const Point mp = mouse;

    // ── Header row (h=40): bold 16px "GreenCode" + ChevronDown, Search + NewThread ──
    {
        const Rect header{x, y, w, shell::kSidebarHeaderHeight};

        // Title + chevron on the left.
        const float title_w = r.measure_text("GreenCode", 16.f, FontStyle::UiBold).w;
        r.push_clipped_text("GreenCode", {x + 4.f, header.y, title_w + 4.f, header.h}, 16.f,
                            tk.foreground, FontStyle::UiBold, true);
        const Rect chevron{x + 4.f + title_w + 4.f, header.y + (header.h - 14.f) * 0.5f, 14.f,
                           14.f};
        const bool chevron_hovered = chevron.contains(mp);
        r.draw_icon(IconId::ChevronDown, chevron,
                    chevron_hovered ? tk.foreground : tk.text_tertiary);
        H.sidebar_header_chevron = chevron;

        // Search + Add Folder buttons on the right.
        const Rect add_btn{header.right() - 28.f, header.y + (header.h - 28.f) * 0.5f, 28.f,
                           28.f};
        const Rect search_btn{add_btn.x - 30.f, add_btn.y, 28.f, 28.f};
        auto draw_small = [&](Rect rc, IconId icon, Rect& hit) {
            const bool hovered = rc.contains(mp);
            if (hovered) r.push_quad(rc, tk.list_hover, metrics::RADIUS_SM);
            r.draw_icon(icon, shell::centered_rect(rc, 15.f, 15.f),
                        hovered ? tk.foreground : tk.text_tertiary);
            hit = rc;
        };
        draw_small(search_btn, IconId::Search, H.sidebar_search);
        draw_small(add_btn, IconId::Plus, H.sidebar_add_folder);
        y += header.h + 2.f;
    }

    // ── "New thread" button row (h=32) ─────────────────────────────────────
    {
        const Rect row{x, y, w, 32.f};
        const bool hovered = row.contains(mp);
        if (hovered) r.push_quad(row, tk.list_hover, metrics::RADIUS_MD);
        r.draw_icon(IconId::NewThread, {row.x + 8.f, row.y + 8.f, 16.f, 16.f},
                    hovered ? tk.foreground : tk.text_secondary);
        r.push_clipped_text("New thread", {row.x + 32.f, row.y, w - 38.f, row.h},
                            metrics::TEXT_UI, tk.foreground, FontStyle::UiMedium, true);
        H.sidebar_new_thread = row;
        y += row.h + 6.f;
    }

    // ── Quick filter input, visible while searching ────────────────────────
    if (st.search_focused || !st.sidebar_filter.empty()) {
        const Rect filter{x, y, w, 28.f};
        r.push_quad(filter, tk.editor_bg, metrics::RADIUS_SM, 1.f,
                    st.search_focused ? tk.border_focus : tk.border);
        r.draw_icon(IconId::Search, {filter.x + 8.f, filter.y + 7.f, 14.f, 14.f},
                    tk.text_tertiary);
        const bool empty = st.sidebar_filter.empty();
        const std::string shown = empty ? "Filter threads..." : st.sidebar_filter;
        const Color fg = empty ? tk.text_tertiary : tk.foreground;
        r.push_clipped_text(shown, {filter.x + 28.f, filter.y, filter.w - 34.f, filter.h},
                            metrics::TEXT_UI_SM, fg, FontStyle::Ui, true);
        if (st.search_focused && std::fmod(r.animation_time(), 1.f) < 0.5f) {
            const float tw =
                r.measure_text(st.sidebar_filter, metrics::TEXT_UI_SM, FontStyle::Ui).w;
            const float caret_x = std::min(filter.x + 28.f + tw, filter.right() - 6.f);
            r.push_quad({caret_x, filter.y + 6.f, 1.5f, filter.h - 12.f}, tk.accent);
        }
        H.sidebar_filter = filter;
        if (st.window) st.window->set_ime_rect(filter);
        y += filter.h + 8.f;
    }

    auto thread_visible = [&](const SessionMeta& meta) {
        if (st.sidebar_filter.empty()) return true;
        return shell::contains_case_insensitive(meta.title, st.sidebar_filter) ||
               shell::contains_case_insensitive(shell::path_basename(meta.cwd),
                                                st.sidebar_filter);
    };

    auto render_section_header = [&](const char* label) {
        r.push_clipped_text(label, {x + 4.f, y, w - 8.f, 18.f}, metrics::TEXT_UI_SM,
                            tk.text_tertiary, FontStyle::UiSemiBold, true);
        y += 22.f;
    };

    auto render_thread_row = [&](float row_x, float row_w, const SessionMeta& meta) {
        const Rect row{row_x, y, row_w, shell::kSidebarThreadRowHeight};
        const bool active =
            st.route == RouteKind::Thread && st.active_session_id == meta.id;
        const bool hovered = row.contains(mp);
        if (active) {
            r.push_quad(row, tk.list_active, metrics::RADIUS_MD);
        } else if (hovered) {
            r.push_quad(row, tk.list_hover, metrics::RADIUS_MD);
        }

        // Leading 14x14 provider badge (or animated spinner while running).
        const std::string provider = shell::provider_of_model(meta.model);
        const Color accent = shell::provider_accent_color(provider, tk);
        const Rect badge_rc{row.x + 6.f, row.y + (row.h - 14.f) * 0.5f, 14.f, 14.f};

        bool running = false;
        const auto rit = st.runtimes.find(meta.id);
        if (rit != st.runtimes.end() && rit->second) running = rit->second->running;
        if (running) {
            r.draw_icon(IconId::Spinner, badge_rc, tk.accent, r.animation_time() * 1.6f);
        } else {
            r.draw_provider_badge(provider, badge_rc, accent);
        }

        // Trailing: unread dot.
        if (!running && meta.unread) {
            r.push_quad({row.right() - 14.f, row.y + row.h * 0.5f - 3.f, 6.f, 6.f}, tk.accent,
                        3.f);
        }

        // 13px ellipsized title.
        const std::string title = meta.title.empty() ? "New thread" : meta.title;
        const float text_x = badge_rc.right() + 6.f;
        const float text_w = std::max(0.f, row.right() - 20.f - text_x);
        if (text_w > 4.f) {
            const std::string shown =
                shell::ellipsize(r, title, text_w, metrics::TEXT_UI, FontStyle::Ui);
            r.push_clipped_text(shown, {text_x, row.y, text_w, row.h}, metrics::TEXT_UI,
                                active ? tk.foreground : tk.text_secondary, FontStyle::Ui, true);
        }
        H.sidebar_threads.push_back({row, meta.id});
        y += row.h;
    };

    auto render_show_more = [&](float row_x, float row_w, const std::string& key, bool expanded) {
        const Rect more{row_x, y, row_w, 24.f};
        const bool hovered = more.contains(mp);
        if (hovered) r.push_quad(more, tk.list_hover, metrics::RADIUS_SM);
        r.push_clipped_text(expanded ? "Show less" : "Show more",
                            {more.x + 24.f, more.y, more.w - 28.f, more.h},
                            metrics::TEXT_UI_SM,
                            hovered ? tk.text_secondary : tk.text_tertiary, FontStyle::Ui, true);
        H.sidebar_show_more.push_back({more, key});
        y += more.h;
    };

    // ── Group sessions under projects ──────────────────────────────────────
    std::vector<ProjectGroup> groups;
    std::vector<const SessionMeta*> unassigned;
    group_sessions(st, groups, unassigned);

    // Projects section.
    render_section_header("Projects");
    for (auto& g : groups) {
        std::vector<const SessionMeta*> visible_threads;
        for (const SessionMeta* meta : g.threads) {
            if (thread_visible(*meta)) visible_threads.push_back(meta);
        }
        const bool name_matches =
            st.sidebar_filter.empty() ||
            shell::contains_case_insensitive(shell::path_basename(g.path), st.sidebar_filter);
        if (!name_matches && visible_threads.empty()) continue;

        // Clean project folder row (h=28, no arrow clutter).
        const bool collapsed = st.collapsed_projects[g.key];
        {
            const Rect row{x, y, w, shell::kSidebarRowHeight};
            const bool hovered = row.contains(mp);
            if (hovered) r.push_quad(row, tk.list_hover, metrics::RADIUS_SM);
            r.draw_icon(collapsed ? IconId::Folder : IconId::FolderOpen,
                        {row.x + 4.f, row.y + (row.h - 15.f) * 0.5f, 15.f, 15.f},
                        hovered ? tk.text_secondary : tk.text_tertiary);
            const std::string name = shell::path_basename(g.path);
            r.push_clipped_text(
                shell::ellipsize(r, name, w - 32.f, metrics::TEXT_UI, FontStyle::UiMedium),
                {row.x + 24.f, row.y, w - 28.f, row.h}, metrics::TEXT_UI, tk.text_secondary,
                FontStyle::UiMedium, true);
            H.sidebar_projects.push_back({row, g.key});
            y += row.h;
        }
        if (collapsed) {
            y += 2.f;
            continue;
        }

        // Thread rows under expanded projects (indented 14px, up to 5 shown).
        const bool expanded = st.expanded_projects[g.key];
        const size_t limit =
            expanded ? visible_threads.size()
                     : std::min(shell::kSidebarThreadPreview, visible_threads.size());
        for (size_t i = 0; i < limit; ++i) {
            render_thread_row(x + shell::kSidebarThreadIndent, w - shell::kSidebarThreadIndent,
                              *visible_threads[i]);
        }
        if (visible_threads.size() > shell::kSidebarThreadPreview) {
            render_show_more(x + shell::kSidebarThreadIndent, w - shell::kSidebarThreadIndent,
                             g.key, expanded);
        }
        y += 4.f;
    }

    // ── Chats section: threads outside every listed project ────────────────
    std::vector<const SessionMeta*> visible_chats;
    for (const SessionMeta* meta : unassigned) {
        if (thread_visible(*meta)) visible_chats.push_back(meta);
    }
    if (!visible_chats.empty() || st.sidebar_filter.empty()) {
        const Rect header{x, y, w, shell::kSidebarRowHeight};
        const bool hovered = header.contains(mp);
        if (hovered) r.push_quad(header, tk.list_hover, metrics::RADIUS_SM);
        r.push_clipped_text("Chats", {header.x + 4.f, header.y, w - 40.f, header.h},
                            metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::UiSemiBold, true);
        r.draw_icon(IconId::ChevronRightSm,
                    {header.right() - 20.f, header.y + (header.h - 12.f) * 0.5f, 12.f, 12.f},
                    tk.text_tertiary);
        H.sidebar_chats_header = header;
        y += header.h;

        const bool expanded = st.expanded_projects[kChatsKey];
        const size_t limit =
            expanded ? visible_chats.size()
                     : std::min(shell::kSidebarThreadPreview, visible_chats.size());
        for (size_t i = 0; i < limit; ++i) {
            render_thread_row(x + 4.f, w - 4.f, *visible_chats[i]);
        }
        if (visible_chats.size() > shell::kSidebarThreadPreview) {
            render_show_more(x + 4.f, w - 4.f, kChatsKey, expanded);
        }
        y += 4.f;
    }
}

// ---------------------------------------------------------------------------
// Settings navigation
// ---------------------------------------------------------------------------

void ShellView::Impl::render_sidebar_settings(IRenderer& r, float x, float& y, float w) {
    AppState& st = state;
    const Theme& tk = r.theme();
    shell::ShellHits& H = hits;
    const Point mp = mouse;
    const Rect panel = layout.sidebar;

    r.push_clipped_text("Settings", {x + 4.f, y, w - 8.f, shell::kSidebarHeaderHeight},
                        16.f, tk.foreground, FontStyle::UiBold, true);
    y += shell::kSidebarHeaderHeight + 6.f;

    struct SettingsNavDef {
        SettingsTab tab;
        const char* label;
        IconId icon;
    };
    static constexpr SettingsNavDef kNav[] = {
        {SettingsTab::General, "General", IconId::Settings},
        {SettingsTab::Providers, "Providers", IconId::Plugins},
        {SettingsTab::Models, "Models", IconId::Sparkles},
        {SettingsTab::Permissions, "Permissions", IconId::Shield},
        {SettingsTab::Appearance, "Appearance", IconId::Sun},
        {SettingsTab::Backends, "Backends", IconId::Terminal},
    };
    for (const auto& def : kNav) {
        const Rect row{x, y, w, 30.f};
        const bool active = st.settings_tab == def.tab;
        const bool hovered = row.contains(mp);
        if (active) {
            r.push_quad(row, tk.list_active, metrics::RADIUS_SM, 0.5f, tk.rail_inset_border);
        } else if (hovered) {
            r.push_quad(row, tk.list_hover, metrics::RADIUS_SM);
        }
        const Color fg =
            active ? tk.foreground : (hovered ? tk.foreground : tk.text_secondary);
        r.draw_icon(def.icon, {row.x + 7.f, row.y + 7.f, 16.f, 16.f}, fg);
        r.push_clipped_text(def.label, {row.x + 30.f, row.y, w - 36.f, row.h}, metrics::TEXT_UI,
                            fg, active ? FontStyle::UiSemiBold : FontStyle::Ui, true);
        H.settings_rows.push_back({row, def.tab});
        y += row.h + 2.f;
    }

    // Back to workspace, anchored to the panel bottom.
    const Rect back{x, panel.bottom() - 44.f, w, 30.f};
    const bool hovered = back.contains(mp);
    if (hovered) r.push_quad(back, tk.list_hover, metrics::RADIUS_MD);
    r.draw_icon(IconId::ChevronLeft, {back.x + 7.f, back.y + 7.f, 16.f, 16.f},
                hovered ? tk.foreground : tk.text_secondary);
    r.push_clipped_text("Back to workspace", {back.x + 30.f, back.y, w - 36.f, back.h},
                        metrics::TEXT_UI, hovered ? tk.foreground : tk.text_secondary,
                        FontStyle::UiMedium, true);
    H.settings_back = back;
}

// ---------------------------------------------------------------------------
// Sidebar events
// ---------------------------------------------------------------------------

bool ShellView::Impl::event_sidebar(const InputEvent& ev) {
    AppState& st = state;
    shell::ShellHits& H = hits;

    switch (ev.type) {
        case InputEvent::Type::MouseDown: {
            if (ev.button != 0) return false;
            const Point p = ev.pos;
            if (H.sidebar_seam.contains(p)) {
                if (ev.click_count >= 2) {
                    st.sidebar_width = metrics::SIDEBAR_DEFAULT_WIDTH;
                } else {
                    dragging_sidebar = true;
                }
                return true;
            }
            if (H.sidebar_search.contains(p)) {
                st.command_palette_open = true;
                return true;
            }
            if (H.sidebar_add_folder.contains(p)) {
                if (st.window) {
                    auto dir = st.window->open_folder_dialog();
                    if (dir && !dir->empty()) st.add_project(std::filesystem::path(*dir));
                }
                return true;
            }
            if (H.sidebar_header_chevron.contains(p)) {
                st.command_palette_open = true;
                return true;
            }
            if (H.sidebar_new_thread.contains(p)) {
                (void)st.create_new_thread(st.active_cwd);
                return true;
            }
            if (H.sidebar_filter.contains(p)) {
                st.search_focused = true;
                return true;
            }
            for (const auto& h : H.sidebar_projects) {
                if (h.rect.contains(p)) {
                    st.collapsed_projects[h.key] = !st.collapsed_projects[h.key];
                    return true;
                }
            }
            for (const auto& h : H.sidebar_threads) {
                if (h.rect.contains(p)) {
                    st.open_thread(h.key);
                    return true;
                }
            }
            for (const auto& h : H.sidebar_show_more) {
                if (h.rect.contains(p)) {
                    st.expanded_projects[h.key] = !st.expanded_projects[h.key];
                    return true;
                }
            }
            if (H.sidebar_chats_header.contains(p)) {
                st.expanded_projects[kChatsKey] = !st.expanded_projects[kChatsKey];
                return true;
            }
            if (H.settings_back.contains(p)) {
                st.navigate(RouteKind::Home);
                return true;
            }
            for (const auto& h : H.settings_rows) {
                if (h.rect.contains(p)) {
                    st.settings_tab = h.tab;
                    return true;
                }
            }
            if (H.sidebar_panel.contains(p)) {
                if (st.search_focused) st.search_focused = false;
                return true;
            }
            return false;
        }
        case InputEvent::Type::MouseUp:
            if (dragging_sidebar) {
                dragging_sidebar = false;
                return true;
            }
            return false;
        case InputEvent::Type::MouseMove:
            if (dragging_sidebar) {
                const float max_w = std::max(
                    metrics::SIDEBAR_MIN_WIDTH,
                    std::min(metrics::SIDEBAR_MAX_WIDTH,
                             layout.viewport.w - metrics::RAIL_WIDTH -
                                 metrics::MAIN_CONTENT_MIN_WIDTH));
                st.sidebar_width = std::clamp(ev.pos.x - metrics::RAIL_WIDTH,
                                              metrics::SIDEBAR_MIN_WIDTH, max_w);
                return true;
            }
            return false;
        case InputEvent::Type::Scroll:
            if (H.sidebar_panel.contains(ev.pos)) {
                const float max_scroll =
                    std::max(0.f, H.sidebar_content_height - H.sidebar_panel.h);
                sidebar_scroll = std::clamp(sidebar_scroll - ev.delta.y, 0.f, max_scroll);
                return true;
            }
            return false;
        case InputEvent::Type::KeyDown:
            if (st.search_focused) {
                if (ev.key == KeyCode::Escape) {
                    st.search_focused = false;
                    st.sidebar_filter.clear();
                    return true;
                }
                if (ev.key == KeyCode::Backspace) {
                    shell::utf8_pop_back(st.sidebar_filter);
                    return true;
                }
                if (ev.key == KeyCode::Enter) {
                    st.search_focused = false;
                    return true;
                }
            }
            return false;
        case InputEvent::Type::TextInput:
            if (st.search_focused) {
                st.sidebar_filter += ev.text;
                return true;
            }
            return false;
        default:
            return false;
    }
}

}  // namespace greencode::ui
