// ⌘K Command Palette: centered modal with a search input and keyboard
// (Up/Down/Enter/Esc) + mouse navigation across shell actions and recent
// threads.

#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace greencode::ui {

// ---------------------------------------------------------------------------
// Palette model
// ---------------------------------------------------------------------------

std::vector<shell::PaletteEntry> ShellView::Impl::build_palette_entries() const {
    const AppState& st = state;
    std::vector<shell::PaletteEntry> out;
    const std::string q = shell::to_lower(palette_query);
    auto matches = [&](const std::string& s) {
        return q.empty() || shell::to_lower(s).find(q) != std::string::npos;
    };

    struct ActionDef {
        shell::PaletteAction action;
        const char* label;
        const char* hint;
        IconId icon;
    };
    static constexpr ActionDef kActions[] = {
        {shell::PaletteAction::NewThread, "New thread", "⌘N", IconId::NewThread},
        {shell::PaletteAction::NewWorktreeThread, "New worktree thread", "", IconId::GitBranch},
        {shell::PaletteAction::ForkThread, "Fork active thread", "", IconId::SplitPane},
        {shell::PaletteAction::OpenOrchestration, "Orchestration & Workflows", "", IconId::Workflows},
        // Rail routes that had no palette action; icons mirror rail.cpp's
        // kRailRoutes so each entry matches its rail button.
        {shell::PaletteAction::OpenHome, "Home", "", IconId::Home},
        {shell::PaletteAction::OpenInbox, "Inbox", "", IconId::Inbox},
        {shell::PaletteAction::OpenProjects, "Projects", "", IconId::Projects},
        {shell::PaletteAction::OpenTasks, "Tasks", "", IconId::Tasks},
        {shell::PaletteAction::OpenPullRequests, "Pull Requests", "", IconId::CodeReview},
        {shell::PaletteAction::OpenPlugins, "Plugins", "", IconId::Grid},
        {shell::PaletteAction::ToggleSidebar, "Toggle sidebar", "⌘B", IconId::SidebarToggle},
        {shell::PaletteAction::ToggleInspector, "Toggle inspector", "⌘J", IconId::Grid},
        {shell::PaletteAction::ToggleTheme, "Toggle theme", "", IconId::Sun},
        {shell::PaletteAction::SwitchProject, "Switch project...", "", IconId::Folder},
        {shell::PaletteAction::OpenFolder, "Open folder...", "", IconId::Folder},
        {shell::PaletteAction::OpenSettings, "Settings", "⌘,", IconId::Settings},
        {shell::PaletteAction::OpenShortcuts, "Keyboard shortcuts", "⌘/", IconId::Help},
        // Synara-style hubs: create/bind go through the real core API; the
        // icons mirror the sidebar's hub glyph mapping.
        {shell::PaletteAction::CreateHubForCurrentProject, "Create hub for current project", "",
         IconId::Workflows},
        {shell::PaletteAction::BindActiveThreadAsHub, "Bind active thread as hub coordinator", "",
         IconId::Pin},
    };
    for (const auto& def : kActions) {
        if (!matches(def.label)) continue;
        shell::PaletteEntry e;
        e.action = def.action;
        e.label = def.label;
        e.hint = def.hint;
        e.section = "Actions";
        e.icon = def.icon;
        out.push_back(std::move(e));
    }

    // Registered projects use the same normalization/filtering and selection
    // helper as the anchored picker. Opening ⌘K never persists anything;
    // choosing an already-registered row is also config-write-free.
    for (const auto& project : st.projects) {
        if (project.empty()) continue;
        const std::string name = shell::path_basename(project);
        const std::string full_path = project.generic_string();
        if (!matches(name) && !matches(full_path)) continue;
        const bool current = shell::path_key(project) == shell::path_key(st.active_cwd);
        shell::PaletteEntry e;
        e.action = shell::PaletteAction::SelectProject;
        e.id = full_path;
        e.label = name;
        e.hint = std::string(current ? "Current · " : "") + full_path;
        e.section = "Projects";
        e.icon = IconId::Folder;
        out.push_back(std::move(e));
    }

    // Recent threads (sessions are kept sorted by recency). Ranked after the
    // static actions but BEFORE the goal-launch entries below, so typing a
    // thread's name pre-selects the thread (Enter opens it) instead of an
    // orchestration launch with that text as the goal.
    size_t count = 0;
    for (const auto& meta : st.sessions) {
        if (count >= 8) break;
        const std::string title = meta.title.empty() ? "New thread" : meta.title;
        if (!matches(title)) continue;
        shell::PaletteEntry e;
        e.action = shell::PaletteAction::OpenThread;
        e.id = meta.id;
        e.label = title;
        e.section = "Threads";
        e.provider = shell::provider_of_model(meta.model);
        std::string hint;
        for (const auto& p : st.projects) {
            if (shell::path_within(meta.cwd, p)) {
                hint = shell::path_basename(p);
                break;
            }
        }
        const std::string age = shell::format_relative_time(meta.updated, unix_time_ms());
        if (!age.empty()) {
            if (!hint.empty()) hint += ", ";
            hint += age;
        }
        e.hint = std::move(hint);
        out.push_back(std::move(e));
        ++count;
    }

    // Hubs (Synara-style project hubs): one switch entry plus one remove entry
    // per cached hub row, ranked after Projects/Threads and before the goal
    // launches. Rows carry the coordinator identity: mapped icon, coordinator
    // color tint, and the project basename (+ pending-approval/stale hints).
    for (const auto& summary : hub_rows(st)) {
        const std::string name = summary.hub.coordinator_name.empty() ? summary.hub.id
                                                                      : summary.hub.coordinator_name;
        const std::string project_name = shell::path_basename(summary.hub.project_path);
        const bool hub_match = matches(name) || matches(project_name);
        if (hub_match) {
            shell::PaletteEntry e;
            e.action = shell::PaletteAction::OpenHub;
            e.id = summary.hub.id;
            e.label = name;
            e.section = "Hubs";
            e.icon = hub_icon_for_key(summary.hub.coordinator_icon);
            e.accent_rgb = hub_color_for_key(summary.hub.coordinator_color);
            std::string hint = project_name;
            if (summary.pending_approval_count > 0) {
                hint += " · " + std::to_string(summary.pending_approval_count) + " waiting";
            }
            if (!summary.project_exists) {
                hint += " · project missing";
            } else if (!summary.coordinator_error.empty()) {
                hint += " · thread missing";
            }
            e.hint = std::move(hint);
            out.push_back(std::move(e));
        }
        const std::string remove_label = "Remove hub: " + name;
        if (hub_match || matches(remove_label)) {
            shell::PaletteEntry rm;
            rm.action = shell::PaletteAction::RemoveHub;
            rm.id = summary.hub.id;
            rm.label = remove_label;
            rm.section = "Hubs";
            rm.icon = IconId::Close;
            rm.hint = project_name;
            out.push_back(std::move(rm));
        }
    }

    // Goal-driven orchestration launches: when the user has typed something,
    // offer to launch a pipeline / fan-out with that text as the goal.
    //
    // Ranking rationale (top to bottom): static actions > project matches >
    // thread matches > hub matches > goal launches. Static actions come first
    // so an exact label match (e.g. searching "orchestration" to open the
    // board) still wins on Enter. Thread matches come before the goal
    // launches so searching a thread never pre-selects an orchestration
    // launch. The goal-launch entries stay present whenever the query is
    // non-empty: when nothing else matches they are the only entries and
    // launch directly, as before.
    if (!q.empty()) {
        std::string goal = palette_query;
        const size_t first = goal.find_first_not_of(" \t\n\r");
        const size_t last = goal.find_last_not_of(" \t\n\r");
        goal = (first == std::string::npos) ? "" : goal.substr(first, last - first + 1);
        if (!goal.empty()) {
            const std::string short_goal =
                goal.size() > 60 ? goal.substr(0, 57) + "..." : goal;
            shell::PaletteEntry pe;
            pe.action = shell::PaletteAction::LaunchPipeline;
            pe.label = "Launch pipeline with goal: " + short_goal;
            pe.hint = "Planner → Worker → Reviewer";
            pe.section = "Launch";  // own section: entries sit after Threads, so
            // reusing "Actions" would render that header twice
            pe.icon = IconId::Workflows;
            out.push_back(std::move(pe));
            shell::PaletteEntry fe;
            fe.action = shell::PaletteAction::LaunchFanout;
            fe.label = "Launch fan-out with goal: " + short_goal;
            fe.hint = "Parallel agents + synthesizer";
            fe.section = "Launch";
            fe.icon = IconId::Sparkles;
            out.push_back(std::move(fe));
        }
    }
    return out;
}

