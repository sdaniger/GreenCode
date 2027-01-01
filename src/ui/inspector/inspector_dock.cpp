#include "internal.hpp"

#include <atomic>
#include <ctime>
#include <span>
#include <thread>

#include "../../core/tools/computer.hpp"
#include "../shell/internal.hpp"  // shell::ellipsize

#include "greencode/core/crypto.hpp"
#include "greencode/ui/app.hpp"

namespace greencode::ui {

namespace {

constexpr float kSubHeaderHeight = 40.f;
constexpr float kIconButtonSize = 28.f;
constexpr float kIconSize = 14.f;
constexpr float kOpenPillWidth = 86.f;
constexpr float kOpenPillHeight = 28.f;
constexpr float kOpenPillRadius = 7.f;
constexpr float kRightMargin = 10.f;
constexpr float kButtonGap = 6.f;

// Build breadcrumb segments for the active tab context.
// Returns a vector of (text, is_final) pairs.
std::vector<std::pair<std::string, bool>> build_breadcrumb(const AppState& state,
                                                            const std::filesystem::path& cwd) {
    std::vector<std::pair<std::string, bool>> segments;

    std::string repo_name = cwd.filename().string();
    if (repo_name.empty()) repo_name = cwd.string();
    std::string parent_name = cwd.parent_path().filename().string();

    switch (state.right_tab) {
        case RightTab::Preview:
            if (state.preview_file) {
                // repo > dir > ... > file, like Synara's file breadcrumb.
                std::error_code ec;
                auto rel = std::filesystem::relative(*state.preview_file, cwd, ec);
                if (ec || rel.empty() || *rel.begin() == "..") {
                    rel = state.preview_file->filename();
                } else {
                    segments.emplace_back(repo_name, false);
                }
                for (const auto& part : rel) segments.emplace_back(part.string(), false);
                if (!segments.empty()) segments.back().second = true;
            } else {
                if (!parent_name.empty()) {
                    segments.emplace_back(parent_name, false);
                }
                segments.emplace_back(repo_name, true);
            }
            break;
        case RightTab::Diff:
            if (!parent_name.empty()) {
                segments.emplace_back(parent_name, false);
            }
            segments.emplace_back(repo_name, false);
            segments.emplace_back(tr(state, "Git changes", "Git の変更"), true);
            break;
        case RightTab::Terminal:
            if (!parent_name.empty()) {
                segments.emplace_back(parent_name, false);
            }
            segments.emplace_back(repo_name, false);
            segments.emplace_back("Terminal", true);
            break;
        case RightTab::Explorer:
            if (!parent_name.empty()) {
                segments.emplace_back(parent_name, false);
            }
            segments.emplace_back(repo_name, true);
            break;
        case RightTab::Plan:
            segments.emplace_back(tr(state, "Status", "作業の状況"), true);
            break;
        case RightTab::SideChat:
            segments.emplace_back(tr(state, "Side chats", "サイドチャット"), true);
            break;
        case RightTab::Launcher:
            segments.emplace_back(tr(state, "New tab", "新規タブ"), true);
            break;
        case RightTab::Browser:
            segments.emplace_back(tr(state, "Browser", "ブラウザ"), true);
            break;
        case RightTab::Screen:
            segments.emplace_back(tr(state, "Computer Screen", "コンピュータ画面"), true);
            break;
        case RightTab::SourceControl:
            segments.emplace_back(tr(state, "Source control", "ソース管理"), true);
            break;
    }
    return segments;
}

struct StatusHit {
    Rect rect;
    std::string file;  // "" reviews everything
};

// Status pane: where the work is, what changed, and the one next step.
void render_status(IRenderer& r, AppState& state, Rect area, std::vector<StatusHit>& hits, Point mouse) {
    const Theme& th = r.theme();
    hits.clear();
    const float x = area.x + 16.f;
    const float right = area.right() - 16.f;
    const float row_h = 28.f;
    float y = area.y + 14.f;
    auto line = [&](std::string_view s, float lx, float max_w, float size, Color c, FontStyle st) {
        const float ty = y + (row_h - r.line_height(size, st)) * 0.5f;
        r.push_text(shell::ellipsize(r, s, std::max(0.f, max_w), size, st), {lx, ty}, size, c, st);
    };
    auto right_text = [&](std::string_view s, float rx, Color c) {
        const float w = r.measure_text(s, metrics::TEXT_UI_SM, FontStyle::Ui).w;
        line(s, rx - w, w + 1.f, metrics::TEXT_UI_SM, c, FontStyle::Ui);
        return rx - w - 8.f;
    };

    const auto rt = state.active_runtime();
    if (state.route != RouteKind::Thread || !rt || rt->turns.empty()) {
        line(tr(state, "Progress and changes appear here", "進み具合と変更がここに出ます"), x, right - x,
             metrics::TEXT_UI, th.text_tertiary, FontStyle::Ui);
        return;
    }
    const ThreadState thread = thread_state(state, state.active_session_id);
    draw_thread_state(r, thread, {x, y + 7.f, 14.f, 14.f});
    const float branch_left = right_text(current_branch_chip_text(state), right, th.text_tertiary);
    line(thread_state_label(state, thread), x + 24.f, branch_left - x - 24.f, metrics::TEXT_UI, th.foreground,
         FontStyle::UiMedium);
    y += row_h + 6.f;

    // Steps of the newest plan; without a plan, the agents working in the last turn.
    if (const WorkLogEntry* plan = latest_plan_entry(*rt)) {
        for (const PlanStep& s : plan_steps(*plan)) {
            const Rect icon{x, y + 7.f, 14.f, 14.f};
            const bool active = s.state == PlanStep::State::Active;
            if (active && rt->running) draw_thread_state(r, ThreadState::Running, icon);
            else if (s.state == PlanStep::State::Done) draw_thread_state(r, ThreadState::Done, icon);
            else r.draw_icon(IconId::CircleDashed, icon, th.text_tertiary);
            line(s.text, x + 24.f, right - x - 24.f, metrics::TEXT_UI,
                 active ? th.foreground : th.text_secondary, active ? FontStyle::UiMedium : FontStyle::Ui);
            y += row_h;
        }
    } else {
        for (const WorkLogEntry& e : rt->turns.back().work_logs) {
            if (!e.is_subagent) continue;
            draw_thread_state(r, e.running    ? ThreadState::Running
                                 : e.is_error ? ThreadState::Failed
                                              : ThreadState::Done,
                              {x, y + 7.f, 14.f, 14.f});
            line(e.subagent_role.empty() ? e.summary : e.subagent_role, x + 24.f, right - x - 24.f,
                 metrics::TEXT_UI, e.running ? th.foreground : th.text_secondary, FontStyle::Ui);
            y += row_h;
        }
    }

    // Files changed anywhere in the thread, one row per path.
    std::vector<TurnFileEdit> files;
    int added = 0, deleted = 0;
    for (const TranscriptTurn& t : rt->turns) {
        for (const TurnFileEdit& f : t.edited_files) {
            added += f.additions;
            deleted += f.deletions;
            const auto it = std::find_if(files.begin(), files.end(),
                                         [&](const TurnFileEdit& o) { return o.path == f.path; });
            if (it == files.end()) {
                files.push_back({f.path, f.additions, f.deletions, ""});
            } else {
                it->additions += f.additions;
                it->deletions += f.deletions;
            }
        }
    }
    if (files.empty()) return;

    y += 10.f;
    r.push_quad({x, y, right - x, 1.f}, th.border);
    y += 8.f;
    auto counts = [&](int add, int del) {
        float rx = right;
        if (del > 0) rx = right_text("-" + std::to_string(del), rx, th.destructive);
        if (add > 0) rx = right_text("+" + std::to_string(add), rx, th.success);
        return rx;
    };
    const float total_left = counts(added, deleted);
    line(tr(state, "Changes", "変更"), x, total_left - x, metrics::TEXT_UI, th.foreground, FontStyle::UiMedium);
    y += row_h;

    constexpr float kButtonH = 32.f;
    const float list_bottom = area.bottom() - 16.f - kButtonH - 10.f;
    for (size_t i = 0; i < files.size(); ++i) {
        if (y + row_h > list_bottom) break;
        const Rect row{x - 8.f, y, right - x + 16.f, row_h};
        const bool hovered = row.contains(mouse);
        if (hovered) r.push_quad(row, th.list_hover, 6.f);
        if (y + 2.f * row_h > list_bottom && i + 1 < files.size()) {
            const std::string more = "+" + std::to_string(files.size() - i);
            line(is_ja(state) ? "ほか " + std::to_string(files.size() - i) + " 件" : more + " more files", x,
                 right - x, metrics::TEXT_UI, th.text_secondary, FontStyle::Ui);
            hits.push_back({row, ""});
            y += row_h;
            break;
        }
        const float left = counts(files[i].additions, files[i].deletions);
        line(std::filesystem::path(files[i].path).filename().string(), x, left - x, metrics::TEXT_UI,
             hovered ? th.foreground : th.text_secondary, FontStyle::Ui);
        hits.push_back({row, files[i].path});
        y += row_h;
    }

    // Filled only when reviewing really is the next thing to do.
    const bool next = thread != ThreadState::Running && thread != ThreadState::NeedsYou &&
                      thread != ThreadState::Failed && !state.composer_has_text;
    const Rect button{x, y + 10.f, right - x, kButtonH};
    const bool hovered = button.contains(mouse);
    r.push_quad(button, next ? Color::mix(th.accent, th.on_accent(), hovered ? 0.10f : 0.f)
                             : (hovered ? th.list_hover : th.btn_secondary_bg),
                7.f, next ? 0.f : 1.f, th.border);
    const char* label = tr(state, "Review changes", "変更をレビュー");
    const Size ls = r.measure_text(label, metrics::TEXT_UI, FontStyle::UiMedium);
    r.push_text(label, {button.x + (button.w - ls.w) * 0.5f,
                        button.y + (button.h - r.line_height(metrics::TEXT_UI, FontStyle::UiMedium)) * 0.5f},
                metrics::TEXT_UI, next ? th.on_accent() : th.foreground, FontStyle::UiMedium);
    hits.push_back({button, ""});
}

}  // namespace

// ---------------------------------------------------------------------------
// InspectorDock::Impl — ties together all inspector widgets.
// ---------------------------------------------------------------------------

struct InspectorDock::Impl {
    AppState& state;
    std::filesystem::path cwd;

