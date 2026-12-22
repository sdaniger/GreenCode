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
#include <cmath>
#include <fstream>
#include <mutex>
#include <set>
#include <vector>

namespace greencode::ui {
namespace {

// Last mods seen on a pointer event + when (ms). Guards: g_pointer_mods_mu.
std::mutex g_pointer_mods_mu;
Modifiers g_pointer_mods;
uint64_t g_pointer_mods_ms = 0;

void draw_chrome_button(IRenderer& r, const Theme& tk, Rect rc, IconId icon, bool hovered,
                        Color fg, bool fill_active, float icon_size = 15.f) {
    const uint64_t anim_key = (static_cast<uint64_t>(std::lround(rc.x)) << 32) ^
                              (static_cast<uint64_t>(std::lround(rc.y)) << 12) ^
                              (static_cast<uint64_t>(icon) + 0x517cc1b7u);
    const float ht = r.animate_value(anim_key, hovered ? 1.f : 0.f, 18.f);
    if (fill_active) {
        r.push_quad(rc, tk.list_active, metrics::RADIUS_SM, 0.5f, tk.border_light);
    } else if (ht > 0.01f) {
        r.push_quad(rc, tk.list_hover.mul_alpha(ht), metrics::RADIUS_SM);
    }
    const Color icon_col = fill_active ? fg : Color::mix(fg, tk.foreground, ht * 0.45f);
    r.draw_icon(icon, shell::centered_rect(rc, icon_size, icon_size), icon_col);
}

void toggle_right_tab(AppState& st, RightTab tab) {
    if (st.right_dock_open && st.right_tab == tab) {
        st.right_dock_open = false;
    } else {
        st.open_right_tab(tab);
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
        const std::string title = tab.title.empty() ? tr(st, "New thread", "新しいスレッド") : tab.title;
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

    // When crowded, drop inactive tabs (farthest from the active tab first)
    // so the active tab always keeps its minimum readable label instead of
    // collapsing into a bare close button.
    std::vector<bool> dropped(n, false);
    size_t active_idx = n;
    for (size_t i = 0; i < n; ++i) {
        if (is_active(i)) {
            active_idx = i;
            break;
        }
    }
    if (total > avail && active_idx < n && avail >= 48.f) {
        const float active_min = std::min({widths[active_idx], avail, kTabActiveMinWidth});
        auto recompute_total = [&]() {
            float sum = 0.f;
            size_t vis = 0;
            for (size_t i = 0; i < n; ++i) {
                if (dropped[i]) continue;
                sum += widths[i];
                ++vis;
            }
            if (vis > 1) sum += kTabGap * static_cast<float>(vis - 1);
            return sum;
        };
        while (total > avail) {
            size_t victim = n;
            size_t best_dist = 0;
            for (size_t i = 0; i < n; ++i) {
                if (i == active_idx || dropped[i]) continue;
                const size_t dist = i > active_idx ? i - active_idx : active_idx - i;
                if (victim == n || dist > best_dist) {
                    victim = i;
                    best_dist = dist;
                }
            }
            if (victim == n) break;
            dropped[victim] = true;
            total = recompute_total();
            // Stop once the active tab has room to keep its minimum width.
            if (total <= avail && widths[active_idx] >= active_min - 0.01f) break;
        }
        if (widths[active_idx] < active_min) {
            widths[active_idx] = active_min;
        }
    }

    // Lay out left-to-right in original order. Dropped or overflowing pills
    // stay reachable via the overflow chevron / command palette.
    float tx = tabs_left;
    for (size_t i = 0; i < n; ++i) {
        const TabItem& tab = st.tabs[i];
        TabStripEntry e;
        e.index = i;
        e.session_id = tab.session_id;
        e.title = tab.title.empty() ? tr(st, "New thread", "新しいスレッド") : tab.title;
        e.active = is_active(i);
        float w = widths[i];
        if (dropped[i] || tx + w > limit + 0.5f) {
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
// Project chip & picker model (Synara ProjectPicker parity)
//
// State lives in a file-local registry keyed by AppState* because the AppState
// header is frozen and the centered empty-draft pill in the chat view must be
// able to open the same picker (the same frozen-header pattern as the
// runtime/approval/toast books in app_state.cpp). UI thread only; ~AppState
// tears the entry down via project_picker_forget.
// ---------------------------------------------------------------------------

namespace {
std::map<const AppState*, ProjectPickerState> g_picker_states;
}  // namespace

ProjectPickerState& project_picker_state(AppState& st) {
    return g_picker_states[&st];
}

bool project_picker_is_open(const AppState& st) {
    const auto it = g_picker_states.find(&st);
    return it != g_picker_states.end() && it->second.open;
}

void project_picker_set_open(AppState& st, bool open) {
    ProjectPickerState& ps = project_picker_state(st);
    if (ps.open == open) return;
    ps.open = open;
    ps.marked.clear();
    ps.ime_active = false;
    ps.error.clear();
    // AX nodes are valid only for the frame that produced them. Clear them on
    // every real open/close transition; the next render publishes fresh geometry.
    ps.card_rect = Rect{};
    ps.ax_input = AccessibilityNode{};
    ps.ax_rows.clear();
    ps.ax_open_folder = AccessibilityNode{};
    if (open) {
        // Fresh search every time (Synara clears the query on close), with the
        // current project pre-selected so Enter is a safe no-op. Opening the
        // picker never persists anything by itself. The anchor override is
        // cleared: the default anchor is below the top-strip chip.
        ps.query.clear();
        ps.scroll = 0.f;
        ps.selected = 0;
        ps.anchor_rect = Rect{};
        ps.anchor_above = false;
        ps.anchor_center = false;
        const std::string active_key = shell::path_key(st.active_cwd);
        for (size_t i = 0; i < st.projects.size(); ++i) {
            if (shell::path_key(st.projects[i]) == active_key) {
                ps.selected = i;
                break;
            }
        }
    }
}

void open_project_picker(AppState& st) {
    st.command_palette_open = false;
    st.shortcuts_modal_open = false;
    st.model_picker_open = false;
    st.access_picker_open = false;
    project_picker_set_open(st, true);
}

void open_project_picker_at(AppState& st, Rect anchor, bool above, bool center) {
    open_project_picker(st);  // closes competing pickers and resets query/selection
    ProjectPickerState& ps = project_picker_state(st);
    ps.anchor_rect = anchor;
    ps.anchor_above = above;
    ps.anchor_center = center;
}

namespace {

// Read-only current-branch probe: reads .git/HEAD directly instead of spawning
// git (git::current_branch runs a process and is unsafe per frame). Walks up
// from `start` (bounded) so a subdirectory cwd still finds its repo, and
// resolves worktree/submodule .git files ("gitdir: <path>"). Returns the
// branch name, a short SHA for a detached HEAD, or "" when unavailable.
std::string read_git_head_branch(const std::filesystem::path& start) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path dir = start;
    for (int depth = 0; depth < 8 && !dir.empty(); ++depth) {
        const fs::path dotgit = dir / ".git";
        fs::path head;
        if (fs::is_directory(dotgit, ec)) {
            head = dotgit / "HEAD";
        } else if (fs::is_regular_file(dotgit, ec)) {
            std::ifstream in(dotgit);
            std::string line;
            if (std::getline(in, line) && line.rfind("gitdir:", 0) == 0) {
                std::string gd = line.substr(7);
                const size_t b = gd.find_first_not_of(" \t\r\n");
                const size_t e = gd.find_last_not_of(" \t\r\n");
                if (b != std::string::npos) {
                    fs::path gitdir(gd.substr(b, e - b + 1));
                    if (gitdir.is_relative()) gitdir = dir / gitdir;
                    head = gitdir / "HEAD";
                }
            }
        }
        if (!head.empty()) {
            std::ifstream in(head);
            if (!in) return "";
            std::string content((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
            const size_t b = content.find_first_not_of(" \t\r\n");
            const size_t e = content.find_last_not_of(" \t\r\n");
            if (b == std::string::npos) return "";
            const std::string ref = content.substr(b, e - b + 1);
            static const std::string kHeads = "ref: refs/heads/";
            if (ref.rfind(kHeads, 0) == 0) return ref.substr(kHeads.size());
            if (ref.rfind("ref:", 0) == 0) return "";  // unusual ref: not a branch
            // Detached HEAD: show a short SHA.
            return ref.substr(0, std::min<size_t>(ref.size(), 7));
        }
        const fs::path parent = dir.parent_path();
        if (parent == dir) break;
        dir = parent;
    }
    return "";
}

}  // namespace

std::string current_branch_chip_text(AppState& st) {
    ProjectPickerState& ps = project_picker_state(st);
    const uint64_t now = unix_time_ms();
    const std::string cwd_key = shell::path_key(st.active_cwd);
    if (ps.branch_cwd_key == cwd_key && now - ps.branch_fetched_ms < shell::kBranchChipRefreshMs) {
        return ps.branch;
    }
    ps.branch_cwd_key = cwd_key;
    ps.branch_fetched_ms = now;
    ps.branch = read_git_head_branch(st.active_cwd);
    return ps.branch;
}

void branch_chip_refresh(AppState& st) { project_picker_state(st).branch_fetched_ms = 0; }

void project_picker_forget(AppState& st) {
    g_picker_states.erase(&st);
}

namespace shell {

std::vector<ProjectPickerRow> project_picker_rows(const AppState& st, const std::string& query) {
    std::vector<ProjectPickerRow> out;
    const std::string active_key = path_key(st.active_cwd);
    for (const auto& p : st.projects) {
        if (p.empty()) continue;
        ProjectPickerRow row;
        row.path = p;
        row.name = path_basename(p);
        row.current = path_key(p) == active_key;
        // Case-insensitive substring on name OR full path. ASCII case folding
        // only; the byte-substring match is UTF-8 safe, so Japanese (and any
        // other non-ASCII) names/paths filter correctly.
        if (!query.empty() && !contains_case_insensitive(row.name, query) &&
            !contains_case_insensitive(p.generic_string(), query)) {
            continue;
        }
        out.push_back(std::move(row));
    }
    return out;
}

}  // namespace shell

ProjectSelectResult select_project(AppState& st, const std::filesystem::path& dir,
                                   bool persist_add) {
    if (dir.empty()) return ProjectSelectResult::Missing;
    // Validate before the same-project shortcut as well. Otherwise a deep link
    // or crafted dialog result for a deleted active_cwd could register a missing
    // path before returning Unchanged.
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec) {
        st.push_toast("Project unavailable", dir.string() + " no longer exists", true);
        return ProjectSelectResult::Missing;
    }
    const std::string key = shell::path_key(dir);
    if (key == shell::path_key(st.active_cwd)) {
        // Same existing project: selecting it is a strict no-op. An explicit
        // "Open folder..." still registers the path (intentional persistence).
        if (persist_add) st.add_project(dir);
        return ProjectSelectResult::Unchanged;
    }
    if (persist_add) st.add_project(dir);  // explicit intent; writes config once when new
    st.active_cwd = dir;
    rebuild_projects(st);  // active first; no config write, no session reload
    // Home / new-draft context: never open an old thread and never migrate the
    // current thread/draft. Tabs, runtimes, queues and unsaved drafts are
    // untouched; the existing main.cpp tick syncs inspector.set_cwd from
    // active_cwd. (Same clear-then-navigate pattern as close_tab.) Compatible
    // with ephemeral drafts: they are AppState-owned and survive the switch.
    st.active_session_id.clear();
    st.navigate(RouteKind::Home);
    return ProjectSelectResult::Selected;
}

std::vector<AccessibilityNode> project_picker_accessibility(AppState& st) {
    std::vector<AccessibilityNode> out;
    ProjectPickerState& ps = project_picker_state(st);
    // The top-strip chip and the popover have independent geometry. In
    // particular, a narrow layout may hide the chip while a chat trigger still
    // owns a visible, fully operable picker.
    if (!ps.chip_rect.empty()) {
        AccessibilityNode chip;
        chip.role = AccessibilityRole::Button;
        chip.identifier = "project-chip";
        chip.target_key = "project-chip:" + st.active_cwd.generic_string();
        chip.label = "Project: " + shell::path_basename(st.active_cwd);
        chip.value = st.active_cwd.string();
        chip.value_valid = true;
        chip.frame = ps.chip_rect;
        chip.activatable = true;  // toggles the picker; always safe to activate
        out.push_back(std::move(chip));
    }
    if (ps.open && !ps.card_rect.empty()) {
        AccessibilityNode picker;
        picker.role = AccessibilityRole::Group;
        picker.identifier = "project-picker";
        picker.target_key = "project-picker:" + st.active_cwd.generic_string();
        picker.label = "Project picker";
        picker.value =
            std::to_string(shell::project_picker_rows(st, ps.query).size()) + " projects";
        picker.value_valid = true;
        picker.frame = ps.card_rect;
        picker.activatable = false;
        // Only current-frame, visible hit geometry is opted into activation.
        // AX press synthesizes the same mouse event as these exact rects.
        if (!ps.ax_input.frame.empty()) picker.children.push_back(ps.ax_input);
        for (const auto& row : ps.ax_rows) picker.children.push_back(row);
        if (!ps.ax_open_folder.frame.empty())
            picker.children.push_back(ps.ax_open_folder);
        out.push_back(std::move(picker));
    }
    return out;
}

void ShellView::Impl::render_project_picker(IRenderer& r) {
    AppState& st = state;
    shell::ShellHits& H = hits;
    H.project_picker_card = Rect{};
    H.project_picker_input = Rect{};
    H.project_picker_rows.clear();
    H.project_picker_open_folder = Rect{};
    if (!project_picker_is_open(st)) return;

    ProjectPickerState& ps = project_picker_state(st);
    ps.card_rect = Rect{};
    ps.ax_input = AccessibilityNode{};
    ps.ax_rows.clear();
    ps.ax_open_folder = AccessibilityNode{};
    const Theme& tk = r.theme();
    const Size vp = layout.viewport;
    if (vp.w <= 16.f || vp.h <= 16.f) return;
    const float appear = appear_progress(r, project_picker_appear, 0x0A11CE15ull, 32.f);
    const std::vector<shell::ProjectPickerRow> rows =
        shell::project_picker_rows(st, ps.query);
    const size_t total = rows.size() + 1;  // final row is always Open folder...
    if (ps.selected >= total) ps.selected = total - 1;

    // A light backdrop makes the popover readable without hiding the draft.
    r.push_alpha(appear);
    r.push_quad({0.f, 0.f, vp.w, vp.h}, Color::hex(0x000000, 0.20f));
    r.pop_alpha();
    const FadeSlide layer(r, appear, 0.f, 2.f);

    const float card_w = std::min(shell::kProjectPickerWidth, vp.w - 16.f);
    const float content_h = static_cast<float>(rows.size()) * shell::kProjectPickerRowHeight;
    const float empty_h = 44.f;
    const float desired_list_h = rows.empty() ? empty_h : content_h;
    const float viewport_list_cap = std::max(60.f, vp.h - 220.f);
    const float list_h = std::min(desired_list_h,
                                  std::min(shell::kProjectPickerListMaxHeight, viewport_list_cap));
    ps.content_height = content_h;
    ps.list_height = list_h;

    // Keep the keyboard/mouse selection visible; Open folder is docked below
    // the scrolling list and therefore never scrolls out of reach.
    if (ps.selected < rows.size() && list_h > 0.f) {
        const float top = static_cast<float>(ps.selected) * shell::kProjectPickerRowHeight;
        const float bottom = top + shell::kProjectPickerRowHeight;
        if (top < ps.scroll) ps.scroll = top;
        if (bottom > ps.scroll + list_h) ps.scroll = bottom - list_h;
    }
    ps.scroll = std::clamp(ps.scroll, 0.f, std::max(0.f, content_h - list_h));

    const float input_h = shell::kProjectPickerInputHeight;
    const float open_h = 34.f;
    const float error_h = ps.error.empty() ? 0.f : 24.f;
    const float card_h = 8.f + input_h + 8.f + list_h + 6.f + open_h + error_h + 8.f;
    Rect anchor = ps.anchor_rect;
    if (anchor.empty()) anchor = ps.chip_rect;
    if (anchor.empty()) {
        anchor = Rect{8.f, std::max(8.f, metrics::TOP_BAR_HEIGHT - 8.f), 180.f, 26.f};
    }
    float card_x = ps.anchor_center ? anchor.x + (anchor.w - card_w) * 0.5f : anchor.x;
    float card_y = ps.anchor_above ? anchor.y - card_h - 6.f : anchor.bottom() + 6.f;
    if (!ps.anchor_above && card_y + card_h > vp.h - 8.f) {
        card_y = anchor.y - card_h - 6.f;  // flip above when space is tight
    }
    card_x = std::clamp(card_x, 8.f, std::max(8.f, vp.w - card_w - 8.f));
    card_y = std::clamp(card_y, 8.f, std::max(8.f, vp.h - card_h - 8.f));
    const Rect card{card_x, card_y, card_w, card_h};
    H.project_picker_card = card;
    ps.card_rect = card;
    r.push_popover(card, 12.f, 14.f);

    const Rect input{card.x + 8.f, card.y + 8.f, card.w - 16.f, input_h};
    H.project_picker_input = input;
    r.push_quad(input, tk.editor_bg, metrics::RADIUS_SM, 1.f, tk.border_focus);
    r.draw_icon(IconId::Search,
                {input.x + 9.f, input.y + (input.h - 14.f) * 0.5f, 14.f, 14.f},
                tk.text_tertiary);
    const std::string display = ps.query + ps.marked;
    const bool empty = display.empty();
    const std::string shown = empty ? "Search projects..." : display;
    r.push_clipped_text(shown, {input.x + 30.f, input.y, input.w - 38.f, input.h},
                        metrics::TEXT_UI_SM, empty ? tk.text_tertiary : tk.foreground,
                        FontStyle::Ui, true);
    {
        const float caret_a = caret_blink(r, r.animation_time());
        const float text_w = r.measure_text(display, metrics::TEXT_UI_SM, FontStyle::Ui).w;
        const float caret_x = std::min(input.x + 30.f + text_w, input.right() - 8.f);
        r.push_quad({caret_x, input.y + 7.f, 1.5f, input.h - 14.f}, tk.accent.mul_alpha(caret_a));
    }
    if (st.window) st.window->set_ime_rect(input);
    ps.ax_input.role = AccessibilityRole::TextArea;
    ps.ax_input.identifier = "project-search";
    ps.ax_input.target_key = "project-search:" + st.active_cwd.generic_string();
    ps.ax_input.label = "Project search";
    ps.ax_input.value = display;
    ps.ax_input.value_valid = true;
    ps.ax_input.placeholder = "Search projects...";
    ps.ax_input.frame = input;
    ps.ax_input.activatable = true;  // center click is consumed by the modal input/card

    const Rect list{card.x + 6.f, input.bottom() + 8.f, card.w - 12.f, list_h};
    r.push_clip(list);
    if (rows.empty()) {
        r.push_clipped_text("No matching projects",
                            {list.x + 10.f, list.y + 10.f, list.w - 20.f, 24.f},
                            metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::Ui, true);
    }
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto& project = rows[i];
        const Rect row{list.x, list.y + static_cast<float>(i) * shell::kProjectPickerRowHeight -
                                      ps.scroll,
                       list.w, shell::kProjectPickerRowHeight};
        const Rect visible = row.intersect(list);
        H.project_picker_rows.push_back({visible, project.path.generic_string()});
        if (visible.empty()) continue;
        AccessibilityNode ax_row;
        ax_row.role = AccessibilityRole::Button;
        ax_row.identifier = "project-row:" + project.path.generic_string();
        ax_row.target_key = project.path.generic_string();
        ax_row.label = project.name;
        ax_row.value = project.path.generic_string() +
                       (project.current ? " (current project)" : "");
        ax_row.value_valid = true;
        ax_row.frame = visible;  // exactly the hit rect used by event_project_picker
        ax_row.selected = project.current;
        ax_row.activatable = true;
        ps.ax_rows.push_back(std::move(ax_row));
        if (visible.contains(mouse)) ps.selected = i;
        const bool selected = ps.selected == i;
        if (selected || visible.contains(mouse)) {
            r.push_quad(row, selected ? tk.list_active : tk.list_hover, metrics::RADIUS_SM);
        }
        const float cy = row.y + row.h * 0.5f;
        r.draw_icon(IconId::Folder, {row.x + 7.f, cy - 6.f, 12.f, 12.f},
                    selected ? tk.foreground : tk.text_tertiary);
        const float check_w = project.current ? 20.f : 4.f;
        const float name_w = std::min(116.f, std::max(54.f, row.w * 0.34f));
        const float name_x = row.x + 25.f;
        r.push_clipped_text(
            shell::ellipsize(r, project.name, name_w, metrics::TEXT_UI_SM, FontStyle::UiMedium),
            {name_x, row.y, name_w, row.h}, metrics::TEXT_UI_SM,
            selected ? tk.foreground : tk.text_secondary, FontStyle::UiMedium, true);
        const float path_x = name_x + name_w + 8.f;
        const float path_w = std::max(0.f, row.right() - 7.f - check_w - path_x);
        if (path_w > 4.f) {
            r.push_clipped_text(
                shell::ellipsize(r, project.path.generic_string(), path_w,
                                 metrics::TEXT_UI_XS, FontStyle::Ui),
                {path_x, row.y, path_w, row.h}, metrics::TEXT_UI_XS, tk.text_tertiary,
                FontStyle::Ui, true);
        }
        if (project.current) {
            r.draw_icon(IconId::Check, {row.right() - 20.f, cy - 6.f, 12.f, 12.f}, tk.accent);
        }
        if (visible.contains(mouse)) {
            tooltip_text = project.path.generic_string();
            tooltip_anchor = visible;
        }
    }
    r.pop_clip();

    const Rect open_folder{card.x + 6.f, list.bottom() + 6.f, card.w - 12.f, 28.f};
    H.project_picker_open_folder = open_folder;
    ps.ax_open_folder.role = AccessibilityRole::Button;
    ps.ax_open_folder.identifier = "project-open-folder";
    ps.ax_open_folder.target_key =
        "project-open-folder:" + st.active_cwd.generic_string();
    ps.ax_open_folder.label = "Open folder...";
    ps.ax_open_folder.frame = open_folder;
    ps.ax_open_folder.activatable = true;
    if (open_folder.contains(mouse)) ps.selected = rows.size();
    const bool open_selected = ps.selected == rows.size();
    if (open_selected || open_folder.contains(mouse)) {
        r.push_quad(open_folder,
                    open_selected ? tk.list_active : tk.list_hover, metrics::RADIUS_SM);
    }
    r.draw_icon(IconId::FolderOpen,
                {open_folder.x + 7.f, open_folder.y + 8.f, 12.f, 12.f},
                open_selected ? tk.foreground : tk.text_tertiary);
    r.push_clipped_text("Open folder...",
                        {open_folder.x + 25.f, open_folder.y, open_folder.w - 33.f, open_folder.h},
                        metrics::TEXT_UI_SM,
                        open_selected ? tk.foreground : tk.text_secondary, FontStyle::UiMedium,
                        true);
    if (!ps.error.empty() && error_h > 0.f) {
        r.push_clipped_text(shell::ellipsize(r, ps.error, card.w - 20.f,
                                             metrics::TEXT_UI_XS, FontStyle::Ui),
                            {card.x + 10.f, open_folder.bottom() + 3.f, card.w - 20.f, 20.f},
                            metrics::TEXT_UI_XS, tk.destructive, FontStyle::Ui, true);
    }
}

void ShellView::Impl::activate_project_picker_row(size_t row) {
    AppState& st = state;
    if (row >= hits.project_picker_rows.size()) return;
    const std::string key = hits.project_picker_rows[row].key;
    const ProjectSelectResult result = select_project(st, std::filesystem::path(key), false);
    if (result == ProjectSelectResult::Missing) {
        project_picker_state(st).error = "Project is unavailable";
        return;
    }
    project_picker_set_open(st, false);
}

void ShellView::Impl::activate_project_picker_open_folder() {
    AppState& st = state;
    ProjectPickerState& ps = project_picker_state(st);
    if (!st.window) {
        ps.error = "Folder picker is unavailable";
        return;
    }
    auto picked = st.window->open_folder_dialog();
    if (!picked || picked->empty()) return;  // user cancelled: preserve query/selection
    const ProjectSelectResult result =
        select_project(st, std::filesystem::path(*picked), true);
    if (result == ProjectSelectResult::Missing) {
        ps.error = "Selected folder is unavailable";
        return;
    }
    project_picker_set_open(st, false);
}

bool ShellView::Impl::event_project_picker(const InputEvent& ev) {
    AppState& st = state;
    if (!project_picker_is_open(st)) return false;
    ProjectPickerState& ps = project_picker_state(st);
    const std::vector<shell::ProjectPickerRow> rows =
        shell::project_picker_rows(st, ps.query);
    const size_t total = rows.size() + 1;
    if (ps.selected >= total) ps.selected = total - 1;

    switch (ev.type) {
        case InputEvent::Type::KeyDown:
            // As in the composer, an active IME owns every key; Escape cancels
            // only the composition first, not the whole picker.
            if (ps.ime_active) {
                if (ev.key == KeyCode::Escape) {
                    ps.marked.clear();
                    ps.ime_active = false;
                }
                return true;
            }
            if (ev.key == KeyCode::Escape) {
                project_picker_set_open(st, false);
                return true;
            }
            if (shell::is_cmd_key(ev, 'k') || shell::is_cmd_key(ev, 'p')) {
                project_picker_set_open(st, false);
                st.command_palette_open = true;
                return true;
            }
            if (ev.mods.cmd || ev.mods.ctrl) return true;
            if (ev.key == KeyCode::Up) {
                ps.selected = (ps.selected + total - 1) % total;
                return true;
            }
            if (ev.key == KeyCode::Down) {
                ps.selected = (ps.selected + 1) % total;
                return true;
            }
            if (ev.key == KeyCode::Enter) {
                if (ps.selected == rows.size()) {
                    activate_project_picker_open_folder();
                } else {
                    activate_project_picker_row(ps.selected);
                }
                return true;
            }
            if (ev.key == KeyCode::Backspace) {
                shell::utf8_pop_back(ps.query);
                ps.selected = 0;
                ps.scroll = 0.f;
                return true;
            }
            return true;
        case InputEvent::Type::TextInput:
            ps.query += ev.text;
            ps.marked.clear();
            ps.ime_active = false;
            ps.selected = 0;
            ps.scroll = 0.f;
            return true;
        case InputEvent::Type::ImeMarkedText:
            ps.marked = ev.text;
            ps.ime_active = !ev.text.empty();
            return true;
        case InputEvent::Type::ImeUnmark:
            if (ps.ime_active && !ps.marked.empty()) ps.query += ps.marked;
            ps.marked.clear();
            ps.ime_active = false;
            ps.selected = 0;
            ps.scroll = 0.f;
            return true;
        case InputEvent::Type::MouseMove:
            for (size_t i = 0; i < hits.project_picker_rows.size(); ++i) {
                if (hits.project_picker_rows[i].rect.contains(ev.pos)) {
                    ps.selected = i;
                    break;
                }
            }
            if (hits.project_picker_open_folder.contains(ev.pos)) ps.selected = rows.size();
            return true;
        case InputEvent::Type::MouseDown:
            if (ev.button != 0) return true;
            for (size_t i = 0; i < hits.project_picker_rows.size(); ++i) {
                if (hits.project_picker_rows[i].rect.contains(ev.pos)) {
                    activate_project_picker_row(i);
                    return true;
                }
            }
            if (hits.project_picker_open_folder.contains(ev.pos)) {
                activate_project_picker_open_folder();
                return true;
            }
            if (hits.project_picker_card.contains(ev.pos)) return true;
            project_picker_set_open(st, false);
            return true;
        case InputEvent::Type::Scroll: {
            const float content_h = static_cast<float>(rows.size()) * shell::kProjectPickerRowHeight;
            const float max_scroll = std::max(0.f, content_h - ps.list_height);
            ps.scroll = std::clamp(ps.scroll - ev.delta.y, 0.f, max_scroll);
            return true;
        }
        default:
            return true;  // modal popover: do not leak input to the draft
    }
}

// ---------------------------------------------------------------------------
// ShellView lifecycle
// ---------------------------------------------------------------------------

ShellView::ShellView(AppState& state) : impl_(std::make_unique<Impl>(state)) {}

ShellView::~ShellView() {
    if (impl_ && impl_->quota_cache) {
        impl_->quota_cache->destroyed.store(true, std::memory_order_release);
    }
}

ShellView::AccessibilitySnapshot ShellView::accessibility_snapshot() const {
    const Impl& impl = *impl_;
    AccessibilitySnapshot snapshot;
    snapshot.state = &impl.state;
    snapshot.layout.viewport = impl.layout.viewport;
    snapshot.layout.main = impl.layout.main;
    snapshot.layout.inspector = impl.layout.inspector;
    snapshot.layout.sidebar = impl.layout.sidebar;
    snapshot.hits.sidebar_panel = impl.hits.sidebar_panel;
    snapshot.hits.sidebar_new_thread = impl.hits.sidebar_new_thread;
    snapshot.hits.sidebar_toggle = impl.hits.sidebar_toggle;
    snapshot.hits.theme_toggle = impl.hits.theme_toggle;
    snapshot.hits.toolbar_split_pane = impl.hits.toolbar_split_pane;
    snapshot.hits.sidebar_seam = impl.hits.sidebar_seam;

    const auto copy_hits = [](const auto& source) {
        std::vector<AccessibilityHit> result;
        result.reserve(source.size());
        for (const auto& hit : source) {
            result.push_back(AccessibilityHit{hit.rect, hit.key});
        }
        return result;
    };
    snapshot.hits.sidebar_threads = copy_hits(impl.hits.sidebar_threads);
    snapshot.hits.sidebar_thread_pin = copy_hits(impl.hits.sidebar_thread_pin);
    snapshot.hits.sidebar_thread_archive = copy_hits(impl.hits.sidebar_thread_archive);
    snapshot.hits.sidebar_thread_unsnooze = copy_hits(impl.hits.sidebar_thread_unsnooze);
    snapshot.hits.sidebar_monitors_header = impl.hits.sidebar_monitors_header;
    snapshot.hits.sidebar_monitors = copy_hits(impl.hits.sidebar_monitors);
    snapshot.hits.sidebar_side_chat_header = impl.hits.sidebar_side_chat_header;
    snapshot.hits.sidebar_side_chat_rows = copy_hits(impl.hits.sidebar_side_chat_rows);
    snapshot.hits.sidebar_side_chat_bring_back = copy_hits(impl.hits.sidebar_side_chat_bring_back);

    // Monitor AX activation fails closed on any current-frame overlap. Copy
    // the other sidebar regions into the value snapshot rather than letting
    // the publisher peek back into private, potentially newer Impl state.
    const auto append_blockers = [&](const auto& source) {
        for (const auto& hit : source) snapshot.hits.sidebar_blockers.push_back(hit.rect);
    };
    append_blockers(impl.hits.sidebar_projects);
    append_blockers(impl.hits.sidebar_threads);
    append_blockers(impl.hits.sidebar_thread_pin);
    append_blockers(impl.hits.sidebar_thread_archive);
    append_blockers(impl.hits.sidebar_thread_unsnooze);
    append_blockers(impl.hits.sidebar_show_more);
    append_blockers(impl.hits.sidebar_hubs);
    append_blockers(impl.hits.sidebar_hub_remove);
    append_blockers(impl.hits.sidebar_approval_approve);
    append_blockers(impl.hits.sidebar_approval_reject);
    append_blockers(impl.hits.sidebar_approval_cancel);
    for (const auto& hit : impl.hits.sidebar_approval_choices) {
        snapshot.hits.sidebar_blockers.push_back(hit.rect);
    }
    for (const Rect& rect : {impl.hits.sidebar_search, impl.hits.sidebar_add_folder,
                             impl.hits.sidebar_new_thread, impl.hits.sidebar_filter,
                             impl.hits.sidebar_header_chevron, impl.hits.sidebar_rename_field,
                             impl.hits.sidebar_snoozed_header, impl.hits.sidebar_needs_you_header,
                             impl.hits.sidebar_hubs_header, impl.hits.sidebar_monitors_header,
                             impl.hits.sidebar_side_chat_header, impl.hits.sidebar_chats_header,
                             impl.hits.sidebar_approval_reason_field,
                             impl.hits.sidebar_seam}) {
        if (!rect.empty()) snapshot.hits.sidebar_blockers.push_back(rect);
    }
    snapshot.sidebar_scroll = impl.sidebar_scroll;
    snapshot.dragging_sidebar = impl.dragging_sidebar;
    snapshot.dragging_inspector = impl.dragging_inspector;
    snapshot.menu_thread_id = impl.menu_thread_id;
    snapshot.open_usage_provider = impl.open_usage_provider;
    snapshot.renaming_id = impl.renaming_id;
    snapshot.approval_reason_run_id = impl.approval_reason_run_id;
    snapshot.hub_confirm_remove_id = impl.hub_confirm_remove_id;
    snapshot.project_picker_open = project_picker_is_open(impl.state);
    snapshot.project_picker_nodes = project_picker_accessibility(impl.state);
    return snapshot;
}

std::vector<AccessibilityNode> ShellView::monitor_accessibility_nodes(
    const AccessibilitySnapshot& snapshot,
    bool activation_allowed,
    bool publish_sidebar) {
    std::vector<AccessibilityNode> roots;
    if (!publish_sidebar || !snapshot.state) return roots;
    const AppState& state = *snapshot.state;
    const Size viewport_size = snapshot.layout.viewport;
    const Rect viewport{0.f, 0.f, viewport_size.w, viewport_size.h};
    const Rect sidebar = snapshot.layout.sidebar;
    const auto within = [](Rect outer, Rect inner) {
        return !inner.empty() && inner.x >= outer.x && inner.y >= outer.y &&
               inner.right() <= outer.right() && inner.bottom() <= outer.bottom();
    };
    const auto overlaps = [](Rect a, Rect b) { return !a.intersect(b).empty(); };

    // Repeat the safety-critical current-frame checks at this helper boundary
    // so direct tests and future callers cannot accidentally publish stale hits.
    if (state.route == RouteKind::Settings || !state.sidebar_open || sidebar.empty() ||
        snapshot.hits.sidebar_panel != sidebar || !within(viewport, sidebar) ||
        !std::isfinite(snapshot.sidebar_scroll) ||
        std::fabs(snapshot.sidebar_scroll) > 0.01f || snapshot.dragging_sidebar) {
        return roots;
    }

    const std::vector<MonitorStatusRow> rows = monitor_status_rows(state);
    if (rows.empty() || snapshot.hits.sidebar_monitors.empty()) return roots;

    AccessibilityNode list;
    list.role = AccessibilityRole::List;
    list.identifier = "monitor-sidebar";
    list.target_key = "workspace-monitors";
    list.label = "Monitors";
    list.frame = sidebar;

    std::set<std::string> row_ids;
    bool rows_unambiguous = true;
    bool hits_current = true;
    for (const auto& hit : snapshot.hits.sidebar_monitors) {
        if (hit.key.empty() || !within(sidebar, hit.rect) || !within(viewport, hit.rect)) {
            hits_current = false;
            continue;
        }
        const auto row_it = std::find_if(rows.begin(), rows.end(), [&](const MonitorStatusRow& row) {
            return row.id == hit.key;
        });
        if (row_it == rows.end()) {
            hits_current = false;  // a hit without current core-backed row data is stale
            continue;
        }
        if (!row_ids.insert(hit.key).second) {
            rows_unambiguous = false;
            continue;  // never emit the same monitor-row:<id> identity twice
        }
        const MonitorStatusRow& monitor = *row_it;
        bool blocked = overlaps(hit.rect, snapshot.hits.sidebar_seam) ||
                       overlaps(hit.rect, snapshot.hits.sidebar_monitors_header);
        for (const Rect& blocker : snapshot.hits.sidebar_blockers) {
            if (overlaps(hit.rect, blocker)) {
                blocked = true;
                break;
            }
        }
        for (const auto& other : snapshot.hits.sidebar_monitors) {
            if (&other != &hit && overlaps(hit.rect, other.rect)) {
                blocked = true;
                break;
            }
        }
        for (const auto& other : snapshot.hits.sidebar_side_chat_rows) {
            if (overlaps(hit.rect, other.rect)) {
                blocked = true;
                break;
            }
        }
        for (const auto& other : snapshot.hits.sidebar_side_chat_bring_back) {
            if (overlaps(hit.rect, other.rect)) {
                blocked = true;
                break;
            }
        }

        AccessibilityNode row;
        row.role = AccessibilityRole::Row;
        row.identifier = "monitor-row:" + hit.key;
        row.target_key = hit.key;
        row.label = monitor.name.empty() ? monitor.id : monitor.name;
        row.frame = hit.rect;
        row.value = monitor.running ? "Working" : monitor.status;
        if (!monitor.running && !monitor.stop_reason.empty()) {
            row.value += " · " + monitor.stop_reason;
        }
        if (monitor.unread) {
            row.value += monitor.running ? " · unread" : " · unread · Mark read";
        }
        row.value_valid = !blocked;
        row.enabled = !blocked;
        row.activatable = activation_allowed && monitor.unread && !monitor.running && !blocked;
        list.children.push_back(std::move(row));
    }

    if (!rows_unambiguous || !hits_current) {
        for (auto& row : list.children) {
            row.activatable = false;
            row.enabled = false;
            row.value_valid = false;
        }
    }
    if (list.children.empty()) return roots;
    list.value = std::to_string(list.children.size());
    list.value_valid = rows_unambiguous && hits_current;
    roots.push_back(std::move(list));
    return roots;
}

std::vector<AccessibilityNode> ShellView::side_chat_accessibility_nodes(
    const AccessibilitySnapshot& snapshot,
    bool activation_allowed,
    bool publish_sidebar) {
    std::vector<AccessibilityNode> roots;
    if (!publish_sidebar || !snapshot.state) return roots;
    const AppState& state = *snapshot.state;
    const Rect viewport{0.f, 0.f, snapshot.layout.viewport.w, snapshot.layout.viewport.h};
    const Rect sidebar = snapshot.layout.sidebar;
    const auto within = [](Rect outer, Rect inner) {
        return !inner.empty() && inner.x >= outer.x && inner.y >= outer.y &&
               inner.right() <= outer.right() && inner.bottom() <= outer.bottom();
    };
    const auto overlaps = [](Rect a, Rect b) { return !a.intersect(b).empty(); };
    if (state.route == RouteKind::Settings || !state.sidebar_open || sidebar.empty() ||
        snapshot.hits.sidebar_panel != sidebar || !within(viewport, sidebar) ||
        !std::isfinite(snapshot.sidebar_scroll) ||
        std::fabs(snapshot.sidebar_scroll) > 0.01f || snapshot.dragging_sidebar) {
        return roots;
    }

    const auto status = side_chat_status(state);
    if (!status || (snapshot.hits.sidebar_side_chat_rows.empty() &&
                    snapshot.hits.sidebar_side_chat_bring_back.empty())) {
        return roots;
    }
    const std::string& operation_id = status->operation_id;
    bool hits_current = true;
    bool ids_unique = true;
    std::optional<Rect> row_rect;
    std::optional<Rect> button_rect;
    std::set<std::string> row_ids;
    std::set<std::string> button_ids;

    for (const auto& hit : snapshot.hits.sidebar_side_chat_rows) {
        if (hit.key != operation_id || !within(sidebar, hit.rect) ||
            !within(viewport, hit.rect)) {
            hits_current = false;
            continue;
        }
        if (!row_ids.insert(hit.key).second || row_rect) {
            ids_unique = false;
            continue;
        }
        row_rect = hit.rect;
    }
    for (const auto& hit : snapshot.hits.sidebar_side_chat_bring_back) {
        if (hit.key != operation_id || !within(sidebar, hit.rect) ||
            !within(viewport, hit.rect)) {
            hits_current = false;
            continue;
        }
        if (!button_ids.insert(hit.key).second || button_rect) {
            ids_unique = false;
            continue;
        }
        button_rect = hit.rect;
    }
    if (!row_rect) return roots;

    const bool eligible = status->status == "completed" && status->answer_complete &&
                          !status->side_chat_id.empty() && !status->worker_in_flight &&
                          !status->composer_pending && !status->delivered;
    if (button_rect && (!eligible || !within(*row_rect, *button_rect))) {
        // A stale or no-longer-eligible action is never published.
        hits_current = false;
        button_rect.reset();
    }
    if (eligible && !button_rect) hits_current = false;

    bool row_blocked = overlaps(*row_rect, snapshot.hits.sidebar_seam) ||
                       overlaps(*row_rect, snapshot.hits.sidebar_side_chat_header);
    auto block_with = [&](Rect rect, bool& blocked) {
        if (blocked) return;
        for (const Rect& blocker : snapshot.hits.sidebar_blockers) {
            if (overlaps(rect, blocker)) {
                blocked = true;
                return;
            }
        }
        for (const auto& monitor : snapshot.hits.sidebar_monitors) {
            if (overlaps(rect, monitor.rect)) {
                blocked = true;
                return;
            }
        }
    };
    block_with(*row_rect, row_blocked);
    bool button_blocked = row_blocked;
    if (button_rect) block_with(*button_rect, button_blocked);

    AccessibilityNode list;
    list.role = AccessibilityRole::List;
    list.identifier = "side-chat-sidebar";
    list.target_key = "workspace-side-chat";
    list.label = "Side chat";
    list.frame = sidebar;

    AccessibilityNode row;
    row.role = AccessibilityRole::Row;
    row.identifier = "side-chat-row:" + operation_id;
    row.target_key = operation_id;
    row.label = status->prompt.empty() ? "Side chat" : status->prompt;
    row.frame = *row_rect;
    row.value = status->delivered ? "Delivered" : status->status;
    if (!status->side_chat_id.empty()) row.value += " · " + status->side_chat_id;
    if (!status->error.empty()) row.value += " · " + shell::one_line(status->error, 240);
    const bool row_valid = !row_blocked && hits_current && ids_unique;
    row.value_valid = row_valid;
    row.enabled = row_valid;
    row.activatable = false;  // status only; the fork uses ordinary thread rows
    list.children.push_back(std::move(row));

    if (button_rect) {
        AccessibilityNode button;
        button.role = AccessibilityRole::Button;
        button.identifier = "side-chat-bring-back:" + operation_id;
        button.target_key = operation_id;
        button.label = "Bring back";
        button.value = "Return the completed answer to the parent composer";
        button.frame = *button_rect;
        const bool button_valid = !button_blocked && hits_current && ids_unique;
        button.value_valid = button_valid;
        button.enabled = button_valid;
        button.activatable = activation_allowed && button_valid;
        list.children.push_back(std::move(button));
    }

    list.value = std::to_string(list.children.size());
    list.value_valid = hits_current && ids_unique;
    roots.push_back(std::move(list));
    return roots;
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

    // Aurora: theme-coloured light behind the glass, and a breath of it over the chat.
    const bool dark = tk.variant == ThemeVariant::Dark;
    auto aurora = [&](Rect in, float strength) {
        r.push_radial_glow({in.x - in.w * 0.25f, in.y - 420.f, in.w * 0.95f, 840.f},
                           tk.ambient_primary.with_alpha(strength));
        r.push_radial_glow({in.x + in.w * 0.35f, in.y - 380.f, in.w * 0.95f, 760.f},
                           tk.ambient_secondary.with_alpha(strength * 0.8f));
    };
    if (st.cfg.ambient_glow) aurora({0.f, 0.f, viewport.w, viewport.h}, dark ? 0.34f : 0.30f);

    // The rail and sidebar sit straight on the window glass; only reading
    // surfaces get a plate.
    auto plate = [&](Rect rc) {
        r.push_surface(rc, chrome.chat_surface_bg, chrome.chat_surface_bg, Radii::all(shell::kPlateRadius), 0.5f,
                       tk.rail_inset_border, 0.08f, 6.f);
    };
    if (!L.main.empty()) {
        plate(L.main);
        if (st.cfg.ambient_glow) {
            r.push_clip(L.main);
            aurora(L.main, dark ? 0.07f : 0.06f);
            r.pop_clip();
        }
    }
    if (!L.inspector.empty() && !L.inspector_overlay) plate(L.inspector);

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
    const bool thread_menu_open = !impl.menu_thread_id.empty();
    impl.thread_menu_appear.sync(thread_menu_open);
    if (thread_menu_open) {
        impl.render_thread_menu(r);
    } else {
        impl.close_thread_menu();  // also resets the snooze drill-in state
        impl.hits.thread_menu_card = Rect{};
        impl.hits.thread_menu_items.clear();
        impl.hits.thread_menu_custom_field = Rect{};
    }
    const bool usage_open = !impl.open_usage_provider.empty();
    impl.usage_appear.sync(usage_open);
    if (usage_open) {
        impl.render_usage_popover(r);
    } else {
        impl.hits.usage_popover_card = Rect{};
        impl.hits.usage_popover_settings = Rect{};
        impl.hits.usage_popover_refresh = Rect{};
    }
    const bool picker_open = project_picker_is_open(impl.state);
    impl.project_picker_appear.sync(picker_open);
    if (picker_open) {
        impl.render_project_picker(r);
    } else {
        impl.hits.project_picker_card = Rect{};
        impl.hits.project_picker_input = Rect{};
        impl.hits.project_picker_rows.clear();
        impl.hits.project_picker_open_folder = Rect{};
    }
    const bool palette_open = impl.state.command_palette_open;
    impl.palette_appear.sync(palette_open);
    if (palette_open) {
        impl.render_palette(r);
    } else {
        impl.palette_was_open = false;
    }
    const bool shortcuts_open = impl.state.shortcuts_modal_open;
    impl.shortcuts_appear.sync(shortcuts_open);
    if (shortcuts_open) {
        impl.render_shortcuts_modal(r);
    } else {
        impl.shortcuts_was_open = false;
    }
    const bool hub_open = !impl.hub_confirm_remove_id.empty();
    impl.hub_confirm_appear.sync(hub_open);
    if (hub_open) {
        impl.render_hub_confirm(r);
    } else {
        impl.hits.hub_confirm_card = Rect{};
        impl.hits.hub_confirm_remove = Rect{};
        impl.hits.hub_confirm_cancel = Rect{};
    }
    if (!impl.state.right_dock_open) impl.dock_switcher_open = false;
    impl.dock_switcher_appear.sync(impl.dock_switcher_open);
    if (impl.dock_switcher_open) {
        impl.render_dock_switcher(r);
    } else {
        impl.hits.dock_switcher_card = Rect{};
        impl.hits.dock_switcher_rows.clear();
    }
    impl.render_tooltip(r);
}

bool ShellView::has_blocking_overlay() const {
    const Impl& impl = *impl_;
    const AppState& st = impl.state;
    return st.command_palette_open || st.shortcuts_modal_open || st.model_picker_open ||
           st.access_picker_open || st.plus_menu_open || project_picker_is_open(st) ||
           impl.dock_switcher_open || !impl.menu_thread_id.empty() ||
           !impl.open_usage_provider.empty() || !impl.hub_confirm_remove_id.empty();
}

void ShellView::Impl::render_dock_switcher(IRenderer& r) {
    struct SwitcherItem {
        const char* id;
        const char* label_en;
        const char* label_ja;
        IconId icon;
        RightTab tab;
    };
    static const SwitcherItem kItems[] = {
        {"review", "Review", "レビュー", IconId::Diff, RightTab::Diff},
        {"terminal", "Terminal", "ターミナル", IconId::Terminal, RightTab::Terminal},
        {"browser", "Browser", "ブラウザ", IconId::Window, RightTab::Browser},
        {"screen", "Computer Screen", "コンピュータ画面", IconId::Eye, RightTab::Screen},
        {"files", "Files", "ファイル", IconId::Folder, RightTab::Explorer},
        {"side_chat", "Side chats", "サイドチャット", IconId::MessageSquare, RightTab::SideChat},
        {"source_control", "Source control", "ソース管理", IconId::GitBranch, RightTab::SourceControl},
        {"plan", "Status", "作業の状況", IconId::Tasks, RightTab::Plan},
    };
    constexpr size_t kCount = sizeof(kItems) / sizeof(kItems[0]);
    const Theme& tk = r.theme();
    const Size vp = layout.viewport;
    constexpr float kDockSwitcherW = 204.f;
    constexpr float kDockSwitcherRowH = 30.f;
    constexpr float kDockSwitcherPad = 5.f;
    const float h = 2.f * kDockSwitcherPad + static_cast<float>(kCount) * kDockSwitcherRowH;

    const Rect anchor = hits.dock_overflow.empty()
                            ? Rect{vp.w - 48.f, metrics::TOP_BAR_HEIGHT - 4.f, 24.f, 24.f}
                            : hits.dock_overflow;
    float x = anchor.right() - kDockSwitcherW;
    if (x < 8.f) x = 8.f;
    if (x + kDockSwitcherW > vp.w - 8.f) x = std::max(8.f, vp.w - kDockSwitcherW - 8.f);
    float y = anchor.bottom() + 6.f;
    if (y + h > vp.h - 8.f) y = std::max(8.f, anchor.y - h - 6.f);

    const Rect card{x, y, kDockSwitcherW, h};
    hits.dock_switcher_card = card;
    hits.dock_switcher_rows.clear();

    const float appear = appear_progress(r, dock_switcher_appear, 0x0A11CE16ull, 32.f);
    const FadeSlide layer(r, appear, 0.f, 2.f);
    r.push_popover(card, 10.f, 12.f);
    for (size_t i = 0; i < kCount; ++i) {
        const Rect row{card.x + kDockSwitcherPad,
                       card.y + kDockSwitcherPad + static_cast<float>(i) * kDockSwitcherRowH,
                       card.w - 2.f * kDockSwitcherPad, kDockSwitcherRowH};
        const bool active = state.right_dock_open && state.right_tab == kItems[i].tab;
        const bool hovered = row.contains(mouse);
        const float ht = r.animate_value(0x0A11CE30ull + static_cast<uint64_t>(i),
                                         hovered && !active ? 1.f : 0.f, 24.f);
        if (active) {
            r.push_quad(row, tk.list_active, 6.f);
        } else if (ht > 0.01f) {
            r.push_quad(row, tk.list_hover.mul_alpha(ht), 6.f);
        }
        const Color fg = active ? tk.foreground
                                : Color::mix(tk.text_secondary, tk.foreground, ht);
        r.draw_icon(kItems[i].icon, {row.x + 8.f, row.y + (row.h - 14.f) * 0.5f, 14.f, 14.f}, fg);
        r.push_clipped_text(tr(state, kItems[i].label_en, kItems[i].label_ja),
                            {row.x + 29.f, row.y, row.w - 50.f, row.h},
                            metrics::TEXT_UI_SM, fg, active ? FontStyle::UiMedium : FontStyle::Ui,
                            true);
        if (active) {
            r.draw_icon(IconId::Check, {row.right() - 20.f, row.y + (row.h - 12.f) * 0.5f, 12.f, 12.f},
                        tk.success);
        }
        hits.dock_switcher_rows.push_back({row, kItems[i].id});
    }
}

bool ShellView::Impl::event_dock_switcher(const InputEvent& ev) {
    if (ev.type == InputEvent::Type::KeyDown && ev.key == KeyCode::Escape) {
        dock_switcher_open = false;
        return true;
    }
    if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
        if (const auto* key = shell::hit_key(hits.dock_switcher_rows, ev.pos)) {
            if (*key == "review") state.open_right_tab(RightTab::Diff);
            else if (*key == "files") state.open_right_tab(RightTab::Explorer);
            else if (*key == "terminal") state.open_right_tab(RightTab::Terminal);
            else if (*key == "browser") state.open_right_tab(RightTab::Browser);
            else if (*key == "screen") state.open_right_tab(RightTab::Screen);
            else if (*key == "source_control") state.open_right_tab(RightTab::SourceControl);
            else if (*key == "plan") state.open_right_tab(RightTab::Plan);
            else if (*key == "side_chat") state.open_right_tab(RightTab::SideChat);
            dock_switcher_open = false;
            return true;
        }
        if (hits.dock_overflow.contains(ev.pos)) {
            dock_switcher_open = false;
            return true;
        }
        if (!hits.dock_switcher_card.contains(ev.pos)) {
            dock_switcher_open = false;
            return true;
        }
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Hover tooltip (full thread title on truncated tabs, full question text on
// "Needs you" rows). Drawn last so it floats above the frame.
// ---------------------------------------------------------------------------

void ShellView::Impl::render_tooltip(IRenderer& r) {
    if (tooltip_text.empty()) {
        tooltip_appear.sync(false);
        tooltip_last_text.clear();
        return;
    }
    AppState& st = state;
    // Never over modal overlays or open menus/popovers.
    if (st.command_palette_open || st.shortcuts_modal_open || !menu_thread_id.empty() ||
        !open_usage_provider.empty() || !hub_confirm_remove_id.empty() || dock_switcher_open) {
        tooltip_appear.sync(false);
        return;
    }
    // Replay the entrance when the hovered target changes directly (text or
    // anchor moved) instead of snapping the box to its new position.
    if (tooltip_text != tooltip_last_text || tooltip_anchor.x != tooltip_last_anchor.x ||
        tooltip_anchor.y != tooltip_last_anchor.y) {
        tooltip_appear.was_open = false;
    }
    tooltip_last_text = tooltip_text;
    tooltip_last_anchor = tooltip_anchor;
    tooltip_appear.sync(true);
    const float appear = appear_progress(r, tooltip_appear, 0x0A11CE17ull, 30.f);
    const FadeSlide layer(r, appear, 0.f, 0.f);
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
    r.push_popover(box, 8.f, 12.f);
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

    // Project picker is a modal popover even when its anchor lives in ChatView.
    if (project_picker_is_open(st)) {
        (void)impl.event_project_picker(ev);
        impl.update_cursor();
        return true;
    }

    // Hub removal confirmation is modal: it captures everything while open
    // (Enter confirms, Esc/outside click aborts).
    if (!impl.hub_confirm_remove_id.empty()) {
        (void)impl.event_hub_confirm(ev);
        impl.update_cursor();
        return true;
    }

    // Sidebar thread menu and inline rename capture input while open.
    if (!impl.menu_thread_id.empty() && impl.event_thread_menu(ev)) {
        impl.update_cursor();
        return true;
    }
    if (!impl.renaming_id.empty() &&
        (ev.type == InputEvent::Type::KeyDown || ev.type == InputEvent::Type::TextInput ||
         ev.type == InputEvent::Type::ImeMarkedText || ev.type == InputEvent::Type::ImeUnmark)) {
        return impl.event_sidebar(ev);
    }
    // Inline approval-reason input captures typing while open (same pattern).
    if (!impl.approval_reason_run_id.empty() &&
        (ev.type == InputEvent::Type::KeyDown || ev.type == InputEvent::Type::TextInput ||
         ev.type == InputEvent::Type::ImeMarkedText || ev.type == InputEvent::Type::ImeUnmark)) {
        return impl.event_sidebar(ev);
    }

    // Rail provider usage popover (dismisses on Escape or outside click).
    if (!impl.open_usage_provider.empty() && impl.event_usage_popover(ev)) {
        impl.update_cursor();
        return true;
    }
    // Right-panel switcher popover (dismisses on Escape or outside click).
    if (impl.dock_switcher_open && impl.event_dock_switcher(ev)) {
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
            impl.dock_switcher_open = false;
            project_picker_set_open(st, false);
            st.command_palette_open = !st.command_palette_open;
            return true;
        }
        if (shell::is_cmd_key(ev, 'n')) {
            if (ev.mods.alt) {
                (void)st.create_new_thread({});  // unassigned chat
            } else {
                (void)st.create_new_thread(st.active_cwd);
            }
            return true;
        }
        if (shell::is_cmd_key(ev, 'o') && ev.mods.shift) {
            if (st.window) {
                if (auto dir = st.window->open_folder_dialog(); dir && !dir->empty()) {
                    (void)select_project(st, std::filesystem::path(*dir), true);
                }
            }
            return true;
        }
        if (shell::is_cmd_key(ev, 'i') && !ev.mods.shift && !ev.mods.alt) {
            if (st.window) {
                if (auto picked = st.window->open_file_dialog(); picked && !picked->empty()) {
                    st.push_toast(tr(st, "Import thread", "スレッドをインポート"), *picked);
                }
            }
            return true;
        }
        if (shell::is_cmd_key(ev, 'b')) {
            st.sidebar_open = !st.sidebar_open;
            return true;
        }
        if (shell::is_cmd_key(ev, 'j')) {
            impl.dock_switcher_open = false;
            st.right_dock_open = !st.right_dock_open;
            return true;
        }
        if (shell::is_cmd_key(ev, '/')) {
            impl.open_usage_provider.clear();
            impl.dock_switcher_open = false;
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
        if (st.right_tab == RightTab::Diff) st.review_wide = false;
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
    if (H.sidebar_toggle.contains(p) || (state.can_go_back() && H.nav_back.contains(p)) ||
        (state.can_go_forward() && H.nav_forward.contains(p)) ||
        H.project_chip.contains(p) || H.project_picker_open_folder.contains(p) ||
        H.new_tab.contains(p) || H.tab_overflow.contains(p) || H.toolbar_git.contains(p) ||
        H.toolbar_diff.contains(p) || H.toolbar_terminal.contains(p) ||
        H.toolbar_split_pane.contains(p) || H.theme_toggle.contains(p) ||
        H.dock_tab_explorer.contains(p) || H.dock_tab_diff.contains(p) ||
        H.dock_tab_terminal.contains(p) || shell::hit_key(H.dock_file_tabs, p) ||
        H.dock_close.contains(p) || H.dock_overflow.contains(p) || H.top_help.contains(p) ||
        shell::hit_key(H.dock_switcher_rows, p) ||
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
    for (const auto& h : H.sidebar_monitors) {
        if (h.rect.contains(p)) return true;
    }
    for (const auto& h : H.sidebar_side_chat_bring_back) {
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
    if (project_picker_is_open(state)) {
        for (const auto& hit : H.project_picker_rows) {
            if (hit.rect.contains(p)) return true;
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
               (project_picker_is_open(st) && hits.project_picker_input.contains(mouse)) ||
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
    // Synara minimalChrome: tabs and environment/right-panel controls stay,
    // while active thread/project/git/open-in/handoff chrome is suppressed.
    // Local slash commands leave this true until the first real-send promotion.
    const bool minimal_chrome = st.uses_minimal_draft_chrome();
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
        if (hovered) {
            tooltip_text = tr(st, "Toggle sidebar (⌘B)", "サイドバーを切替 (⌘B)");
            tooltip_anchor = toggle;
        }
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
        if (hovered) {
            tooltip_text = tr(st, "Back", "戻る");
            tooltip_anchor = back;
        }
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
        if (hovered) {
            tooltip_text = tr(st, "Forward", "進む");
            tooltip_anchor = fwd;
        }
    }

    // Divider at the sidebar's right edge when the sidebar is open.
    if (st.sidebar_open && !layout.sidebar.empty()) {
        draw_strip_divider(r, zone_b_x, strip, 20.f, chrome.chrome_divider);
    }

    // ── Zone C: right dock tabs (drawn first so Zone B can clamp to it) ────
    H.dock_tab_explorer = H.dock_tab_diff = H.dock_tab_terminal = Rect{};
    H.dock_add_tab = Rect{};
    H.dock_open_tabs.clear();
    H.dock_open_tab_close.clear();
    if (st.right_dock_open && !layout.inspector.empty()) {
        const float zx = layout.inspector.x;
        const float zw = strip.right() - metrics::INSET_GAP - zx;

        // Divider at the inspector's left edge.
        draw_strip_divider(r, zx, strip, 20.f, chrome.chrome_divider);

        const float tab_h = shell::kTabHeight;
        const float tab_y = strip.y + (strip.h - tab_h) * 0.5f;
        float tx = zx + 10.f;

        auto tab_meta = [&](RightTab tab, IconId& icon, const char*& lbl) {
            switch (tab) {
                case RightTab::Explorer:
                    icon = IconId::Folder; lbl = tr(st, "Files", "ファイル"); break;
                case RightTab::Diff:
                    icon = IconId::Diff; lbl = tr(st, "Review", "レビュー"); break;
                case RightTab::Terminal:
                    icon = IconId::Terminal; lbl = tr(st, "Terminal", "ターミナル"); break;
                case RightTab::Plan:
                    icon = IconId::Tasks; lbl = tr(st, "Status", "作業の状況"); break;
                case RightTab::SideChat:
                    icon = IconId::MessageSquare; lbl = tr(st, "Side chats", "サイドチャット"); break;
                case RightTab::Browser:
                    icon = IconId::Window; lbl = tr(st, "Browser", "ブラウザ"); break;
                case RightTab::Screen:
                    icon = IconId::Eye; lbl = tr(st, "Screen", "画面"); break;
                case RightTab::SourceControl:
                    icon = IconId::GitBranch; lbl = tr(st, "Source control", "ソース管理"); break;
                case RightTab::Launcher:
                default:
                    icon = IconId::Plus; lbl = tr(st, "New tab", "新規タブ"); break;
            }
        };

        // Reserve trailing buttons: + launcher + ChevronDown overflow + Close dock.
        const float close_w = shell::kTopButtonSize;
        const float overflow_w = 24.f;
        const float add_w = 24.f;
        const float trailing_w = add_w + 2.f + overflow_w + 2.f + close_w + 8.f;
        const float tabs_max_x = strip.right() - metrics::INSET_GAP - trailing_w;

        // Collect tabs from open_right_tabs, ensuring the active non-file tab is visible.
        std::vector<RightTab> tabs = st.open_right_tabs;
        if (st.right_tab != RightTab::Preview &&
            std::find(tabs.begin(), tabs.end(), st.right_tab) == tabs.end()) {
            tabs.push_back(st.right_tab);
        }
        const bool show_close_on_tabs = tabs.size() > 1 || !st.open_files.empty();
        auto tab_width = [&](RightTab tab) {
            IconId icon = IconId::Plus;
            const char* lbl = "";
            tab_meta(tab, icon, lbl);
            // Whole pixels plus one: an exact fit rounds down and ellipsizes the label.
            const float label_w =
                std::ceil(r.measure_text(lbl, metrics::TEXT_UI_SM, FontStyle::Ui).w) + 1.f;
            const float extra_close = show_close_on_tabs ? 18.f : 0.f;
            return std::min(8.f + 13.f + 5.f + label_w + extra_close + 8.f, 152.f);
        };
        auto file_width = [&](const std::string& name) {
            const float label_w = r.measure_text(name, metrics::TEXT_UI_SM, FontStyle::Ui).w;
            return std::min(8.f + 13.f + 5.f + label_w + 22.f + 8.f, 160.f);
        };
        // Tabs that do not fit stay in the overflow menu, but never the open one:
        // its room is kept until it is drawn.
        float reserved = st.right_tab != RightTab::Preview ? tab_width(st.right_tab) + 2.f
                         : st.preview_file ? file_width(shell::path_basename(*st.preview_file)) + 2.f
                                           : 0.f;
        auto fits = [&](float w, bool active) {
            if (active) reserved = 0.f;
            return tx + w + reserved <= tabs_max_x;
        };
        for (RightTab tab : tabs) {
            IconId icon = IconId::Plus;
            const char* lbl = "";
            tab_meta(tab, icon, lbl);
            const float w = tab_width(tab);
            const bool active = st.right_tab == tab;
            if (!fits(w, active)) continue;
            const Rect rc{tx, tab_y, w, tab_h};
            const bool hovered = rc.contains(m);
            const uint64_t dtab_key = 0xD0C7AB00ull + static_cast<uint64_t>(tab);
            const float dht = r.animate_value(dtab_key, hovered ? 1.f : 0.f, 18.f);
            if (active) {
                r.push_quad(rc, chrome.tab_active_bg, shell::kTabRadius, 0.5f,
                            tk.rail_inset_border);
            } else if (dht > 0.01f) {
                r.push_quad(rc, tk.list_hover.mul_alpha(dht), shell::kTabRadius);
            }
            const Color fg = active || hovered ? tk.foreground : tk.text_secondary;
            const float icon_x = rc.x + 8.f;
            r.draw_icon(icon, {icon_x, rc.y + (rc.h - 13.f) * 0.5f, 13.f, 13.f}, fg);
            const float label_x = icon_x + 13.f + 5.f;
            const float label_max = rc.right() - (show_close_on_tabs ? 22.f : 8.f) - label_x;
            if (label_max > 4.f) {
                const std::string shown = shell::ellipsize(r, lbl, label_max,
                                                           metrics::TEXT_UI_SM, FontStyle::Ui);
                r.push_clipped_text(shown, {label_x, rc.y, label_max, rc.h},
                                    metrics::TEXT_UI_SM, fg, FontStyle::Ui, true);
            }
            const std::string key = std::to_string(static_cast<int>(tab));
            H.dock_open_tabs.push_back({rc, key});
            if (show_close_on_tabs) {
                const Rect close_rc{rc.right() - 20.f, rc.y + (rc.h - 14.f) * 0.5f, 14.f, 14.f};
                if (active || hovered) {
                    r.draw_icon(IconId::Close, close_rc.inset(2.f),
                                close_rc.contains(m) ? tk.foreground : tk.text_tertiary);
                }
                H.dock_open_tab_close.push_back({close_rc, key});
            }
            if (tab == RightTab::Explorer) H.dock_tab_explorer = rc;
            else if (tab == RightTab::Diff) H.dock_tab_diff = rc;
            else if (tab == RightTab::Terminal) H.dock_tab_terminal = rc;
            tx += w + 2.f;
        }

        // One tab per opened file (Synara-style), each with its own close button.
        for (const auto& file : st.open_files) {
            const std::string name = shell::path_basename(file);
            const float w = file_width(name);
            const bool active = st.right_tab == RightTab::Preview && st.preview_file == file;
            if (!fits(w, active)) continue;
            const Rect rc{tx, tab_y, w, tab_h};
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
            if (st.unsaved_files.count(file) != 0 && !close_rc.contains(m)) {
                r.push_quad(close_rc.inset(4.f), tk.foreground, 3.f);
            } else if (active || hovered) {
                r.draw_icon(IconId::Close, close_rc.inset(2.f),
                            close_rc.contains(m) ? tk.foreground : tk.text_tertiary);
            }
            H.dock_file_tabs.push_back({rc, file.string()});
            H.dock_file_tab_close.push_back({close_rc, file.string()});
            tx += w + 2.f;
        }

        // Trailing: + launcher + ChevronDown overflow + Close dock button.
        const float trail_x = strip.right() - metrics::INSET_GAP - trailing_w;
        Rect add_btn{trail_x, cy, add_w, shell::kTopButtonSize};
        {
            const bool hovered = add_btn.contains(m);
            draw_chrome_button(r, tk, add_btn, IconId::Plus, hovered,
                               hovered ? tk.foreground : tk.text_tertiary, false, 13.f);
            H.dock_add_tab = add_btn;
            if (hovered) {
                tooltip_text = tr(st, "New panel tab", "新しいパネルタブ");
                tooltip_anchor = add_btn;
            }
        }
        Rect overflow{add_btn.x + add_w + 2.f, cy, overflow_w, shell::kTopButtonSize};
        {
            const bool hovered = overflow.contains(m);
            draw_chrome_button(r, tk, overflow, IconId::ChevronDown, hovered,
                               hovered ? tk.foreground : tk.text_tertiary, false, 13.f);
            H.dock_overflow = overflow;
            if (hovered) {
                tooltip_text = tr(st, "Switch panel", "パネルを切替");
                tooltip_anchor = overflow;
            }
        }
        Rect close_btn{overflow.x + overflow_w + 2.f, cy, close_w, shell::kTopButtonSize};
        {
            const bool hovered = close_btn.contains(m);
            draw_chrome_button(r, tk, close_btn, IconId::Close, hovered,
                               hovered ? tk.foreground : tk.text_tertiary, false, 13.f);
            H.dock_close = close_btn;
            if (hovered) {
                tooltip_text = tr(st, "Close panel", "パネルを閉じる");
                tooltip_anchor = close_btn;
            }
        }
        (void)zw;
    }

    // ── Zone B: project chip + thread tabs + trailing toolbar ──────────────
    // The current-project chip sits at Zone B's leading edge (Synara's project
    // chip), ahead of the thread tabs. Pass 1 measures the desired width and
    // sets the provisional tab edge the optional toolbar buttons yield
    // against; pass 2 (after the toolbar is placed) shrinks or hides the chip
    // so the tab strip always keeps its minimum zone — the chip is kept only
    // while it fits without crowding the tabs, and never overlaps them or the
    // toolbar at narrow widths.
    const float chip_x = zone_b_x + 14.f;
    const std::string chip_name = shell::path_basename(st.active_cwd);
    const float chip_text_w =
        r.measure_text(chip_name, metrics::TEXT_UI_SM, FontStyle::UiMedium).w;
    // padding(9) + folder(13) + gap(6) + text + gap(5) + chevron(10) + padding(9)
    const float chip_desired = std::clamp(9.f + 13.f + 6.f + chip_text_w + 5.f + 10.f + 9.f,
                                          shell::kProjectChipMinWidth, shell::kProjectChipMaxWidth);
    float tabs_left = chip_x + chip_desired + shell::kProjectChipGap;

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
        if (hovered) {
            tooltip_text = tr(st, "Switch theme", "テーマを切替");
            tooltip_anchor = theme;
        }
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
        if (hovered) {
            tooltip_text = tr(st, "Toggle right panel", "右パネルを切替");
            tooltip_anchor = split;
        }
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
    // Terminal/Diff/SplitPane are right-panel controls and remain available.
    place_optional(IconId::Terminal, H.toolbar_terminal,
                   st.right_dock_open && st.right_tab == RightTab::Terminal);
    if (!H.toolbar_terminal.empty() && H.toolbar_terminal.contains(m)) {
        tooltip_text = tr(st, "Terminal", "ターミナル");
        tooltip_anchor = H.toolbar_terminal;
    }
    place_optional(IconId::Diff, H.toolbar_diff,
                   st.right_dock_open && st.right_tab == RightTab::Diff);
    if (!H.toolbar_diff.empty() && H.toolbar_diff.contains(m)) {
        tooltip_text = tr(st, "Review changes", "変更をレビュー");
        tooltip_anchor = H.toolbar_diff;
    }
    if (!minimal_chrome) {
        place_optional(IconId::GitBranch, H.toolbar_git, false);
        if (!H.toolbar_git.empty() && H.toolbar_git.contains(m)) {
            const std::string branch = current_branch_chip_text(st);
            tooltip_text = !branch.empty()
                               ? (std::string(tr(st, "Branch: ", "ブランチ: ")) + branch)
                               : std::string(tr(st, "Source control", "ソース管理"));
            tooltip_anchor = H.toolbar_git;
        }
    } else {
        // ShellHits is reset each frame; an empty rect also prevents stale
        // click dispatch from treating the hidden git action as visible.
        H.toolbar_git = Rect{};
    }
    const float toolbar_left = rx - 8.f;

    // Pass 2: final chip width — shrink (ellipsis) or hide so the tab strip
    // keeps its minimum zone; the chip yields before the tabs are crowded.
    bool chip_visible = !chip_name.empty();
    float chip_w = chip_desired;
    if (chip_visible) {
        const float chip_room = toolbar_left - min_tabs_zone - shell::kProjectChipGap - chip_x;
        if (chip_room < shell::kProjectChipMinWidth) {
            chip_visible = false;
        } else {
            chip_w = std::min(chip_desired, chip_room);
        }
    }
    tabs_left = chip_visible ? chip_x + chip_w + shell::kProjectChipGap : chip_x;

    // Current-project chip: folder icon + basename + chevron, full-path
    // tooltip on hover, stable hit region (hover never re-clips the label).
    if (chip_visible) {
        const float chip_y = strip.y + (strip.h - shell::kProjectChipHeight) * 0.5f;
        const Rect chip{chip_x, chip_y, chip_w, shell::kProjectChipHeight};
        const bool hovered = chip.contains(m);
        const bool picker_open = project_picker_is_open(st);
        const float cht = r.animate_value(0x9801EC7Cu, hovered ? 1.f : 0.f, 18.f);
        if (picker_open) {
            r.push_quad(chip, chrome.tab_active_bg, shell::kTabRadius,
                        0.5f, tk.rail_inset_border);
        } else {
            const Color base_bg = Color::mix(tk.list_hover, chrome.tab_active_bg, cht);
            r.push_quad(chip, base_bg, shell::kTabRadius,
                        0.5f, tk.rail_inset_border);
        }
        const Color fg = (hovered || picker_open) ? tk.foreground : tk.text_secondary;
        r.draw_icon(IconId::Folder, {chip.x + 9.f, chip.y + (chip.h - 13.f) * 0.5f, 13.f, 13.f},
                    fg);
        const float text_x = chip.x + 9.f + 13.f + 6.f;
        const float text_w = std::max(0.f, chip.right() - 9.f - 10.f - 5.f - text_x);
        if (text_w > 4.f) {
            r.push_clipped_text(
                shell::ellipsize(r, chip_name, text_w, metrics::TEXT_UI_SM, FontStyle::UiMedium),
                {text_x, chip.y, text_w, chip.h}, metrics::TEXT_UI_SM, fg, FontStyle::UiMedium,
                true);
        }
        r.draw_icon(IconId::ChevronDown,
                    {chip.right() - 9.f - 10.f, chip.y + (chip.h - 10.f) * 0.5f, 10.f, 10.f},
                    tk.text_tertiary);
        H.project_chip = chip;
        project_picker_state(st).chip_rect = chip;
        if (hovered && !picker_open) {
            tooltip_text = st.active_cwd.string();
            tooltip_anchor = chip;
        }
    } else {
        H.project_chip = Rect{};
        project_picker_state(st).chip_rect = Rect{};
    }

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
        uint64_t tab_hash = 1469598103934665603ull;
        for (unsigned char ch : e.session_id) { tab_hash ^= ch; tab_hash *= 1099511628211ull; }
        const float tht = r.animate_value(tab_hash ^ 0x7AB01001ull, hovered ? 1.f : 0.f, 18.f);

        if (e.active) {
            r.push_quad(pill, chrome.tab_active_bg, shell::kTabRadius, 0.5f,
                        tk.rail_inset_border);
        } else if (tht > 0.01f) {
            r.push_quad(pill, tk.list_hover.mul_alpha(tht), shell::kTabRadius);
        }

        // State mark, or the provider badge (14x14) at rest. Compact pills drop
        // it so the title always has room, and show the mark in the close slot. An ephemeral tab uses
        // a draft glyph instead: even a running local slash command must not
        // look like a persisted provider turn. Tabs themselves always remain.
        const ThreadState tab_state = thread_state(st, tab.session_id);
        if (!e.compact) {
            const Rect badge_rc{pill.x + 7.f, pill.y + (pill.h - 14.f) * 0.5f, 14.f, 14.f};
            if (st.is_ephemeral_draft(tab.session_id)) {
                r.draw_icon(IconId::NewThread, badge_rc, tk.text_tertiary);
            } else if (tab_state != ThreadState::Done) {
                draw_thread_state(r, tab_state, badge_rc);
            } else {
                const Color accent = shell::provider_accent_color(tab.provider_hint, tk);
                r.draw_provider_badge(tab.provider_hint, badge_rc, accent);
            }
        }

        // Trailing affordance: close on hover/active.
        const Rect& close_rc = e.close;
        if (hovered || e.active) {
            const bool close_hovered = close_rc.contains(m);
            r.draw_icon(IconId::Close, close_rc.inset(2.f),
                        close_hovered ? tk.foreground : tk.text_tertiary);
        } else if (e.compact && tab_state != ThreadState::Done) {
            draw_thread_state(r, tab_state, shell::centered_rect(close_rc, 12.f, 12.f));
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
    if (!st.tabs.empty() && after_tabs_x >= tabs_left - 0.5f && overflow.x + 24.f <= tabs_right + 0.5f) {
        const bool hovered = overflow.contains(m);
        draw_chrome_button(r, tk, overflow, IconId::ChevronDown, hovered,
                           hovered ? tk.foreground : tk.text_tertiary, false, 13.f);
        H.tab_overflow = overflow;
        if (hovered) {
            tooltip_text = tr(st, "All tabs", "すべてのタブ");
            tooltip_anchor = overflow;
        }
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
        if (hovered) {
            tooltip_text = tr(st, "New thread (⌘N)", "新規スレッド (⌘N)");
            tooltip_anchor = new_tab;
        }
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
        // Zone B: current-project chip, then thread tabs.
        if (H.project_chip.contains(p)) {
            open_project_picker(st);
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
        // Zone C: right dock tabs (close buttons first since they sit inside tab rects).
        if (const auto* key = shell::hit_key(H.dock_open_tab_close, p)) {
            st.close_right_tab(static_cast<RightTab>(std::atoi(key->c_str())));
            return true;
        }
        if (const auto* key = shell::hit_key(H.dock_open_tabs, p)) {
            st.open_right_tab(static_cast<RightTab>(std::atoi(key->c_str())));
            return true;
        }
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
        if (H.dock_add_tab.contains(p)) {
            st.open_right_tab(RightTab::Launcher);
            return true;
        }
        if (H.dock_close.contains(p)) {
            st.right_dock_open = false;
            return true;
        }
        if (H.dock_overflow.contains(p)) {
            open_usage_provider.clear();
            project_picker_set_open(st, false);
            dock_switcher_open = !dock_switcher_open;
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