void ShellView::Impl::ensure_palette_entries() {
    if (!palette_dirty) return;
    palette_entries = build_palette_entries();
    palette_dirty = false;
    if (palette_selected >= palette_entries.size()) palette_selected = 0;
}

void ShellView::Impl::move_palette_selection(int delta) {
    ensure_palette_entries();
    const size_t n = palette_entries.size();
    if (n == 0) {
        palette_selected = 0;
        return;
    }
    if (delta > 0) {
        palette_selected = (palette_selected + 1) % n;
    } else {
        palette_selected = (palette_selected + n - 1) % n;
    }
}

void ShellView::Impl::run_palette_action(const shell::PaletteEntry& entry) {
    AppState& st = state;
    st.command_palette_open = false;
    palette_was_open = false;
    switch (entry.action) {
        case shell::PaletteAction::NewThread:
            (void)st.create_new_thread(st.active_cwd);
            break;
        case shell::PaletteAction::NewWorktreeThread:
            (void)st.create_worktree_thread(st.active_cwd);
            break;
        case shell::PaletteAction::ForkThread:
            (void)st.fork_active_thread();
            break;
        case shell::PaletteAction::OpenOrchestration:
            st.navigate(RouteKind::Workflows);
            break;
        case shell::PaletteAction::OpenHome:
            st.navigate(RouteKind::Home);
            break;
        case shell::PaletteAction::OpenInbox:
            st.navigate(RouteKind::Inbox);
            break;
        case shell::PaletteAction::OpenProjects:
            st.navigate(RouteKind::Projects);
            break;
        case shell::PaletteAction::OpenTasks:
            st.navigate(RouteKind::Tasks);
            break;
        case shell::PaletteAction::OpenPullRequests:
            st.navigate(RouteKind::PullRequests);
            break;
        case shell::PaletteAction::OpenPlugins:
            st.navigate(RouteKind::Plugins);
            break;
        case shell::PaletteAction::LaunchPipeline:
        case shell::PaletteAction::LaunchFanout: {
            // palette_query still holds the typed goal here (it is cleared on
            // the next palette open, in render_palette). Trim stray whitespace.
            std::string goal = palette_query;
            const size_t first = goal.find_first_not_of(" \t\n\r");
            const size_t last = goal.find_last_not_of(" \t\n\r");
            goal = (first == std::string::npos) ? "" : goal.substr(first, last - first + 1);
            if (entry.action == shell::PaletteAction::LaunchPipeline) {
                (void)st.launch_pipeline_orchestration(goal);
            } else {
                (void)st.launch_fanout_orchestration(goal);
            }
            break;
        }
        case shell::PaletteAction::ToggleSidebar:
            st.sidebar_open = !st.sidebar_open;
            break;
        case shell::PaletteAction::ToggleInspector:
            st.right_dock_open = !st.right_dock_open;
            break;
        case shell::PaletteAction::ToggleTheme:
            st.toggle_theme();
            break;
        case shell::PaletteAction::SwitchProject:
            open_project_picker(st);
            break;
        case shell::PaletteAction::SelectProject:
            (void)select_project(st, std::filesystem::path(entry.id), false);
            break;
        case shell::PaletteAction::OpenFolder:
            if (st.window) {
                auto dir = st.window->open_folder_dialog();
                if (dir && !dir->empty())
                    (void)select_project(st, std::filesystem::path(*dir), true);
            }
            break;
        case shell::PaletteAction::OpenSettings:
            st.navigate(RouteKind::Settings);
            break;
        case shell::PaletteAction::OpenShortcuts:
            st.shortcuts_modal_open = true;
            break;
        case shell::PaletteAction::OpenThread:
            st.open_thread(entry.id);
            break;
        case shell::PaletteAction::CreateHubForCurrentProject: {
            const std::filesystem::path project = hub_context_project(st);
            if (project.empty()) {
                st.push_toast("Couldn't create hub", "No current project", true);
                break;
            }
            // Default appearance: the core derives the coordinator name from
            // the project basename and uses the "hub"/"default" icon/color.
            (void)hub_create_for_project(st, project, HubAppearance{});
            break;
        }
        case shell::PaletteAction::BindActiveThreadAsHub: {
            if (st.active_session_id.empty()) {
                st.push_toast("Couldn't bind hub",
                              "Open the thread to designate as coordinator first", true);
                break;
            }
            (void)hub_bind_thread(st, hub_context_project(st), st.active_session_id,
                                  HubAppearance{});
            break;
        }
        case shell::PaletteAction::OpenHub:
            (void)hub_open_coordinator(st, entry.id);
            break;
        case shell::PaletteAction::RemoveHub:
            // Clear confirmation: open the modal overlay; removal only happens
            // on explicit confirm (Enter/click Remove), never directly from
            // the palette. run_palette_action already closed the palette.
            open_hub_confirm(entry.id);
            break;
    }
}