    inspector::TerminalView terminal;
    inspector::FileExplorer explorer;
    inspector::DiffViewer diff_viewer;
    inspector::SourceControl source_control;
    inspector::FilePreview file_preview;

    std::filesystem::path last_preview_path;
    bool diff_shown = false;       // Review was on screen last frame
    bool diff_cwd_synced = false;  // defer DiffViewer git work until Diff tab opens
    uint64_t diff_revision = 0;    // files_revision the diff was read at
    bool git_shown = false;        // the same for Source control
    bool git_cwd_synced = false;   // defer SourceControl git work until tab opens
    uint64_t git_revision = 0;
    Rect hit_save{};
    InspectorDock::MediaView media;
    Rect browser_area{};
    PlatformWindow::ScreenOverlay screen_ov{};
    Point mouse{};
    std::vector<std::pair<Rect, RightTab>> launcher_hits;
    std::vector<StatusHit> status_hits;

    // Computer Screen pane state
    uint32_t screen_selected_display_id = 0;
    uint64_t screen_last_perm_check_ms = 0;
    uint64_t screen_last_disp_check_ms = 0;
    computer::Permissions screen_perms{};
    std::vector<computer::LiveDisplayInfo> screen_displays;
    std::shared_ptr<std::atomic<bool>> screen_alive = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> screen_refreshing{false};
    std::string screen_last_err;
    Rect hit_s_display{};
    Rect hit_s_virtual{};
    Rect hit_s_end{};
    Rect hit_s_pause{};
    Rect hit_s_refresh{};
    Rect hit_s_attach{};
    Rect hit_s_enable{};
    Rect hit_s_perm_ax{};
    Rect hit_s_perm_sc{};
    Rect hit_s_empty_virtual{};
    Rect hit_s_empty_capture{};

    // Sub-header hit regions (recomputed each frame).
    Rect hit_refresh{};
    Rect hit_ellipsis{};
    Rect hit_open_left{};
    Rect hit_open_chevron{};

    // Side chats pane cache (1s TTL, scoped to active_session_id).
    std::vector<SideChatRecord> side_chat_cache;
    std::string side_chat_cache_parent;
    uint64_t side_chat_cache_ms = 0;
    std::vector<std::pair<Rect, std::string>> side_chat_bring_hits;
    std::vector<std::pair<Rect, std::string>> side_chat_copy_hits;
    std::vector<std::pair<Rect, std::string>> side_chat_open_hits;
    std::string side_chat_input;
    std::string side_chat_marked;
    bool side_chat_input_focused = false;
    float side_chat_scroll = 0.f;
    Rect hit_side_chat_input{};
    Rect hit_side_chat_send{};

    // Browser pane state
    std::string browser_url_input = "http://localhost:3000";
    std::string browser_url_marked;
    std::string browser_last_synced_url;
    bool browser_url_focused = false;
    Rect hit_b_back{};
    Rect hit_b_fwd{};
    Rect hit_b_reload{};
    Rect hit_b_url{};
    Rect hit_b_snap{};
    Rect hit_b_ext{};

    void refresh_side_chats(bool force = false) {
        const uint64_t now = unix_time_ms();
        const std::string& parent = state.active_session_id;
        if (!force && parent == side_chat_cache_parent && side_chat_cache_ms != 0 &&
            now - side_chat_cache_ms < 1000) {
            return;
        }
        side_chat_cache_parent = parent;
        side_chat_cache_ms = now;
        side_chat_cache.clear();
        if (parent.empty()) return;
        auto listed = list_side_chats();
        if (!listed.ok) return;
        for (auto& rec : listed.value()) {
            if (rec.parent_id == parent) side_chat_cache.push_back(std::move(rec));
        }
        std::sort(side_chat_cache.begin(), side_chat_cache.end(),
                  [](const SideChatRecord& a, const SideChatRecord& b) {
                      const uint64_t ta = a.updated_at ? a.updated_at : a.created_at;
                      const uint64_t tb = b.updated_at ? b.updated_at : b.created_at;
                      return ta > tb;
                  });
    }

    explicit Impl(AppState& s)
        : state(s),
          explorer(s),
          diff_viewer(s),
          source_control(s),
          file_preview(s) {
        source_control.set_open_diff_callback([this](const std::string& rel) {
            state.pending_diff_file = rel;
            state.open_right_tab(RightTab::Diff);
        });
        terminal.set_send_to_chat_callback([this](const std::string& snippet) {
            if (state.pending_composer_insert && !state.pending_composer_insert->empty()) {
                *state.pending_composer_insert += "\n" + snippet;
            } else {
                state.pending_composer_insert = snippet;
            }
            state.push_toast(tr(state, "Sent terminal output to composer",
                                "ターミナル出力をコンポーザーに送信しました"));
        });
    }

    void set_cwd(const std::filesystem::path& dir) {
        cwd = dir;
        terminal.set_cwd(dir);
        explorer.set_cwd(dir);
        file_preview.set_cwd(dir);
        diff_cwd_synced = false;
        git_cwd_synced = false;
        if (state.right_dock_open && state.right_tab == RightTab::Diff) {
            diff_viewer.set_cwd(dir);
            diff_cwd_synced = true;
            diff_revision = state.files_revision;
        }
        if (state.right_dock_open && state.right_tab == RightTab::SourceControl) {
            source_control.set_cwd(dir);
            git_cwd_synced = true;
            git_revision = state.files_revision;
        }
    }

    void sync_preview_from_state() {
        if (!state.preview_file) {
            if (!last_preview_path.empty()) {
                if (!file_preview.dirty()) file_preview.open_file({});
                last_preview_path.clear();
            }
            return;
        }
        if (*state.preview_file != last_preview_path) {
            last_preview_path = *state.preview_file;
            file_preview.open_file(*state.preview_file);
            state.right_tab = RightTab::Preview;
        }
        file_preview.show_line(std::exchange(state.preview_line, 0));
    }

    ~Impl() {
        if (screen_alive) screen_alive->store(false, std::memory_order_release);
    }

    void trigger_screen_refresh(uint32_t disp_id) {
        if (screen_refreshing.exchange(true)) return;
        auto alive = screen_alive;
        PlatformWindow* win = state.window;
        std::thread([this, alive, win, disp_id]() {
            auto res = computer::ui_refresh_screen(disp_id);
            if (!alive->load(std::memory_order_acquire)) return;
            if (!res.ok) screen_last_err = res.err;
            else screen_last_err.clear();
            screen_refreshing.store(false, std::memory_order_release);
            if (win) win->request_redraw();
        }).detach();
    }

    void refresh_active_pane() {
        switch (state.right_tab) {
            case RightTab::Explorer:
                explorer.refresh();
                break;
            case RightTab::Diff:
                diff_viewer.refresh();
                break;
            case RightTab::Terminal:
                terminal.restart();
                break;
            case RightTab::Preview:
                if (state.preview_file) file_preview.open_file(*state.preview_file);
                break;
            case RightTab::Plan:
                break;
            case RightTab::SideChat:
                refresh_side_chats(true);
                break;
            case RightTab::Launcher:
            case RightTab::Browser:
                break;
            case RightTab::Screen:
                trigger_screen_refresh(screen_selected_display_id);
                break;
            case RightTab::SourceControl:
                source_control.refresh();
                break;
        }
    }

    void open_in_finder() {
        if (state.window && !cwd.empty()) {
            state.window->open_url_external("file://" + cwd.string());
        }
    }