// ---------------------------------------------------------------------------
// Palette rendering
// ---------------------------------------------------------------------------

void ShellView::Impl::render_palette(IRenderer& r) {
    AppState& st = state;
    const Theme& tk = r.theme();
    shell::ShellHits& H = hits;
    const Size vp = layout.viewport;
    const Point mp = mouse;

    if (!palette_was_open) {
        palette_was_open = true;
        palette_query.clear();
        palette_selected = 0;
        palette_scroll = 0.f;
        palette_dirty = true;
        // Fresh open: refresh the core-backed hub cache once so the palette's
        // hub list/badges are current (user-initiated, not the 50 ms tick).
        (void)refresh_hubs(state, true);
    }
    ensure_palette_entries();

    // Dim backdrop.
    r.push_quad({0.f, 0.f, vp.w, vp.h}, Color::hex(0x000000, 0.45f));

    const float card_w = std::min(shell::kPaletteWidth, vp.w - 40.f);
    const float card_x = (vp.w - card_w) * 0.5f;
    const float card_y = std::max(72.f, vp.h * 0.16f);

    // Pre-pass: entry offsets (section headers included) for scroll clamping.
    const size_t n = palette_entries.size();
    std::vector<float> entry_y(n);
    float content_h = 0.f;
    std::string last_section;
    for (size_t i = 0; i < n; ++i) {
        if (palette_entries[i].section != last_section) {
            content_h += 22.f;
            last_section = palette_entries[i].section;
        }
        entry_y[i] = content_h;
        content_h += shell::kPaletteRowHeight;
    }
    const float list_h = std::min(content_h, shell::kPaletteListMaxHeight);
    palette_content_height = content_h;
    palette_list_height = list_h;

    // Keep the selection visible.
    if (n > 0 && palette_selected < n) {
        const float sel_top = entry_y[palette_selected];
        const float sel_bottom = sel_top + shell::kPaletteRowHeight;
        if (sel_top - palette_scroll < 0.f) {
            palette_scroll = sel_top;
        } else if (sel_bottom - palette_scroll > list_h) {
            palette_scroll = sel_bottom - list_h;
        }
    }
    palette_scroll = std::clamp(palette_scroll, 0.f, std::max(0.f, content_h - list_h));

    const float input_h = shell::kPaletteInputHeight;
    const float card_h = 10.f + input_h + 8.f + list_h + 8.f;
    const Rect card{card_x, card_y, card_w, card_h};
    H.palette_card = card;

    r.push_quad(card, tk.popover_bg, metrics::RADIUS_XL, 1.f, tk.popover_border, 24.f);

    // Search input.
    const Rect input{card.x + 10.f, card.y + 10.f, card.w - 20.f, input_h};
    r.push_quad(input, tk.editor_bg, metrics::RADIUS_SM, 1.f, tk.border_focus);
    r.draw_icon(IconId::Search,
                {input.x + 10.f, input.y + (input.h - 14.f) * 0.5f, 14.f, 14.f},
                tk.text_tertiary);
    const bool query_empty = palette_query.empty();
    const std::string shown = query_empty ? "Search threads, projects, routes, or commands..."
                                          : palette_query;
    const Color query_fg = query_empty ? tk.text_tertiary : tk.foreground;
    r.push_clipped_text(shown, {input.x + 32.f, input.y, input.w - 40.f, input.h},
                        metrics::TEXT_UI, query_fg, FontStyle::Ui, true);
    if (std::fmod(r.animation_time(), 1.f) < 0.5f) {
        const float tw = r.measure_text(palette_query, metrics::TEXT_UI, FontStyle::Ui).w;
        const float caret_x = std::min(input.x + 32.f + tw, input.right() - 8.f);
        r.push_quad({caret_x, input.y + 8.f, 1.5f, input.h - 16.f}, tk.accent);
    }
    H.palette_input = input;
    if (st.window) st.window->set_ime_rect(input);

    // Results list.
    const Rect list_rect{card.x, card.y + 10.f + input_h + 8.f, card.w, list_h};
    H.palette_rows.clear();
    r.push_clip(list_rect);
    float ry = list_rect.y - palette_scroll;
    last_section.clear();
    for (size_t i = 0; i < n; ++i) {
        const shell::PaletteEntry& e = palette_entries[i];
        if (e.section != last_section) {
            r.push_clipped_text(e.section, {card.x + 16.f, ry, card.w - 32.f, 18.f},
                                metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::UiSemiBold,
                                true);
            ry += 22.f;
            last_section = e.section;
        }
        const Rect row{card.x + 8.f, ry, card.w - 16.f, shell::kPaletteRowHeight};
        const bool hovered = row.contains(mp);
        if (hovered) palette_selected = i;
        const bool selected = i == palette_selected;
        if (selected || hovered) {
            r.push_quad(row, selected ? tk.list_active : tk.list_hover, metrics::RADIUS_SM);
        }

        const Rect icon_rc{row.x + 8.f, row.y + (row.h - 16.f) * 0.5f, 16.f, 16.f};
        if (e.action == shell::PaletteAction::OpenThread && !e.provider.empty()) {
            r.draw_provider_badge(e.provider, icon_rc,
                                  shell::provider_accent_color(e.provider, tk));
        } else if (e.accent_rgb.has_value()) {
            // Hub rows: the coordinator color tints the mapped icon.
            r.draw_icon(e.icon, icon_rc, Color::hex(*e.accent_rgb));
        } else {
            r.draw_icon(e.icon, icon_rc, selected ? tk.foreground : tk.text_secondary);
        }

        const float hint_w = e.hint.empty()
                                 ? 0.f
                                 : r.measure_text(e.hint, metrics::TEXT_UI_XS, FontStyle::Ui).w +
                                       16.f;
        const float label_x = row.x + 32.f;
        const float label_w = std::max(0.f, row.right() - 10.f - hint_w - label_x);
        if (label_w > 4.f) {
            r.push_clipped_text(
                shell::ellipsize(r, e.label, label_w, metrics::TEXT_UI, FontStyle::Ui),
                {label_x, row.y, label_w, row.h}, metrics::TEXT_UI,
                selected ? tk.foreground : tk.text_secondary, FontStyle::Ui, true);
        }
        if (!e.hint.empty() && hint_w > 8.f) {
            r.push_clipped_text(e.hint,
                                {row.right() - 2.f - hint_w + 8.f, row.y, hint_w - 8.f, row.h},
                                metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui, true);
        }
        H.palette_rows.push_back(row);
        ry += shell::kPaletteRowHeight;
    }
    if (n == 0) {
        r.push_clipped_text("No results",
                            {card.x + 16.f, list_rect.y + 12.f, card.w - 32.f, 24.f},
                            metrics::TEXT_UI, tk.text_tertiary, FontStyle::Ui, true);
    }
    r.pop_clip();
}

// ---------------------------------------------------------------------------
// Palette events
// ---------------------------------------------------------------------------

bool ShellView::Impl::event_palette(const InputEvent& ev) {
    AppState& st = state;

    switch (ev.type) {
        case InputEvent::Type::KeyDown: {
            if (ev.key == KeyCode::Escape) {
                st.command_palette_open = false;
                palette_was_open = false;
                return true;
            }
            if (shell::is_cmd_key(ev, 'k') || shell::is_cmd_key(ev, 'p')) {
                st.command_palette_open = false;
                palette_was_open = false;
                return true;
            }
            if (ev.mods.cmd || ev.mods.ctrl) return true;  // swallow other combos
            ensure_palette_entries();
            if (ev.key == KeyCode::Up) {
                move_palette_selection(-1);
                return true;
            }
            if (ev.key == KeyCode::Down) {
                move_palette_selection(1);
                return true;
            }
            if (ev.key == KeyCode::Enter) {
                if (palette_selected < palette_entries.size()) {
                    run_palette_action(palette_entries[palette_selected]);
                }
                return true;
            }
            if (ev.key == KeyCode::Backspace) {
                shell::utf8_pop_back(palette_query);
                palette_selected = 0;
                palette_dirty = true;
                return true;
            }
            return true;  // modal: swallow everything else (TextInput carries text)
        }
        case InputEvent::Type::TextInput:
            palette_query += ev.text;
            palette_selected = 0;
            palette_dirty = true;
            return true;
        case InputEvent::Type::MouseMove:
            for (size_t i = 0; i < hits.palette_rows.size() && i < palette_entries.size(); ++i) {
                if (hits.palette_rows[i].contains(ev.pos)) {
                    palette_selected = i;
                    break;
                }
            }
            return true;
        case InputEvent::Type::MouseDown: {
            if (ev.button != 0) return true;
            ensure_palette_entries();
            for (size_t i = 0; i < hits.palette_rows.size() && i < palette_entries.size(); ++i) {
                if (hits.palette_rows[i].contains(ev.pos)) {
                    run_palette_action(palette_entries[i]);
                    return true;
                }
            }
            return false;  // outside the rows: handle_event closes on backdrop clicks
        }
        case InputEvent::Type::Scroll: {
            const float max_scroll =
                std::max(0.f, palette_content_height - palette_list_height);
            palette_scroll = std::clamp(palette_scroll - ev.delta.y, 0.f, max_scroll);
            return true;
        }
        default:
            return true;  // modal swallows everything else
    }
}

}  // namespace greencode::ui