    void open_active_target() {
        if (!state.window) return;
        if (state.right_tab == RightTab::Preview && state.preview_file) {
            state.window->open_url_external("file://" + state.preview_file->string());
        } else if (!cwd.empty()) {
            state.window->open_url_external("file://" + cwd.string());
        }
    }
};

InspectorDock::InspectorDock(AppState& state)
    : impl_(std::make_unique<Impl>(state)) {
    impl_->set_cwd(state.active_cwd);
}

InspectorDock::~InspectorDock() = default;

void InspectorDock::set_cwd(const std::filesystem::path& cwd) {
    impl_->set_cwd(cwd);
}

void InspectorDock::open_file_preview(const std::filesystem::path& file) {
    impl_->file_preview.open_file(file);
    impl_->last_preview_path = file;
    impl_->state.right_tab = RightTab::Preview;
    impl_->state.right_dock_open = true;
}

void InspectorDock::refresh() {
    impl_->explorer.refresh();
    if (impl_->diff_cwd_synced) impl_->diff_viewer.refresh();
    if (impl_->git_cwd_synced) impl_->source_control.refresh();
}

void InspectorDock::release_unused_memory() {
    impl_->diff_viewer.release_cached_data();
    impl_->diff_shown = false;
    if (!impl_->state.preview_file && !impl_->file_preview.dirty()) {
        impl_->file_preview.open_file({});
        impl_->last_preview_path.clear();
    }
}

bool InspectorDock::editing() const {
    return impl_->state.right_tab == RightTab::Preview && impl_->file_preview.capture_input();
}

bool InspectorDock::poll_terminal() {
    if (impl_->source_control.poll()) return true;
    if (impl_->state.right_tab != RightTab::Terminal) return false;
    if (!impl_->state.right_dock_open) return false;
    return impl_->terminal.poll();
}

void InspectorDock::render(IRenderer& r, Rect bounds) {
    if (bounds.empty()) return;
    auto& th = r.theme();
    auto& state = impl_->state;
    auto& impl = *impl_;

    impl.sync_preview_from_state();
    impl.hit_save = Rect{};
    impl.media = {};
    impl.browser_area = {};
    impl.screen_ov = {};
    impl.launcher_hits.clear();

    // ShellView already draws the unified rounded inset card (content_bg +
    // rail_inset_border) and the vertical hairline seam. We only render the
    // 40px sub-header and the active pane content below it — no duplicate
    // background, no duplicate tab strip.

    r.push_clip(bounds);

    // Launcher, Diff and Status own their full height (no 40px sub-header), matching Synara.
    const bool has_sub_header = state.right_tab != RightTab::Launcher &&
                                state.right_tab != RightTab::Diff && state.right_tab != RightTab::Plan;
    Rect header = has_sub_header ? Rect{bounds.x, bounds.y, bounds.w, kSubHeaderHeight} : Rect{};
    Rect view_area = has_sub_header
                         ? Rect{bounds.x, header.bottom(), bounds.w, bounds.bottom() - header.bottom()}
                         : bounds;

    if (!has_sub_header) {
        impl.hit_refresh = impl.hit_ellipsis = impl.hit_open_left = impl.hit_open_chevron = Rect{};
    } else {
        // --- 40px Synara breadcrumb & action sub-header ---
        // No fill: it would square off the plate's rounded corners.
        Rect hairline = {bounds.x, header.bottom() - 1.f, bounds.w, 1.f};
        r.push_quad(hairline, th.surface_divider);

        const bool compact_header = bounds.w < 400.f;
        const float open_pill_w = compact_header ? 50.f : kOpenPillWidth;
        const float buttons_w =
            compact_header
                ? (kIconButtonSize + kButtonGap + open_pill_w)
                : (kIconButtonSize * 2.f + kButtonGap * 2.f + kOpenPillWidth + kButtonGap);

        // Save shows only while there is something to save.
        const bool can_save = state.right_tab == RightTab::Preview && impl.file_preview.dirty();
        const char* save_label = tr(state, "Save", "保存");
        const float save_w = can_save
            ? std::ceil(r.measure_text(save_label, metrics::TEXT_UI_SM, FontStyle::UiMedium).w) + 25.f
            : 0.f;

        auto segments = build_breadcrumb(state, impl.cwd);
        float bx = bounds.x + 12.f;
        const float text_y = header.y + (kSubHeaderHeight - metrics::TEXT_UI_SM) * 0.5f - 1.f;
        const float max_breadcrumb_w =
            std::max(0.f, bounds.w - 12.f - kRightMargin - buttons_w - 8.f - save_w);

        if (!segments.empty() && max_breadcrumb_w > 8.f) {
            const char* sep = "  >  ";
            const float sep_w = r.measure_text(sep, metrics::TEXT_UI_SM, FontStyle::Ui).w;
            const std::string& title = segments.back().first;
            const float title_full_w =
                r.measure_text(title, metrics::TEXT_UI_SM, FontStyle::UiMedium).w;
            const float title_reserve =
                std::min(title_full_w, std::max(56.f, max_breadcrumb_w * 0.5f));
            const float prefix_budget = std::max(
                0.f, max_breadcrumb_w - title_reserve - (segments.size() > 1 ? sep_w : 0.f));

            float consumed = 0.f;
            for (size_t i = 0; i + 1 < segments.size(); ++i) {
                const std::string& text = segments[i].first;
                const Size seg_size = r.measure_text(text, metrics::TEXT_UI_SM, FontStyle::Ui);
                if (consumed + seg_size.w + sep_w > prefix_budget) break;
                r.push_text(text, {bx, text_y}, metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui);
                bx += seg_size.w;
                consumed += seg_size.w;
                r.push_text(sep, {bx, text_y}, metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui);
                bx += sep_w;
                consumed += sep_w;
            }

            const float title_w = std::max(0.f, max_breadcrumb_w - consumed);
            if (title_w > 4.f) {
                const std::string shown =
                    shell::ellipsize(r, title, title_w, metrics::TEXT_UI_SM, FontStyle::UiMedium);
                r.push_clipped_text(shown, {bx, header.y, title_w, kSubHeaderHeight},
                                    metrics::TEXT_UI_SM, th.foreground, FontStyle::UiMedium, true);
            }
        }

        // Plan, Side chats, Browser, and Screen panes have no file actions; the dock's tab-strip × closes them.
        if (state.right_tab == RightTab::Plan || state.right_tab == RightTab::SideChat ||
            state.right_tab == RightTab::Browser || state.right_tab == RightTab::Screen) {
            impl.hit_refresh = impl.hit_ellipsis = impl.hit_open_left = impl.hit_open_chevron = Rect{};
        } else {
            float rx = bounds.right() - kRightMargin;
            Rect open_pill = {rx - open_pill_w,
                              header.y + (kSubHeaderHeight - kOpenPillHeight) * 0.5f,
                              open_pill_w, kOpenPillHeight};
            r.push_quad(open_pill, th.open_btn_bg, kOpenPillRadius, 1.f, th.open_btn_border);
            Rect open_left = {open_pill.x, open_pill.y, open_pill.w - 24.f, open_pill.h};
            r.draw_icon(IconId::FolderOpen,
                        {open_left.x + 8.f, open_left.y + (open_left.h - 13.f) * 0.5f, 13.f, 13.f},
                        th.foreground);
            if (!compact_header) {
                r.push_clipped_text(tr(state, "Open", "開く"),
                                    {open_left.x + 25.f, open_left.y, open_left.w - 27.f, open_left.h},
                                    metrics::TEXT_UI_SM, th.foreground, FontStyle::UiMedium, true);
                Rect pill_divider = {open_pill.right() - 24.f, open_pill.y + 6.f, 1.f,
                                     open_pill.h - 12.f};
                r.push_quad(pill_divider, th.surface_divider);
            }
            Rect chevron_rect = {open_pill.right() - 22.f,
                                 open_pill.y + (open_pill.h - 12.f) * 0.5f, 12.f, 12.f};
            r.draw_icon(IconId::ChevronDown, chevron_rect, th.text_secondary);
            impl.hit_open_left = open_left;
            impl.hit_open_chevron = {open_pill.right() - 24.f, open_pill.y, 24.f, open_pill.h};
            rx = open_pill.x - kButtonGap;

            if (!compact_header) {
                Rect ellipsis_btn = {rx - kIconButtonSize,
                                     header.y + (kSubHeaderHeight - kIconButtonSize) * 0.5f,
                                     kIconButtonSize, kIconButtonSize};
                r.draw_icon(IconId::Ellipsis,
                            {ellipsis_btn.x + (kIconButtonSize - kIconSize) * 0.5f,
                             ellipsis_btn.y + (kIconButtonSize - kIconSize) * 0.5f,
                             kIconSize, kIconSize},
                            th.text_secondary);
                impl.hit_ellipsis = ellipsis_btn;
                rx = ellipsis_btn.x - kButtonGap;
            } else {
                impl.hit_ellipsis = Rect{};
            }

            Rect refresh_btn = {rx - kIconButtonSize,
                                header.y + (kSubHeaderHeight - kIconButtonSize) * 0.5f,
                                kIconButtonSize, kIconButtonSize};
            r.draw_icon(IconId::Refresh,
                        {refresh_btn.x + (kIconButtonSize - kIconSize) * 0.5f,
                         refresh_btn.y + (kIconButtonSize - kIconSize) * 0.5f,
                         kIconSize, kIconSize},
                        th.text_secondary);
            impl.hit_refresh = refresh_btn;
            if (can_save) {
                const Rect save{refresh_btn.x - kButtonGap - save_w, open_pill.y, save_w, kOpenPillHeight};
                r.push_quad(save, th.accent, kOpenPillRadius);
                r.push_clipped_text(save_label, {save.x + 12.f, save.y, save_w - 24.f, save.h},
                                    metrics::TEXT_UI_SM, th.on_accent(), FontStyle::UiMedium, true);
                impl.hit_save = save;
            }
        }
    }

    if (impl.diff_shown && state.right_tab != RightTab::Diff) {
        impl.diff_viewer.release_cached_data();
        impl.diff_shown = false;
    }
    impl.git_shown = impl.git_shown && state.right_tab == RightTab::SourceControl;

    // --- Active pane content ---
    if (!view_area.empty()) {
        switch (state.right_tab) {
            case RightTab::Explorer:
                impl.explorer.render(r, view_area);
                break;
            case RightTab::Diff:
                // Re-read when shown and after each turn or save, but never
                // under a selection the user is about to act on.
                if (!impl.diff_cwd_synced) {
                    impl.diff_viewer.set_cwd(impl.cwd);
                    impl.diff_cwd_synced = true;
                    impl.diff_revision = state.files_revision;
                    impl.diff_shown = true;
                } else if (state.pending_diff_file || !impl.diff_shown ||
                    (impl.diff_revision != state.files_revision && !impl.diff_viewer.has_selection())) {
                    impl.diff_revision = state.files_revision;
                    impl.diff_viewer.refresh();
                }
                impl.diff_viewer.render(r, view_area);
                impl.diff_shown = true;
                if (state.pending_diff_file) {
                    // The first pass measured the cards; scroll there and draw again.
                    impl.diff_viewer.select_file(*std::exchange(state.pending_diff_file, std::nullopt));
                    impl.diff_viewer.render(r, view_area);
                }
                break;
            case RightTab::Terminal:
                impl.terminal.render(r, view_area);
                break;
            case RightTab::Plan:
                render_status(r, state, view_area, impl.status_hits, impl.mouse);
                break;
            case RightTab::SideChat: {
                impl.refresh_side_chats(false);
                impl.side_chat_bring_hits.clear();
                impl.side_chat_copy_hits.clear();
                impl.side_chat_open_hits.clear();
                constexpr float kSideChatPanePad = 14.f;
                constexpr float kSideChatCardPad = 10.f;
                constexpr float kSideChatCardGap = 10.f;
                constexpr float kSideChatBtnH = 24.f;
                constexpr float kComposerBarH = 48.f;

                const Rect list_area{view_area.x, view_area.y, view_area.w,
                                     std::max(0.f, view_area.h - kComposerBarH)};
                const Rect bar_area{view_area.x, list_area.bottom(), view_area.w,
                                    std::min(kComposerBarH, view_area.h)};

                const float x = list_area.x + kSideChatPanePad;
                const float w = std::max(60.f, list_area.w - 2.f * kSideChatPanePad);
                float y = list_area.y + kSideChatPanePad - impl.side_chat_scroll;

                r.push_clip(list_area);
                const std::optional<SideChatStatusRow> active_sc = side_chat_status(state);
                const bool has_active_for_parent =
                    active_sc.has_value() && active_sc->parent_id == state.active_session_id;
                if (!has_active_for_parent && impl.side_chat_cache.empty()) {
                    const std::string empty_msg = tr(
                        state,
                        "No side chats for this thread \xE2\x80\x94 ask below without polluting context.",
                        "このスレッドのサイドチャットはまだありません。コンテキストを汚さず下から質問できます。");
                    const auto lines = r.wrap_text(empty_msg, w, metrics::TEXT_UI_SM, FontStyle::Ui);
                    const float lh = r.line_height(metrics::TEXT_UI_SM, FontStyle::Ui) + 3.f;
                    for (const auto& sp : lines) {
                        r.push_text(std::string_view(empty_msg.data() + sp.start, sp.end - sp.start),
                                    {x, y}, metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui);
                        y += lh;
                    }
                } else {
                    auto has_session = [&](const std::string& sid) {
                        if (sid.empty()) return false;
                        for (const auto& m : state.sessions) {
                            if (m.id == sid) return true;
                        }
                        return false;
                    };
                    auto draw_side_card = [&](const std::string& rec_id,
                                              const std::string& prompt,
                                              const std::string& status,
                                              const std::string& body,
                                              bool is_error,
                                              bool can_bring_back,
                                              const std::string& op_id,
                                              const std::string& quote_to_copy) {
                        const float inner_w = std::max(40.f, w - 2.f * kSideChatCardPad);
                        const float lh_sm = r.line_height(metrics::TEXT_UI_SM, FontStyle::Ui) + 2.f;
                        const float lh_xs = r.line_height(metrics::TEXT_UI_XS, FontStyle::Ui);
                        const std::string p_shown =
                            shell::ellipsize(r, prompt, std::max(24.f, inner_w - 72.f),
                                             metrics::TEXT_UI_SM, FontStyle::UiMedium);
                        std::vector<ByteSpan> body_lines;
                        if (!body.empty()) {
                            body_lines = r.wrap_text(body, inner_w, metrics::TEXT_UI_XS, FontStyle::Ui);
                            if (body_lines.size() > 6) body_lines.resize(6);
                        }
                        const bool can_open = has_session(rec_id);
                        const bool has_btn = can_bring_back || !quote_to_copy.empty() || can_open;
                        const float card_h = kSideChatCardPad + lh_sm +
                                             (body_lines.empty() ? 0.f : 6.f + static_cast<float>(body_lines.size()) * (lh_xs + 2.f)) +
                                             (has_btn ? 8.f + kSideChatBtnH : 0.f) + kSideChatCardPad;
                        const Rect card{x, y, w, card_h};
                        if (card.bottom() >= list_area.y && card.y <= list_area.bottom()) {
                            r.push_quad(card, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
                            float cy = y + kSideChatCardPad;
                            r.push_text(p_shown, {x + kSideChatCardPad, cy}, metrics::TEXT_UI_SM,
                                        th.foreground, FontStyle::UiMedium);
                            const Color st_col = is_error ? th.destructive
                                                          : (status == "completed" ? th.success : th.warning);
                            const float sw = r.measure_text(status, metrics::TEXT_UI_XS, FontStyle::UiMedium).w;
                            r.push_text(status, {card.right() - kSideChatCardPad - sw, cy + 1.f},
                                        metrics::TEXT_UI_XS, st_col, FontStyle::UiMedium);
                            cy += lh_sm;
                            if (!body_lines.empty()) {
                                cy += 6.f;
                                for (const auto& sp : body_lines) {
                                    r.push_text(std::string_view(body.data() + sp.start, sp.end - sp.start),
                                                {x + kSideChatCardPad, cy}, metrics::TEXT_UI_XS,
                                                is_error ? th.destructive : th.text_secondary, FontStyle::Ui);
                                    cy += lh_xs + 2.f;
                                }
                            }
                            if (has_btn) {
                                cy += 8.f;
                                float bx_r = card.right() - kSideChatCardPad;
                                auto draw_btn = [&](const char* lbl, bool primary) -> Rect {
                                    const float bw = r.measure_text(lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 18.f;
                                    const Rect btn{bx_r - bw, cy, bw, kSideChatBtnH};
                                    r.push_quad(btn, primary ? th.btn_primary_bg : th.btn_secondary_bg,
                                                kSideChatBtnH * 0.5f, primary ? 0.f : 1.f, th.border);
                                    const float tw = r.measure_text(lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w;
                                    r.push_text(lbl, {btn.x + (btn.w - tw) * 0.5f,
                                                      btn.y + (btn.h - r.line_height(metrics::TEXT_UI_XS, FontStyle::UiMedium)) * 0.5f},
                                                metrics::TEXT_UI_XS,
                                                primary ? th.btn_primary_fg : th.foreground,
                                                FontStyle::UiMedium);
                                    bx_r = btn.x - 6.f;
                                    return btn;
                                };
                                if (can_bring_back) {
                                    impl.side_chat_bring_hits.emplace_back(
                                        draw_btn(tr(state, "Bring back", "元に戻す"), true), op_id);
                                } else if (!quote_to_copy.empty()) {
                                    impl.side_chat_copy_hits.emplace_back(
                                        draw_btn(tr(state, "Copy quote", "引用をコピー"), false), quote_to_copy);
                                }
                                if (can_open) {
                                    impl.side_chat_open_hits.emplace_back(
                                        draw_btn(tr(state, "Open as thread", "スレッドで開く"), false), rec_id);
                                }
                            }
                        }
                        y += card_h + kSideChatCardGap;
                    };

                    std::string seen_id;
                    if (has_active_for_parent) {
                        seen_id = active_sc->side_chat_id;
                        const bool is_err = active_sc->status == "failed" || active_sc->status == "timeout";
                        const bool can_bb = active_sc->answer_complete && !active_sc->delivered &&
                                            !active_sc->bring_back_in_flight;
                        const std::string body = is_err ? active_sc->error : active_sc->answer;
                        const std::string quote = !active_sc->quote.empty()
                                                      ? active_sc->quote
                                                      : (active_sc->answer.empty() ? std::string() : side_chat_quote(active_sc->answer));
                        draw_side_card(active_sc->side_chat_id, active_sc->prompt, active_sc->status,
                                       body, is_err, can_bb, active_sc->operation_id,
                                       can_bb ? std::string() : quote);
                    }
                    for (const auto& rec : impl.side_chat_cache) {
                        if (!seen_id.empty() && rec.id == seen_id) continue;
                        const bool is_err = rec.status == "failed" || rec.status == "timeout";
                        const std::string body = is_err ? rec.error : rec.answer;
                        const std::string quote = !rec.quote.empty()
                                                      ? rec.quote
                                                      : (rec.answer.empty() ? std::string() : side_chat_quote(rec.answer));
                        draw_side_card(rec.id, rec.prompt, rec.status, body, is_err, false, "", quote);
                    }
                }
                r.pop_clip();

                // Bottom inline prompt composer
                r.push_quad(bar_area, th.chat_surface_bg);
                r.push_quad({bar_area.x, bar_area.y, bar_area.w, 1.f}, th.surface_divider);
                constexpr float kSendW = 58.f;
                impl.hit_side_chat_input = {bar_area.x + 10.f, bar_area.y + 10.f,
                                            std::max(40.f, bar_area.w - 26.f - kSendW), 28.f};
                impl.hit_side_chat_send = {impl.hit_side_chat_input.right() + 6.f,
                                           bar_area.y + 10.f, kSendW, 28.f};
                r.push_quad(impl.hit_side_chat_input,
                            impl.side_chat_input_focused ? th.editor_bg : th.code_block_bg,
                            metrics::RADIUS_SM, 1.f,
                            impl.side_chat_input_focused ? th.border_focus : th.border);
                const std::string sc_disp = impl.side_chat_input + impl.side_chat_marked;
                const std::string show_sc = sc_disp.empty() && !impl.side_chat_input_focused
                                                ? std::string(tr(state, "Ask a side question\xE2\x80\xA6", "サイド質問を入力…"))
                                                : sc_disp;
                r.push_clipped_text(show_sc, impl.hit_side_chat_input.inset(8.f, 0.f),
                                    metrics::TEXT_UI_SM,
                                    sc_disp.empty() ? th.text_tertiary : th.foreground,
                                    FontStyle::Ui, true);
                if (impl.side_chat_input_focused && state.window) {
                    state.window->set_ime_rect(impl.hit_side_chat_input);
                }
                const bool can_send = !impl.side_chat_input.empty();
                r.push_quad(impl.hit_side_chat_send,
                            can_send ? th.btn_primary_bg : th.btn_secondary_bg,
                            metrics::RADIUS_SM, can_send ? 0.f : 1.f, th.border);
                r.push_clipped_text(tr(state, "Send", "送信"), impl.hit_side_chat_send.inset(4.f, 0.f),
                                    metrics::TEXT_UI_XS,
                                    can_send ? th.btn_primary_fg : th.text_tertiary,
                                    FontStyle::UiMedium, true);
                break;
            }
            case RightTab::Preview:
                impl.file_preview.render(r, view_area);
                if (const auto kind = impl.file_preview.media();
                    kind != inspector::MediaKind::None && state.preview_file) {
                    impl.media = {impl.file_preview.file().string(),
                                  {view_area.x, view_area.y + 4.f, view_area.w,
                                   view_area.h - 4.f},
                                  kind == inspector::MediaKind::Video};
                }
                break;
            case RightTab::SourceControl:
                if (!impl.git_cwd_synced) {
                    impl.source_control.set_cwd(impl.cwd);
                    impl.git_cwd_synced = true;
                    impl.git_shown = true;
                    impl.git_revision = state.files_revision;
                } else if (!impl.git_shown || impl.git_revision != state.files_revision) {
                    impl.git_shown = true;
                    impl.git_revision = state.files_revision;
                    impl.source_control.refresh();
                }
                impl.source_control.render(r, view_area);
                break;
            case RightTab::Browser: {
                constexpr float kBrowserBarH = 36.f;
                const Rect tb{view_area.x, view_area.y, view_area.w, kBrowserBarH};
                r.push_quad(tb, th.chat_surface_bg);
                r.push_quad({tb.x, tb.bottom() - 1.f, tb.w, 1.f}, th.surface_divider);

                PlatformWindow::BrowserState bstate;
                if (state.window) bstate = state.window->browser_state();
                if (!impl.browser_url_focused && !bstate.url.empty() &&
                    bstate.url != impl.browser_last_synced_url) {
                    impl.browser_url_input = bstate.url;
                    impl.browser_last_synced_url = bstate.url;
                }

                float bx = tb.x + 8.f;
                auto nav_btn = [&](IconId icon, bool enabled, Rect& out) {
                    out = {bx, tb.y + 6.f, 24.f, 24.f};
                    if (enabled && out.contains(impl.mouse)) r.push_quad(out, th.list_hover, 5.f);
                    r.draw_icon(icon, {out.x + 5.f, out.y + 5.f, 14.f, 14.f},
                                enabled ? th.text_secondary : th.text_tertiary.with_alpha(0.35f));
                    bx = out.right() + 2.f;
                };
                nav_btn(IconId::ArrowLeft, bstate.can_go_back, impl.hit_b_back);
                nav_btn(IconId::ArrowRight, bstate.can_go_forward, impl.hit_b_fwd);
                nav_btn(IconId::Refresh, true, impl.hit_b_reload);

                float rx = tb.right() - 8.f;
                impl.hit_b_ext = {rx - 24.f, tb.y + 6.f, 24.f, 24.f};
                if (impl.hit_b_ext.contains(impl.mouse)) r.push_quad(impl.hit_b_ext, th.list_hover, 5.f);
                r.draw_icon(IconId::ExternalOpen,
                            {impl.hit_b_ext.x + 5.f, impl.hit_b_ext.y + 5.f, 14.f, 14.f},
                            th.text_secondary);
                rx = impl.hit_b_ext.x - 4.f;

                impl.hit_b_snap = {rx - 26.f, tb.y + 6.f, 26.f, 24.f};
                if (impl.hit_b_snap.contains(impl.mouse)) r.push_quad(impl.hit_b_snap, th.list_hover, 5.f);
                r.draw_icon(IconId::Image,
                            {impl.hit_b_snap.x + 6.f, impl.hit_b_snap.y + 5.f, 14.f, 14.f},
                            th.text_secondary);
                rx = impl.hit_b_snap.x - 6.f;

                impl.hit_b_url = {bx + 4.f, tb.y + 5.f, std::max(40.f, rx - (bx + 4.f)), 26.f};
                r.push_quad(impl.hit_b_url,
                            impl.browser_url_focused ? th.editor_bg : th.code_block_bg,
                            metrics::RADIUS_SM, 1.f,
                            impl.browser_url_focused ? th.border_focus : th.border);
                const std::string url_disp = impl.browser_url_input + impl.browser_url_marked;
                const std::string show_url = url_disp.empty() && !impl.browser_url_focused
                                                 ? std::string(tr(state, "Enter URL\xE2\x80\xA6", "URL を入力…"))
                                                 : url_disp;
                r.push_clipped_text(show_url, impl.hit_b_url.inset(8.f, 0.f), metrics::TEXT_UI_XS,
                                    url_disp.empty() ? th.text_tertiary : th.foreground,
                                    FontStyle::Ui, true);
                if (impl.browser_url_focused && state.window) {
                    state.window->set_ime_rect(impl.hit_b_url);
                }

                impl.browser_area = {view_area.x, tb.bottom(), view_area.w,
                                     std::max(0.f, view_area.bottom() - tb.bottom())};
                if (!impl.browser_area.empty()) {
                    r.push_quad(impl.browser_area, th.code_block_bg);
                    r.push_clipped_text(tr(state, "Embedded browser viewport",
                                           "内蔵ブラウザ表示領域"),
                                        impl.browser_area.inset(16.f), metrics::TEXT_UI_SM,
                                        th.text_tertiary, FontStyle::Ui, true);
                }
                break;
            }
            case RightTab::Screen: {
                const uint64_t now_ms = unix_time_ms();
                if (now_ms - impl.screen_last_perm_check_ms > 2000) {
                    impl.screen_perms = computer::computer_permissions();
                    impl.screen_last_perm_check_ms = now_ms;
                }
                if (now_ms - impl.screen_last_disp_check_ms > 2000) {
                    impl.screen_displays = computer::ui_list_displays();
                    impl.screen_last_disp_check_ms = now_ms;
                }
                const auto snap = computer::live_screen_snapshot();
                if (impl.screen_selected_display_id == 0 && !impl.screen_displays.empty()) {
                    impl.screen_selected_display_id = impl.screen_displays.front().display_id;
                    for (const auto& d : impl.screen_displays) {
                        if (d.is_virtual) {
                            impl.screen_selected_display_id = d.display_id;
                            break;
                        }
                    }
                }
                const computer::LiveDisplayInfo* sel_disp = nullptr;
                for (const auto& d : impl.screen_displays) {
                    if (d.display_id == impl.screen_selected_display_id) {
                        sel_disp = &d;
                        break;
                    }
                }

                // Clear hits for this frame
                impl.hit_s_display = impl.hit_s_virtual = impl.hit_s_end = Rect{};
                impl.hit_s_pause = impl.hit_s_refresh = impl.hit_s_attach = Rect{};
                impl.hit_s_enable = impl.hit_s_perm_ax = impl.hit_s_perm_sc = Rect{};
                impl.hit_s_empty_virtual = impl.hit_s_empty_capture = Rect{};

                // Control bar (40px)
                constexpr float kBarH = 40.f;
                const Rect bar{view_area.x, view_area.y, view_area.w, kBarH};
                r.push_quad(bar, th.chat_surface_bg);
                r.push_quad({bar.x, bar.bottom() - 1.f, bar.w, 1.f}, th.surface_divider);

                float bx = bar.x + 10.f;
                const Color dot_col = snap.input_paused
                                          ? th.warning
                                          : (snap.frame_seq > 0 ? th.success : th.text_tertiary);
                r.push_quad({bx, bar.y + 16.f, 8.f, 8.f}, dot_col, 4.f);
                bx += 14.f;

                // Right-side compact controls packed right-to-left
                float rx = bar.right() - 8.f;
                auto bar_btn = [&](const char* lbl, float min_w, bool accent, bool warn, Rect& out) {
                    const float w = std::max(min_w, r.measure_text(lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 14.f);
                    out = {rx - w, bar.y + 8.f, w, 24.f};
                    const bool hov = out.contains(impl.mouse);
                    const Color bg = warn ? th.warning.with_alpha(0.18f)
                                          : (accent ? th.btn_primary_bg : (hov ? th.list_hover : th.btn_secondary_bg));
                    const Color bd = warn ? th.warning.with_alpha(0.55f) : th.border;
                    const Color fg = warn ? th.warning : (accent ? th.btn_primary_fg : th.foreground);
                    r.push_quad(out, bg, 6.f, accent ? 0.f : 1.f, bd);
                    const float tw = r.measure_text(lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w;
                    r.push_clipped_text(lbl, {out.x + (out.w - tw) * 0.5f, out.y, out.w, out.h},
                                        metrics::TEXT_UI_2XS, fg, FontStyle::UiMedium, true);
                    rx = out.x - 5.f;
                };
                auto icon_btn = [&](IconId ic, Rect& out) {
                    out = {rx - 24.f, bar.y + 8.f, 24.f, 24.f};
                    const bool hov = out.contains(impl.mouse);
                    r.push_quad(out, hov ? th.list_hover : th.btn_secondary_bg, 6.f, 1.f, th.border);
                    r.draw_icon(ic, out.inset(5.f), th.text_secondary);
                    rx = out.x - 5.f;
                };

                icon_btn(IconId::Image, impl.hit_s_attach);
                icon_btn(IconId::Refresh, impl.hit_s_refresh);
                bar_btn(snap.input_paused ? tr(state, "Resume", "再開") : tr(state, "Pause", "一時停止"),
                        54.f, false, snap.input_paused, impl.hit_s_pause);
                if (sel_disp && sel_disp->is_virtual) {
                    bar_btn(tr(state, "End", "終了"), 38.f, false, false, impl.hit_s_end);
                }
                bar_btn(tr(state, "+ Virtual", "+ 仮想"), 58.f, false, false, impl.hit_s_virtual);

                const float disp_w = std::max(60.f, rx - bx - 4.f);
                impl.hit_s_display = {bx, bar.y + 8.f, disp_w, 24.f};
                r.push_quad(impl.hit_s_display, th.code_block_bg, 6.f, 1.f, th.border);
                std::string disp_label = sel_disp
                    ? (sel_disp->name + " (" + std::to_string(sel_disp->width) + "×" + std::to_string(sel_disp->height) + ")")
                    : std::string(tr(state, "No display", "ディスプレイなし"));
                r.push_clipped_text(shell::ellipsize(r, disp_label, std::max(10.f, disp_w - 22.f),
                                                     metrics::TEXT_UI_2XS, FontStyle::UiMedium),
                                    {impl.hit_s_display.x + 8.f, impl.hit_s_display.y, std::max(10.f, disp_w - 22.f), 24.f},
                                    metrics::TEXT_UI_2XS, th.foreground, FontStyle::UiMedium, true);
                r.draw_icon(IconId::ChevronDown,
                            {impl.hit_s_display.right() - 15.f, impl.hit_s_display.y + 7.f, 10.f, 10.f},
                            th.text_tertiary);

                float cy = bar.bottom() + 8.f;

                // Setup / Permission banner (compact, shown only when needed)
                const bool need_enable = !state.cfg.computer_use;
                const bool need_ax = !impl.screen_perms.accessibility;
                const bool need_sc = !impl.screen_perms.screen_recording;
                if (need_enable || need_ax || need_sc) {
                    const float banner_h = 34.f;
                    const Rect banner{view_area.x + 10.f, cy, std::max(40.f, view_area.w - 20.f), banner_h};
                    r.push_quad(banner, th.warning.with_alpha(0.09f), 8.f, 1.f, th.warning.with_alpha(0.35f));
                    float brx = banner.right() - 8.f;
                    auto bbtn = [&](const char* lbl, bool primary, Rect& out) {
                        const float bw = r.measure_text(lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 14.f;
                        out = {brx - bw, banner.y + 6.f, bw, 22.f};
                        r.push_quad(out, primary ? th.btn_primary_bg : th.btn_secondary_bg, 5.f,
                                    primary ? 0.f : 1.f, th.border);
                        const float tw = r.measure_text(lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w;
                        r.push_clipped_text(lbl, {out.x + (out.w - tw) * 0.5f, out.y, out.w, out.h},
                                            metrics::TEXT_UI_2XS,
                                            primary ? th.btn_primary_fg : th.foreground,
                                            FontStyle::UiMedium, true);
                        brx = out.x - 6.f;
                    };
                    if (need_sc) bbtn(tr(state, "Screen Rec", "画面収録"), false, impl.hit_s_perm_sc);
                    if (need_ax) bbtn(tr(state, "Accessibility", "アクセシビリティ"), false, impl.hit_s_perm_ax);
                    if (need_enable) bbtn(tr(state, "Enable", "有効化"), true, impl.hit_s_enable);
                    const char* bmsg = need_enable
                        ? tr(state, "Computer use is disabled", "コンピュータ操作が無効です")
                        : tr(state, "Grant permissions:", "権限を許可:");
                    r.push_clipped_text(bmsg, {banner.x + 10.f, banner.y, std::max(20.f, brx - banner.x - 14.f), banner_h},
                                        metrics::TEXT_UI_2XS, th.warning, FontStyle::UiMedium, true);
                    cy += banner_h + 8.f;
                }

                // Bottom Agent Actions strip (124px)
                constexpr float kActionsH = 124.f;
                const float vp_h = std::max(60.f, view_area.bottom() - cy - kActionsH - 12.f);
                const Rect viewport_rc{view_area.x + 10.f, cy, std::max(60.f, view_area.w - 20.f), vp_h};
                if (!snap.jpeg_bytes.empty() && snap.frame_seq > 0) {
                    impl.screen_ov.frame_seq = snap.frame_seq;
                    impl.screen_ov.jpeg_bytes = snap.jpeg_bytes;
                    impl.screen_ov.rect = viewport_rc;
                    impl.screen_ov.has_marker = snap.has_marker;
                    impl.screen_ov.marker_nx = snap.marker_nx;
                    impl.screen_ov.marker_ny = snap.marker_ny;
                    impl.screen_ov.paused = snap.input_paused;
                    r.push_quad(viewport_rc, th.code_block_bg, 10.f, 1.f,
                                snap.input_paused ? th.warning.with_alpha(0.65f) : th.border);
                } else {
                    r.push_quad(viewport_rc, th.code_block_bg, 10.f, 1.f, th.border);
                    const float mid_x = viewport_rc.x + viewport_rc.w * 0.5f;
                    const float mid_y = viewport_rc.y + viewport_rc.h * 0.5f;
                    r.draw_icon(IconId::Eye, {mid_x - 14.f, mid_y - 42.f, 28.f, 28.f}, th.text_tertiary);
                    const char* etitle = tr(state, "No screen frame yet", "まだ画面フレームがありません");
                    const float etw = r.measure_text(etitle, metrics::TEXT_UI_SM, FontStyle::UiMedium).w;
                    r.push_text(etitle, {mid_x - etw * 0.5f, mid_y - 6.f}, metrics::TEXT_UI_SM,
                                th.foreground, FontStyle::UiMedium);
                    const std::string sub = impl.screen_last_err.empty()
                        ? std::string(tr(state, "Create a virtual display or capture a display to watch agents live",
                                         "仮想ディスプレイを作成するか画面を取得して操作をリアルタイム監視"))
                        : impl.screen_last_err;
                    r.push_clipped_text(sub, {viewport_rc.x + 16.f, mid_y + 14.f, std::max(20.f, viewport_rc.w - 32.f), 16.f},
                                        metrics::TEXT_UI_2XS,
                                        impl.screen_last_err.empty() ? th.text_tertiary : th.destructive,
                                        FontStyle::Ui, true);
                    const char* cv_lbl = tr(state, "Create Virtual Display", "仮想ディスプレイを作成");
                    const char* cap_lbl = tr(state, "Capture Display", "画面を取得");
                    const float cv_w = r.measure_text(cv_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 22.f;
                    const float cap_w = r.measure_text(cap_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 22.f;
                    const float tot_w = cv_w + 8.f + cap_w;
                    const float sx0 = mid_x - tot_w * 0.5f;
                    impl.hit_s_empty_virtual = {sx0, mid_y + 38.f, cv_w, 28.f};
                    impl.hit_s_empty_capture = {impl.hit_s_empty_virtual.right() + 8.f, mid_y + 38.f, cap_w, 28.f};
                    r.push_quad(impl.hit_s_empty_virtual, th.btn_primary_bg, 7.f);
                    const float cvtw = r.measure_text(cv_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w;
                    r.push_clipped_text(cv_lbl,
                                        {impl.hit_s_empty_virtual.x + (cv_w - cvtw) * 0.5f,
                                         impl.hit_s_empty_virtual.y, cv_w, 28.f},
                                        metrics::TEXT_UI_XS, th.btn_primary_fg, FontStyle::UiMedium, true);
                    r.push_quad(impl.hit_s_empty_capture, th.btn_secondary_bg, 7.f, 1.f, th.border);
                    const float captw = r.measure_text(cap_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w;
                    r.push_clipped_text(cap_lbl,
                                        {impl.hit_s_empty_capture.x + (cap_w - captw) * 0.5f,
                                         impl.hit_s_empty_capture.y, cap_w, 28.f},
                                        metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);
                }

                // Recent actions feed
                const Rect feed{view_area.x + 10.f, viewport_rc.bottom() + 8.f,
                                std::max(60.f, view_area.w - 20.f), kActionsH};
                r.push_quad(feed, th.card_bg, 8.f, 1.f, th.border);
                std::string fhdr = std::string(tr(state, "AGENT ACTIONS", "エージェント操作ログ"));
                if (!snap.target_app.empty()) fhdr += "  ·  " + snap.target_app;
                if (snap.input_paused) fhdr += std::string(tr(state, "  ·  PAUSED (Esc to stop)", "  ·  一時停止中"));
                r.push_clipped_text(fhdr, {feed.x + 10.f, feed.y + 6.f, feed.w - 20.f, 14.f},
                                    metrics::TEXT_UI_2XS,
                                    snap.input_paused ? th.warning : th.text_tertiary,
                                    FontStyle::UiSemiBold, true);
                float fy = feed.y + 24.f;
                if (snap.recent_actions.empty()) {
                    r.push_text(tr(state, "No computer actions recorded yet. Press Esc to pause anytime.",
                                   "まだ操作ログがありません。Esc キーでいつでも一時停止できます。"),
                                {feed.x + 10.f, fy + 6.f}, metrics::TEXT_UI_2XS, th.text_tertiary);
                } else {
                    const size_t n = snap.recent_actions.size();
                    const size_t start = n > 5 ? n - 5 : 0;
                    for (size_t i = n; i > start; --i) {
                        const auto& rec = snap.recent_actions[i - 1];
                        const Color vc = rec.is_error ? th.destructive
                                       : (rec.verdict == "verified" ? th.success
                                       : (rec.verdict == "paused" ? th.warning : th.text_secondary));
                        r.push_quad({feed.x + 10.f, fy + 6.f, 6.f, 6.f}, vc, 3.f);
                        const std::string right_txt =
                            rec.verdict + (rec.duration_ms > 0 ? " · " + std::to_string(rec.duration_ms) + "ms" : "");
                        const float rtw = r.measure_text(right_txt, metrics::TEXT_UI_2XS, FontStyle::Mono).w;
                        r.push_text(right_txt, {feed.right() - 10.f - rtw, fy + 2.f},
                                    metrics::TEXT_UI_2XS, vc, FontStyle::Mono);
                        const float sum_w = std::max(20.f, feed.w - 36.f - rtw);
                        const std::string sum = rec.summary.empty() ? rec.action : rec.summary;
                        r.push_clipped_text(shell::ellipsize(r, sum, sum_w, metrics::TEXT_UI_2XS, FontStyle::Mono),
                                            {feed.x + 22.f, fy, sum_w, 16.f},
                                            metrics::TEXT_UI_2XS, th.foreground, FontStyle::Mono, true);
                        fy += 18.f;
                    }
                }
                break;
            }
            case RightTab::Launcher: {
                struct LauncherCard {
                    RightTab tab;
                    IconId icon;
                    const char* title_en;
                    const char* title_ja;
                };
                static const LauncherCard kCards[] = {
                    {RightTab::Diff, IconId::Diff, "Review", "レビュー"},
                    {RightTab::Terminal, IconId::Terminal, "Terminal", "ターミナル"},
                    {RightTab::Browser, IconId::Window, "Browser", "ブラウザ"},
                    {RightTab::Screen, IconId::Eye, "Computer Screen", "コンピュータ画面"},
                    {RightTab::Explorer, IconId::Folder, "Files", "ファイル"},
                    {RightTab::SideChat, IconId::MessageSquare, "Side chats", "サイドチャット"},
                    {RightTab::SourceControl, IconId::GitBranch, "Source control", "ソース管理"},
                };
                constexpr size_t kN = sizeof(kCards) / sizeof(kCards[0]);
                const float row_w = std::min(300.f, std::max(140.f, view_area.w - 48.f));
                const float row_h = 42.f;
                const float gap = 10.f;
                const float total_h = static_cast<float>(kN) * row_h + static_cast<float>(kN - 1) * gap;
                const float gx = view_area.x + (view_area.w - row_w) * 0.5f;
                float gy = view_area.y + std::max(24.f, (view_area.h - total_h) * 0.5f);
                for (size_t i = 0; i < kN; ++i) {
                    const Rect card{gx, gy, row_w, row_h};
                    const bool hov = card.contains(impl.mouse);
                    const float lht = r.animate_value(0x1A01C400ull + i, hov ? 1.f : 0.f, 18.f);
                    const Color base_bg = Color::mix(th.card_bg, th.list_hover, lht);
                    const Color border = Color::mix(th.border, th.border_heavy, lht);
                    r.push_quad(card, base_bg, 10.f, 1.f, border);
                    r.draw_icon(kCards[i].icon,
                                {card.x + 14.f, card.y + (card.h - 15.f) * 0.5f, 15.f, 15.f},
                                Color::mix(th.text_secondary, th.foreground, lht));
                    r.push_clipped_text(tr(state, kCards[i].title_en, kCards[i].title_ja),
                                        {card.x + 38.f, card.y, std::max(20.f, card.w - 50.f), card.h},
                                        metrics::TEXT_UI_SM, th.foreground, FontStyle::UiMedium, true);
                    impl.launcher_hits.emplace_back(card, kCards[i].tab);
                    gy += row_h + gap;
                }
                break;
            }
        }
    }

    r.pop_clip();
}

InspectorDock::MediaView InspectorDock::media_view() const {
    return impl_->media;
}

Rect InspectorDock::browser_rect() const {
    return impl_->browser_area;
}

PlatformWindow::ScreenOverlay InspectorDock::screen_overlay() const {
    return impl_->screen_ov;
}

bool InspectorDock::handle_event(const InputEvent& ev, Rect bounds) {
    if (bounds.empty()) return false;
    auto& state = impl_->state;
    auto& impl = *impl_;
    if (ev.type == InputEvent::Type::MouseMove) impl.mouse = ev.pos;

    const bool has_sub_header = state.right_tab != RightTab::Launcher &&
                                state.right_tab != RightTab::Diff && state.right_tab != RightTab::Plan;
    Rect header = has_sub_header ? Rect{bounds.x, bounds.y, bounds.w, kSubHeaderHeight} : Rect{};
    Rect view_area = has_sub_header
                         ? Rect{bounds.x, header.bottom(), bounds.w, bounds.bottom() - header.bottom()}
                         : bounds;

    // A click outside the pane drops any preview/diff text selection or field focus.
    if (ev.type == InputEvent::Type::MouseDown && ev.button == 0 && !view_area.contains(ev.pos) &&
        !impl.hit_save.contains(ev.pos)) {
        impl.file_preview.unfocus();
        impl.diff_viewer.unfocus();
        impl.side_chat_input_focused = false;
        impl.side_chat_marked.clear();
        impl.browser_url_focused = false;
        impl.browser_url_marked.clear();
    }

    // Sub-header button interactions — consume pointer events so they don't
    // leak to the active pane below. Never swallow keyboard/IME events (their pos
    // is the mouse cursor position or {0,0}).
    const bool is_key_ev = (ev.type == InputEvent::Type::KeyDown ||
                            ev.type == InputEvent::Type::TextInput ||
                            ev.type == InputEvent::Type::ImeMarkedText ||
                            ev.type == InputEvent::Type::ImeUnmark);
    if (!is_key_ev && !header.empty() && header.contains(ev.pos)) {
        if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
            if (impl.hit_save.contains(ev.pos)) {
                (void)impl.file_preview.save();
                return true;
            }
            if (impl.hit_refresh.contains(ev.pos)) {
                impl.refresh_active_pane();
                return true;
            }
            if (impl.hit_ellipsis.contains(ev.pos)) {
                impl.open_in_finder();
                return true;
            }
            if (impl.hit_open_left.contains(ev.pos)) {
                impl.open_active_target();
                return true;
            }
            if (impl.hit_open_chevron.contains(ev.pos)) {
                impl.open_in_finder();
                return true;
            }
        }
        return true;
    }

    // Dispatch pointer/scroll events to the hovered active pane.
    if (!is_key_ev && !view_area.empty() && view_area.contains(ev.pos)) {
        switch (state.right_tab) {
            case RightTab::Explorer:
                return impl.explorer.handle_event(ev, view_area);
            case RightTab::Diff:
                return impl.diff_viewer.handle_event(ev, view_area);
            case RightTab::Terminal:
                return impl.terminal.handle_event(ev, view_area, state.window);
            case RightTab::Preview:
                return impl.file_preview.handle_event(ev, view_area);
            case RightTab::Plan:
                if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
                    for (const StatusHit& hit : impl.status_hits) {
                        if (!hit.rect.contains(ev.pos)) continue;
                        state.open_review(hit.file);
                        break;
                    }
                }
                return true;
            case RightTab::SideChat:
                if (ev.type == InputEvent::Type::Scroll) {
                    impl.side_chat_scroll = std::max(0.f, impl.side_chat_scroll - ev.delta.y);
                    return true;
                }
                if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
                    impl.side_chat_input_focused = impl.hit_side_chat_input.contains(ev.pos);
                    if (!impl.side_chat_input_focused) impl.side_chat_marked.clear();
                    if (impl.side_chat_input_focused) return true;
                    if (impl.hit_side_chat_send.contains(ev.pos) && !impl.side_chat_input.empty()) {
                        const std::string prompt = impl.side_chat_input;
                        impl.side_chat_input.clear();
                        impl.side_chat_marked.clear();
                        (void)state.send_user_prompt("/side " + prompt);
                        impl.refresh_side_chats(true);
                        return true;
                    }
                    for (const auto& [rc, op_id] : impl.side_chat_bring_hits) {
                        if (rc.contains(ev.pos)) {
                            (void)side_chat_bring_back(state, op_id);
                            return true;
                        }
                    }
                    for (const auto& [rc, quote] : impl.side_chat_copy_hits) {
                        if (rc.contains(ev.pos)) {
                            if (state.window) state.window->clipboard_set(quote);
                            state.push_toast(tr(state, "Quote copied", "引用をコピーしました"));
                            return true;
                        }
                    }
                    for (const auto& [rc, sid] : impl.side_chat_open_hits) {
                        if (rc.contains(ev.pos)) {
                            state.open_thread(sid);
                            return true;
                        }
                    }
                }
                return true;
            case RightTab::SourceControl:
                return impl.source_control.handle_event(ev, view_area);
            case RightTab::Browser:
                if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
                    impl.browser_url_focused = impl.hit_b_url.contains(ev.pos);
                    if (!impl.browser_url_focused) impl.browser_url_marked.clear();
                    if (impl.browser_url_focused) return true;
                    if (impl.hit_b_back.contains(ev.pos)) {
                        if (state.window) state.window->browser_back();
                        return true;
                    }
                    if (impl.hit_b_fwd.contains(ev.pos)) {
                        if (state.window) state.window->browser_forward();
                        return true;
                    }
                    if (impl.hit_b_reload.contains(ev.pos)) {
                        if (state.window) state.window->browser_reload();
                        return true;
                    }
                    if (impl.hit_b_snap.contains(ev.pos)) {
                        if (state.window) {
                            if (auto img = state.window->browser_screenshot()) {
                                state.pending_composer_images.push_back(std::move(*img));
                                state.push_toast(tr(state, "Attached browser screenshot",
                                                    "ブラウザのスクリーンショットを添付しました"));
                            } else {
                                state.push_toast(tr(state, "Screenshot unavailable",
                                                    "スクリーンショットを取得できません"), "", true);
                            }
                        }
                        return true;
                    }
                    if (impl.hit_b_ext.contains(ev.pos)) {
                        if (state.window && !impl.browser_url_input.empty()) {
                            state.window->open_url_external(impl.browser_url_input);
                        }
                        return true;
                    }
                    return true;
                }
                return true;
            case RightTab::Screen:
                if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
                    if (impl.hit_s_enable.contains(ev.pos)) {
                        state.cfg.computer_use = true;
                        state.save_config();
                        state.push_toast(tr(state, "Computer use enabled", "コンピュータ操作を有効化しました"));
                        return true;
                    }
                    if (impl.hit_s_perm_ax.contains(ev.pos)) {
                        computer::open_privacy_settings("accessibility");
                        impl.screen_last_perm_check_ms = 0;
                        return true;
                    }
                    if (impl.hit_s_perm_sc.contains(ev.pos)) {
                        computer::open_privacy_settings("screen_recording");
                        impl.screen_last_perm_check_ms = 0;
                        return true;
                    }
                    if (impl.hit_s_pause.contains(ev.pos)) {
                        const bool next = !computer::is_input_paused();
                        computer::set_input_paused(next);
                        state.push_toast(next ? tr(state, "Agent computer input paused", "画面操作を一時停止しました")
                                              : tr(state, "Agent computer input resumed", "画面操作を再開しました"));
                        return true;
                    }
                    if (impl.hit_s_virtual.contains(ev.pos) || impl.hit_s_empty_virtual.contains(ev.pos)) {
                        auto res = computer::ui_create_virtual_display(1280, 800);
                        if (res.ok) {
                            impl.screen_selected_display_id = res.value();
                            impl.screen_last_disp_check_ms = 0;
                            impl.trigger_screen_refresh(res.value());
                            state.push_toast(tr(state, "Virtual display created", "仮想ディスプレイを作成しました"),
                                             "display_id " + std::to_string(res.value()));
                        } else {
                            impl.screen_last_err = res.err;
                            state.push_toast(tr(state, "Virtual display failed", "仮想ディスプレイの作成に失敗"), res.err, true);
                        }
                        return true;
                    }
                    if (impl.hit_s_end.contains(ev.pos) && impl.screen_selected_display_id != 0) {
                        auto res = computer::ui_end_virtual_display(impl.screen_selected_display_id);
                        if (res.ok) {
                            impl.screen_selected_display_id = 0;
                            impl.screen_last_disp_check_ms = 0;
                            state.push_toast(tr(state, "Virtual display ended", "仮想ディスプレイを終了しました"));
                        }
                        return true;
                    }
                    if (impl.hit_s_refresh.contains(ev.pos) || impl.hit_s_empty_capture.contains(ev.pos)) {
                        impl.trigger_screen_refresh(impl.screen_selected_display_id);
                        return true;
                    }
                    if (impl.hit_s_attach.contains(ev.pos)) {
                        const auto snap = computer::live_screen_snapshot();
                        if (!snap.jpeg_bytes.empty()) {
                            ImageAttachment img;
                            img.mime_type = "image/jpeg";
                            img.data_base64 = crypto::base64_encode(
                                std::span<const uint8_t>(
                                    reinterpret_cast<const uint8_t*>(snap.jpeg_bytes.data()),
                                    snap.jpeg_bytes.size()));
                            img.name = "Screen capture";
                            state.pending_composer_images.push_back(std::move(img));
                            state.push_toast(tr(state, "Attached screen capture", "画面キャプチャを添付しました"));
                        } else {
                            state.push_toast(tr(state, "No screen frame to attach", "添付する画面フレームがありません"), "", true);
                        }
                        return true;
                    }
                    if (impl.hit_s_display.contains(ev.pos) && !impl.screen_displays.empty()) {
                        size_t cur = 0;
                        for (size_t i = 0; i < impl.screen_displays.size(); ++i) {
                            if (impl.screen_displays[i].display_id == impl.screen_selected_display_id) {
                                cur = i;
                                break;
                            }
                        }
                        const size_t next = (cur + 1) % impl.screen_displays.size();
                        impl.screen_selected_display_id = impl.screen_displays[next].display_id;
                        impl.trigger_screen_refresh(impl.screen_selected_display_id);
                        return true;
                    }
                }
                return true;
            case RightTab::Launcher:
                if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
                    for (const auto& [rc, tab] : impl.launcher_hits) {
                        if (rc.contains(ev.pos)) {
                            state.open_right_tab(tab);
                            return true;
                        }
                    }
                }
                return true;
        }
    }

    // Keyboard & IME events ONLY go to whichever inspector pane holds focus;
    // otherwise return false so ChatView receives them even if the mouse rests here.
    if (is_key_ev) {
        if (state.right_tab == RightTab::Browser && impl.browser_url_focused) {
            if (ev.type == InputEvent::Type::ImeMarkedText) {
                impl.browser_url_marked = ev.text;
                return true;
            }
            if (ev.type == InputEvent::Type::ImeUnmark) {
                impl.browser_url_input += impl.browser_url_marked;
                impl.browser_url_marked.clear();
                return true;
            }
            if (ev.type == InputEvent::Type::TextInput) {
                impl.browser_url_marked.clear();
                impl.browser_url_input += ev.text;
                return true;
            }
            if (ev.type == InputEvent::Type::KeyDown) {
                if (!impl.browser_url_marked.empty()) {
                    if (ev.key == KeyCode::Escape) impl.browser_url_marked.clear();
                    return true;
                }
                if (ev.key == KeyCode::Backspace && !impl.browser_url_input.empty()) {
                    size_t sz = impl.browser_url_input.size() - 1;
                    while (sz > 0 && (static_cast<unsigned char>(impl.browser_url_input[sz]) & 0xC0) == 0x80) --sz;
                    impl.browser_url_input.resize(sz);
                    return true;
                }
                if (ev.key == KeyCode::Enter) {
                    impl.browser_url_focused = false;
                    impl.browser_url_marked.clear();
                    if (state.window && !impl.browser_url_input.empty()) {
                        state.window->browser_navigate(impl.browser_url_input);
                    }
                    return true;
                }
                if (ev.key == KeyCode::Escape) {
                    impl.browser_url_focused = false;
                    impl.browser_url_marked.clear();
                    return true;
                }
            }
            return true;
        }
        if (state.right_tab == RightTab::SideChat && impl.side_chat_input_focused) {
            if (ev.type == InputEvent::Type::ImeMarkedText) {
                impl.side_chat_marked = ev.text;
                return true;
            }
            if (ev.type == InputEvent::Type::ImeUnmark) {
                impl.side_chat_input += impl.side_chat_marked;
                impl.side_chat_marked.clear();
                return true;
            }
            if (ev.type == InputEvent::Type::TextInput) {
                impl.side_chat_marked.clear();
                impl.side_chat_input += ev.text;
                return true;
            }
            if (ev.type == InputEvent::Type::KeyDown) {
                if (!impl.side_chat_marked.empty()) {
                    if (ev.key == KeyCode::Escape) impl.side_chat_marked.clear();
                    return true;
                }
                if (ev.key == KeyCode::Backspace && !impl.side_chat_input.empty()) {
                    size_t sz = impl.side_chat_input.size() - 1;
                    while (sz > 0 && (static_cast<unsigned char>(impl.side_chat_input[sz]) & 0xC0) == 0x80) --sz;
                    impl.side_chat_input.resize(sz);
                    return true;
                }
                if (ev.key == KeyCode::Enter) {
                    if (!impl.side_chat_input.empty()) {
                        const std::string prompt = impl.side_chat_input;
                        impl.side_chat_input.clear();
                        impl.side_chat_marked.clear();
                        (void)state.send_user_prompt("/side " + prompt);
                        impl.refresh_side_chats(true);
                    }
                    return true;
                }
                if (ev.key == KeyCode::Escape) {
                    impl.side_chat_input_focused = false;
                    impl.side_chat_marked.clear();
                    return true;
                }
            }
            return true;
        }
        if (state.right_tab == RightTab::Terminal && impl.terminal.focused()) {
            return impl.terminal.handle_event(ev, view_area, state.window);
        }
        if (state.right_tab == RightTab::Diff && impl.diff_viewer.capture_input()) {
            return impl.diff_viewer.handle_event(ev, view_area);
        }
        if (state.right_tab == RightTab::SourceControl && impl.source_control.capture_input()) {
            return impl.source_control.handle_event(ev, view_area);
        }
        if (state.right_tab == RightTab::Screen &&
            ev.type == InputEvent::Type::KeyDown && ev.key == KeyCode::Escape) {
            computer::set_input_paused(true);
            state.push_toast(tr(state, "Agent computer input paused (Esc)", "画面操作を一時停止しました (Esc)"));
            return true;
        }
        if (state.right_tab == RightTab::Preview && impl.file_preview.capture_input()) {
            return impl.file_preview.handle_event(ev, view_area);
        }
        return false;
    }

    if (state.right_tab == RightTab::Terminal && impl.terminal.focused() &&
        ev.type == InputEvent::Type::MouseUp) {
        return impl.terminal.handle_event(ev, view_area, state.window);
    }

    // Preview/diff text selection keeps capturing drags that land outside the pane.
    if (ev.type == InputEvent::Type::MouseMove || ev.type == InputEvent::Type::MouseUp) {
        if (state.right_tab == RightTab::Preview && impl.file_preview.capture_input()) {
            return impl.file_preview.handle_event(ev, view_area);
        }
        if (state.right_tab == RightTab::Diff && impl.diff_viewer.capture_input()) {
            return impl.diff_viewer.handle_event(ev, view_area);
        }
    }

    return false;
}

}  // namespace greencode::ui
