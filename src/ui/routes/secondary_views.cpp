#include "internal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

#include "greencode/core/auth.hpp"
#include "greencode/core/git.hpp"
#include "greencode/core/provider.hpp"
#include "greencode/core/task_delegation.hpp"
#include "greencode/core/workflow.hpp"
#include "greencode/core/workspace_meta.hpp"
#include "greencode/ui/app.hpp"

namespace greencode::ui {

TaskSection task_section_for_status(std::string_view status) {
    std::string normalized(status);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    std::replace(normalized.begin(), normalized.end(), '-', '_');
    if (normalized == "completed" || normalized == "complete" || normalized == "done" ||
        normalized == "cancelled" || normalized == "canceled") {
        return TaskSection::Done;
    }
    if (normalized == "needs_you" || normalized == "needs" || normalized == "review" ||
        normalized == "failed" || normalized == "stopped" || normalized == "blocked") {
        return TaskSection::NeedsYou;
    }
    if (normalized == "in_progress" || normalized == "running" ||
        normalized == "working" || normalized == "starting") {
        return TaskSection::Working;
    }
    return TaskSection::ToDo;
}

const char* task_section_label(TaskSection section) {
    switch (section) {
        case TaskSection::NeedsYou: return "Needs you";
        case TaskSection::Working: return "Working";
        case TaskSection::ToDo: return "To do";
        case TaskSection::Done: return "Done";
    }
    return "To do";
}

const char* task_section_status_value(TaskSection section) {
    switch (section) {
        case TaskSection::NeedsYou: return "needs_you";
        case TaskSection::Working: return "in_progress";
        case TaskSection::ToDo: return "pending";
        case TaskSection::Done: return "completed";
    }
    return "pending";
}

namespace {

constexpr float kHeaderHeight = 52.f;
constexpr float kOrchHeaderHeight = 64.f;
constexpr float kCardGap = 12.f;
constexpr float kCardPadding = 16.f;

struct PrRow {
    int number = 0;
    std::string title;
    std::string detail;
    std::string url;
};

// Open pull requests of the repository at `cwd`; `error` says why there are none.
std::vector<PrRow> fetch_open_prs(const std::filesystem::path& cwd, std::string& error) {
    std::vector<PrRow> out;
    auto res = git::run_command(cwd, {"gh", "pr", "list", "--limit", "30", "--json",
                                      "number,title,headRefName,author,isDraft,url"}, 20);
    if (res.exit_code != 0) {
        error = res.stderr_str.substr(0, res.stderr_str.find('\n'));
        if (error.empty()) error = "Install the GitHub CLI (gh) and run `gh auth login` to list pull requests.";
        return out;
    }
    const auto list = Json::parse(res.stdout_str);
    if (!list || !list->is_array()) {
        error = "gh returned an unreadable list";
        return out;
    }
    for (const Json& pr : list->as_array()) {
        PrRow row;
        row.number = static_cast<int>(pr.get_int("number"));
        row.title = pr.get_str("title");
        row.url = pr.get_str("url");
        row.detail = pr.get_str("headRefName");
        if (const std::string who = pr["author"].get_str("login"); !who.empty()) row.detail += "  ·  " + who;
        if (pr.get_bool("isDraft")) row.detail += "  ·  Draft";
        out.push_back(std::move(row));
    }
    return out;
}

// Non-blocking async git snapshot cache so render_*() never blocks the UI thread.
struct AsyncGitCache {
    struct Entry {
        git::GitStatus status;
        bool has_status = false;
        std::string status_error;
        std::vector<git::GitCommitInfo> log;
        uint64_t fetched_ms = 0;
        bool fetching = false;
        std::vector<PrRow> prs;  // open pull requests, from `gh`
        std::string prs_error;
        uint64_t prs_ms = 0;
    };
    std::mutex mu;
    std::map<std::string, Entry> entries;

    Entry snapshot_or_fetch(const std::filesystem::path& cwd, bool want_log, PlatformWindow* win) {
        const std::string key = cwd.string();
        const uint64_t now = unix_time_ms();
        Entry snap;
        bool launch = false;
        bool want_prs = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            auto& e = entries[key];
            snap = e;
            want_prs = want_log && (e.prs_ms == 0 || now - e.prs_ms > 60000);
            if (!e.fetching && (e.fetched_ms == 0 || now - e.fetched_ms > 5000)) {
                e.fetching = true;
                launch = true;
            }
        }
        if (launch) {
            std::thread([this, key, cwd, want_log, want_prs, win]() {
                bool want_prs_done = false;
                auto st = git::status(cwd);
                std::vector<git::GitCommitInfo> lg;
                if (want_log && st.ok && st.value().is_repo) {
                    auto l = git::log(cwd, 10);
                    if (l.ok) lg = std::move(l.value());
                }
                {
                    std::lock_guard<std::mutex> lk(mu);
                    auto& e = entries[key];
                    if (st.ok) {
                        e.status = std::move(st.value());
                        e.has_status = true;
                        e.status_error.clear();
                    } else {
                        e.status_error = st.err;
                    }
                    if (want_log) e.log = std::move(lg);
                    e.fetched_ms = unix_time_ms();
                    e.fetching = want_prs && e.status.is_repo;  // the network part follows
                    if (!e.fetching) want_prs_done = true;
                }
                if (win) win->request_redraw();
                if (want_prs_done) return;
                std::string error;
                auto prs = fetch_open_prs(cwd, error);
                {
                    std::lock_guard<std::mutex> lk(mu);
                    auto& e = entries[key];
                    e.prs = std::move(prs);
                    e.prs_error = std::move(error);
                    e.prs_ms = unix_time_ms();
                    e.fetching = false;
                }
                if (win) win->request_redraw();
            }).detach();
        }
        return snap;
    }
};

AsyncGitCache& git_cache() {
    static AsyncGitCache c;
    return c;
}

void routes_centered_text(IRenderer& r, Rect rc, std::string_view text, float size,
                          Color color, FontStyle style) {
    if (text.empty() || rc.empty()) return;
    const float tw = r.measure_text(text, size, style).w;
    if (tw <= rc.w - 4.f) {
        const float tx = rc.x + (rc.w - tw) * 0.5f;
        r.push_clipped_text(text, {tx, rc.y, rc.right() - tx, rc.h}, size, color, style, true);
    } else {
        r.push_clipped_text(text, rc.inset(4.f, 0.f), size, color, style, true);
    }
}

std::string routes_ellipsize(IRenderer& r, std::string_view text, float max_w,
                             float size, FontStyle style) {
    if (text.empty() || max_w <= 0.f) return {};
    if (r.measure_text(text, size, style).w <= max_w) return std::string(text);
    static const std::string kDots = "...";
    const float dw = r.measure_text(kDots, size, style).w;
    if (max_w <= dw + 2.f) return {};
    std::string out(text);
    while (!out.empty()) {
        size_t cut = out.size() - 1;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
        out.erase(cut);
        if (r.measure_text(out, size, style).w + dw <= max_w) break;
    }
    out += kDots;
    return out;
}

std::string format_run_relative_time(uint64_t then_ms, uint64_t now_ms);

void draw_page_header(IRenderer& r, Rect bounds, std::string_view title,
                      std::string_view subtitle, const Theme& th) {
    Rect header = {bounds.x, bounds.y, bounds.w, kHeaderHeight};
    r.push_text(title, {header.x + 24.f, header.y + 12.f},
                metrics::TEXT_UI_XL, th.foreground, FontStyle::UiBold);
    if (!subtitle.empty()) {
        r.push_text(subtitle, {header.x + 24.f, header.y + 34.f},
                    metrics::TEXT_UI_SM, th.text_tertiary);
    }
}

// ---- Inbox ---------------------------------------------------------------

void render_inbox(IRenderer& r, Rect bounds, AppState& state,
                  std::vector<std::pair<Rect, std::string>>& inbox_hits,
                  float& inbox_scroll, float& inbox_content_h) {
    auto& th = r.theme();
    draw_page_header(r, bounds, "Inbox", "Unread and recent threads", th);

    Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                    bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
    inbox_hits.clear();
    r.push_clip(content);

    const uint64_t now_ms = unix_time_ms();
    float y = content.y - inbox_scroll;
    int shown = 0;
    uint64_t newest_ts = 0;
    for (const auto& meta : state.sessions) {
        if (meta.updated > newest_ts) newest_ts = meta.updated;
    }
    for (const auto& meta : state.sessions) {
        if (shown >= 50) break;
        if (state.is_ephemeral_draft(meta.id) || meta.archived || is_run_task(meta)) continue;
        const bool empty_untitled = meta.title.empty() && meta.total_usage.input == 0 &&
                                    meta.total_usage.output == 0;
        if (empty_untitled && !meta.unread && !meta.goal.has_value()) continue;
        if (!meta.unread && !meta.goal.has_value() && shown > 5 &&
            newest_ts > 86400000ull && meta.updated < newest_ts - 86400000ull) {
            continue;
        }
        Rect row = {content.x, y, content.w, 56.f};
        if (row.bottom() >= content.y && row.y <= content.bottom()) {
            r.push_quad(row, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);

            // Unread dot.
            if (meta.unread) {
                r.push_quad({row.x + 12.f, row.y + 24.f, 8.f, 8.f}, th.accent, 4.f);
            }

            const std::string rel = format_run_relative_time(meta.updated, now_ms);
            float right = row.right() - 14.f;
            if (!rel.empty()) {
                const float rw = r.measure_text(rel, metrics::TEXT_UI_XS, FontStyle::Ui).w;
                r.push_text(rel, {right - rw, row.y + 10.f}, metrics::TEXT_UI_XS, th.text_tertiary);
                right -= rw + 10.f;
            }
            if (meta.goal.has_value()) {
                const float gw = r.measure_text("Goal", metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 12.f;
                const Rect gpill{right - gw, row.y + 8.f, gw, 18.f};
                r.push_quad(gpill, th.accent.with_alpha(0.14f), 9.f, 0.5f, th.accent.with_alpha(0.45f));
                routes_centered_text(r, gpill, "Goal", metrics::TEXT_UI_2XS, th.accent, FontStyle::UiMedium);
                right = gpill.x - 8.f;
            }

            const std::string title = meta.title.empty() ? "Untitled" : meta.title;
            const float title_w = std::max(40.f, right - (row.x + 28.f));
            r.push_clipped_text(routes_ellipsize(r, title, title_w, metrics::TEXT_UI_SM, FontStyle::UiMedium),
                                {row.x + 28.f, row.y + 8.f, title_w, 18.f}, metrics::TEXT_UI_SM,
                                th.foreground, FontStyle::UiMedium, true);
            std::string detail = meta.cwd.filename().string() + "  ·  " + meta.model;
            r.push_clipped_text(routes_ellipsize(r, detail, std::max(40.f, row.w - 42.f),
                                                 metrics::TEXT_UI_XS, FontStyle::Ui),
                                {row.x + 28.f, row.y + 28.f, std::max(40.f, row.w - 42.f), 16.f},
                                metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::Ui, true);
            const Rect hit = row.intersect(content);
            if (!hit.empty()) inbox_hits.emplace_back(hit, meta.id);
        }
        y += 56.f + 8.f;
        ++shown;
    }
    inbox_content_h = static_cast<float>(shown) * 64.f;
    const float max_scroll = std::max(0.f, inbox_content_h - content.h);
    if (inbox_scroll > max_scroll) inbox_scroll = max_scroll;

    if (shown == 0) {
        r.push_text("No recent threads yet", {content.x, content.y + 20.f},
                    metrics::TEXT_UI_SM, th.text_tertiary);
    }

    r.pop_clip();
}

// ---- Projects ------------------------------------------------------------

void render_projects(IRenderer& r, Rect bounds, AppState& state,
                     float& projects_scroll, float& projects_content_h) {
    auto& th = r.theme();
    draw_page_header(r, bounds, "Projects", "Workspace folders", th);

    Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                    bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
    r.push_clip(content);

    float card_w = (content.w - kCardGap) * 0.5f;
    float y = content.y - projects_scroll;
    float x = content.x;
    int col = 0;

    for (const auto& proj : state.projects) {
        Rect card = {x, y, card_w, 100.f};
        r.push_quad(card, th.card_bg, metrics::RADIUS_LG, 1.f, th.border);

        std::string name = proj.filename().string();
        if (name.empty()) name = proj.string();
        r.push_clipped_text(routes_ellipsize(r, name, std::max(40.f, card.w - 2.f * kCardPadding),
                                             metrics::TEXT_UI_SM, FontStyle::UiSemiBold),
                            {card.x + kCardPadding, card.y + 12.f,
                             std::max(40.f, card.w - 2.f * kCardPadding), 18.f},
                            metrics::TEXT_UI_SM, th.foreground, FontStyle::UiSemiBold, true);

        // Git info (async cached so render never blocks the UI thread).
        auto entry = git_cache().snapshot_or_fetch(proj, false, state.window);
        std::string branch = entry.has_status ? "not a repo" : "loading...";
        std::string changes;
        bool has_changes = false;
        if (entry.has_status && entry.status.is_repo) {
            branch = entry.status.branch;
            size_t n = entry.status.files.size();
            has_changes = n > 0;
            changes = has_changes ? std::to_string(n) + " changed" : "Clean";
        }
        r.draw_icon(IconId::GitBranch,
                    {card.x + kCardPadding, card.y + 36.f, 14.f, 14.f},
                    th.text_tertiary);
        r.push_clipped_text(routes_ellipsize(r, branch, std::max(40.f, card.w - 2.f * kCardPadding - 18.f),
                                             metrics::TEXT_UI_XS, FontStyle::Ui),
                            {card.x + kCardPadding + 18.f, card.y + 36.f,
                             std::max(40.f, card.w - 2.f * kCardPadding - 18.f), 14.f},
                            metrics::TEXT_UI_XS, th.text_secondary, FontStyle::Ui, true);
        if (!changes.empty()) {
            r.push_text(changes, {card.x + kCardPadding, card.y + 54.f},
                        metrics::TEXT_UI_XS, has_changes ? th.warning : th.text_tertiary);
        }

        // Open button.
        Rect open_btn = {card.x + kCardPadding, card.y + 70.f, 88.f, 22.f};
        r.push_quad(open_btn, th.btn_secondary_bg, metrics::RADIUS_SM, 1.f, th.border);
        routes_centered_text(r, open_btn, "Open Thread", metrics::TEXT_UI_XS,
                             th.foreground, FontStyle::UiMedium);

        x += card_w + kCardGap;
        if (++col >= 2) {
            col = 0;
            x = content.x;
            y += 100.f + kCardGap;
        }
    }

    // Add Folder card.
    Rect add_card = {x, y, card_w, 100.f};
    r.push_quad(add_card, Color{}, metrics::RADIUS_LG, 1.f, th.border);
    r.draw_icon(IconId::Plus,
                {add_card.x + add_card.w * 0.5f - 10.f, add_card.y + 30.f, 20.f, 20.f},
                th.text_tertiary);
    routes_centered_text(r, {add_card.x, add_card.y + 54.f, add_card.w, 18.f},
                         "Add Folder", metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::Ui);

    projects_content_h = (y + 100.f + projects_scroll) - content.y;
    const float max_scroll = std::max(0.f, projects_content_h - content.h);
    if (projects_scroll > max_scroll) projects_scroll = max_scroll;

    r.pop_clip();
}

// ---- Tasks ---------------------------------------------------------------

constexpr float kTaskRowHeight = 54.f;
constexpr float kTaskCardHeight = 112.f;
constexpr float kTaskColumnGap = 12.f;
constexpr float kTaskColumnMinWidth = 220.f;
constexpr float kTaskBoardHeaderHeight = 34.f;
constexpr uint64_t kTaskPollMs = 250;
constexpr uint64_t kTaskLinkRefreshMs = 1000;

struct TaskRow {
    TaskDelegationRef ref;
    TodoItem todo;
    std::string source_title;
    TaskSection list_section = TaskSection::ToDo;
    bool run_exists = false;
    bool run_in_flight = false;
    bool terminal_status_stale = false;
    TaskStatus run_status = TaskStatus::Pending;
    std::string run_id;
    std::string status_detail;
};

struct TaskStatusMenu {
    TaskDelegationRef ref;
    Point anchor{};
    // Identity check for the menu action: a writer that changes the row while
    // this menu is open must win over the stale rendered choice.
    std::string expected_status;
};

struct TasksUiState {
    TaskViewMode view_mode = TaskViewMode::List;
    std::vector<TaskHit> hits;
    std::optional<TaskStatusMenu> status_menu;
    Rect status_menu_rect{};
    Rect content_rect{};

    TaskDelegationBook delegation;
    std::vector<TaskRow> rows;
    bool rows_loaded = false;
    bool rows_dirty = true;
    uint64_t rows_fetched_ms = 0;
    uint64_t last_poll_ms = 0;
    uint64_t last_link_refresh_ms = 0;
    // Terminal status repair is attempted once per run after success (or a
    // concurrent status change), with retries only after a real DB error.
    std::set<std::string> terminal_status_reconciled;

    float scroll_x = 0.f;
    float scroll_y = 0.f;
    float content_height = 0.f;
    float max_scroll_x = 0.f;
    float max_scroll_y = 0.f;
};

Color task_section_color(TaskSection section, const Theme& th) {
    switch (section) {
        case TaskSection::NeedsYou: return th.warning;
        case TaskSection::Working: return th.accent;
        case TaskSection::ToDo: return th.text_secondary;
        case TaskSection::Done: return th.success;
    }
    return th.text_secondary;
}

void poll_task_delegations(AppState& state, TasksUiState& ui, bool force = false) {
    const uint64_t now = unix_time_ms();
    if (!force && ui.last_poll_ms != 0 && now - ui.last_poll_ms < kTaskPollMs) return;
    ui.last_poll_ms = now;
    auto orchestrator = state.ensure_orchestrator();
    if (!orchestrator) return;
    auto outcomes = ui.delegation.poll(orchestrator, state.db.get(), state.store.get());
    for (const auto& outcome : outcomes) {
        ui.rows_dirty = true;
        if (state.db) {
            // The core already attempted the terminal CAS. If the row is no
            // longer in_progress, record that reconciliation so a later manual
            // status choice is never repeatedly overwritten. If it is still
            // in_progress, the snapshot path retries after a transient error.
            auto todos = state.db->load_todos(outcome.ref.session_id);
            if (todos) {
                auto todo = std::find_if(todos.value().begin(), todos.value().end(),
                    [&](const TodoItem& item) { return item.id == outcome.ref.todo_id; });
                if (todo != todos.value().end() && todo->status != "in_progress") {
                    ui.terminal_status_reconciled.insert(outcome.run_id);
                }
            }
        }
        const std::string& title = outcome.run.goal.empty() ? outcome.run.name : outcome.run.goal;
        switch (outcome.run.status) {
            case TaskStatus::Completed:
                state.push_toast("Task ready for review", title + " · " + outcome.run_id);
                break;
            case TaskStatus::Failed: {
                std::string error;
                if (!outcome.run.tasks.empty()) error = outcome.run.tasks.front().error;
                state.push_toast("Task delegation failed",
                                 title + (error.empty() ? "" : " — " + error), true);
                break;
            }
            case TaskStatus::Cancelled:
                state.push_toast("Task delegation cancelled", title + " · " + outcome.run_id);
                break;
            default:
                state.push_toast("Task delegation " + std::string(task_status_to_str(outcome.run.status)),
                                 title + " · " + outcome.run_id);
                break;
        }
    }
}

TaskSection derive_task_list_section(
    AppState& state, const TaskRow& row, const OrchestrationRun* run,
    const std::map<std::string, SessionMeta>& metas, std::string& detail) {
    const TaskSection raw = task_section_for_status(row.todo.status);
    if (raw == TaskSection::Done) {
        detail = row.todo.status == "cancelled" ? "Cancelled" : "Done";
        return raw;
    }

    std::shared_ptr<ThreadRuntime> runtime;
    if (!row.todo.thread_id.empty()) {
        auto it = state.runtimes.find(row.todo.thread_id);
        if (it != state.runtimes.end()) runtime = it->second;
    }
    if (runtime && runtime->pending_permission) {
        detail = "Needs approval";
        return TaskSection::NeedsYou;
    }
    if (raw == TaskSection::NeedsYou) {
        detail = "Ready for you";
        return raw;
    }

    if (run && task_delegation_run_in_flight(*run)) {
        detail = "Working";
        return TaskSection::Working;
    }
    if (runtime && runtime->running) {
        detail = "Working";
        return TaskSection::Working;
    }
    if (run) {
        if (row.terminal_status_stale) {
            switch (run->status) {
                case TaskStatus::Completed:
                    detail = "Ready for you";
                    return TaskSection::NeedsYou;
                case TaskStatus::Failed:
                    detail = "Failed";
                    return TaskSection::NeedsYou;
                case TaskStatus::Cancelled:
                case TaskStatus::Skipped:
                    detail = "Stopped";
                    return TaskSection::NeedsYou;
                case TaskStatus::Pending:
                case TaskStatus::Running:
                    break;
            }
        }
        // Once terminal reconciliation has completed (or the user has made a
        // newer manual choice), raw TodoItem.status is authoritative again.
        detail = task_section_label(raw);
        return raw;
    }
    if (runtime && !runtime->turns.empty()) {
        detail = "Ready for you";
        return TaskSection::NeedsYou;
    }

    if (!row.todo.thread_id.empty()) {
        auto meta = metas.find(row.todo.thread_id);
        if (meta != metas.end()) {
            if (session_turn_active(row.todo.thread_id)) {
                detail = "Working";
                return TaskSection::Working;
            }
            if (meta->second.updated > meta->second.created) {
                detail = "Ready for you";
                return TaskSection::NeedsYou;
            }
            detail = "Starting";
            return TaskSection::Working;
        }
        detail = "Chat not found";
        return raw;
    }

    detail = task_section_label(raw);
    return raw;
}

const std::vector<TaskRow>& task_rows_snapshot(AppState& state, TasksUiState& ui) {
    const uint64_t now = unix_time_ms();
    if (ui.rows_loaded && !ui.rows_dirty && now - ui.rows_fetched_ms < kTaskPollMs) {
        return ui.rows;
    }
    poll_task_delegations(state, ui);
    auto orchestrator = state.ensure_orchestrator();

    // Latest run per stable todo marker. Run ids are unique per attempt; the
    // marker is what survives restart and lets a newer attempt supersede an old
    // child link only after the new SessionMeta actually exists.
    std::map<std::string, OrchestrationRun> runs;
    if (orchestrator) {
        for (const auto& run : orchestrator->list_runs()) {
            for (const auto& task : run.tasks) {
                if (task.id.rfind("delegate-", 0) != 0) continue;
                auto existing = runs.find(task.id);
                if (existing == runs.end() || run.created_at > existing->second.created_at ||
                    (run.created_at == existing->second.created_at &&
                     run.run_id > existing->second.run_id)) {
                    runs[task.id] = run;
                }
            }
        }
    }
    std::map<std::string, SessionMeta> metas;
    for (const auto& meta : state.sessions) metas[meta.id] = meta;
    if (state.store) {
        auto stored = state.store->list_metas(true);
        if (stored) {
            for (const auto& meta : stored.value()) metas[meta.id] = meta;
        }
    }

    const bool repair_links = ui.rows_dirty || ui.last_link_refresh_ms == 0 ||
                              now - ui.last_link_refresh_ms >= kTaskLinkRefreshMs;
    ui.rows.clear();
    if (state.db) {
        for (const auto& source : state.sessions) {
            auto todos = state.db->load_todos(source.id);
            if (!todos) continue;
            for (const auto& todo : todos.value()) {
                TaskRow row;
                row.ref = TaskDelegationRef{source.id, todo.id};
                row.todo = todo;
                row.source_title = source.title.empty() ? source.id : source.title;
                const std::string marker = task_delegation_marker(row.ref);
                auto run_it = runs.find(marker);
                const OrchestrationRun* run = nullptr;
                if (run_it != runs.end()) {
                    run = &run_it->second;
                    row.run_exists = true;
                    row.run_status = run->status;
                    row.run_id = run->run_id;
                }

                if (repair_links && row.run_exists && state.store && orchestrator) {
                    auto linked = reconcile_task_delegation_link(
                        *state.db, *state.store, *orchestrator, row.ref);
                    if (linked && linked.value().has_value()) {
                        row.todo.thread_id = *linked.value();
                    }
                }
                if (run && !task_delegation_run_in_flight(*run) &&
                    (row.todo.status == "in_progress" || row.todo.status == "pending") &&
                    state.db) {
                    const std::string& key = row.run_id;
                    if (ui.terminal_status_reconciled.find(key) ==
                        ui.terminal_status_reconciled.end()) {
                        // Repairs a restart/crash window where the run settled
                        // before the UI drained it. Once attempted successfully
                        // (or superseded by another writer), later manual status
                        // choices are left alone. Until then, derivation uses the
                        // terminal run as a fallback if this DB write fails.
                        row.terminal_status_stale = true;
                        const std::string expected = row.todo.status;
                        auto reconciled = state.db->update_todo_status(
                            row.ref.session_id, row.ref.todo_id, "needs_you",
                            std::string_view(expected));
                        if (reconciled) {
                            ui.terminal_status_reconciled.insert(key);
                            row.terminal_status_stale = false;
                            if (reconciled.value()) row.todo.status = "needs_you";
                        }
                    }
                }
                row.run_in_flight = ui.delegation.in_flight(row.ref) ||
                                    (run && task_delegation_run_in_flight(*run));
                row.list_section = derive_task_list_section(state, row, run, metas,
                                                             row.status_detail);
                ui.rows.push_back(std::move(row));
            }
        }
    }
    ui.rows_loaded = true;
    ui.rows_dirty = false;
    ui.rows_fetched_ms = now;
    if (repair_links) ui.last_link_refresh_ms = now;
    return ui.rows;
}

std::string task_list_summary(const std::vector<TaskRow>& rows) {
    if (rows.empty()) return "Cross-session todo checklist · delegate work to an agent";
    size_t needs = 0;
    size_t working = 0;
    size_t todo = 0;
    for (const auto& row : rows) {
        switch (row.list_section) {
            case TaskSection::NeedsYou: ++needs; break;
            case TaskSection::Working: ++working; break;
            case TaskSection::ToDo: ++todo; break;
            case TaskSection::Done: break;
        }
    }
    std::string summary;
    auto append = [&](const std::string& part) {
        if (!summary.empty()) summary += " · ";
        summary += part;
    };
    if (needs) append(std::to_string(needs) + (needs == 1 ? " needs you" : " need you"));
    if (working) append(std::to_string(working) + " working");
    if (todo) append(std::to_string(todo) + " to do");
    return summary.empty() ? "All tasks done" : summary;
}

void render_tasks_header(IRenderer& r, Rect bounds, TasksUiState& ui) {
    auto& th = r.theme();
    constexpr float button_h = 26.f;
    constexpr float list_w = 54.f;
    constexpr float board_w = 64.f;
    constexpr float gap = 4.f;
    Rect board_button = {bounds.right() - 24.f - board_w, bounds.y + 13.f, board_w, button_h};
    Rect list_button = {board_button.x - gap - list_w, bounds.y + 13.f, list_w, button_h};
    const float text_x = bounds.x + 24.f;
    const float text_w = std::max(0.f, list_button.x - text_x - 16.f);
    r.push_clipped_text("Tasks", {text_x, bounds.y + 8.f, text_w, 24.f},
                        metrics::TEXT_UI_XL, th.foreground, FontStyle::UiBold, false);
    r.push_clipped_text(task_list_summary(ui.rows),
                        {text_x, bounds.y + 34.f, text_w, 14.f},
                        metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui, false);

    auto draw_toggle = [&](Rect rect, const char* label, TaskViewMode mode) {
        const bool selected = ui.view_mode == mode;
        r.push_quad(rect, selected ? th.btn_primary_bg : th.card_bg, metrics::RADIUS_MD,
                    selected ? 0.f : 1.f, th.border);
        routes_centered_text(r, rect, label, metrics::TEXT_UI_XS,
                             selected ? th.btn_primary_fg : th.text_secondary,
                             FontStyle::UiMedium);
        ui.hits.push_back({TaskHit::Kind::ToggleView, rect, "", "",
                           mode == TaskViewMode::Board ? "board" : "list"});
    };
    draw_toggle(list_button, "List", TaskViewMode::List);
    draw_toggle(board_button, "Board", TaskViewMode::Board);
}

void render_tasks(IRenderer& r, Rect bounds, AppState& state, TasksUiState& ui);

bool task_can_delegate(const TaskRow& row) {
    if (row.run_in_flight || task_section_for_status(row.todo.status) == TaskSection::Done) {
        return false;
    }
    // An unlinked todo, or a terminal previous attempt, may be delegated. A
    // manually linked thread with no delegation run is left alone.
    return row.todo.thread_id.empty() || row.run_exists;
}

// Draws right-aligned row/card actions and returns the left edge available to
// the title. Action hits are registered after the body hit so reverse hit
// testing always gives the button priority.
float draw_task_actions(IRenderer& r, const TaskRow& row, Rect bounds,
                        float action_y, TasksUiState& ui) {
    auto& th = r.theme();
    float right = bounds.right() - 10.f;
    if (!row.todo.thread_id.empty()) {
        Rect open_button = {right - 50.f, action_y, 50.f, 24.f};
        r.push_quad(open_button, th.btn_secondary_bg, metrics::RADIUS_SM, 1.f, th.border);
        routes_centered_text(r, open_button, "Open", metrics::TEXT_UI_XS, th.foreground,
                             FontStyle::UiMedium);
        ui.hits.push_back({TaskHit::Kind::OpenThread, open_button,
                           row.ref.session_id, row.ref.todo_id, row.todo.thread_id});
        right = open_button.x - 8.f;
    }
    if (task_can_delegate(row)) {
        Rect delegate_button = {right - 76.f, action_y, 76.f, 24.f};
        r.push_quad(delegate_button, th.btn_primary_bg, metrics::RADIUS_SM);
        routes_centered_text(r, delegate_button, "Delegate", metrics::TEXT_UI_XS,
                             th.btn_primary_fg, FontStyle::UiMedium);
        ui.hits.push_back({TaskHit::Kind::Delegate, delegate_button,
                           row.ref.session_id, row.ref.todo_id, ""});
        right = delegate_button.x - 8.f;
    } else if (row.run_exists || row.run_in_flight) {
        Rect status = {right - 76.f, action_y, 76.f, 24.f};
        r.push_quad(status, th.btn_secondary_bg.with_alpha(0.45f), metrics::RADIUS_SM,
                    1.f, th.border.with_alpha(0.5f));
        routes_centered_text(r, status, row.run_in_flight ? "Working…" : "Delegated",
                             metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::UiMedium);
        right = status.x - 8.f;
    }
    return right;
}

void render_task_row(IRenderer& r, const TaskRow& row, Rect rect, TasksUiState& ui) {
    auto& th = r.theme();
    const TaskSection raw_section = task_section_for_status(row.todo.status);
    const bool done = raw_section == TaskSection::Done;
    const Color section_color = task_section_color(row.list_section, th);
    r.push_quad(rect, done ? th.card_bg.with_alpha(0.55f) : th.card_bg,
                metrics::RADIUS_MD, 1.f, th.border.with_alpha(0.75f));
    ui.hits.push_back({TaskHit::Kind::OpenStatusMenu, rect,
                       row.ref.session_id, row.ref.todo_id, ""});

    Rect glyph = {rect.x + 12.f, rect.y + 19.f, 16.f, 16.f};
    r.push_quad(glyph, done ? th.success.with_alpha(0.2f) : Color{},
                metrics::RADIUS_SM, 1.5f, done ? th.success : section_color);
    if (done) {
        r.draw_icon(IconId::Check, {glyph.x + 2.f, glyph.y + 2.f, 12.f, 12.f}, th.success);
    }

    const float action_y = rect.y + (rect.h - 24.f) * 0.5f;
    const float actions_left = draw_task_actions(r, row, rect, action_y, ui);
    const float text_x = rect.x + 38.f;
    const float text_w = std::max(0.f, actions_left - text_x);
    if (text_w > 4.f) {
        r.push_clipped_text(row.todo.content.empty() ? "Untitled task" : row.todo.content,
                            {text_x, rect.y + 6.f, text_w, 20.f}, metrics::TEXT_UI_SM,
                            done ? th.text_tertiary : th.foreground,
                            FontStyle::UiMedium, false);
        std::string detail = row.source_title + " · " + row.status_detail +
                             " · " + row.todo.priority;
        r.push_clipped_text(detail, {text_x, rect.y + 30.f, text_w, 15.f},
                            metrics::TEXT_UI_2XS,
                            row.list_section == TaskSection::NeedsYou ? th.warning : th.text_tertiary,
                            FontStyle::Ui, false);
    }
}

void render_task_card(IRenderer& r, const TaskRow& row, Rect rect, TasksUiState& ui) {
    auto& th = r.theme();
    const TaskSection raw_section = task_section_for_status(row.todo.status);
    const bool done = raw_section == TaskSection::Done;
    const Color section_color = task_section_color(raw_section, th);
    r.push_quad(rect, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
    r.push_quad({rect.x, rect.y, 3.f, rect.h}, section_color, 1.5f);
    ui.hits.push_back({TaskHit::Kind::OpenStatusMenu, rect,
                       row.ref.session_id, row.ref.todo_id, ""});

    const float text_x = rect.x + 12.f;
    const float text_w = std::max(0.f, rect.w - 24.f);
    r.push_clipped_text(row.todo.content.empty() ? "Untitled task" : row.todo.content,
                        {text_x, rect.y + 9.f, text_w, 20.f}, metrics::TEXT_UI_SM,
                        done ? th.text_tertiary : th.foreground, FontStyle::UiMedium, false);
    r.push_clipped_text(row.source_title, {text_x, rect.y + 33.f, text_w, 15.f},
                        metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Ui, false);
    r.push_clipped_text(row.status_detail + " · " + row.todo.priority,
                        {text_x, rect.y + 52.f, text_w, 15.f}, metrics::TEXT_UI_2XS,
                        raw_section == TaskSection::NeedsYou ? th.warning : section_color,
                        FontStyle::Ui, false);
    draw_task_actions(r, row, rect, rect.bottom() - 34.f, ui);
}

void render_task_list(IRenderer& r, Rect content, const std::vector<TaskRow>& rows,
                      TasksUiState& ui) {
    auto& th = r.theme();
    ui.scroll_y = std::clamp(ui.scroll_y, 0.f, ui.max_scroll_y);
    std::array<std::vector<const TaskRow*>, 4> sections;
    for (const auto& row : rows) {
        sections[static_cast<size_t>(row.list_section)].push_back(&row);
    }
    constexpr std::array<TaskSection, 4> order = {
        TaskSection::NeedsYou, TaskSection::Working, TaskSection::ToDo, TaskSection::Done};
    float y = content.y - ui.scroll_y;
    for (TaskSection section : order) {
        const auto& section_rows = sections[static_cast<size_t>(section)];
        if (section_rows.empty()) continue;
        r.push_clipped_text(task_section_label(section),
                            {content.x, y, 140.f, 18.f}, metrics::TEXT_UI_XS,
                            task_section_color(section, th), FontStyle::UiSemiBold, false);
        r.push_text(std::to_string(section_rows.size()), {content.x + 146.f, y + 1.f},
                    metrics::TEXT_UI_2XS, th.text_tertiary);
        y += 24.f;
        for (const TaskRow* row : section_rows) {
            render_task_row(r, *row, {content.x, y, content.w, kTaskRowHeight}, ui);
            y += kTaskRowHeight + 4.f;
        }
        y += 10.f;
    }
    if (rows.empty()) {
        r.push_text("No tasks yet — todos appear here as agents work",
                    {content.x, content.y + 20.f}, metrics::TEXT_UI_SM, th.text_tertiary);
        ui.content_height = content.h;
    } else {
        ui.content_height = std::max(0.f, y + ui.scroll_y - content.y);
    }
    ui.max_scroll_y = std::max(0.f, ui.content_height - content.h);
    ui.max_scroll_x = 0.f;
}

void render_task_board(IRenderer& r, Rect content, const std::vector<TaskRow>& rows,
                       TasksUiState& ui) {
    auto& th = r.theme();
    const float column_w = std::max(
        kTaskColumnMinWidth, (content.w - 3.f * kTaskColumnGap) / 4.f);
    const float board_w = 4.f * column_w + 3.f * kTaskColumnGap;
    ui.max_scroll_x = std::max(0.f, board_w - content.w);
    ui.scroll_x = std::clamp(ui.scroll_x, 0.f, ui.max_scroll_x);
    ui.scroll_y = std::clamp(ui.scroll_y, 0.f, ui.max_scroll_y);
    constexpr std::array<TaskSection, 4> order = {
        TaskSection::NeedsYou, TaskSection::Working, TaskSection::ToDo, TaskSection::Done};

    float max_y = content.y;
    for (size_t i = 0; i < order.size(); ++i) {
        const TaskSection section = order[i];
        const float x = content.x + static_cast<float>(i) * (column_w + kTaskColumnGap) -
                        ui.scroll_x;
        r.push_quad({x, content.y, column_w, content.h},
                    th.card_bg.with_alpha(0.38f), metrics::RADIUS_MD,
                    1.f, th.border.with_alpha(0.55f));

        size_t count = 0;
        for (const auto& row : rows) {
            if (task_section_for_status(row.todo.status) == section) ++count;
        }

        // Cards scroll only below the sticky header band. The clip is also
        // mirrored in handle_tasks_event so an offscreen card cannot receive a
        // click through the header.
        Rect cards_clip = {x, content.y + kTaskBoardHeaderHeight, column_w,
                           std::max(0.f, content.h - kTaskBoardHeaderHeight)};
        r.push_clip(cards_clip);
        float y = content.y + kTaskBoardHeaderHeight + 6.f - ui.scroll_y;
        bool any = false;
        for (const auto& row : rows) {
            // Board columns deliberately follow raw TodoItem.status. Linked
            // thread/run state refines the list section and status detail.
            if (task_section_for_status(row.todo.status) != section) continue;
            any = true;
            render_task_card(r, row, {x + 8.f, y, column_w - 16.f, kTaskCardHeight}, ui);
            y += kTaskCardHeight + 10.f;
        }
        if (!any) {
            r.push_text("No tasks", {x + 12.f, y + 4.f},
                        metrics::TEXT_UI_XS, th.text_tertiary);
            y += 28.f;
        }
        r.pop_clip();

        // Redraw an opaque header after the cards so it remains sticky and
        // visually above anything scrolled underneath it.
        r.push_quad({x, content.y, column_w, kTaskBoardHeaderHeight}, th.card_bg,
                    metrics::RADIUS_MD, 1.f, th.border.with_alpha(0.75f));
        r.push_clipped_text(task_section_label(section),
                            {x + 10.f, content.y + 10.f, column_w - 52.f, 18.f},
                            metrics::TEXT_UI_XS, task_section_color(section, th),
                            FontStyle::UiSemiBold, false);
        r.push_clipped_text(std::to_string(count),
                            {x + column_w - 34.f, content.y + 10.f, 24.f, 18.f},
                            metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::UiMedium, false);
        max_y = std::max(max_y, y);
    }
    ui.content_height = std::max(0.f, max_y + ui.scroll_y - content.y + 8.f);
    ui.max_scroll_y = std::max(0.f, ui.content_height - content.h);

    if (ui.max_scroll_x > 0.f && content.h > 10.f) {
        const float track_y = content.bottom() - 5.f;
        r.push_quad({content.x, track_y, content.w, 3.f},
                    th.border.with_alpha(0.45f), 1.5f);
        const float thumb_w = std::max(24.f, content.w * content.w / board_w);
        const float thumb_x = content.x + (content.w - thumb_w) *
                                           (ui.scroll_x / ui.max_scroll_x);
        r.push_quad({thumb_x, track_y, thumb_w, 3.f}, th.text_tertiary, 1.5f);
    }
}

void render_task_status_menu(IRenderer& r, Rect bounds, const std::vector<TaskRow>& rows,
                             TasksUiState& ui) {
    if (!ui.status_menu) return;
    const auto& ref = ui.status_menu->ref;
    auto row_it = std::find_if(rows.begin(), rows.end(), [&](const TaskRow& row) {
        return row.ref == ref;
    });
    if (row_it == rows.end()) {
        ui.status_menu.reset();
        ui.status_menu_rect = {};
        return;
    }

    auto& th = r.theme();
    constexpr float row_h = 30.f;
    constexpr float header_h = 28.f;
    constexpr size_t option_count = 5;
    const float menu_w = std::min(180.f, std::max(120.f, bounds.w - 16.f));
    const float menu_h = header_h + static_cast<float>(option_count) * row_h + 8.f;
    const float min_x = bounds.x + 8.f;
    const float min_y = bounds.y + 8.f;
    const float max_x = std::max(min_x, bounds.right() - menu_w - 8.f);
    const float max_y = std::max(min_y, bounds.bottom() - menu_h - 8.f);
    Rect menu = {std::clamp(ui.status_menu->anchor.x, min_x, max_x),
                 std::clamp(ui.status_menu->anchor.y, min_y, max_y), menu_w, menu_h};
    ui.status_menu_rect = menu;
    r.push_clip(bounds);
    r.push_popover(menu, metrics::RADIUS_LG, 12.f);
    r.push_clipped_text("Move task", {menu.x + 12.f, menu.y + 6.f, menu.w - 24.f, 16.f},
                        metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::UiSemiBold, false);

    constexpr std::array<std::pair<const char*, const char*>, option_count> options = {{
        {"Needs you", "needs_you"},
        {"Working", "in_progress"},
        {"To do", "pending"},
        {"Done", "completed"},
        {"Cancelled", "cancelled"},
    }};
    for (size_t i = 0; i < options.size(); ++i) {
        Rect option = {menu.x + 6.f, menu.y + header_h + static_cast<float>(i) * row_h,
                       menu.w - 12.f, row_h - 2.f};
        const bool current = row_it->todo.status == options[i].second;
        if (current) r.push_quad(option, th.list_active, metrics::RADIUS_SM);
        r.push_clipped_text(options[i].first,
                            {option.x + 8.f, option.y, option.w - 28.f, option.h},
                            metrics::TEXT_UI_XS, th.foreground,
                            current ? FontStyle::UiSemiBold : FontStyle::Ui, true);
        if (current) {
            r.draw_icon(IconId::Check,
                        {option.right() - 20.f, option.y + 7.f, 12.f, 12.f}, th.accent);
        }
        ui.hits.push_back({TaskHit::Kind::SetStatus, option,
                           ref.session_id, ref.todo_id, options[i].second});
    }
    r.pop_clip();
}

void render_tasks(IRenderer& r, Rect bounds, AppState& state, TasksUiState& ui) {
    const auto& rows = task_rows_snapshot(state, ui);
    ui.hits.clear();
    ui.content_rect = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                       std::max(0.f, bounds.w - 48.f),
                       std::max(0.f, bounds.h - kHeaderHeight - 24.f)};
    render_tasks_header(r, bounds, ui);
    if (!ui.content_rect.empty()) {
        r.push_clip(ui.content_rect);
        if (ui.view_mode == TaskViewMode::Board) {
            render_task_board(r, ui.content_rect, rows, ui);
        } else {
            render_task_list(r, ui.content_rect, rows, ui);
        }
        r.pop_clip();
    } else {
        ui.max_scroll_x = 0.f;
        ui.max_scroll_y = 0.f;
    }
    render_task_status_menu(r, bounds, rows, ui);
}

bool load_task_todo(AppState& state, const TaskDelegationRef& ref, TodoItem& out) {
    if (!state.db) return false;
    auto todos = state.db->load_todos(ref.session_id);
    if (!todos) return false;
    auto it = std::find_if(todos.value().begin(), todos.value().end(), [&](const TodoItem& item) {
        return item.id == ref.todo_id;
    });
    if (it == todos.value().end()) return false;
    out = *it;
    return true;
}

bool dispatch_task_delegation(AppState& state, TasksUiState& ui,
                              const TaskDelegationRef& ref) {
    TodoItem todo;
    if (!load_task_todo(state, ref, todo)) {
        state.push_toast("Task changed", "Reload the Tasks route and try again", true);
        ui.rows_dirty = true;
        return false;
    }
    if (task_section_for_status(todo.status) == TaskSection::Done) {
        state.push_toast("Reopen the task before delegating", todo.content, true);
        return false;
    }
    auto orchestrator = state.ensure_orchestrator();
    if (!orchestrator) {
        state.push_toast("Delegation unavailable", "Orchestrator could not be created", true);
        return false;
    }
    auto existing = find_task_delegation_run(*orchestrator, ref);
    if (existing && task_delegation_run_in_flight(*existing)) {
        state.push_toast("Delegation already in flight", existing->run_id);
        ui.rows_dirty = true;
        return false;
    }
    if (!todo.thread_id.empty() && !existing) {
        state.push_toast("Task already linked", todo.thread_id);
        return false;
    }

    SessionMeta source;
    bool have_source = false;
    for (const auto& meta : state.sessions) {
        if (meta.id == ref.session_id) {
            source = meta;
            have_source = true;
            break;
        }
    }
    if (!have_source && state.store) {
        auto loaded = state.store->load_meta(ref.session_id);
        if (loaded) {
            source = std::move(loaded).value();
            have_source = true;
        }
    }
    std::filesystem::path cwd = have_source ? source.cwd : std::filesystem::path{};
    if (cwd.empty()) cwd = state.active_cwd;
    if (cwd.empty() && !state.projects.empty()) cwd = state.projects.front();
    if (cwd.empty()) {
        state.push_toast("Choose a workspace before delegating", todo.content, true);
        return false;
    }

    TaskDelegationRequest request;
    request.ref = ref;
    request.todo = todo;
    request.cwd = std::move(cwd);
    request.model = !state.cfg.thread_model().empty()
        ? state.cfg.thread_model()
        : (have_source ? source.model : std::string{});
    request.backend = "native";  // an agent spec in `model` is routed to its agent
    request.mode = state.cfg.mode;
    request.isolation = IsolationMode::SharedCwd;

    // Mark the raw status first so both board and list move to Working even
    // before the child SessionMeta appears. CAS avoids overwriting a newer edit.
    const std::string previous_status = todo.status;
    auto marked = state.db->update_todo_status(
        ref.session_id, ref.todo_id, "in_progress", std::string_view(previous_status));
    if (!marked || !marked.value()) {
        state.push_toast("Task changed", "Reload the Tasks route and try again", true);
        ui.rows_dirty = true;
        return false;
    }

    auto started = ui.delegation.start(request, orchestrator);
    if (!started) {
        (void)state.db->update_todo_status(
            ref.session_id, ref.todo_id, previous_status, std::string_view("in_progress"));
        state.push_toast("Delegation failed", started.err, true);
        ui.rows_dirty = true;
        return false;
    }
    ui.rows_dirty = true;
    state.push_toast("Task delegated", todo.content + " · " + started.value());
    return true;
}

bool handle_tasks_event(const InputEvent& ev, Rect bounds, AppState& state, TasksUiState& ui) {
    if (ev.type == InputEvent::Type::KeyDown && ev.key == KeyCode::Escape && ui.status_menu) {
        ui.status_menu.reset();
        ui.status_menu_rect = {};
        return true;
    }
    if (ev.type == InputEvent::Type::Scroll) {
        if (!ui.content_rect.contains(ev.pos)) return false;
        ui.status_menu.reset();
        ui.status_menu_rect = {};
        if (ui.view_mode == TaskViewMode::Board) {
            float horizontal = ev.delta.x;
            if (std::fabs(horizontal) < 0.01f && ev.mods.shift) horizontal = ev.delta.y;
            if (std::fabs(horizontal) >= 0.01f) {
                ui.scroll_x = std::clamp(ui.scroll_x - horizontal, 0.f, ui.max_scroll_x);
                return true;
            }
        }
        ui.scroll_y = std::clamp(ui.scroll_y - ev.delta.y, 0.f, ui.max_scroll_y);
        return true;
    }
    if (ev.type != InputEvent::Type::MouseDown || ev.button != 0 || !bounds.contains(ev.pos)) {
        return false;
    }

    if (ui.status_menu) {
        if (ui.status_menu_rect.contains(ev.pos)) {
            for (auto it = ui.hits.rbegin(); it != ui.hits.rend(); ++it) {
                if (it->kind != TaskHit::Kind::SetStatus || !it->rect.contains(ev.pos)) continue;
                const TaskDelegationRef ref{it->session_id, it->todo_id};
                TodoItem current;
                bool updated = false;
                if (load_task_todo(state, ref, current) && state.db) {
                    // CAS against the status captured when the menu opened,
                    // not a fresh read at click time. An edit made while the
                    // menu was open therefore wins over this stale action.
                    const std::string& expected_status = ui.status_menu->expected_status;
                    auto result = state.db->update_todo_status(
                        ref.session_id, ref.todo_id, it->value,
                        std::string_view(expected_status));
                    updated = result && result.value();
                }
                if (updated) {
                    ui.rows_dirty = true;
                    const std::string label = it->value == "cancelled"
                        ? "Cancelled"
                        : task_section_label(task_section_for_status(it->value));
                    state.push_toast("Task moved", current.content + " → " + label);
                } else {
                    ui.rows_dirty = true;
                    state.push_toast("Task changed", "Reload the Tasks route and try again", true);
                }
                ui.status_menu.reset();
                ui.status_menu_rect = {};
                return true;
            }
            return true;  // menu header/padding consumes the click
        }
        // Clicking away dismisses without activating the row underneath.
        ui.status_menu.reset();
        ui.status_menu_rect = {};
        return true;
    }

    for (auto it = ui.hits.rbegin(); it != ui.hits.rend(); ++it) {
        if (!it->rect.contains(ev.pos)) continue;
        if (it->kind == TaskHit::Kind::ToggleView) {
            const TaskViewMode next = it->value == "board"
                ? TaskViewMode::Board
                : TaskViewMode::List;
            if (next != ui.view_mode) {
                ui.view_mode = next;
                ui.scroll_x = 0.f;
                ui.scroll_y = 0.f;
                ui.max_scroll_x = 0.f;
                ui.max_scroll_y = 0.f;
                ui.content_height = 0.f;
            }
            ui.status_menu.reset();
            ui.status_menu_rect = {};
            return true;
        }
        if (it->kind == TaskHit::Kind::SetStatus) continue;
        if (!ui.content_rect.contains(ev.pos)) continue;
        if (ui.view_mode == TaskViewMode::Board &&
            ev.pos.y < ui.content_rect.y + kTaskBoardHeaderHeight) {
            continue;  // sticky board header: no scrolled-card hits through it
        }

        const TaskDelegationRef ref{it->session_id, it->todo_id};
        switch (it->kind) {
            case TaskHit::Kind::OpenStatusMenu: {
                TodoItem current;
                if (!load_task_todo(state, ref, current)) {
                    ui.rows_dirty = true;
                    return true;
                }
                ui.status_menu = TaskStatusMenu{ref, ev.pos, current.status};
                ui.status_menu_rect = {};
                return true;
            }
            case TaskHit::Kind::Delegate:
                (void)dispatch_task_delegation(state, ui, ref);
                return true;
            case TaskHit::Kind::OpenThread: {
                TodoItem current;
                if (!load_task_todo(state, ref, current) || current.thread_id != it->value) {
                    ui.rows_dirty = true;
                    return true;
                }
                bool known = false;
                for (const auto& meta : state.sessions) {
                    if (meta.id == current.thread_id) {
                        known = true;
                        break;
                    }
                }
                if (state.store) {
                    auto meta = state.store->load_meta(current.thread_id);
                    known = known || meta.ok;
                }
                if (!known) {
                    state.push_toast("Linked thread is unavailable", current.thread_id, true);
                    return true;
                }
                bool listed = false;
                for (const auto& meta : state.sessions) {
                    if (meta.id == current.thread_id) {
                        listed = true;
                        break;
                    }
                }
                if (!listed) state.reload_sessions();
                state.open_thread(current.thread_id);
                return true;
            }
            case TaskHit::Kind::ToggleView:
            case TaskHit::Kind::SetStatus:
                break;
        }
    }
    return false;
}

// ---- Workflows & Orchestration Board -------------------------------------

// ---------------------------------------------------------------------------
// Workflow file runs (board "Run" buttons)
//
// Same frozen-header constraint as the shell's ApprovalBook: the state lives
// in a file-local registry keyed by AppState*. execute_workflow_persisted()
// runs SYNCHRONOUSLY and can call providers, so a Run click dispatches a
// DETACHED worker thread (never the UI thread); the worker posts its outcome
// to the book and the UI thread drains it into toasts from
// RoutesView::render(). Detached workers hold a shared_ptr to the book, so
// teardown only has to flag `destroyed` (~RoutesView; main.cpp destroys the
// RoutesView before the PlatformWindow) — a worker then never touches the
// window afterwards, and the book dies with the last worker.
// ---------------------------------------------------------------------------

struct WorkflowRunOutcome {
    std::string file_path;      // workflow file that was run
    std::string workflow_name;  // "" when the file could not be parsed
    bool ok = false;            // the run record itself was persisted
    std::string run_id;
    std::string status;         // workflow_run_status_to_str (when ok)
    std::string error;          // call failure, or the record error
};

struct WorkflowRunBook {
    std::mutex mu;
    std::set<std::string> in_flight;             // file paths with a worker out
    std::vector<WorkflowRunOutcome> completed;   // drained on the UI thread
    // Throttled cache of list_workflow_runs() so render never hits disk every
    // frame; `runs_dirty` forces a refresh after a worker lands an outcome.
    std::vector<WorkflowRunRecord> runs_cache;
    uint64_t runs_fetched_ms = 0;
    bool runs_loaded = false;
    bool runs_dirty = false;
    std::atomic<bool> destroyed{false};
};

constexpr uint64_t kWorkflowRunsRefreshMs = 2000;

std::mutex g_wfrun_mu;
std::map<const AppState*, std::shared_ptr<WorkflowRunBook>> g_wfrun_books;

std::shared_ptr<WorkflowRunBook> workflow_run_book(const AppState* st) {
    std::lock_guard<std::mutex> lk(g_wfrun_mu);
    auto& p = g_wfrun_books[st];
    if (!p) p = std::make_shared<WorkflowRunBook>();
    return p;
}

std::shared_ptr<WorkflowRunBook> find_workflow_run_book(const AppState* st) {
    std::lock_guard<std::mutex> lk(g_wfrun_mu);
    auto it = g_wfrun_books.find(st);
    return it != g_wfrun_books.end() ? it->second : nullptr;
}

bool workflow_run_in_flight(const AppState& st, const std::string& file_key) {
    auto book = find_workflow_run_book(&st);
    if (!book) return false;
    std::lock_guard<std::mutex> lk(book->mu);
    return book->in_flight.count(file_key) > 0;
}

// Worker entry: loads the workflow file and runs it through
// execute_workflow_persisted (synchronous, provider-calling — hence the
// detached thread). The outcome is posted to the book and toasted by the UI
// thread in drain_workflow_run_outcomes.
void workflow_run_worker(std::shared_ptr<WorkflowRunBook> book, const Config& cfg,
                         PlatformWindow* win, const std::string& file) {
    WorkflowRunOutcome out;
    out.file_path = file;
    auto wf = load_workflow_file(file);
    if (!wf.ok) {
        out.error = wf.err;
    } else {
        out.workflow_name = wf.value().name;
        // The CLI/TUI/serve/MCP callers all pass a null EventQueue and the
        // desktop app has no app-global queue, so nullptr matches existing
        // usage. No cancel flag: a board run is cancelled from the CLI.
        auto res = execute_workflow_persisted(wf.value(), file, cfg, nullptr, nullptr,
                                              "manual", "");
        if (res.ok) {
            out.ok = true;
            out.run_id = res.value().run_id;
            out.status = workflow_run_status_to_str(res.value().status);
            out.error = res.value().error;
            if (out.workflow_name.empty()) out.workflow_name = res.value().workflow_name;
        } else {
            out.error = res.err;
        }
    }
    {
        std::lock_guard<std::mutex> lk(book->mu);
        book->completed.push_back(std::move(out));
        book->in_flight.erase(file);
        book->runs_dirty = true;
    }
    // Wake the UI so the toast + history refresh appear without waiting for
    // the next tick; never touch a torn-down app.
    if (!book->destroyed.load(std::memory_order_acquire) && win) win->request_redraw();
}

// UI thread. Dispatches one workflow file run on a detached worker. Returns
// false when the file is already in flight (the button is greyed then, so
// this is only a race guard) or the state is torn down.
bool dispatch_workflow_run(AppState& st, const std::string& file) {
    if (file.empty()) return false;
    auto book = workflow_run_book(&st);
    {
        std::lock_guard<std::mutex> lk(book->mu);
        if (book->destroyed.load(std::memory_order_acquire)) return false;
        if (!book->in_flight.insert(file).second) return false;  // already in flight
        book->runs_dirty = true;  // the "running" record lands on disk shortly
    }
    // Same Config source as every other app operation (st.cfg), copied for
    // the worker so the UI thread keeps sole ownership of the live config.
    Config cfg = st.cfg;
    PlatformWindow* win = st.window;
    std::thread([book = std::move(book), cfg = std::move(cfg), win, file]() mutable {
        workflow_run_worker(std::move(book), cfg, win, file);
    }).detach();
    return true;
}

std::string workflow_error_snippet(const std::string& err) {
    std::string s = err;
    std::replace(s.begin(), s.end(), '\n', ' ');
    constexpr size_t kMax = 140;
    if (s.size() > kMax) {
        s.resize(kMax);
        s += "…";
    }
    return s;
}

// UI thread only (called from RoutesView::render). Drains finished worker
// outcomes into toasts. Returns true when anything was drained.
bool drain_workflow_run_outcomes(AppState& st) {
    auto book = find_workflow_run_book(&st);
    if (!book) return false;
    std::vector<WorkflowRunOutcome> done;
    {
        std::lock_guard<std::mutex> lk(book->mu);
        done.swap(book->completed);
    }
    for (const auto& out : done) {
        const std::string name = out.workflow_name.empty() ? out.file_path : out.workflow_name;
        if (!out.ok) {
            st.push_toast("Workflow run failed",
                          name + " — " + workflow_error_snippet(out.error), true);
        } else if (out.status == "waiting_for_approval") {
            st.push_toast("Workflow paused",
                          name + " — paused waiting for approval — see Needs you");
        } else if (out.status == "failed") {
            st.push_toast("Workflow failed",
                          name + " — " + workflow_error_snippet(out.error), true);
        } else if (out.status == "cancelled") {
            st.push_toast("Workflow cancelled",
                          name + (out.error.empty() ? "" : " — " + workflow_error_snippet(out.error)));
        } else {
            st.push_toast("Workflow " + out.status, name + " · " + out.run_id);
        }
    }
    return !done.empty();
}

// UI thread only. Newest-first run records for the history section, served
// from a throttled cache (disk reads are too hot for every frame).
std::vector<WorkflowRunRecord> workflow_runs_snapshot(AppState& st) {
    auto book = workflow_run_book(&st);
    const uint64_t now = unix_time_ms();
    bool refresh = false;
    {
        std::lock_guard<std::mutex> lk(book->mu);
        if (book->runs_dirty || !book->runs_loaded ||
            now - book->runs_fetched_ms >= kWorkflowRunsRefreshMs) {
            refresh = true;
            book->runs_dirty = false;
            book->runs_fetched_ms = now;
            book->runs_loaded = true;
        }
    }
    if (refresh) {
        auto res = list_workflow_runs();
        if (res.ok) {
            std::lock_guard<std::mutex> lk(book->mu);
            book->runs_cache = std::move(res.value());
        }
        // On failure keep showing the last good list.
    }
    std::lock_guard<std::mutex> lk(book->mu);
    return book->runs_cache;
}

// "just now" / "5m ago" / "3h ago" / "2d ago" / "1mo ago" ("" when the
// timestamp is missing or in the future). Floor semantics mirror
// shell::format_relative_time.
std::string format_run_relative_time(uint64_t then_ms, uint64_t now_ms) {
    if (then_ms == 0 || now_ms <= then_ms) return {};
    const uint64_t sec = (now_ms - then_ms) / 1000;
    if (sec < 60) return "just now";
    const uint64_t min = sec / 60;
    if (min < 60) return std::to_string(min) + "m ago";
    const uint64_t hr = min / 60;
    if (hr < 24) return std::to_string(hr) + "h ago";
    const uint64_t days = hr / 24;
    if (days < 30) return std::to_string(days) + "d ago";
    return std::to_string(days / 30) + "mo ago";
}

// "wfrun-0123abcd…" — run ids are "wfrun-<16 hex>"; show the prefix + 8 hex.
std::string short_run_id(const std::string& run_id) {
    constexpr size_t kShort = 14;
    if (run_id.size() <= kShort) return run_id;
    return run_id.substr(0, kShort);
}

static Color orch_status_color(TaskStatus s, const Theme& th) {
    switch (s) {
        case TaskStatus::Running: return th.accent;
        case TaskStatus::Completed: return th.success;
        case TaskStatus::Failed: return th.destructive;
        case TaskStatus::Cancelled: return th.text_tertiary;
        case TaskStatus::Skipped: return th.warning;
        case TaskStatus::Pending: return th.text_secondary;
    }
    return th.text_secondary;
}

static Color workflow_run_status_color(WorkflowRunStatus s, const Theme& th) {
    switch (s) {
        case WorkflowRunStatus::Running: return th.accent;
        case WorkflowRunStatus::Completed: return th.success;
        case WorkflowRunStatus::Failed: return th.destructive;
        case WorkflowRunStatus::Cancelled: return th.text_tertiary;
        case WorkflowRunStatus::WaitingForApproval: return th.warning;
    }
    return th.text_secondary;
}

struct OrchestrationStudioState {
    std::string mode = "pipeline";  // "pipeline" | "fanout" | "subagent"
    std::string goal_text;
    std::string goal_marked;
    bool goal_focused = false;
    bool goal_selected_all = false;
    bool goal_error_hint = false;
    std::string active_recipe_id;
    bool use_worktrees = true;
    bool include_synthesizer = true;
    bool initialized = false;
    std::array<std::string, 3> stage_specs;
    std::vector<std::string> fanout_specs;
    std::string synth_spec;
    std::string lead_spec;
    std::set<std::string> subagent_helpers;
    // Unified searchable target picker popover state
    std::string open_picker_slot;  // "" = closed, else "stage:0".."stage:2" | "fanout:N" | "add_fanout" | "synth" | "lead"
    Rect picker_anchor{};
    Rect picker_popup{};
    std::string picker_query;
    std::string picker_marked;
    float picker_scroll = 0.f;
    int picker_active = 0;
    std::vector<std::string> picker_filtered;
    std::string selected_stage_key;  // "<run_id>:<task_id>"
    std::string runs_filter = "all"; // "all" | "active" | "completed" | "failed"
    std::vector<std::filesystem::path> pinned_workflow_files;
    bool workflow_files_expanded = false;
    std::set<std::string> cleaned_worktree_runs;
    Rect goal_input_rect{};
    Point mouse{};
};

struct HarnessReadiness {
    bool ready = false;
    std::string short_reason_en;
    std::string short_reason_ja;
};

struct ResolvedOrchTarget {
    std::string backend;  // "native" or external backend id
    std::string model;    // model id ("" = external harness default)
    std::string effort;   // optional effort override
};

struct OrchAuthCache {
    std::mutex mu;
    std::map<std::string, std::pair<uint64_t, AuthStatus>> entries;

    AuthStatus status(const std::string& provider, const Config& cfg) {
        const uint64_t now = unix_time_ms();
        {
            std::lock_guard<std::mutex> lk(mu);
            auto it = entries.find(provider);
            if (it != entries.end() && now - it->second.first < 5000) {
                return it->second.second;
            }
        }
        AuthStatus st = AuthStore::status(provider, cfg);
        {
            std::lock_guard<std::mutex> lk(mu);
            entries[provider] = {now, st};
        }
        return st;
    }
};

static OrchAuthCache& orch_auth_cache() {
    static OrchAuthCache c;
    return c;
}

static std::string orch_ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

static std::pair<std::string, std::string> strip_orch_effort(std::string_view spec) {
    if (const size_t colon = spec.rfind(':'); colon != std::string_view::npos) {
        const std::string_view tail = spec.substr(colon + 1);
        for (const char* level : kEffortLevels) {
            if (tail == level) {
                return {std::string(spec.substr(0, colon)), std::string(tail)};
            }
        }
    }
    return {std::string(spec), {}};
}

static ResolvedOrchTarget resolve_orch_target(const Config& cfg, std::string_view spec, int depth = 0) {
    auto [base, effort] = strip_orch_effort(spec);
    if (base.empty()) {
        if (depth == 0 && !cfg.thread_model().empty()) {
            auto r = resolve_orch_target(cfg, cfg.thread_model(), depth + 1);
            if (!effort.empty()) r.effort = effort;
            return r;
        }
        return {"native", cfg.model, effort};
    }
    if (auto bs = cfg.backend_spec(base)) {
        return {bs->first, bs->second, effort};
    }
    return {"native", base, effort};
}

static std::string orch_humanize_model(std::string_view spec) {
    auto [base, _] = strip_orch_effort(spec);
    std::string_view name = base;
    const size_t slash = name.rfind('/');
    if (slash != std::string_view::npos) name = name.substr(slash + 1);
    std::string out;
    size_t i = 0;
    bool prev_digit = false;
    while (i < name.size()) {
        size_t j = i;
        while (j < name.size() && name[j] != '-' && name[j] != '_' && name[j] != '.') ++j;
        const std::string_view tok = name.substr(i, j - i);
        const bool digit = !tok.empty() &&
                           std::all_of(tok.begin(), tok.end(), [](char c) {
                               return std::isdigit(static_cast<unsigned char>(c));
                           });
        if (!out.empty()) out += (digit && prev_digit) ? '.' : ' ';
        if (digit) {
            out.append(tok);
        } else {
            std::string w(tok);
            const std::string low = orch_ascii_lower(w);
            if (low == "gpt" || low == "llm" || low == "ai" || low == "api" || low == "ui") {
                for (char& c : w) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            } else if (!w.empty()) {
                w[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(w[0])));
            }
            out += w;
        }
        prev_digit = digit;
        i = (j < name.size()) ? j + 1 : j;
    }
    return out.empty() ? std::string(base) : out;
}

static std::string orch_effort_label(std::string_view effort) {
    if (effort.empty()) return {};
    std::string out(effort);
    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    if (out == "Xhigh") return "XHigh";
    return out;
}

static std::string harness_label_short(std::string_view backend) {
    if (backend.empty() || backend == "native") return "Native";
    return Config::harness_display_name(std::string(backend));
}

static Color harness_badge_color(std::string_view backend, const Theme& th) {
    if (backend == "claude" || backend == "anthropic") return th.claude_accent;
    if (backend == "codex" || backend == "openai") return Color::hex(0x10a37f);
    if (backend == "antigravity" || backend == "gemini" || backend == "google") return th.blue;
    if (backend == "vibe" || backend == "mistral") return Color::hex(0xf2612d);
    if (backend == "opencode") return th.purple;
    if (backend == "native" || backend == "greencode") return th.success;
    return th.text_secondary;
}

static std::string orch_target_brand(const Config& cfg, std::string_view spec) {
    const auto rt = resolve_orch_target(cfg, spec);
    if (rt.backend != "native" && !rt.backend.empty()) return rt.backend;
    const std::string prov = ProviderRegistry::split_model_spec(rt.model).first;
    return prov.empty() ? std::string("native") : prov;
}

static std::string orch_target_title(const Config& cfg, std::string_view spec, bool ja) {
    const auto rt = resolve_orch_target(cfg, spec);
    if (!rt.model.empty()) return orch_humanize_model(rt.model);
    if (!rt.backend.empty() && rt.backend != "native") {
        return Config::harness_display_name(rt.backend) + (ja ? "（既定）" : " (Default)");
    }
    return ja ? "ネイティブ既定" : "Native Default";
}

static std::string orch_target_subtitle(const Config& cfg, std::string_view spec) {
    const auto rt = resolve_orch_target(cfg, spec);
    std::string sub;
    if (!rt.backend.empty() && rt.backend != "native") {
        sub = Config::harness_display_name(rt.backend);
    } else {
        const std::string prov = ProviderRegistry::split_model_spec(rt.model).first;
        if (const ApiProviderDef* p = find_api_provider(prov)) {
            sub = std::string(p->label);
        } else if (!prov.empty()) {
            sub = prov;
            sub[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(sub[0])));
        } else {
            sub = "Native API";
        }
    }
    if (!rt.effort.empty()) sub += " · " + orch_effort_label(rt.effort);
    return sub;
}

static bool is_local_provider(std::string_view prov) {
    return prov == "ollama" || prov == "lmstudio" || prov == "llamacpp" ||
           prov == "vllm" || prov == "localai";
}

static HarnessReadiness orch_target_readiness(const Config& cfg, std::string_view spec) {
    const auto rt = resolve_orch_target(cfg, spec);
    if (!rt.backend.empty() && rt.backend != "native") {
        for (const auto& b : cfg.backends) {
            if (b.name == rt.backend) {
                if (!b.enabled) return {false, "Disabled", "無効"};
                if (!b.available) return {false, "CLI missing", "CLI未検出"};
                return {true, "Ready", "利用可"};
            }
        }
        return {false, "Unavailable", "利用不可"};
    }
    const std::string prov = ProviderRegistry::split_model_spec(rt.model).first;
    if (is_local_provider(prov)) return {true, "Local", "ローカル"};
    if (prov.empty()) return {false, "No model set", "モデル未設定"};
    const AuthStatus st = orch_auth_cache().status(prov, cfg);
    if (st.signed_in) return {true, "Ready", "利用可"};
    return {false, "No API key (" + prov + ")", "APIキー未設定 (" + prov + ")"};
}

static std::vector<std::string> available_orch_harnesses(const Config& cfg) {
    std::vector<std::string> out;
    for (const auto& b : cfg.backends) {
        if (b.available && b.enabled && !b.name.empty() && b.name != "native") {
            if (std::find(out.begin(), out.end(), b.name) == out.end()) {
                out.push_back(b.name);
            }
        }
    }
    if (out.empty()) out.push_back("native");
    return out;
}

static std::vector<std::string> orch_pickable_targets(const Config& cfg) {
    std::vector<std::string> out;
    auto push_unique = [&](const std::string& s) {
        if (s.empty()) return;
        if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
    };
    // 1. User's active main model and configured chat role models first.
    push_unique(cfg.thread_model());
    for (const auto& [role, spec] : cfg.subagent_models) {
        (void)role;
        push_unique(spec);
    }
    // 2. Installed & enabled external harnesses (bare harness defaults).
    for (const auto& b : cfg.backends) {
        if (b.available && b.enabled && !b.name.empty() && b.name != "native") {
            push_unique(b.name);
        }
    }
    // 3. All harness/discovered/API models from Config.
    for (const auto& m : cfg.models_for_harness("all")) {
        push_unique(m);
    }
    std::stable_partition(out.begin(), out.end(), [&](const std::string& s) {
        return orch_target_readiness(cfg, s).ready;
    });
    return out;
}

static std::string orch_task_target_label(const TaskRunState& t, bool ja) {
    if (!t.model.empty()) return orch_humanize_model(t.model);
    if (!t.backend.empty() && t.backend != "native") return Config::harness_display_name(t.backend);
    return ja ? "ネイティブ" : "Native";
}

static std::string orch_task_brand(const TaskRunState& t) {
    if (!t.backend.empty() && t.backend != "native") return t.backend;
    const size_t slash = t.model.find('/');
    if (slash != std::string::npos) return t.model.substr(0, slash);
    return "native";
}

static const char* orch_status_label(TaskStatus s, bool ja) {
    switch (s) {
        case TaskStatus::Pending: return ja ? "待機中" : "Pending";
        case TaskStatus::Running: return ja ? "実行中" : "Running";
        case TaskStatus::Completed: return ja ? "完了" : "Completed";
        case TaskStatus::Failed: return ja ? "失敗" : "Failed";
        case TaskStatus::Cancelled: return ja ? "キャンセル" : "Cancelled";
        case TaskStatus::Skipped: return ja ? "スキップ" : "Skipped";
    }
    return ja ? "待機中" : "Pending";
}

static std::string format_run_relative_time_loc(uint64_t then_ms, uint64_t now_ms, bool ja) {
    if (then_ms == 0 || now_ms <= then_ms) return {};
    const uint64_t sec = (now_ms - then_ms) / 1000;
    if (sec < 60) return ja ? "たった今" : "just now";
    const uint64_t min = sec / 60;
    if (min < 60) return std::to_string(min) + (ja ? "分前" : "m ago");
    const uint64_t hr = min / 60;
    if (hr < 24) return std::to_string(hr) + (ja ? "時間前" : "h ago");
    const uint64_t days = hr / 24;
    if (days < 30) return std::to_string(days) + (ja ? "日前" : "d ago");
    return std::to_string(days / 30) + (ja ? "か月前" : "mo ago");
}

static std::string orch_stage_short_title(const TaskRunState& t, bool ja) {
    if (t.role == "planner") return ja ? "設計" : "Plan";
    if (t.role == "worker") return ja ? "実装" : "Implement";
    if (t.role == "reviewer") return ja ? "レビュー" : "Review";
    if (t.role == "synthesizer") return ja ? "比較・統合" : "Synthesize";
    return t.title.empty() ? t.id : t.title;
}

static std::string orch_run_spec_from_task(const TaskRunState& t) {
    if (!t.backend.empty() && t.backend != "native") {
        return t.model.empty() ? t.backend : (t.backend + "/" + t.model);
    }
    return t.model;
}

static bool error_mentions_auth(std::string_view err) {
    const std::string low = orch_ascii_lower(err);
    return low.find("api key") != std::string::npos ||
           low.find("configure auth") != std::string::npos ||
           low.find("not configured") != std::string::npos ||
           low.find("auth") != std::string::npos;
}

static std::vector<std::string> wrap_text_to_width(IRenderer& r, std::string_view text,
                                                   float max_w, float font_size,
                                                   FontStyle style, size_t max_lines) {
    std::vector<std::string> out;
    if (max_lines == 0) return out;
    const float limit = std::max(24.f, max_w);
    size_t pos = 0;
    while (pos <= text.size() && out.size() < max_lines) {
        size_t nl = text.find('\n', pos);
        const bool has_nl = (nl != std::string_view::npos);
        if (!has_nl) nl = text.size();
        std::string_view para = text.substr(pos, nl - pos);
        if (para.empty()) {
            out.emplace_back();
        } else {
            size_t off = 0;
            while (off < para.size() && out.size() < max_lines) {
                if (r.measure_text(para.substr(off), font_size, style).w <= limit) {
                    out.emplace_back(para.substr(off));
                    break;
                }
                // Binary search the longest UTF-8-aligned prefix that fits.
                size_t lo = off + 1;
                size_t hi = para.size();
                size_t best = off;
                while (lo <= hi) {
                    size_t mid = lo + (hi - lo) / 2;
                    while (mid < para.size() && (static_cast<unsigned char>(para[mid]) & 0xC0) == 0x80) ++mid;
                    if (mid == off) break;
                    if (r.measure_text(para.substr(off, mid - off), font_size, style).w <= limit) {
                        best = mid;
                        if (mid >= para.size()) break;
                        lo = mid + 1;
                    } else {
                        if (mid <= off + 1) break;
                        size_t prev = mid - 1;
                        while (prev > off && (static_cast<unsigned char>(para[prev]) & 0xC0) == 0x80) --prev;
                        hi = prev;
                    }
                }
                if (best <= off) {
                    size_t step = off + 1;
                    while (step < para.size() && (static_cast<unsigned char>(para[step]) & 0xC0) == 0x80) ++step;
                    best = step;
                } else if (best < para.size()) {
                    // Prefer breaking at a space inside the trailing half for readability.
                    const size_t min_sp = off + (best - off) / 2;
                    for (size_t sp = best; sp > min_sp; --sp) {
                        if (para[sp - 1] == ' ') {
                            best = sp;
                            break;
                        }
                    }
                }
                std::string line(para.substr(off, best - off));
                while (!line.empty() && line.back() == ' ' && best < para.size()) line.pop_back();
                out.push_back(std::move(line));
                off = best;
            }
        }
        if (!has_nl) break;
        pos = nl + 1;
    }
    return out;
}

static std::string trim_studio_str(std::string_view s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

static void sync_studio_from_config(OrchestrationStudioState& st, const Config& cfg, bool reset_fanout) {
    const auto pickable = orch_pickable_targets(cfg);
    auto first_ready = [&](const std::set<std::string>& exclude) -> std::string {
        for (const auto& s : pickable) {
            if (exclude.count(s) == 0 && orch_target_readiness(cfg, s).ready) return s;
        }
        for (const auto& s : pickable) {
            if (orch_target_readiness(cfg, s).ready) return s;
        }
        return !cfg.thread_model().empty() ? cfg.thread_model() : cfg.model;
    };

    const std::string main_spec = cfg.thread_model();
    const std::string plan_spec =
        (!main_spec.empty() && orch_target_readiness(cfg, main_spec).ready) ? main_spec : first_ready({});

    auto role_spec = [&](const char* role) -> std::string {
        const SubagentChoice ch = cfg.effective_subagent(role);
        if (!ch.model.empty()) {
            std::string combined = ch.model + (ch.effort.empty() ? "" : ":" + ch.effort);
            if (orch_target_readiness(cfg, combined).ready) return combined;
        }
        return plan_spec;
    };

    st.stage_specs = {plan_spec, role_spec("task"), role_spec("reviewer")};
    st.lead_spec = plan_spec;
    st.synth_spec = plan_spec;

    if (reset_fanout || st.fanout_specs.size() < 2) {
        st.fanout_specs.clear();
        std::set<std::string> used_brands;
        auto try_add = [&](const std::string& spec) {
            if (spec.empty() || st.fanout_specs.size() >= 3) return;
            if (!orch_target_readiness(cfg, spec).ready) return;
            const std::string br = orch_target_brand(cfg, spec);
            if (used_brands.count(br) != 0) return;
            used_brands.insert(br);
            st.fanout_specs.push_back(spec);
        };
        try_add(plan_spec);
        for (const auto& s : pickable) try_add(s);
        while (st.fanout_specs.size() < 2) {
            const std::string fallback = first_ready(std::set<std::string>(st.fanout_specs.begin(), st.fanout_specs.end()));
            st.fanout_specs.push_back(fallback);
        }
    }

    if (reset_fanout || st.subagent_helpers.empty()) {
        st.subagent_helpers.clear();
        for (const auto& b : cfg.backends) {
            if (b.available && b.enabled && !b.name.empty() && b.name != "native" &&
                st.subagent_helpers.size() < 4) {
                st.subagent_helpers.insert(b.name);
            }
        }
    }
}

static void init_studio_defaults(OrchestrationStudioState& st, const Config& cfg) {
    if (st.initialized) return;
    st.initialized = true;
    sync_studio_from_config(st, cfg, true);
}

struct StudioRecipe {
    const char* id;
    const char* label_en;
    const char* label_ja;
    const char* mode;
    const char* goal_en;
    const char* goal_ja;
};

static constexpr StudioRecipe kStudioRecipes[] = {
    {"bug", "Fix a bug", "バグ修正", "pipeline",
     "Reproduce the bug, implement the minimal root-cause fix, and verify with tests.",
     "バグの原因を特定して最小限の修正を行い、テストで検証してください。"},
    {"feature", "Build a feature", "機能実装", "pipeline",
     "Design, implement, and review a new feature following repository conventions.",
     "リポジトリの規約に沿って新機能を設計・実装・レビューしてください。"},
    {"audit", "Review & refactor", "コード監査", "pipeline",
     "Audit recent changes for bugs, security issues, and maintainability improvements.",
     "最近の変更をバグ・セキュリティ・保守性の観点で監査して改善案を出してください。"},
    {"compare", "Compare approaches", "設計案を比較", "fanout",
     "Propose two independent implementation approaches with trade-offs and recommend the best one.",
     "独立した2つの実装方針とトレードオフを提案し、最適な案を比較・統合してください。"},
};

static std::string format_task_duration_short(const TaskRunState& t) {
    if (t.started_at == 0) return {};
    const uint64_t end_ms = (t.finished_at > t.started_at) ? t.finished_at : unix_time_ms();
    if (end_ms <= t.started_at) return {};
    const uint64_t sec = (end_ms - t.started_at) / 1000;
    if (sec < 60) return std::to_string(sec) + "s";
    return std::to_string(sec / 60) + "m " + std::to_string(sec % 60) + "s";
}

static void apply_target_to_slot(OrchestrationStudioState& st, const std::string& slot,
                                 const std::string& spec) {
    if (slot.rfind("stage:", 0) == 0) {
        const int idx = std::atoi(slot.substr(6).c_str());
        if (idx >= 0 && idx < 3) st.stage_specs[static_cast<size_t>(idx)] = spec;
    } else if (slot == "add_fanout") {
        if (st.fanout_specs.size() < 4) st.fanout_specs.push_back(spec);
    } else if (slot.rfind("fanout:", 0) == 0) {
        const int idx = std::atoi(slot.substr(7).c_str());
        if (idx >= 0 && idx < static_cast<int>(st.fanout_specs.size())) {
            st.fanout_specs[static_cast<size_t>(idx)] = spec;
        }
    } else if (slot == "synth") {
        st.synth_spec = spec;
    } else if (slot == "lead") {
        st.lead_spec = spec;
    }
}

static void launch_from_studio(AppState& state, OrchestrationStudioState& studio) {
    const std::string goal = trim_studio_str(studio.goal_text);
    if (goal.empty()) {
        studio.goal_focused = true;
        studio.goal_error_hint = true;
        return;
    }
    studio.goal_error_hint = false;
    const IsolationMode iso = studio.use_worktrees ? IsolationMode::PerTaskWorktree
                                                   : IsolationMode::SharedCwd;
    if (studio.mode == "pipeline") {
        const std::array<ResolvedOrchTarget, 3> ts = {
            resolve_orch_target(state.cfg, studio.stage_specs[0]),
            resolve_orch_target(state.cfg, studio.stage_specs[1]),
            resolve_orch_target(state.cfg, studio.stage_specs[2]),
        };
        auto plan = OrchestrationPlan::make_pipeline_with_backends(
            state.active_cwd, goal,
            {ts[0].backend, ts[0].model},
            {ts[1].backend, ts[1].model},
            {ts[2].backend, ts[2].model},
            iso);
        for (size_t i = 0; i < 3 && i < plan.tasks.size(); ++i) {
            plan.tasks[i].effort = ts[i].effort;
        }
        (void)state.launch_orchestration_plan(plan);
    } else if (studio.mode == "fanout") {
        std::vector<std::pair<std::string, std::string>> pairs;
        std::vector<std::string> efforts;
        for (const auto& sp : studio.fanout_specs) {
            const auto rt = resolve_orch_target(state.cfg, sp);
            pairs.emplace_back(rt.backend, rt.model);
            efforts.push_back(rt.effort);
        }
        if (pairs.empty()) {
            const auto rt = resolve_orch_target(state.cfg, studio.stage_specs[0]);
            pairs.emplace_back(rt.backend, rt.model);
            efforts.push_back(rt.effort);
        }
        if (pairs.size() == 1) {
            const auto rt = resolve_orch_target(state.cfg, studio.stage_specs[1]);
            pairs.emplace_back(rt.backend, rt.model);
            efforts.push_back(rt.effort);
        }
        const auto synth_rt = resolve_orch_target(state.cfg, studio.synth_spec);
        auto plan = OrchestrationPlan::make_fanout(
            state.active_cwd, goal, std::move(pairs), iso,
            studio.include_synthesizer, {synth_rt.backend, synth_rt.model});
        for (size_t i = 0; i < efforts.size() && i < plan.tasks.size(); ++i) {
            plan.tasks[i].effort = efforts[i];
        }
        if (studio.include_synthesizer && !plan.tasks.empty() && plan.tasks.back().role == "synthesizer") {
            plan.tasks.back().effort = synth_rt.effort;
        }
        (void)state.launch_orchestration_plan(plan);
    } else {
        // Subagent Chat: open a fresh coordinator thread on the chosen lead model/agent.
        std::string harness_list;
        for (const auto& b : studio.subagent_helpers) {
            if (!harness_list.empty()) harness_list += ", ";
            harness_list += b;
        }
        if (harness_list.empty()) harness_list = "native";
        const auto [lead_base, lead_effort] = strip_orch_effort(studio.lead_spec);
        const std::string sid = state.create_new_thread(state.active_cwd);
        if (!sid.empty()) {
            if (!lead_base.empty()) state.set_active_model(lead_base);
            if (!lead_effort.empty()) state.set_active_effort(lead_effort);
            state.cfg.orchestration = true;
            const std::string prompt =
                "Coordinate this task using native cross-harness subagents (`spawn_subagent` / "
                "`spawn_subagents`) across these harnesses: " + harness_list + ".\n" +
                (studio.use_worktrees
                     ? "Use `worktree: true` for mutating subagents so edits stay isolated.\n"
                     : "") +
                "Synthesize the subagents' findings clearly.\n\nGoal:\n" + goal;
            (void)state.send_user_prompt(prompt);
        }
    }
    studio.goal_text.clear();
    studio.goal_marked.clear();
    studio.goal_selected_all = false;
    studio.goal_focused = false;
    studio.active_recipe_id.clear();
}

static bool has_live_worktree(const OrchestrationRun& run,
                              const std::set<std::string>& cleaned_runs) {
    if (cleaned_runs.count(run.run_id) != 0) return false;
    std::error_code ec;
    for (const auto& t : run.tasks) {
        if (!t.branch.empty() && !t.cwd.empty() && t.cwd != run.repo_cwd &&
            std::filesystem::exists(t.cwd, ec)) {
            return true;
        }
    }
    return false;
}

static std::string current_target_for_slot(const OrchestrationStudioState& st,
                                           const std::string& slot) {
    if (slot.rfind("stage:", 0) == 0) {
        const int idx = std::atoi(slot.substr(6).c_str());
        if (idx >= 0 && idx < 3) return st.stage_specs[static_cast<size_t>(idx)];
    } else if (slot.rfind("fanout:", 0) == 0) {
        const int idx = std::atoi(slot.substr(7).c_str());
        if (idx >= 0 && idx < static_cast<int>(st.fanout_specs.size())) {
            return st.fanout_specs[static_cast<size_t>(idx)];
        }
    } else if (slot == "synth") {
        return st.synth_spec;
    } else if (slot == "lead") {
        return st.lead_spec;
    }
    return {};
}

static void render_target_card(IRenderer& r, Rect rc, const Config& cfg,
                               std::string_view caption, std::string_view spec,
                               const std::string& slot, OrchestrationStudioState& studio,
                               std::vector<BoardHit>& hits, bool ja, bool removable,
                               std::string_view remove_payload) {
    auto& th = r.theme();
    const bool open = (studio.open_picker_slot == slot);
    const bool hov = rc.contains(studio.mouse);
    const auto rd = orch_target_readiness(cfg, spec);
    if (open) studio.picker_anchor = rc;
    r.push_quad(rc, open ? th.list_active : (hov ? th.list_hover : th.btn_secondary_bg),
                9.f, open ? 1.5f : 1.f,
                open ? th.border_focus : (rd.ready ? th.border : th.warning.with_alpha(0.6f)));
    const float pad_x = 10.f;
    float cap_right = rc.right() - 10.f;
    if (removable) {
        const Rect xbtn{rc.right() - 22.f, rc.y + 4.f, 18.f, 18.f};
        if (xbtn.contains(studio.mouse)) r.push_quad(xbtn, th.list_hover, 4.f);
        r.draw_icon(IconId::Close, xbtn.inset(4.f), th.text_tertiary);
        hits.push_back({BoardHit::Kind::OrchRemoveFanoutSlot, xbtn, std::string(remove_payload)});
        cap_right = xbtn.x - 4.f;
    }
    // Top row: role caption + readiness dot
    r.push_quad({cap_right - 6.f, rc.y + 9.f, 6.f, 6.f}, rd.ready ? th.success : th.warning, 3.f);
    r.push_clipped_text(caption, {rc.x + pad_x, rc.y + 5.f, std::max(10.f, cap_right - 12.f - (rc.x + pad_x)), 14.f},
                        metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::UiMedium, true);
    // Middle row: brand badge + humanized model name
    const std::string brand = orch_target_brand(cfg, spec);
    const std::string title = orch_target_title(cfg, spec, ja);
    r.draw_provider_badge(brand, {rc.x + pad_x, rc.y + 22.f, 14.f, 14.f},
                          harness_badge_color(brand, th));
    r.push_clipped_text(title, {rc.x + pad_x + 19.f, rc.y + 20.f, std::max(10.f, rc.w - pad_x - 38.f), 17.f},
                        metrics::TEXT_UI_XS, th.foreground, FontStyle::UiSemiBold, true);
    // Bottom row: harness / provider subtitle + chevron
    const std::string sub = orch_target_subtitle(cfg, spec);
    r.push_clipped_text(sub, {rc.x + pad_x + 19.f, rc.y + 37.f, std::max(10.f, rc.w - pad_x - 42.f), 13.f},
                        metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Ui, true);
    r.draw_icon(IconId::ChevronDown, {rc.right() - 18.f, rc.y + (rc.h - 10.f) * 0.5f + 4.f, 10.f, 10.f},
                th.text_tertiary);
    hits.push_back({BoardHit::Kind::OrchOpenTargetPicker, rc, slot});
}

void render_workflows(IRenderer& r, Rect bounds, AppState& state, std::vector<BoardHit>& hits,
                      float scroll, float& content_h, OrchestrationStudioState& studio) {
    auto& th = r.theme();
    const bool ja = is_ja(state);
    const bool dark = th.variant == ThemeVariant::Dark;
    const bool glass_on = th.glass_style != GlassStyle::Solid;
    init_studio_defaults(studio, state.cfg);
    const auto avail_harnesses = available_orch_harnesses(state.cfg);

    // Centered column matching the redesigned workspace aesthetic.
    const float col_w = std::max(260.f, std::min(bounds.w - 48.f, 940.f));
    const float col_x = bounds.x + (bounds.w - col_w) * 0.5f;

    // Async git snapshot for workspace badge & worktree hint (never blocks UI thread).
    AsyncGitCache::Entry git_entry{};
    bool has_git_info = false;
    if (!state.active_cwd.empty()) {
        git_entry = git_cache().snapshot_or_fetch(state.active_cwd, false, state.window);
        has_git_info = git_entry.has_status;
    }
    const bool is_git_repo = !has_git_info || git_entry.status.is_repo;

    // ── Header ─────────────────────────────────────────────────────────────
    const float hy_top = bounds.y;
    const char* title_str = tr(state, "Orchestration & Workflows", "オーケストレーション & ワークフロー");

    // Right utility buttons (Worktree Thread + Workflow File) — laid out first so title clips cleanly.
    float hdr_right = col_x + col_w;
    {
        const float by = hy_top + 16.f;
        const float bh = 28.f;
        const char* wf_lbl = col_w < 540.f ? tr(state, "File", "読込")
                                           : tr(state, "Workflow File", "ワークフロー読込");
        const float wfw = r.measure_text(wf_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 36.f;
        const Rect wfb{hdr_right - wfw, by, wfw, bh};
        r.push_quad(wfb, wfb.contains(studio.mouse) ? th.list_hover : th.btn_secondary_bg, 7.f, 1.f, th.border);
        r.draw_icon(IconId::FolderOpen, {wfb.x + 10.f, wfb.y + 8.f, 12.f, 12.f}, th.text_secondary);
        r.push_clipped_text(wf_lbl, {wfb.x + 26.f, wfb.y, std::max(10.f, wfb.w - 34.f), wfb.h},
                            metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);
        hits.push_back({BoardHit::Kind::PickWorkflowFile, wfb, ""});
        hdr_right = wfb.x - 8.f;

        const char* wt_lbl = col_w < 540.f ? tr(state, "Worktree", "Worktree")
                                           : tr(state, "+ Worktree", "+ Worktree");
        const float wtw = r.measure_text(wt_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 36.f;
        if (col_w >= 410.f && wtw < col_w * 0.36f) {
            const Rect wtb{hdr_right - wtw, by, wtw, bh};
            r.push_quad(wtb, wtb.contains(studio.mouse) ? th.list_hover : th.btn_secondary_bg, 7.f, 1.f, th.border);
            r.draw_icon(IconId::GitBranch, {wtb.x + 10.f, wtb.y + 8.f, 12.f, 12.f}, th.text_secondary);
            r.push_clipped_text(wt_lbl, {wtb.x + 26.f, wtb.y, std::max(10.f, wtb.w - 34.f), wtb.h},
                                metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);
            hits.push_back({BoardHit::Kind::NewWorktreeThread, wtb, ""});
            hdr_right = wtb.x - 10.f;
        }
    }
    r.push_clipped_text(title_str, {col_x, hy_top + 11.f, std::max(40.f, hdr_right - col_x), 24.f},
                        metrics::TEXT_UI_XL, th.foreground, FontStyle::UiBold, true);

    // Subtitle row: active workspace pill + short caption
    {
        float sx = col_x;
        const float sub_y = hy_top + 39.f;
        if (!state.active_cwd.empty()) {
            std::string ws = state.active_cwd.filename().string();
            if (ws.empty()) ws = state.active_cwd.string();
            if (has_git_info && git_entry.status.is_repo && !git_entry.status.branch.empty()) {
                ws += " · " + git_entry.status.branch;
            }
            const float ws_w = std::min(col_w * 0.62f,
                                        r.measure_text(ws, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 28.f);
            const Rect wsp{sx, sub_y - 1.f, ws_w, 18.f};
            r.push_quad(wsp, th.foreground.with_alpha(dark ? 0.07f : 0.055f), 9.f, 1.f, th.border);
            r.draw_icon(has_git_info && git_entry.status.is_repo ? IconId::GitBranch : IconId::Folder,
                        {wsp.x + 6.f, wsp.y + 4.f, 10.f, 10.f}, th.text_tertiary);
            r.push_clipped_text(ws, {wsp.x + 19.f, wsp.y, std::max(10.f, wsp.w - 25.f), wsp.h},
                                metrics::TEXT_UI_2XS, th.text_secondary, FontStyle::UiMedium, true);
            sx = wsp.right() + 10.f;
        }
        const char* sub_desc = tr(state, "Plan, compare, or delegate tasks across agents",
                                  "複数エージェントで設計・並列比較・委譲を実行");
        const float avail_desc = (col_x + col_w) - sx;
        if (avail_desc > 140.f) {
            r.push_clipped_text(routes_ellipsize(r, sub_desc, avail_desc, metrics::TEXT_UI_XS, FontStyle::Ui),
                                {sx, sub_y, avail_desc, 16.f},
                                metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::Ui, true);
        }
    }

    Rect content = {col_x, bounds.y + kOrchHeaderHeight, col_w,
                    std::max(0.f, bounds.h - kOrchHeaderHeight - 16.f)};
    r.push_clip(content);
    float y = content.y - scroll;

    // ── Hero Launch Studio Card ────────────────────────────────────────────
    const float studio_pad = 16.f;
    const float inner_w = std::max(220.f, content.w - 2.f * studio_pad);
    const float step_lbl_h = 16.f;
    const bool narrow_modes = inner_w < 500.f;
    const float mode_card_h = narrow_modes ? 42.f : 56.f;
    const float mode_block_h = narrow_modes ? (3.f * mode_card_h + 2.f * 6.f) : mode_card_h;
    const float recipe_row_h = 24.f;
    const float input_h = 76.f;
    const bool narrow_footer = inner_w < 460.f;
    const float foot_h = narrow_footer ? 76.f : 34.f;
    const bool show_err_hint = studio.goal_error_hint && trim_studio_str(studio.goal_text).empty();
    const bool narrow_stages = inner_w < 580.f;

    // Check readiness of currently selected targets.
    std::string not_ready_summary;
    auto check_ready = [&](const std::string& spec) {
        const auto rd = orch_target_readiness(state.cfg, spec);
        if (!rd.ready) {
            if (!not_ready_summary.empty()) not_ready_summary += ", ";
            not_ready_summary += orch_target_title(state.cfg, spec, ja) + " (" +
                                 (ja ? rd.short_reason_ja : rd.short_reason_en) + ")";
        }
    };
    if (studio.mode == "pipeline") {
        for (size_t i = 0; i < 3; ++i) check_ready(studio.stage_specs[i]);
    } else if (studio.mode == "fanout") {
        for (const auto& sp : studio.fanout_specs) check_ready(sp);
        if (studio.include_synthesizer) check_ready(studio.synth_spec);
    } else {
        check_ready(studio.lead_spec);
    }

    // Check whether the selected lead agent in Subagent Chat can orchestrate.
    const auto lead_rt = resolve_orch_target(state.cfg, studio.lead_spec);
    const bool lead_can_orch = (studio.mode != "subagent") || state.cfg.can_orchestrate(lead_rt.backend);

    // Pre-compute Step 3 height so layout stays exact.
    float step3_h = 54.f;
    if (studio.mode == "pipeline") {
        step3_h = narrow_stages ? (3.f * 54.f + 2.f * 8.f) : 54.f;
    } else if (studio.mode == "fanout") {
        const size_t n_cand = studio.fanout_specs.size();
        const int cand_rows = static_cast<int>((n_cand + 1) / 2);
        step3_h = static_cast<float>(cand_rows) * 54.f + static_cast<float>(std::max(0, cand_rows - 1)) * 8.f;
        if (studio.include_synthesizer) step3_h += 10.f + 54.f;
    } else {
        const float helpers_avail_w = narrow_stages ? inner_w : std::max(180.f, inner_w - 230.f);
        float px = 0.f;
        int rows_n = 1;
        for (const auto& bid : avail_harnesses) {
            const float pw = 38.f + r.measure_text(harness_label_short(bid), metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 16.f;
            if (px > 0.f && px + pw > helpers_avail_w) {
                ++rows_n;
                px = 0.f;
            }
            px += pw + 6.f;
        }
        const float helpers_h = static_cast<float>(rows_n) * 30.f + static_cast<float>(rows_n - 1) * 6.f + 18.f;
        step3_h = narrow_stages ? (54.f + 10.f + helpers_h) : std::max(54.f, helpers_h);
    }

    const float warn_h = (!not_ready_summary.empty() || !lead_can_orch) ? 36.f : 0.f;
    const float studio_h = studio_pad +
                           step_lbl_h + 6.f + mode_block_h + 14.f +
                           step_lbl_h + 6.f + recipe_row_h + 8.f + input_h + (show_err_hint ? 18.f : 0.f) + 14.f +
                           step_lbl_h + 6.f + step3_h + (warn_h > 0.f ? 8.f + warn_h : 0.f) + 14.f +
                           1.f + 12.f + foot_h + studio_pad;
    const Rect studio_card{content.x, y, content.w, studio_h};
    if (glass_on) {
        r.push_glass(studio_card, th.card_bg.with_alpha(dark ? 0.68f : 0.84f), 14.f, th.border_heavy);
    } else {
        r.push_quad(studio_card, th.card_bg, 14.f, 1.f, th.border);
    }

    float sy = studio_card.y + studio_pad;
    const float sx0 = studio_card.x + studio_pad;

    // Step 1: Choose mode
    r.push_text(tr(state, "1. Choose how agents work", "1. 進め方を選ぶ"), {sx0, sy},
                metrics::TEXT_UI_XS, th.text_secondary, FontStyle::UiSemiBold);
    sy += step_lbl_h + 6.f;

    struct ModeCardSpec {
        const char* id;
        IconId icon;
        const char* title_en;
        const char* title_ja;
        const char* desc_en;
        const char* desc_ja;
    };
    static constexpr ModeCardSpec kModes[] = {
        {"pipeline", IconId::Workflows, "Pipeline", "パイプライン",
         "Plan → Implement → Review in order", "設計 → 実装 → レビューを順番に実行"},
        {"fanout", IconId::Sparkles, "Compare in Parallel", "並列で比較",
         "Run 2+ agents side by side & synthesize", "複数エージェントを同時実行して比較・統合"},
        {"subagent", IconId::MessageSquare, "Subagent Chat", "チャットで委譲",
         "Lead agent delegates live inside chat", "メインがチャット内でサブエージェントへ委譲"},
    };
    const float mode_gap = 10.f;
    const float mode_w = (inner_w - 2.f * mode_gap) / 3.f;
    for (size_t i = 0; i < 3; ++i) {
        const auto& m = kModes[i];
        const bool active = (studio.mode == m.id);
        const Rect mc = narrow_modes
            ? Rect{sx0, sy + static_cast<float>(i) * (mode_card_h + 6.f), inner_w, mode_card_h}
            : Rect{sx0 + static_cast<float>(i) * (mode_w + mode_gap), sy, mode_w, mode_card_h};
        const bool hov = mc.contains(studio.mouse);
        r.push_quad(mc,
                    active ? th.accent.with_alpha(dark ? 0.14f : 0.09f)
                           : (hov ? th.list_hover : th.btn_secondary_bg),
                    10.f, active ? 1.5f : 1.f,
                    active ? th.accent.with_alpha(0.85f) : (hov ? th.border_heavy : th.border));
        r.draw_icon(m.icon, {mc.x + 11.f, mc.y + (narrow_modes ? 14.f : 11.f), 14.f, 14.f},
                    active ? th.accent : th.text_secondary);
        if (active) {
            const Rect chk{mc.right() - 22.f, mc.y + (narrow_modes ? 14.f : 9.f), 14.f, 14.f};
            r.push_quad(chk, th.accent, 7.f);
            r.draw_icon(IconId::Check, chk.inset(3.f), th.on_accent());
        }
        r.push_clipped_text(ja ? m.title_ja : m.title_en,
                            {mc.x + 31.f, mc.y + (narrow_modes ? 5.f : 8.f), mc.w - (active ? 58.f : 40.f), 17.f},
                            metrics::TEXT_UI_XS, th.foreground, FontStyle::UiSemiBold, true);
        r.push_clipped_text(ja ? m.desc_ja : m.desc_en,
                            {mc.x + (narrow_modes ? 31.f : 11.f), mc.y + (narrow_modes ? 22.f : 30.f),
                             mc.w - (narrow_modes ? 58.f : 22.f), 16.f},
                            metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Ui, true);
        hits.push_back({BoardHit::Kind::OrchModeSelect, mc, m.id});
    }
    sy += mode_block_h + 14.f;

    // Step 2: Goal description + starter chips + multi-line textarea
    r.push_text(tr(state, "2. Describe the task", "2. タスク内容"), {sx0, sy},
                metrics::TEXT_UI_XS, th.text_secondary, FontStyle::UiSemiBold);
    sy += step_lbl_h + 6.f;

    float rx = sx0;
    for (const auto& rec : kStudioRecipes) {
        const char* rlbl = ja ? rec.label_ja : rec.label_en;
        const float rw = r.measure_text(rlbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 18.f;
        if (rx + rw > studio_card.right() - studio_pad) break;
        const Rect rc{rx, sy, rw, recipe_row_h};
        const bool hov = rc.contains(studio.mouse);
        const bool rec_active = (studio.active_recipe_id == rec.id);
        r.push_quad(rc,
                    rec_active ? th.accent.with_alpha(dark ? 0.16f : 0.11f)
                               : (hov ? th.list_hover : th.editor_bg),
                    12.f, 1.f,
                    rec_active ? th.accent.with_alpha(0.65f) : (hov ? th.border_heavy : th.border));
        routes_centered_text(r, rc, rlbl, metrics::TEXT_UI_2XS,
                             rec_active ? th.foreground : (hov ? th.foreground : th.text_secondary),
                             FontStyle::UiMedium);
        hits.push_back({BoardHit::Kind::OrchApplyRecipe, rc, rec.id});
        rx += rw + 6.f;
    }
    sy += recipe_row_h + 8.f;

    const Rect input_rc{sx0, sy, inner_w, input_h};
    studio.goal_input_rect = input_rc;
    r.push_quad(input_rc, th.editor_bg, 10.f, studio.goal_focused ? 1.5f : 1.f,
                studio.goal_focused ? th.border_focus : (show_err_hint ? th.warning : th.border));
    const std::string disp_goal = studio.goal_text + studio.goal_marked;
    const bool show_clear = !studio.goal_text.empty();
    const float clear_reserve = show_clear ? 28.f : 0.f;
    const Rect text_rc{input_rc.x + 12.f, input_rc.y + 9.f,
                       std::max(20.f, input_rc.w - 24.f - clear_reserve), input_h - 18.f};
    const float line_h = 17.f;
    if (disp_goal.empty()) {
        const char* ph = studio.mode == "pipeline"
            ? tr(state, "What should the team plan, build, and review? (⌘↵ to run, Enter for newline)",
                 "設計・実装・レビューしたい内容を入力 (⌘↵ で実行 / Enter で改行)")
            : (studio.mode == "fanout"
                   ? tr(state, "What should the agents tackle in parallel and compare? (⌘↵ to run)",
                        "並列で比較したい課題や調査内容を入力 (⌘↵ で実行 / Enter で改行)")
                   : tr(state, "What should the lead agent coordinate inside chat? (⌘↵ to start)",
                        "メインエージェントに委譲・統合させたい依頼を入力 (⌘↵ で開始 / Enter で改行)"));
        const auto ph_lines = wrap_text_to_width(r, ph, text_rc.w, metrics::TEXT_UI_SM, FontStyle::Ui, 3);
        for (size_t li = 0; li < ph_lines.size(); ++li) {
            r.push_clipped_text(ph_lines[li],
                                {text_rc.x, text_rc.y + static_cast<float>(li) * line_h, text_rc.w, line_h},
                                metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui, true);
        }
        if (studio.goal_focused) {
            r.push_quad({text_rc.x, text_rc.y + 1.f, 1.5f, 16.f}, th.foreground.mul_alpha(0.95f));
            if (state.window) state.window->set_ime_rect({text_rc.x, text_rc.y, 2.f, 18.f});
        }
    } else {
        auto lines = wrap_text_to_width(r, disp_goal, text_rc.w, metrics::TEXT_UI_SM, FontStyle::Ui, 4);
        if (studio.goal_selected_all && studio.goal_focused) {
            for (size_t li = 0; li < lines.size(); ++li) {
                const float lw = r.measure_text(lines[li], metrics::TEXT_UI_SM, FontStyle::Ui).w;
                r.push_quad({text_rc.x, text_rc.y + static_cast<float>(li) * line_h,
                             std::min(text_rc.w, std::max(8.f, lw + 2.f)), line_h},
                            th.accent.with_alpha(0.24f), 3.f);
            }
        }
        for (size_t li = 0; li < lines.size(); ++li) {
            r.push_clipped_text(lines[li],
                                {text_rc.x, text_rc.y + static_cast<float>(li) * line_h, text_rc.w, line_h},
                                metrics::TEXT_UI_SM, th.foreground, FontStyle::Ui, true);
        }
        if (!studio.goal_marked.empty() && !lines.empty()) {
            const float full_w = r.measure_text(lines.back(), metrics::TEXT_UI_SM, FontStyle::Ui).w;
            const float mk_w = r.measure_text(studio.goal_marked, metrics::TEXT_UI_SM, FontStyle::Ui).w;
            const float uy = text_rc.y + static_cast<float>(lines.size()) * line_h - 1.f;
            const float ux1 = std::min(text_rc.right(), text_rc.x + full_w);
            const float ux0 = std::max(text_rc.x, ux1 - mk_w);
            r.push_line({ux0, uy}, {ux1, uy}, 1.5f, th.accent);
        }
        if (studio.goal_focused && !lines.empty()) {
            const size_t last = lines.size() - 1;
            const float tw = r.measure_text(lines[last], metrics::TEXT_UI_SM, FontStyle::Ui).w;
            const float cx = std::min(text_rc.right() - 2.f, text_rc.x + tw);
            const float cy_caret = text_rc.y + static_cast<float>(last) * line_h + 1.f;
            r.push_quad({cx, cy_caret, 1.5f, 15.f}, th.foreground.mul_alpha(0.95f));
            if (state.window) state.window->set_ime_rect({cx, cy_caret, 2.f, 16.f});
        }
    }
    if (show_clear) {
        const Rect clr{input_rc.right() - 27.f, input_rc.y + 7.f, 20.f, 20.f};
        if (clr.contains(studio.mouse)) r.push_quad(clr, th.list_hover, 5.f);
        r.draw_icon(IconId::Close, clr.inset(5.f), th.text_tertiary);
        hits.push_back({BoardHit::Kind::OrchClearGoal, clr, ""});
    }
    hits.push_back({BoardHit::Kind::OrchGoalInput, input_rc, ""});
    sy += input_h;
    if (show_err_hint) {
        r.push_text(tr(state, "Enter a task description above before launching.",
                       "先にタスク内容を入力してください。"),
                    {sx0 + 2.f, sy + 3.f}, metrics::TEXT_UI_2XS, th.warning, FontStyle::UiMedium);
        sy += 18.f;
    }
    sy += 14.f;

    // Step 3: Assign agents & models
    r.push_text(tr(state, "3. Assign agents & models", "3. 担当エージェント・モデル"), {sx0, sy},
                metrics::TEXT_UI_XS, th.text_secondary, FontStyle::UiSemiBold);
    if (studio.mode == "pipeline" || studio.mode == "subagent") {
        const char* sync_lbl = tr(state, "Sync from Chat", "チャット設定を反映");
        const float sw = r.measure_text(sync_lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 26.f;
        const Rect sb{studio_card.right() - studio_pad - sw, sy - 3.f, sw, 21.f};
        r.push_quad(sb, sb.contains(studio.mouse) ? th.list_hover : th.btn_secondary_bg, 6.f, 1.f, th.border);
        r.draw_icon(IconId::Refresh, {sb.x + 7.f, sb.y + 5.f, 10.f, 10.f}, th.text_secondary);
        r.push_clipped_text(sync_lbl, {sb.x + 20.f, sb.y, sb.w - 24.f, sb.h},
                            metrics::TEXT_UI_2XS, th.text_secondary, FontStyle::UiMedium, true);
        hits.push_back({BoardHit::Kind::OrchSyncFromChat, sb, ""});
    } else if (studio.fanout_specs.size() < 4) {
        const char* add_lbl = tr(state, "+ Add Agent", "+ エージェント追加");
        const float aw = r.measure_text(add_lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 16.f;
        const Rect ab{studio_card.right() - studio_pad - aw, sy - 3.f, aw, 21.f};
        if (studio.open_picker_slot == "add_fanout") studio.picker_anchor = ab;
        r.push_quad(ab, ab.contains(studio.mouse) ? th.list_hover : th.btn_secondary_bg, 6.f, 1.f, th.border);
        routes_centered_text(r, ab, add_lbl, metrics::TEXT_UI_2XS, th.foreground, FontStyle::UiMedium);
        hits.push_back({BoardHit::Kind::OrchOpenTargetPicker, ab, "add_fanout"});
    }
    sy += step_lbl_h + 6.f;

    if (studio.mode == "pipeline") {
        const char* stage_names[3] = {
            tr(state, "1 · Plan", "1 · 設計"),
            tr(state, "2 · Implement", "2 · 実装"),
            tr(state, "3 · Review", "3 · レビュー"),
        };
        if (narrow_stages) {
            for (size_t i = 0; i < 3; ++i) {
                const Rect pr{sx0, sy + static_cast<float>(i) * 62.f, inner_w, 54.f};
                render_target_card(r, pr, state.cfg, stage_names[i], studio.stage_specs[i],
                                   "stage:" + std::to_string(i), studio, hits, ja, false, "");
            }
        } else {
            const float arrow_w = 22.f;
            const float card_w = (inner_w - 2.f * arrow_w) / 3.f;
            float sx = sx0;
            for (size_t i = 0; i < 3; ++i) {
                if (i > 0) {
                    routes_centered_text(r, {sx, sy, arrow_w, 54.f}, "→",
                                         metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui);
                    sx += arrow_w;
                }
                const Rect pr{sx, sy, card_w, 54.f};
                render_target_card(r, pr, state.cfg, stage_names[i], studio.stage_specs[i],
                                   "stage:" + std::to_string(i), studio, hits, ja, false, "");
                sx += card_w;
            }
        }
        sy += step3_h;
    } else if (studio.mode == "fanout") {
        const float col_gap = 10.f;
        const float card_w = (inner_w - col_gap) * 0.5f;
        const size_t n = studio.fanout_specs.size();
        const bool can_remove = (n > 2);
        for (size_t i = 0; i < n; ++i) {
            const size_t row_i = i / 2;
            const size_t col_i = i % 2;
            const float cx = sx0 + static_cast<float>(col_i) * (card_w + col_gap);
            const float cy = sy + static_cast<float>(row_i) * 62.f;
            const std::string cap = (ja ? "エージェント " : "Agent ") + std::to_string(i + 1);
            render_target_card(r, {cx, cy, card_w, 54.f}, state.cfg, cap, studio.fanout_specs[i],
                               "fanout:" + std::to_string(i), studio, hits, ja,
                               can_remove, std::to_string(i));
        }
        const int cand_rows = static_cast<int>((n + 1) / 2);
        sy += static_cast<float>(cand_rows) * 54.f + static_cast<float>(std::max(0, cand_rows - 1)) * 8.f;
        if (studio.include_synthesizer) {
            sy += 10.f;
            routes_centered_text(r, {sx0, sy, 22.f, 54.f}, "→",
                                 metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui);
            const char* syn_cap = tr(state, "Synthesizer · Compare & recommend", "比較・統合担当");
            render_target_card(r, {sx0 + 24.f, sy, std::max(140.f, inner_w - 24.f), 54.f},
                               state.cfg, syn_cap, studio.synth_spec, "synth",
                               studio, hits, ja, false, "");
            sy += 54.f;
        }
    } else {
        // Subagent Chat: Lead agent card -> toggleable helper harness pills
        const float lead_w = narrow_stages ? inner_w : 200.f;
        render_target_card(r, {sx0, sy, lead_w, 54.f}, state.cfg,
                           tr(state, "Lead agent", "メイン担当"), studio.lead_spec, "lead",
                           studio, hits, ja, false, "");
        float hx = narrow_stages ? sx0 : (sx0 + lead_w + 28.f);
        float hy = narrow_stages ? (sy + 64.f) : sy;
        if (!narrow_stages) {
            routes_centered_text(r, {sx0 + lead_w + 2.f, sy, 24.f, 54.f}, "→",
                                 metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui);
        }
        r.push_text(tr(state, "Helper agents the lead can delegate to:", "委譲先として使えるエージェント:"),
                    {hx, hy}, metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::UiMedium);
        hy += 18.f;
        float px = hx;
        const float max_x = studio_card.right() - studio_pad;
        for (const auto& bid : avail_harnesses) {
            const bool on = studio.subagent_helpers.count(bid) != 0;
            const std::string hname = harness_label_short(bid);
            const float pw = 38.f + r.measure_text(hname, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 16.f;
            if (px > hx && px + pw > max_x) {
                px = hx;
                hy += 36.f;
            }
            const Rect pr{px, hy, std::min(pw, max_x - px), 30.f};
            r.push_quad(pr, on ? th.foreground.with_alpha(dark ? 0.12f : 0.08f) : th.btn_secondary_bg,
                        15.f, 1.f, on ? th.border_heavy : th.border);
            r.draw_provider_badge(bid, {pr.x + 10.f, pr.y + 8.f, 13.f, 13.f},
                                  harness_badge_color(bid, th));
            r.push_clipped_text(hname, {pr.x + 28.f, pr.y, std::max(10.f, pr.w - 46.f), pr.h},
                                metrics::TEXT_UI_XS, on ? th.foreground : th.text_tertiary,
                                FontStyle::UiMedium, true);
            if (on) r.draw_icon(IconId::Check, {pr.right() - 16.f, pr.y + 10.f, 10.f, 10.f}, th.foreground);
            hits.push_back({BoardHit::Kind::OrchToggleFanoutHarness, pr, bid});
            px += pr.w + 6.f;
        }
        sy += step3_h;
    }

    if (warn_h > 0.f) {
        sy += 8.f;
        const Rect wb{sx0, sy, inner_w, warn_h};
        r.push_quad(wb, th.warning.with_alpha(0.09f), 8.f, 1.f, th.warning.with_alpha(0.38f));
        const char* set_lbl = tr(state, "Open Providers →", "プロバイダ設定 →");
        const float sw = r.measure_text(set_lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 16.f;
        const Rect sb{wb.right() - sw - 8.f, wb.y + 7.f, sw, 22.f};
        if (!not_ready_summary.empty()) {
            r.push_quad(sb, th.btn_secondary_bg, 6.f, 1.f, th.warning.with_alpha(0.45f));
            routes_centered_text(r, sb, set_lbl, metrics::TEXT_UI_2XS, th.warning, FontStyle::UiMedium);
            hits.push_back({BoardHit::Kind::OrchOpenProviderSettings, sb, ""});
        }
        const std::string wmsg = !not_ready_summary.empty()
            ? ((ja ? "未設定の担当: " : "Needs setup: ") + not_ready_summary)
            : std::string(tr(state,
                             "Selected lead agent cannot spawn subagents. Pick Claude, Codex, Antigravity, or Native.",
                             "選択中のメイン担当はサブエージェントを起動できません。Claude・Codex・Antigravity・Native 等を選んでください。"));
        const float msg_w = !not_ready_summary.empty() ? std::max(20.f, sb.x - wb.x - 16.f) : (wb.w - 20.f);
        r.push_clipped_text(wmsg, {wb.x + 10.f, wb.y, msg_w, wb.h},
                            metrics::TEXT_UI_2XS, th.warning, FontStyle::UiMedium, true);
        sy += warn_h;
    }

    // Divider before footer
    sy += 14.f;
    r.push_quad({sx0, sy, inner_w, 1.f}, th.surface_divider);
    sy += 13.f;

    // Footer options (left) + CTA (right; stacks cleanly on narrow widths)
    const char* cta_lbl = studio.mode == "pipeline"
        ? tr(state, "Run Pipeline  ⌘↵", "パイプライン実行  ⌘↵")
        : (studio.mode == "fanout"
               ? tr(state, "Compare in Parallel  ⌘↵", "並列比較を実行  ⌘↵")
               : tr(state, "Start Subagent Chat  ⌘↵", "チャットで開始  ⌘↵"));
    const float cta_w = narrow_footer
        ? inner_w
        : std::max(158.f, r.measure_text(cta_lbl, metrics::TEXT_UI_XS, FontStyle::UiSemiBold).w + 28.f);
    const Rect cta_rc = narrow_footer
        ? Rect{sx0, sy + 42.f, inner_w, 34.f}
        : Rect{studio_card.right() - studio_pad - cta_w, sy, cta_w, foot_h};
    r.push_quad(cta_rc, cta_rc.contains(studio.mouse) ? Color::mix(th.btn_primary_bg, th.btn_primary_fg, 0.12f) : th.btn_primary_bg, 8.f);
    routes_centered_text(r, cta_rc, cta_lbl, metrics::TEXT_UI_XS, th.btn_primary_fg, FontStyle::UiSemiBold);
    hits.push_back({BoardHit::Kind::OrchLaunchStudio, cta_rc, ""});

    float fx = sx0;
    const float opts_right = narrow_footer ? (sx0 + inner_w) : (cta_rc.x - 12.f);
    {
        const char* wt_lbl = studio.mode == "pipeline"
            ? tr(state, "Separate git branch", "別ブランチで実行")
            : (studio.mode == "fanout"
                   ? tr(state, "Isolated branch per agent", "エージェントごとに別ブランチ")
                   : tr(state, "Isolate helper edits", "編集をWorktreeに隔離"));
        const float wtw = 22.f + r.measure_text(wt_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 6.f;
        const Rect wtr{fx, sy + 2.f, std::min(wtw, std::max(40.f, opts_right - fx)), 20.f};
        const Rect cb{wtr.x + 1.f, wtr.y + 4.f, 12.f, 12.f};
        const bool wt_on = studio.use_worktrees && is_git_repo;
        r.push_quad(cb, wt_on ? th.accent : Color{}, 3.f, 1.f,
                    wt_on ? th.accent : th.text_tertiary);
        if (wt_on) r.draw_icon(IconId::Check, cb.inset(1.5f), th.on_accent());
        r.push_clipped_text(wt_lbl, {cb.right() + 6.f, wtr.y, std::max(10.f, wtr.right() - cb.right() - 6.f), wtr.h},
                            metrics::TEXT_UI_XS, is_git_repo ? th.foreground : th.text_tertiary,
                            FontStyle::UiMedium, true);
        if (is_git_repo) hits.push_back({BoardHit::Kind::OrchToggleWorktrees, wtr, ""});
        const char* wt_sub = !is_git_repo
            ? tr(state, "Not a git repository", "Gitリポジトリ外のため無効")
            : (studio.mode == "pipeline"
                   ? tr(state, "Worker edits & Reviewer checks one worktree", "実装とレビューが専用Worktreeを共有")
                   : (studio.mode == "fanout"
                          ? tr(state, "Prevents file conflicts between agents", "エージェント間のファイル競合を防止")
                          : tr(state, "Passes worktree: true to mutating helpers", "変更するサブエージェントに worktree を指定")));
        r.push_clipped_text(wt_sub, {cb.right() + 6.f, sy + 21.f, std::max(10.f, opts_right - (cb.right() + 6.f)), 14.f},
                            metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Ui, true);
        fx = wtr.right() + 14.f;
    }
    if (studio.mode == "fanout" && fx + 120.f < opts_right) {
        const char* syn_lbl = tr(state, "Synthesize results", "結果を比較・統合");
        const float sw = 22.f + r.measure_text(syn_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 6.f;
        const Rect sr{fx, sy + 2.f, std::min(sw, opts_right - fx), 20.f};
        const Rect cb{sr.x + 1.f, sr.y + 4.f, 12.f, 12.f};
        r.push_quad(cb, studio.include_synthesizer ? th.accent : Color{}, 3.f, 1.f,
                    studio.include_synthesizer ? th.accent : th.text_tertiary);
        if (studio.include_synthesizer) r.draw_icon(IconId::Check, cb.inset(1.5f), th.on_accent());
        r.push_clipped_text(syn_lbl, {cb.right() + 6.f, sr.y, std::max(10.f, sr.right() - cb.right() - 6.f), sr.h},
                            metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);
        hits.push_back({BoardHit::Kind::OrchToggleSynthesize, sr, ""});
    }

    y += studio_h + 22.f;

    // ── Runs History Section ───────────────────────────────────────────────
    auto orch = state.ensure_orchestrator();
    auto all_runs = orch ? orch->list_runs() : std::vector<OrchestrationRun>{};
    size_t running_n = 0, completed_n = 0, failed_n = 0, finished_n = 0;
    for (const auto& run : all_runs) {
        if (run.status == TaskStatus::Running) ++running_n;
        else ++finished_n;
        if (run.status == TaskStatus::Completed) ++completed_n;
        if (run.status == TaskStatus::Failed) ++failed_n;
    }
    std::vector<OrchestrationRun> runs;
    for (const auto& run : all_runs) {
        if (studio.runs_filter == "active" && run.status != TaskStatus::Running) continue;
        if (studio.runs_filter == "completed" && run.status != TaskStatus::Completed) continue;
        if (studio.runs_filter == "failed" && run.status != TaskStatus::Failed) continue;
        runs.push_back(run);
    }
    {
        const char* hdr = tr(state, "Runs", "実行履歴");
        r.push_text(hdr, {content.x, y + 2.f}, metrics::TEXT_UI_SM, th.foreground, FontStyle::UiSemiBold);
        float rx_left = content.x + r.measure_text(hdr, metrics::TEXT_UI_SM, FontStyle::UiSemiBold).w + 12.f;

        auto draw_filter = [&](const char* fid, const std::string& lbl) {
            const bool active = (studio.runs_filter == fid);
            const float fw = r.measure_text(lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 14.f;
            const Rect fr{rx_left, y, fw, 21.f};
            r.push_quad(fr, active ? th.foreground.with_alpha(dark ? 0.14f : 0.10f) : Color{},
                        10.5f, active ? 0.f : 1.f, th.border.with_alpha(0.75f));
            routes_centered_text(r, fr, lbl, metrics::TEXT_UI_2XS,
                                 active ? th.foreground : th.text_tertiary, FontStyle::UiMedium);
            hits.push_back({BoardHit::Kind::OrchFilterRuns, fr, fid});
            rx_left += fw + 5.f;
        };
        draw_filter("all", (ja ? "すべて " : "All ") + std::to_string(all_runs.size()));
        draw_filter("active", (ja ? "実行中 " : "Active ") + std::to_string(running_n));
        draw_filter("completed", (ja ? "完了 " : "Done ") + std::to_string(completed_n));
        draw_filter("failed", (ja ? "失敗 " : "Failed ") + std::to_string(failed_n));

        float r_end = content.right();
        if (finished_n > 0) {
            const char* clr_lbl = tr(state, "Clear finished", "終了済みを削除");
            const float cw = r.measure_text(clr_lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 16.f;
            const Rect clr_rc{r_end - cw, y - 1.f, cw, 22.f};
            r.push_quad(clr_rc, clr_rc.contains(studio.mouse) ? th.list_hover : th.btn_secondary_bg,
                        6.f, 1.f, th.border);
            routes_centered_text(r, clr_rc, clr_lbl, metrics::TEXT_UI_2XS, th.text_secondary, FontStyle::UiMedium);
            hits.push_back({BoardHit::Kind::OrchClearFinished, clr_rc, ""});
        }
    }
    y += 28.f;

    if (runs.empty()) {
        Rect empty_card = {content.x, y, content.w, 54.f};
        r.push_quad(empty_card, th.card_bg.with_alpha(glass_on ? (dark ? 0.6f : 0.78f) : 1.f),
                    10.f, 1.f, th.border);
        r.push_clipped_text(
            all_runs.empty()
                ? tr(state, "No runs yet. Choose a starter template or describe a task above to begin.",
                     "まだ実行履歴がありません。上のテンプレートかタスク入力から開始してください。")
                : tr(state, "No runs match the selected filter.",
                     "このフィルタに一致する実行履歴はありません。"),
            {empty_card.x + 14.f, empty_card.y, empty_card.w - 28.f, empty_card.h},
            metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui, true);
        y += 66.f;
    } else {
        struct LaidChip {
            size_t task_idx;
            Rect rect;
            bool show_sep;
            const char* sep;
            Point sep_pos;
        };
        size_t shown = 0;
        const uint64_t now_ms = unix_time_ms();
        for (const auto& run : runs) {
            if (shown >= 20) break;
            ++shown;

            const TaskRunState* selected_task = nullptr;
            const TaskRunState* first_failed = nullptr;
            std::string first_branch;
            bool is_fanout = (run.name.find("Fan-Out") != std::string::npos);
            size_t done_steps = 0;
            for (const auto& t : run.tasks) {
                if (studio.selected_stage_key == run.run_id + ":" + t.id) selected_task = &t;
                if (!first_failed && t.status == TaskStatus::Failed && !t.error.empty()) first_failed = &t;
                if (first_branch.empty() && !t.branch.empty()) first_branch = t.branch;
                if (t.role == "candidate") is_fanout = true;
                if (t.status == TaskStatus::Completed) ++done_steps;
            }
            const bool show_fail_summary = (!selected_task && first_failed != nullptr);
            const bool show_wt_cleanup = (run.status != TaskStatus::Running &&
                                          has_live_worktree(run, studio.cleaned_worktree_runs));

            // Pre-layout wrapped stage stepper chips.
            std::vector<LaidChip> chips;
            const float chip_h = 30.f;
            const float row_gap = 6.f;
            const float avail_chip_w = std::max(120.f, content.w - 28.f);
            float cx = 0.f;
            float cy_rel = 0.f;
            for (size_t ti = 0; ti < run.tasks.size(); ++ti) {
                const auto& t = run.tasks[ti];
                const std::string dur = t.status == TaskStatus::Skipped
                                            ? std::string(ja ? "スキップ" : "Skipped")
                                            : format_task_duration_short(t);
                const std::string stitle = orch_stage_short_title(t, ja);
                const std::string target_lbl = orch_task_target_label(t, ja);
                std::string chip_txt = stitle + " · " + target_lbl;
                if (!dur.empty()) chip_txt += " · " + dur;
                const float cw = std::min({290.f, avail_chip_w,
                    r.measure_text(chip_txt, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 48.f});
                bool show_sep = (ti > 0);
                const char* sep_str = (is_fanout && t.role != "synthesizer") ? "∥" : "→";
                const float sep_w = show_sep ? 18.f : 0.f;
                if (ti > 0 && cx + sep_w + cw > avail_chip_w) {
                    cx = 0.f;
                    cy_rel += chip_h + row_gap;
                    show_sep = false;
                }
                LaidChip lc{};
                lc.task_idx = ti;
                lc.show_sep = show_sep;
                lc.sep = sep_str;
                lc.sep_pos = {cx, cy_rel};
                if (show_sep) cx += sep_w;
                lc.rect = {cx, cy_rel, cw, chip_h};
                chips.push_back(lc);
                cx += cw + 4.f;
            }
            const float stage_band_h = run.tasks.empty() ? 8.f : (cy_rel + chip_h + 10.f);

            // Pre-wrap drawer error & output lines so drawer height fits exactly.
            float drawer_h = 0.f;
            std::vector<std::string> err_lines;
            std::vector<std::string> out_lines;
            float err_box_h = 0.f;
            if (selected_task) {
                const float d_inner_w = std::max(100.f, content.w - 48.f);
                drawer_h = 44.f;
                if (!selected_task->branch.empty() || !selected_task->cwd.empty()) drawer_h += 18.f;
                if (!selected_task->error.empty()) {
                    const bool auth_err = error_mentions_auth(selected_task->error);
                    err_lines = wrap_text_to_width(
                        r, selected_task->error,
                        auth_err ? std::max(80.f, d_inner_w - 150.f) : (d_inner_w - 16.f),
                        metrics::TEXT_UI_XS, FontStyle::Mono, 4);
                    err_box_h = std::max(30.f, static_cast<float>(err_lines.size()) * 16.f + 12.f);
                    drawer_h += err_box_h + 8.f;
                }
                if (!selected_task->output.empty()) {
                    out_lines = wrap_text_to_width(r, selected_task->output, d_inner_w,
                                                   metrics::TEXT_UI_2XS, FontStyle::Mono, 12);
                    drawer_h += static_cast<float>(out_lines.size()) * 15.f + 10.f;
                }
                drawer_h += 34.f;
            }

            const float header_h = 46.f;
            const float fail_h = show_fail_summary ? 26.f : 0.f;
            const float card_h = header_h + stage_band_h + fail_h + drawer_h + 8.f;
            Rect card = {content.x, y, content.w, card_h};
            Color sc = orch_status_color(run.status, th);
            r.push_quad(card, th.card_bg.with_alpha(glass_on ? (dark ? 0.66f : 0.84f) : 1.f),
                        11.f, 1.f, th.border);
            // Subtle left status stripe.
            r.push_quad({card.x + 1.f, card.y + 10.f, 3.f, std::max(12.f, card.h - 20.f)},
                        sc.with_alpha(run.status == TaskStatus::Cancelled ? 0.45f : 0.85f), 1.5f);

            // Row 1: status mark + bold task goal + right action buttons
            if (run.status == TaskStatus::Running) {
                r.draw_icon(IconId::Spinner, {card.x + 14.f, card.y + 12.f, 13.f, 13.f},
                            th.accent, r.animation_time() * 1.4f);
            } else if (run.status == TaskStatus::Completed) {
                r.draw_icon(IconId::Check, {card.x + 14.f, card.y + 12.f, 13.f, 13.f}, th.success);
            } else {
                r.push_quad({card.x + 16.f, card.y + 15.f, 8.f, 8.f}, sc, 4.f);
            }

            float ax = card.right() - 10.f;
            if (run.status != TaskStatus::Running) {
                const Rect rm_btn{ax - 24.f, card.y + 8.f, 24.f, 24.f};
                r.push_quad(rm_btn, rm_btn.contains(studio.mouse) ? th.list_hover : th.btn_secondary_bg,
                            6.f, 1.f, th.border);
                r.draw_icon(IconId::Close, rm_btn.inset(6.f), th.text_tertiary);
                hits.push_back({BoardHit::Kind::OrchRemoveRun, rm_btn, run.run_id});
                ax = rm_btn.x - 6.f;

                if (show_wt_cleanup) {
                    const char* clean_lbl = tr(state, "Remove WT", "WT削除");
                    const float clw = r.measure_text(clean_lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 14.f;
                    const Rect cl_btn{ax - clw, card.y + 8.f, clw, 24.f};
                    r.push_quad(cl_btn, cl_btn.contains(studio.mouse) ? th.list_hover : th.btn_secondary_bg,
                                6.f, 1.f, th.border);
                    routes_centered_text(r, cl_btn, clean_lbl, metrics::TEXT_UI_2XS, th.text_secondary, FontStyle::UiMedium);
                    hits.push_back({BoardHit::Kind::OrchCleanupRun, cl_btn, run.run_id});
                    ax = cl_btn.x - 6.f;
                }

                const char* ret_lbl = tr(state, "Retry", "再実行");
                const float rtw = r.measure_text(ret_lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 14.f;
                const Rect rt_btn{ax - rtw, card.y + 8.f, rtw, 24.f};
                r.push_quad(rt_btn, rt_btn.contains(studio.mouse) ? th.list_hover : th.btn_secondary_bg,
                            6.f, 1.f, th.border);
                routes_centered_text(r, rt_btn, ret_lbl, metrics::TEXT_UI_2XS, th.foreground, FontStyle::UiMedium);
                hits.push_back({BoardHit::Kind::OrchRetryRun, rt_btn, run.run_id});
                ax = rt_btn.x - 6.f;

                const char* load_lbl = tr(state, "Load", "再編集");
                const float lw = r.measure_text(load_lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 14.f;
                const Rect ld_btn{ax - lw, card.y + 8.f, lw, 24.f};
                r.push_quad(ld_btn, ld_btn.contains(studio.mouse) ? th.list_hover : th.btn_secondary_bg,
                            6.f, 1.f, th.border);
                routes_centered_text(r, ld_btn, load_lbl, metrics::TEXT_UI_2XS, th.text_secondary, FontStyle::UiMedium);
                hits.push_back({BoardHit::Kind::OrchLoadRunIntoStudio, ld_btn, run.run_id});
                ax = ld_btn.x - 10.f;
            } else {
                const char* stop_lbl = tr(state, "Stop", "停止");
                const float stw = r.measure_text(stop_lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 18.f;
                const Rect st_btn{ax - stw, card.y + 8.f, stw, 24.f};
                r.push_quad(st_btn, th.destructive.with_alpha(0.14f), 6.f, 1.f, th.destructive.with_alpha(0.42f));
                routes_centered_text(r, st_btn, stop_lbl, metrics::TEXT_UI_2XS, th.destructive, FontStyle::UiMedium);
                hits.push_back({BoardHit::Kind::OrchCancelRun, st_btn, run.run_id});
                ax = st_btn.x - 10.f;
            }

            const std::string headline = run.goal.empty() ? run.name : run.goal;
            r.push_clipped_text(headline, {card.x + 32.f, card.y + 9.f, std::max(40.f, ax - (card.x + 32.f)), 18.f},
                                metrics::TEXT_UI_SM, th.foreground, FontStyle::UiSemiBold, true);

            // Row 2: mode pill · status · relative time · branch pill
            float mx = card.x + 32.f;
            const float my = card.y + 28.f;
            const char* mode_pill = is_fanout ? tr(state, "Parallel", "並列比較")
                                              : tr(state, "Pipeline", "パイプライン");
            const float mpw = r.measure_text(mode_pill, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 12.f;
            const Rect mpr{mx, my, mpw, 16.f};
            r.push_quad(mpr, th.foreground.with_alpha(dark ? 0.08f : 0.06f), 8.f);
            routes_centered_text(r, mpr, mode_pill, metrics::TEXT_UI_2XS, th.text_secondary, FontStyle::UiMedium);
            mx = mpr.right() + 8.f;

            std::string meta = orch_status_label(run.status, ja);
            if (run.status == TaskStatus::Running && !run.tasks.empty()) {
                meta += ja ? (" · ステップ " + std::to_string(std::min(done_steps + 1, run.tasks.size())) + "/" + std::to_string(run.tasks.size()))
                           : (" · Step " + std::to_string(std::min(done_steps + 1, run.tasks.size())) + "/" + std::to_string(run.tasks.size()));
            }
            const float mtw = r.measure_text(meta, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w;
            r.push_text(meta, {mx, my + 2.f}, metrics::TEXT_UI_2XS, sc, FontStyle::UiMedium);
            mx += mtw + 8.f;

            const std::string rel = format_run_relative_time_loc(run.created_at, now_ms, ja);
            if (!rel.empty()) {
                const std::string rtxt = "· " + rel;
                const float rw = r.measure_text(rtxt, metrics::TEXT_UI_2XS, FontStyle::Ui).w;
                r.push_text(rtxt, {mx, my + 2.f}, metrics::TEXT_UI_2XS, th.text_tertiary);
                mx += rw + 8.f;
            }
            if (!first_branch.empty() && mx + 80.f < card.right() - 16.f) {
                const float bw = std::min(card.right() - 16.f - mx,
                                          r.measure_text(first_branch, metrics::TEXT_UI_2XS, FontStyle::Mono).w + 26.f);
                const Rect br{mx, my, bw, 16.f};
                r.push_quad(br, th.foreground.with_alpha(dark ? 0.06f : 0.045f), 8.f, 1.f, th.border);
                r.draw_icon(IconId::GitBranch, {br.x + 5.f, br.y + 3.f, 10.f, 10.f}, th.text_tertiary);
                r.push_clipped_text(first_branch, {br.x + 17.f, br.y, std::max(10.f, br.w - 24.f), br.h},
                                    metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Mono, true);
            }

            // Row 3: Wrapped clickable stage stepper chips
            const float base_x = card.x + 14.f;
            const float base_y = card.y + header_h + 4.f;
            for (const auto& lc : chips) {
                const auto& t = run.tasks[lc.task_idx];
                if (lc.show_sep) {
                    routes_centered_text(r, {base_x + lc.sep_pos.x, base_y + lc.sep_pos.y, 16.f, chip_h},
                                         lc.sep, metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Ui);
                }
                const Rect chip{base_x + lc.rect.x, base_y + lc.rect.y, lc.rect.w, lc.rect.h};
                const std::string dur = t.status == TaskStatus::Skipped
                                            ? std::string(ja ? "スキップ" : "Skipped")
                                            : format_task_duration_short(t);
                std::string chip_txt = orch_stage_short_title(t, ja) + " · " + orch_task_target_label(t, ja);
                if (!dur.empty()) chip_txt += " · " + dur;
                const Color tsc = orch_status_color(t.status, th);
                const bool is_sel = (selected_task == &t);
                const bool chov = chip.contains(studio.mouse);
                r.push_quad(chip, is_sel ? th.list_active : (chov ? th.list_hover : th.btn_secondary_bg),
                            8.f, is_sel ? 1.5f : 1.f,
                            is_sel ? th.border_focus : (chov ? th.border_heavy : tsc.with_alpha(0.45f)));
                if (t.status == TaskStatus::Running) {
                    r.draw_icon(IconId::Spinner, {chip.x + 7.f, chip.y + 9.f, 12.f, 12.f},
                                th.accent, r.animation_time() * 1.4f);
                } else if (t.status == TaskStatus::Completed) {
                    r.draw_icon(IconId::Check, {chip.x + 7.f, chip.y + 9.f, 11.f, 11.f}, th.success);
                } else {
                    r.push_quad({chip.x + 9.f, chip.y + 12.f, 6.f, 6.f}, tsc, 3.f);
                }
                const std::string brand = orch_task_brand(t);
                r.draw_provider_badge(brand, {chip.x + 22.f, chip.y + 9.f, 12.f, 12.f},
                                      harness_badge_color(brand, th));
                r.push_clipped_text(chip_txt, {chip.x + 38.f, chip.y, std::max(10.f, chip.w - 44.f), chip.h},
                                    metrics::TEXT_UI_2XS,
                                    t.status == TaskStatus::Skipped ? th.text_tertiary : th.foreground,
                                    FontStyle::UiMedium, true);
                hits.push_back({BoardHit::Kind::OrchSelectStage, chip, run.run_id + ":" + t.id});
            }

            // Failure preview bar when collapsed
            float dy = base_y + stage_band_h;
            if (show_fail_summary) {
                const Rect fbar{card.x + 14.f, dy, card.w - 28.f, 20.f};
                if (fbar.contains(studio.mouse)) r.push_quad(fbar, th.destructive.with_alpha(0.08f), 5.f);
                const char* insp_lbl = tr(state, "Inspect ▾", "詳細 ▾");
                const float iw = r.measure_text(insp_lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 8.f;
                r.push_text(insp_lbl, {fbar.right() - iw, fbar.y + 3.f}, metrics::TEXT_UI_2XS,
                            th.destructive, FontStyle::UiMedium);
                const std::string fmsg = orch_stage_short_title(*first_failed, ja) + ": " +
                                         workflow_error_snippet(first_failed->error);
                r.push_clipped_text(fmsg, {fbar.x + 6.f, fbar.y, std::max(20.f, fbar.w - iw - 14.f), fbar.h},
                                    metrics::TEXT_UI_2XS, th.destructive, FontStyle::Ui, true);
                hits.push_back({BoardHit::Kind::OrchSelectStage, fbar, run.run_id + ":" + first_failed->id});
                dy += fail_h;
            }

            // Inline Stage Inspector Drawer
            if (selected_task) {
                const Rect drawer{card.x + 12.f, dy, card.w - 24.f, drawer_h - 4.f};
                r.push_quad(drawer, th.code_block_bg, 9.f, 1.f, th.border);
                float iy = drawer.y + 10.f;
                const std::string dur_s = format_task_duration_short(*selected_task);
                std::string meta_line = selected_task->title + "  ·  " +
                                        orch_task_target_label(*selected_task, ja) +
                                        "  ·  " + orch_status_label(selected_task->status, ja);
                if (!dur_s.empty()) meta_line += "  ·  " + dur_s;
                const std::string rid_short = short_run_id(run.run_id);
                const float rid_w = r.measure_text(rid_short, metrics::TEXT_UI_2XS, FontStyle::Mono).w;
                r.push_text(rid_short, {drawer.right() - 12.f - rid_w, iy + 1.f},
                            metrics::TEXT_UI_2XS, th.text_tertiary.with_alpha(0.75f), FontStyle::Mono);
                r.push_clipped_text(meta_line,
                                    {drawer.x + 12.f, iy, std::max(40.f, drawer.w - rid_w - 36.f), 16.f},
                                    metrics::TEXT_UI_XS, th.foreground, FontStyle::UiSemiBold, true);
                iy += 20.f;
                if (!selected_task->branch.empty() || !selected_task->cwd.empty()) {
                    const std::string loc_line = !selected_task->branch.empty()
                        ? (std::string(tr(state, "Branch: ", "ブランチ: ")) + selected_task->branch)
                        : selected_task->cwd.string();
                    float loc_right = drawer.right() - 12.f;
                    if (!selected_task->branch.empty()) {
                        const char* cp_br = tr(state, "Copy branch", "ブランチ名コピー");
                        const float cpw = r.measure_text(cp_br, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 12.f;
                        const Rect cpb{loc_right - cpw, iy - 1.f, cpw, 16.f};
                        r.push_quad(cpb, cpb.contains(studio.mouse) ? th.list_hover : th.btn_secondary_bg,
                                    4.f, 1.f, th.border);
                        routes_centered_text(r, cpb, cp_br, metrics::TEXT_UI_2XS, th.text_secondary, FontStyle::UiMedium);
                        hits.push_back({BoardHit::Kind::CopyText, cpb, selected_task->branch});
                        loc_right = cpb.x - 8.f;
                    }
                    r.push_clipped_text(loc_line, {drawer.x + 12.f, iy, std::max(20.f, loc_right - (drawer.x + 12.f)), 14.f},
                                        metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Mono, true);
                    iy += 18.f;
                }
                if (!selected_task->error.empty()) {
                    const bool auth_err = error_mentions_auth(selected_task->error);
                    const Rect err_rc{drawer.x + 12.f, iy, drawer.w - 24.f, err_box_h};
                    r.push_quad(err_rc, th.destructive.with_alpha(0.09f), 6.f, 1.f,
                                th.destructive.with_alpha(0.35f));
                    float err_text_w = err_rc.w - 16.f;
                    if (auth_err) {
                        const char* fix_lbl = tr(state, "Open Providers →", "プロバイダ設定 →");
                        const float fw = r.measure_text(fix_lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 14.f;
                        const Rect fb{err_rc.right() - fw - 8.f, err_rc.y + (err_rc.h - 20.f) * 0.5f, fw, 20.f};
                        r.push_quad(fb, th.btn_secondary_bg, 5.f, 1.f, th.destructive.with_alpha(0.45f));
                        routes_centered_text(r, fb, fix_lbl, metrics::TEXT_UI_2XS, th.destructive, FontStyle::UiMedium);
                        hits.push_back({BoardHit::Kind::OrchOpenProviderSettings, fb, ""});
                        err_text_w = std::max(40.f, fb.x - err_rc.x - 16.f);
                    }
                    float ey = err_rc.y + 6.f;
                    for (const auto& el : err_lines) {
                        r.push_clipped_text(el, {err_rc.x + 8.f, ey, err_text_w, 15.f},
                                            metrics::TEXT_UI_XS, th.destructive, FontStyle::Mono, true);
                        ey += 16.f;
                    }
                    iy += err_box_h + 8.f;
                }
                if (!out_lines.empty()) {
                    for (const auto& ol : out_lines) {
                        r.push_clipped_text(ol, {drawer.x + 12.f, iy, drawer.w - 24.f, 14.f},
                                            metrics::TEXT_UI_2XS, th.text_secondary, FontStyle::Mono, true);
                        iy += 15.f;
                    }
                }
                float bx = drawer.x + 12.f;
                if (!selected_task->session_id.empty()) {
                    const char* olbl = tr(state, "Open Thread ↗", "スレッドを開く ↗");
                    const float ow = r.measure_text(olbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 18.f;
                    const Rect ob{bx, drawer.bottom() - 28.f, ow, 22.f};
                    r.push_quad(ob, th.btn_primary_bg, 6.f);
                    routes_centered_text(r, ob, olbl, metrics::TEXT_UI_2XS, th.btn_primary_fg, FontStyle::UiMedium);
                    hits.push_back({BoardHit::Kind::OpenThread, ob, selected_task->session_id});
                    bx = ob.right() + 6.f;
                }
                if (!selected_task->branch.empty()) {
                    const char* dlbl = tr(state, "Review Diff", "差分を見る");
                    const float dw = r.measure_text(dlbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 18.f;
                    const Rect db{bx, drawer.bottom() - 28.f, dw, 22.f};
                    r.push_quad(db, th.btn_secondary_bg, 6.f, 1.f, th.border);
                    routes_centered_text(r, db, dlbl, metrics::TEXT_UI_2XS, th.foreground, FontStyle::UiMedium);
                    hits.push_back({BoardHit::Kind::OrchOpenStageDiff, db, run.run_id + ":" + selected_task->id});
                    bx = db.right() + 6.f;
                }
                const std::string& copy_src = !selected_task->output.empty() ? selected_task->output : selected_task->error;
                if (!copy_src.empty()) {
                    const char* clbl = tr(state, "Copy Output", "出力をコピー");
                    const float cw = r.measure_text(clbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w + 18.f;
                    const Rect cb{bx, drawer.bottom() - 28.f, cw, 22.f};
                    r.push_quad(cb, th.btn_secondary_bg, 6.f, 1.f, th.border);
                    routes_centered_text(r, cb, clbl, metrics::TEXT_UI_2XS, th.foreground, FontStyle::UiMedium);
                    hits.push_back({BoardHit::Kind::CopyText, cb, copy_src});
                }
            }
            y += card_h + 10.f;
        }
    }

    // ── Workspace Workflow Files & History ─────────────────────────────────
    std::vector<std::filesystem::path> wf_paths = studio.pinned_workflow_files;
    if (!state.active_cwd.empty()) {
        std::error_code ec;
        for (auto it = std::filesystem::directory_iterator(state.active_cwd, ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            const std::string ext = it->path().extension().string();
            if (ext == ".yaml" || ext == ".yml" || ext == ".json" || ext == ".toml") {
                if (std::find(wf_paths.begin(), wf_paths.end(), it->path()) == wf_paths.end()) {
                    wf_paths.push_back(it->path());
                }
            }
        }
    }
    std::vector<std::pair<std::filesystem::path, WorkflowDef>> valid_wfs;
    for (const auto& p : wf_paths) {
        auto wf = load_workflow_file(p);
        if (wf.ok) valid_wfs.emplace_back(p, std::move(wf.value()));
    }
    const auto wf_runs = workflow_runs_snapshot(state);
    y += 10.f;
    if (valid_wfs.empty() && wf_runs.empty() && !studio.workflow_files_expanded) {
        const Rect bar{content.x, y, content.w, 34.f};
        r.push_quad(bar, bar.contains(studio.mouse) ? th.list_hover : Color{}, 8.f, 1.f, th.border);
        r.draw_icon(IconId::FolderOpen, {bar.x + 12.f, bar.y + 11.f, 12.f, 12.f}, th.text_tertiary);
        const char* quiet = tr(state, "Workflow files (YAML/JSON/TOML) — none found in this workspace",
                               "ワークフローファイル（YAML/JSON/TOML）— このワークスペースにはありません");
        r.push_clipped_text(quiet, {bar.x + 30.f, bar.y, bar.w - 60.f, bar.h},
                            metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::Ui, true);
        r.draw_icon(IconId::ChevronRightSm, {bar.right() - 22.f, bar.y + 11.f, 12.f, 12.f}, th.text_tertiary);
        hits.push_back({BoardHit::Kind::OrchToggleWorkflowFiles, bar, ""});
        y += 42.f;
    } else {
        const Rect hdr_rc{content.x, y, content.w, 20.f};
        r.push_text(tr(state, "Workflow Files", "ワークフローファイル"),
                    {content.x, y + 2.f}, metrics::TEXT_UI_SM, th.foreground, FontStyle::UiSemiBold);
        if (valid_wfs.empty() && wf_runs.empty()) {
            r.draw_icon(IconId::ChevronDown, {hdr_rc.right() - 16.f, y + 4.f, 12.f, 12.f}, th.text_tertiary);
            hits.push_back({BoardHit::Kind::OrchToggleWorkflowFiles, hdr_rc, ""});
        }
        y += 24.f;
        if (valid_wfs.empty()) {
            r.push_clipped_text(
                tr(state, "Place YAML/JSON/TOML workflow files in the project root or use Workflow File above.",
                   "プロジェクト直下に YAML/JSON/TOML を置くか、右上の「ワークフロー読込」から開いてください。"),
                {content.x, y, content.w, 18.f}, metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::Ui, true);
            y += 24.f;
        } else {
            for (const auto& [path, wf] : valid_wfs) {
                Rect row = {content.x, y, content.w, 46.f};
                r.push_quad(row, th.card_bg.with_alpha(glass_on ? (dark ? 0.66f : 0.84f) : 1.f),
                            10.f, 1.f, th.border);
                r.draw_icon(IconId::Workflows, {row.x + 12.f, row.y + 13.f, 20.f, 20.f}, th.accent);
                r.push_clipped_text(wf.name,
                                    {row.x + 40.f, row.y + 7.f, row.w - 40.f - 96.f, 18.f},
                                    metrics::TEXT_UI_SM, th.foreground, FontStyle::UiMedium, false);
                const size_t n_steps = wf.steps.size();
                const std::string steps = ja ? (std::to_string(n_steps) + " ステップ")
                                             : (std::to_string(n_steps) + (n_steps == 1 ? " step" : " steps"));
                r.push_text(steps, {row.x + 40.f, row.y + 25.f}, metrics::TEXT_UI_XS, th.text_tertiary);

                const std::string file_key = path.string();
                Rect run_btn = {row.x + row.w - 84.f, row.y + 11.f, 72.f, 24.f};
                if (workflow_run_in_flight(state, file_key)) {
                    r.push_quad(run_btn, th.btn_secondary_bg.with_alpha(0.45f), 6.f, 1.f, th.border.with_alpha(0.5f));
                    routes_centered_text(r, run_btn, tr(state, "Running…", "実行中…"),
                                         metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::UiMedium);
                } else {
                    r.push_quad(run_btn, run_btn.contains(studio.mouse) ? th.list_hover : th.btn_secondary_bg,
                                6.f, 1.f, th.border);
                    routes_centered_text(r, run_btn, tr(state, "Run", "実行"),
                                         metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium);
                    hits.push_back({BoardHit::Kind::RunWorkflowFile, run_btn, file_key});
                }
                y += 54.f;
            }
        }
        if (!wf_runs.empty()) {
            y += 8.f;
            r.push_text(tr(state, "Workflow Runs", "ワークフロー実行履歴"),
                        {content.x, y}, metrics::TEXT_UI_XS, th.text_secondary, FontStyle::UiSemiBold);
            y += 20.f;
            constexpr size_t kMaxRunRows = 8;
            size_t shown = 0;
            const uint64_t wf_now = unix_time_ms();
            for (const auto& rec : wf_runs) {
                if (shown >= kMaxRunRows) break;
                ++shown;
                const bool show_error = !rec.error.empty();
                const float row_h = show_error ? 54.f : 40.f;
                Rect row = {content.x, y, content.w, row_h};
                r.push_quad(row, th.card_bg.with_alpha(glass_on ? (dark ? 0.66f : 0.84f) : 1.f),
                            8.f, 1.f, th.border);
                Color sc = workflow_run_status_color(rec.status, th);
                r.push_quad({row.x + 10.f, row.y + 16.f, 8.f, 8.f}, sc, 4.f);
                const std::string head = short_run_id(rec.run_id) + "  " + rec.workflow_name;
                r.push_clipped_text(head, {row.x + 26.f, row.y + 5.f, row.w - 42.f, 16.f},
                                    metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, false);
                std::string meta = workflow_run_status_to_str(rec.status);
                meta += " · " + (rec.trigger.empty() ? "manual" : rec.trigger);
                const std::string rel = format_run_relative_time_loc(rec.created_at, wf_now, ja);
                if (!rel.empty()) meta += " · " + rel;
                r.push_clipped_text(meta, {row.x + 26.f, row.y + 21.f, row.w - 42.f, 14.f},
                                    metrics::TEXT_UI_2XS, sc, FontStyle::Ui, false);
                if (show_error) {
                    r.push_clipped_text(workflow_error_snippet(rec.error),
                                        {row.x + 26.f, row.y + 36.f, row.w - 42.f, 14.f},
                                        metrics::TEXT_UI_2XS, th.destructive, FontStyle::Ui, false);
                    hits.push_back({BoardHit::Kind::CopyText, row, rec.error});
                }
                y += row_h + 4.f;
            }
        }
    }

    content_h = y + scroll - content.y;
    r.pop_clip();

    // ── Floating Searchable Model/Agent Picker Popover (drawn unclipped) ───
    studio.picker_popup = {};
    studio.picker_filtered.clear();
    if (!studio.open_picker_slot.empty() && !studio.picker_anchor.empty()) {
        const auto all_opts = orch_pickable_targets(state.cfg);
        const std::string q = orch_ascii_lower(studio.picker_query + studio.picker_marked);
        for (const auto& sp : all_opts) {
            if (q.empty()) {
                studio.picker_filtered.push_back(sp);
                continue;
            }
            const std::string hay = orch_ascii_lower(
                sp + " " + orch_target_title(state.cfg, sp, ja) + " " + orch_target_subtitle(state.cfg, sp));
            if (hay.find(q) != std::string::npos) studio.picker_filtered.push_back(sp);
        }
        if (studio.picker_filtered.empty()) studio.picker_active = 0;
        else studio.picker_active = std::clamp(studio.picker_active, 0,
                                               static_cast<int>(studio.picker_filtered.size()) - 1);

        const float pad = 6.f;
        const float search_h = 34.f;
        const float row_h = 36.f;
        const float pop_w = std::min(std::max(300.f, studio.picker_anchor.w), bounds.w - 24.f);
        const float list_total = std::max(row_h, static_cast<float>(studio.picker_filtered.size()) * row_h);
        const float list_h = std::min(list_total, std::min(300.f, bounds.h - 80.f));
        const float pop_h = pad + search_h + 1.f + pad + list_h + pad;
        float pop_x = std::min(studio.picker_anchor.x, bounds.right() - pop_w - 12.f);
        if (pop_x < bounds.x + 12.f) pop_x = bounds.x + 12.f;
        float pop_y = studio.picker_anchor.bottom() + 4.f;
        if (pop_y + pop_h > bounds.bottom() - 12.f) {
            pop_y = std::max(bounds.y + 12.f, studio.picker_anchor.y - pop_h - 4.f);
        }
        const Rect pop{pop_x, pop_y, pop_w, pop_h};
        studio.picker_popup = pop;
        r.push_popover(pop, 12.f, 16.f);

        // Search input row
        const Rect srow{pop.x + pad, pop.y + pad, pop.w - 2.f * pad, search_h};
        r.draw_icon(IconId::Search, {srow.x + 8.f, srow.y + 10.f, 13.f, 13.f}, th.text_tertiary);
        const std::string qdisp = studio.picker_query + studio.picker_marked;
        const Rect qbox{srow.x + 27.f, srow.y, srow.w - 35.f, srow.h};
        r.push_clipped_text(
            qdisp.empty()
                ? std::string(tr(state, "Type to search models or agents...", "モデル・エージェントを検索..."))
                : qdisp,
            qbox, metrics::TEXT_UI_SM, qdisp.empty() ? th.text_tertiary : th.foreground,
            FontStyle::Ui, true);
        const float qw = r.measure_text(qdisp, metrics::TEXT_UI_SM, FontStyle::Ui).w;
        const float qcx = std::min(qbox.right() - 2.f, qbox.x + qw);
        r.push_quad({qcx, srow.y + 9.f, 1.5f, 16.f}, th.accent);
        r.push_quad({pop.x, srow.bottom(), pop.w, 1.f}, th.surface_divider);

        // Scrollable options list
        const Rect list_rc{pop.x + pad, srow.bottom() + 1.f + pad, pop.w - 2.f * pad, list_h};
        studio.picker_scroll = std::clamp(studio.picker_scroll, 0.f, std::max(0.f, list_total - list_h));
        r.push_clip(list_rc);
        if (studio.picker_filtered.empty()) {
            r.push_clipped_text(tr(state, "No matching models or agents", "該当するモデル・エージェントがありません"),
                                list_rc.inset(8.f, 0.f), metrics::TEXT_UI_XS, th.text_tertiary,
                                FontStyle::Ui, true);
        } else {
            const std::string current = current_target_for_slot(studio, studio.open_picker_slot);
            for (size_t i = 0; i < studio.picker_filtered.size(); ++i) {
                const float ry = list_rc.y + static_cast<float>(i) * row_h - studio.picker_scroll;
                const Rect row{list_rc.x, ry, list_rc.w, row_h};
                if (row.bottom() < list_rc.y || row.y > list_rc.bottom()) continue;
                const std::string& sp = studio.picker_filtered[i];
                const bool sel = (!current.empty() && sp == current);
                const bool active = (static_cast<int>(i) == studio.picker_active);
                const bool hov = row.contains(studio.mouse);
                if (sel) r.push_quad(row, th.list_active, 7.f);
                else if (active || hov) r.push_quad(row, th.list_hover, 7.f);

                const auto rd = orch_target_readiness(state.cfg, sp);
                const std::string brand = orch_target_brand(state.cfg, sp);
                r.draw_provider_badge(brand, {row.x + 8.f, row.y + 11.f, 14.f, 14.f},
                                      harness_badge_color(brand, th));
                const std::string& rtxt = ja ? rd.short_reason_ja : rd.short_reason_en;
                const float rtw = r.measure_text(rtxt, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w;
                const float right_reserve = rtw + (sel ? 38.f : 22.f);
                r.push_clipped_text(orch_target_title(state.cfg, sp, ja),
                                    {row.x + 28.f, row.y + 4.f, std::max(20.f, row.w - 34.f - right_reserve), 16.f},
                                    metrics::TEXT_UI_XS, th.foreground,
                                    sel ? FontStyle::UiSemiBold : FontStyle::UiMedium, true);
                r.push_clipped_text(orch_target_subtitle(state.cfg, sp),
                                    {row.x + 28.f, row.y + 20.f, std::max(20.f, row.w - 34.f - right_reserve), 13.f},
                                    metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Ui, true);
                r.push_text(rtxt, {row.right() - (sel ? 32.f : 16.f) - rtw, row.y + 12.f},
                            metrics::TEXT_UI_2XS, rd.ready ? th.success : th.warning, FontStyle::UiMedium);
                r.push_quad({row.right() - (sel ? 26.f : 10.f), row.y + 15.f, 6.f, 6.f},
                            rd.ready ? th.success : th.warning, 3.f);
                if (sel) r.draw_icon(IconId::Check, {row.right() - 16.f, row.y + 12.f, 12.f, 12.f}, th.accent);
                hits.push_back({BoardHit::Kind::OrchPickTarget, row, studio.open_picker_slot + "\n" + sp});
            }
        }
        r.pop_clip();
    }
}

// ---- Pull Requests -------------------------------------------------------

void render_pull_requests(IRenderer& r, Rect bounds, AppState& state, std::vector<BoardHit>& hits,
                          float scroll, float& content_h) {
    auto& th = r.theme();
    draw_page_header(r, bounds, "Pull Requests", "Open pull requests, branch and recent commits", th);

    Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                    bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
    r.push_clip(content);

    float y = content.y - scroll;

    if (state.active_cwd.empty()) {
        r.push_text("No active workspace", {content.x, y},
                    metrics::TEXT_UI_SM, th.text_tertiary);
        r.pop_clip();
        return;
    }

    auto entry = git_cache().snapshot_or_fetch(state.active_cwd, true, state.window);
    if (!entry.has_status) {
        if (!entry.status_error.empty()) {
            r.push_text("Could not read git status", {content.x, y},
                        metrics::TEXT_UI_SM, th.destructive);
            r.push_clipped_text(entry.status_error,
                                {content.x, y + 22.f, content.w, 16.f},
                                metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Ui, true);
        } else {
            r.push_text("Loading git status...", {content.x, y},
                        metrics::TEXT_UI_SM, th.text_tertiary);
        }
        r.pop_clip();
        return;
    }
    if (!entry.status.is_repo) {
        r.push_text("Not a git repository", {content.x, y},
                    metrics::TEXT_UI_SM, th.text_tertiary);
        r.pop_clip();
        return;
    }

    // Branch card.
    Rect branch_card = {content.x, y, content.w, 72.f};
    r.push_quad(branch_card, th.card_bg, metrics::RADIUS_LG, 1.f, th.border);
    r.draw_icon(IconId::GitBranch,
                {branch_card.x + kCardPadding, branch_card.y + 12.f, 18.f, 18.f},
                th.accent);
    r.push_text(entry.status.branch, {branch_card.x + kCardPadding + 26.f, branch_card.y + 12.f},
                metrics::TEXT_UI_LG, th.foreground, FontStyle::UiSemiBold);

    std::string sync;
    if (entry.status.ahead > 0) sync += "↑" + std::to_string(entry.status.ahead);
    if (entry.status.behind > 0) sync += " ↓" + std::to_string(entry.status.behind);
    if (sync.empty()) sync = "up to date";
    r.push_text(sync, {branch_card.x + kCardPadding, branch_card.y + 40.f},
                metrics::TEXT_UI_SM, th.text_secondary);

    const size_t n_files = entry.status.files.size();
    std::string changes = std::to_string(n_files) + (n_files == 1 ? " file changed" : " files changed");
    hits.push_back({BoardHit::Kind::OpenDiff, branch_card, ""});
    r.push_text(changes, {branch_card.x + kCardPadding, branch_card.y + 56.f},
                metrics::TEXT_UI_XS, entry.status.files.empty() ? th.text_tertiary : th.warning);

    y += 72.f + kCardGap;

    r.push_text("Open pull requests", {content.x, y},
                metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::UiSemiBold);
    y += 24.f;
    if (entry.prs.empty()) {
        const std::string note = entry.prs_ms == 0          ? "Loading pull requests..."
                                 : entry.prs_error.empty() ? "No open pull requests"
                                                           : entry.prs_error;
        r.push_clipped_text(note, {content.x, y, content.w, 18.f}, metrics::TEXT_UI_SM,
                            th.text_tertiary, FontStyle::Ui, true);
        y += 24.f;
    }
    for (const PrRow& pr : entry.prs) {
        const Rect row{content.x, y, content.w, 44.f};
        r.push_quad(row, th.card_bg, metrics::RADIUS_SM, 1.f, th.border);
        r.push_text("#" + std::to_string(pr.number), {row.x + 10.f, row.y + 7.f},
                    metrics::TEXT_UI_XS, th.accent, FontStyle::Mono);
        const float text_w = std::max(40.f, row.w - 110.f);
        r.push_clipped_text(routes_ellipsize(r, pr.title, text_w, metrics::TEXT_UI_SM, FontStyle::UiMedium),
                            {row.x + 70.f, row.y + 4.f, text_w, 18.f}, metrics::TEXT_UI_SM,
                            th.foreground, FontStyle::UiMedium, true);
        r.push_clipped_text(routes_ellipsize(r, pr.detail, text_w, metrics::TEXT_UI_XS, FontStyle::Ui),
                            {row.x + 70.f, row.y + 23.f, text_w, 16.f}, metrics::TEXT_UI_XS,
                            th.text_tertiary, FontStyle::Ui, true);
        r.draw_icon(IconId::ExternalOpen, {row.right() - 26.f, row.y + 15.f, 14.f, 14.f}, th.text_tertiary);
        hits.push_back({BoardHit::Kind::OpenUrl, row, pr.url});
        y += 48.f;
    }
    y += kCardGap;

    // Recent commits.
    r.push_text("Recent Commits", {content.x, y},
                metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::UiSemiBold);
    y += 24.f;

    const float commit_lh_xs = r.line_height(metrics::TEXT_UI_XS, FontStyle::Mono);
    const float rel_lh_xs = r.line_height(metrics::TEXT_UI_XS, FontStyle::Ui);
    for (const auto& commit : entry.log) {
        Rect row = {content.x, y, content.w, 40.f};
        r.push_quad(row, th.card_bg, metrics::RADIUS_SM, 1.f, th.border);
        r.push_text(commit.short_hash,
                    {row.x + 10.f, row.y + (row.h - commit_lh_xs) * 0.5f},
                    metrics::TEXT_UI_XS, th.accent, FontStyle::Mono);
        r.push_clipped_text(routes_ellipsize(r, commit.subject, std::max(40.f, row.w - 180.f),
                                             metrics::TEXT_UI_SM, FontStyle::Ui),
                            {row.x + 70.f, row.y, std::max(40.f, row.w - 180.f), row.h},
                            metrics::TEXT_UI_SM, th.foreground,
                            FontStyle::Ui, true);
        r.push_text(commit.relative_time,
                    {row.right() - 100.f, row.y + (row.h - rel_lh_xs) * 0.5f},
                    metrics::TEXT_UI_XS, th.text_tertiary);
        hits.push_back({BoardHit::Kind::CopyText, row, commit.hash});
        y += 40.f + 4.f;
    }
    content_h = y + scroll - content.y;

    r.pop_clip();
}

// ---- Plugins -------------------------------------------------------------

void render_plugins(IRenderer& r, Rect bounds, AppState& state, std::vector<BoardHit>& hits,
                    float scroll, float& content_h) {
    auto& th = r.theme();
    draw_page_header(r, bounds, "Plugins", "Discovered skills and rules", th);

    Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                    bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
    r.push_clip(content);

    float y = content.y - scroll;
    std::filesystem::path cwd = state.active_cwd.empty()
        ? std::filesystem::current_path()
        : state.active_cwd;
    // Discovery reads every skill file, so not on every frame.
    static std::filesystem::path listed_cwd;
    static uint64_t listed_ms = 0;
    static std::vector<Skill> skills;
    static std::vector<Rule> rules;
    if (const uint64_t now = unix_time_ms(); cwd != listed_cwd || now - listed_ms > 5000) {
        listed_cwd = cwd;
        listed_ms = now;
        skills = discover_skills(cwd);
        rules = discover_rules(cwd);
    }

    // Skills section.
    r.push_text("Skills", {content.x, y},
                metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::UiSemiBold);
    y += 24.f;

    if (skills.empty()) {
        r.push_text("No skills yet. Add .agents/skills/<name>/SKILL.md to this project.", {content.x + 8.f, y},
                    metrics::TEXT_UI_SM, th.text_tertiary);
        y += 24.f;
    } else {
        for (const auto& skill : skills) {
            Rect row = {content.x, y, content.w, 44.f};
            r.push_quad(row, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
            r.draw_icon(IconId::Sparkles,
                        {row.x + 12.f, row.y + 12.f, 20.f, 20.f},
                        th.purple);
            r.push_text(skill.name, {row.x + 40.f, row.y + 6.f},
                        metrics::TEXT_UI_SM, th.foreground, FontStyle::UiMedium);
            const float desc_w = std::max(40.f, row.w - 52.f);
            r.push_clipped_text(routes_ellipsize(r, skill.description, desc_w,
                                                 metrics::TEXT_UI_XS, FontStyle::Ui),
                                {row.x + 40.f, row.y + 24.f, desc_w, 16.f},
                                metrics::TEXT_UI_XS, th.text_tertiary,
                                FontStyle::Ui, true);
            hits.push_back({BoardHit::Kind::OpenFile, row, skill.path.string()});
            y += 44.f + 6.f;
        }
    }

    y += kCardGap;

    // Rules section.
    r.push_text("Rules", {content.x, y},
                metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::UiSemiBold);
    y += 24.f;

    if (rules.empty()) {
        r.push_text("No rules yet. Add .greencode/rules/<name>.md to this project.", {content.x + 8.f, y},
                    metrics::TEXT_UI_SM, th.text_tertiary);
        y += 24.f;
    } else {
        for (const auto& rule : rules) {
            Rect row = {content.x, y, content.w, 36.f};
            r.push_quad(row, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
            r.draw_icon(IconId::Shield,
                        {row.x + 12.f, row.y + 8.f, 20.f, 20.f},
                        th.blue);
            r.push_clipped_text(rule.name,
                                {row.x + 40.f, row.y, row.w - 50.f, row.h},
                                metrics::TEXT_UI_SM, th.foreground,
                                FontStyle::Ui, true);
            hits.push_back({BoardHit::Kind::OpenFile, row, rule.path.string()});
            y += 36.f + 4.f;
        }
    }
    content_h = y + scroll - content.y;

    r.pop_clip();
}

}  // namespace

// ---------------------------------------------------------------------------
// RoutesView PIMPL — dispatches to the correct secondary route renderer.
// ---------------------------------------------------------------------------

struct RoutesView::Impl {
    AppState& state;
    float scroll_y = 0.f;
    // Hit regions registered by the most recent render pass (immediate-mode:
    // handle_event hit-tests against these, so layout lives only in render).
    std::vector<BoardHit> board_hits;
    RouteKind board_route = RouteKind::Workflows;  // route board_scroll belongs to
    float board_scroll = 0.f;
    float board_content_h = 0.f;
    std::vector<std::pair<Rect, std::string>> inbox_hits;
    float inbox_scroll = 0.f;
    float inbox_content_h = 0.f;
    float projects_scroll = 0.f;
    float projects_content_h = 0.f;
    TasksUiState tasks;
    OrchestrationStudioState orch;

    explicit Impl(AppState& s) : state(s) {}
};

RoutesView::RoutesView(AppState& state) : impl_(std::make_unique<Impl>(state)) {}

RoutesView::~RoutesView() {
    // Detached workflow-run workers hold a shared_ptr to their book, so
    // teardown only has to flag it: a worker must never touch the window
    // after this point (main.cpp destroys the RoutesView before the
    // PlatformWindow). The book itself dies with the last worker.
    if (impl_) {
        if (auto book = find_workflow_run_book(&impl_->state)) {
            book->destroyed.store(true, std::memory_order_release);
        }
        std::lock_guard<std::mutex> lk(g_wfrun_mu);
        g_wfrun_books.erase(&impl_->state);
    }
}

void RoutesView::render(IRenderer& r, Rect bounds) {
    if (bounds.empty()) return;
    auto& state = impl_->state;

    // UI-thread drain of finished workflow-run workers into toasts. Done for
    // every secondary route so an outcome is never stranded while the user
    // navigates away from the board.
    drain_workflow_run_outcomes(state);
    // Once Tasks has been visited, keep reconciliation/outcome draining alive
    // on other secondary routes. Before the first visit, avoid creating an
    // orchestrator merely by opening Inbox/Projects/Settings.
    if (impl_->tasks.rows_loaded) {
        poll_task_delegations(state, impl_->tasks);
    }
    if (state.route != RouteKind::Tasks) {
        impl_->tasks.status_menu.reset();
        impl_->tasks.status_menu_rect = {};
        impl_->tasks.hits.clear();
    }

    impl_->board_hits.clear();
    if (impl_->board_route != state.route) {
        impl_->board_route = state.route;
        impl_->board_scroll = 0.f;
        impl_->board_content_h = 0.f;
    }
    // The content can shrink (runs cleaned up, another project selected).
    const float view_hdr_h = (state.route == RouteKind::Workflows) ? kOrchHeaderHeight : kHeaderHeight;
    const float view_bot_pad = (state.route == RouteKind::Workflows) ? 16.f : 24.f;
    impl_->board_scroll = std::clamp(impl_->board_scroll, 0.f,
                                     std::max(0.f, impl_->board_content_h - (bounds.h - view_hdr_h - view_bot_pad)));

    switch (state.route) {
        case RouteKind::Inbox:
            render_inbox(r, bounds, state, impl_->inbox_hits,
                         impl_->inbox_scroll, impl_->inbox_content_h);
            break;
        case RouteKind::Projects:
            render_projects(r, bounds, state,
                            impl_->projects_scroll, impl_->projects_content_h);
            break;
        case RouteKind::Tasks:
            render_tasks(r, bounds, state, impl_->tasks);
            break;
        case RouteKind::Workflows:
            render_workflows(r, bounds, state, impl_->board_hits, impl_->board_scroll,
                             impl_->board_content_h, impl_->orch);
            break;
        case RouteKind::PullRequests:
            render_pull_requests(r, bounds, state, impl_->board_hits, impl_->board_scroll,
                                 impl_->board_content_h);
            break;
        case RouteKind::Plugins:
            render_plugins(r, bounds, state, impl_->board_hits, impl_->board_scroll,
                           impl_->board_content_h);
            break;
        case RouteKind::Settings:
            render_settings_page(r, bounds, state);
            break;
        case RouteKind::Home:
        case RouteKind::Thread:
            // Handled by ChatView, not RoutesView.
            break;
    }
}

bool RoutesView::handle_event(const InputEvent& ev, Rect bounds) {
    if (bounds.empty()) return false;
    auto& state = impl_->state;

    if (ev.type == InputEvent::Type::MouseMove && state.window && bounds.contains(ev.pos) &&
        state.route != RouteKind::Settings) {
        if (state.route == RouteKind::Workflows) impl_->orch.mouse = ev.pos;
        auto over = [&](const auto& hits, auto rect_of) {
            return std::any_of(hits.begin(), hits.end(),
                               [&](const auto& h) { return rect_of(h).contains(ev.pos); });
        };
        const bool ibeam = state.route == RouteKind::Workflows &&
                           impl_->orch.goal_input_rect.contains(ev.pos);
        const bool hand =
            !ibeam && (state.route == RouteKind::Tasks   ? over(impl_->tasks.hits, [](const auto& h) { return h.rect; })
                       : state.route == RouteKind::Inbox ? over(impl_->inbox_hits, [](const auto& h) { return h.first; })
                                                         : over(impl_->board_hits, [](const auto& h) { return h.rect; }));
        state.window->set_cursor(ibeam ? CursorStyle::IBeam
                                       : (hand ? CursorStyle::PointingHand : CursorStyle::Arrow));
    }

    switch (state.route) {
        case RouteKind::Settings:
            return handle_settings_event(ev, bounds, state);

        case RouteKind::Tasks:
            return handle_tasks_event(ev, bounds, state, impl_->tasks);

        case RouteKind::Projects: {
            Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                            bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
            if (ev.type == InputEvent::Type::Scroll && content.contains(ev.pos)) {
                impl_->projects_scroll -= ev.delta.y;
                const float max_s = std::max(0.f, impl_->projects_content_h - content.h);
                impl_->projects_scroll = std::clamp(impl_->projects_scroll, 0.f, max_s);
                return true;
            }
            if (ev.type == InputEvent::Type::MouseDown) {
                if (content.contains(ev.pos)) {
                    float card_w = (content.w - kCardGap) * 0.5f;
                    float local_x = ev.pos.x - content.x;
                    float local_y = ev.pos.y - content.y + impl_->projects_scroll;
                    int col = static_cast<int>(local_x / (card_w + kCardGap));
                    int row_idx = static_cast<int>(local_y / (100.f + kCardGap));
                    int idx = row_idx * 2 + col;
                    if (idx >= 0 && idx < static_cast<int>(state.projects.size())) {
                        // Open thread for this project.
                        const std::filesystem::path dir = state.projects[static_cast<size_t>(idx)];
                        std::error_code ec;
                        if (std::filesystem::is_directory(dir, ec)) {
                            state.active_cwd = dir;
                        }
                        state.create_new_thread(dir);
                        return true;
                    }
                    // Check "Add Folder" card.
                    if (idx == static_cast<int>(state.projects.size()) && state.window) {
                        if (auto dir = state.window->open_folder_dialog()) {
                            state.add_project(*dir);
                        }
                        return true;
                    }
                }
            }
            return false;
        }

        case RouteKind::PullRequests:
        case RouteKind::Plugins:
        case RouteKind::Workflows: {
            if (state.route == RouteKind::Workflows && !impl_->orch.open_picker_slot.empty()) {
                auto& st_ui = impl_->orch;
                if (ev.type == InputEvent::Type::TextInput) {
                    st_ui.picker_query += ev.text;
                    st_ui.picker_marked.clear();
                    st_ui.picker_active = 0;
                    st_ui.picker_scroll = 0.f;
                    return true;
                }
                if (ev.type == InputEvent::Type::ImeMarkedText) {
                    st_ui.picker_marked = ev.text;
                    st_ui.picker_active = 0;
                    st_ui.picker_scroll = 0.f;
                    return true;
                }
                if (ev.type == InputEvent::Type::ImeUnmark) {
                    st_ui.picker_marked.clear();
                    return true;
                }
                if (ev.type == InputEvent::Type::Scroll && st_ui.picker_popup.contains(ev.pos)) {
                    const float list_total = std::max(36.f, static_cast<float>(st_ui.picker_filtered.size()) * 36.f);
                    const float list_h = std::max(36.f, st_ui.picker_popup.h - 59.f);
                    st_ui.picker_scroll = std::clamp(st_ui.picker_scroll - ev.delta.y, 0.f,
                                                     std::max(0.f, list_total - list_h));
                    return true;
                }
                if (ev.type == InputEvent::Type::KeyDown) {
                    if (ev.key == KeyCode::Escape) {
                        st_ui.open_picker_slot.clear();
                        st_ui.picker_query.clear();
                        st_ui.picker_marked.clear();
                        return true;
                    }
                    if (ev.key == KeyCode::Backspace && !st_ui.picker_query.empty() && st_ui.picker_marked.empty()) {
                        size_t pos = st_ui.picker_query.size() - 1;
                        while (pos > 0 && (static_cast<unsigned char>(st_ui.picker_query[pos]) & 0xC0) == 0x80) --pos;
                        st_ui.picker_query.resize(pos);
                        st_ui.picker_active = 0;
                        st_ui.picker_scroll = 0.f;
                        return true;
                    }
                    if (ev.key == KeyCode::Down && !st_ui.picker_filtered.empty()) {
                        st_ui.picker_active = std::min(static_cast<int>(st_ui.picker_filtered.size()) - 1,
                                                       st_ui.picker_active + 1);
                        const float row_bot = static_cast<float>(st_ui.picker_active + 1) * 36.f;
                        const float list_h = std::max(36.f, st_ui.picker_popup.h - 59.f);
                        if (row_bot - st_ui.picker_scroll > list_h) st_ui.picker_scroll = row_bot - list_h;
                        return true;
                    }
                    if (ev.key == KeyCode::Up && !st_ui.picker_filtered.empty()) {
                        st_ui.picker_active = std::max(0, st_ui.picker_active - 1);
                        const float row_top = static_cast<float>(st_ui.picker_active) * 36.f;
                        if (row_top < st_ui.picker_scroll) st_ui.picker_scroll = row_top;
                        return true;
                    }
                    if (ev.key == KeyCode::Enter && st_ui.picker_marked.empty() && !st_ui.picker_filtered.empty()) {
                        const int idx = std::clamp(st_ui.picker_active, 0,
                                                   static_cast<int>(st_ui.picker_filtered.size()) - 1);
                        apply_target_to_slot(st_ui, st_ui.open_picker_slot, st_ui.picker_filtered[static_cast<size_t>(idx)]);
                        st_ui.open_picker_slot.clear();
                        st_ui.picker_query.clear();
                        st_ui.picker_marked.clear();
                        return true;
                    }
                    return true;
                }
                if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
                    for (auto it = impl_->board_hits.rbegin(); it != impl_->board_hits.rend(); ++it) {
                        if (it->kind == BoardHit::Kind::OrchPickTarget && it->rect.contains(ev.pos)) {
                            const size_t nl = it->payload.find('\n');
                            if (nl != std::string::npos) {
                                apply_target_to_slot(st_ui, it->payload.substr(0, nl),
                                                     it->payload.substr(nl + 1));
                            }
                            st_ui.open_picker_slot.clear();
                            st_ui.picker_query.clear();
                            st_ui.picker_marked.clear();
                            return true;
                        }
                    }
                    if (st_ui.picker_popup.contains(ev.pos)) return true;
                    st_ui.open_picker_slot.clear();
                    st_ui.picker_query.clear();
                    st_ui.picker_marked.clear();
                    return true;
                }
            }
            if (state.route == RouteKind::Workflows && impl_->orch.goal_focused) {
                auto& st_ui = impl_->orch;
                if (ev.type == InputEvent::Type::TextInput) {
                    if (st_ui.goal_selected_all) {
                        st_ui.goal_text.clear();
                        st_ui.goal_selected_all = false;
                    }
                    st_ui.goal_text += ev.text;
                    st_ui.goal_marked.clear();
                    st_ui.goal_error_hint = false;
                    st_ui.active_recipe_id.clear();
                    return true;
                }
                if (ev.type == InputEvent::Type::ImeMarkedText) {
                    if (st_ui.goal_selected_all) {
                        st_ui.goal_text.clear();
                        st_ui.goal_selected_all = false;
                    }
                    st_ui.goal_marked = ev.text;
                    st_ui.goal_error_hint = false;
                    return true;
                }
                if (ev.type == InputEvent::Type::ImeUnmark) {
                    st_ui.goal_marked.clear();
                    return true;
                }
                if (ev.type == InputEvent::Type::KeyDown) {
                    if (ev.key == KeyCode::Escape) {
                        st_ui.goal_focused = false;
                        st_ui.goal_selected_all = false;
                        st_ui.goal_marked.clear();
                        if (state.window) state.window->discard_ime_marked_text();
                        return true;
                    }
                    if (ev.key == KeyCode::Backspace && st_ui.goal_marked.empty()) {
                        if (st_ui.goal_selected_all) {
                            st_ui.goal_text.clear();
                            st_ui.goal_selected_all = false;
                            st_ui.active_recipe_id.clear();
                        } else if (!st_ui.goal_text.empty()) {
                            size_t pos = st_ui.goal_text.size() - 1;
                            while (pos > 0 && (static_cast<unsigned char>(st_ui.goal_text[pos]) & 0xC0) == 0x80) --pos;
                            st_ui.goal_text.resize(pos);
                            st_ui.active_recipe_id.clear();
                        }
                        return true;
                    }
                    if (ev.key == KeyCode::Enter && st_ui.goal_marked.empty()) {
                        if (ev.mods.cmd || ev.mods.ctrl) {
                            launch_from_studio(state, st_ui);
                        } else {
                            if (st_ui.goal_selected_all) {
                                st_ui.goal_text.clear();
                                st_ui.goal_selected_all = false;
                            }
                            st_ui.goal_text += '\n';
                            st_ui.goal_error_hint = false;
                        }
                        return true;
                    }
                    if (ev.key == KeyCode::Char && ev.mods.cmd) {
                        if (ev.codepoint == 'a' || ev.codepoint == 'A') {
                            st_ui.goal_selected_all = !st_ui.goal_text.empty();
                            return true;
                        }
                        if (ev.codepoint == 'v' || ev.codepoint == 'V') {
                            if (state.window) {
                                if (st_ui.goal_selected_all) {
                                    st_ui.goal_text.clear();
                                    st_ui.goal_selected_all = false;
                                }
                                st_ui.goal_text += state.window->clipboard_get();
                                st_ui.goal_error_hint = false;
                                st_ui.active_recipe_id.clear();
                            }
                            return true;
                        }
                        if ((ev.codepoint == 'c' || ev.codepoint == 'C') && st_ui.goal_selected_all) {
                            if (state.window) state.window->clipboard_set(st_ui.goal_text);
                            return true;
                        }
                    }
                    return true;
                }
            }
            const float hdr_h = (state.route == RouteKind::Workflows) ? kOrchHeaderHeight : kHeaderHeight;
            const float bot_pad = (state.route == RouteKind::Workflows) ? 16.f : 24.f;
            const float col_w = (state.route == RouteKind::Workflows)
                                    ? std::max(260.f, std::min(bounds.w - 48.f, 940.f))
                                    : (bounds.w - 48.f);
            const float col_x = (state.route == RouteKind::Workflows)
                                    ? (bounds.x + (bounds.w - col_w) * 0.5f)
                                    : (bounds.x + 24.f);
            const Rect content = {col_x, bounds.y + hdr_h, col_w,
                                  std::max(0.f, bounds.h - hdr_h - bot_pad)};
            const bool in_header_btns = (state.route == RouteKind::Workflows &&
                                         ev.type == InputEvent::Type::MouseDown &&
                                         ev.button == 0 && bounds.contains(ev.pos) && !content.contains(ev.pos));
            if (!content.contains(ev.pos) && !in_header_btns) {
                if (state.route == RouteKind::Workflows && ev.type == InputEvent::Type::MouseDown) {
                    impl_->orch.goal_focused = false;
                    impl_->orch.goal_selected_all = false;
                    impl_->orch.goal_marked.clear();
                }
                return false;  // scrolled-out rows are not clickable
            }
            if (!in_header_btns && ev.type == InputEvent::Type::Scroll) {
                impl_->board_scroll = std::clamp(impl_->board_scroll - ev.delta.y, 0.f,
                                                 std::max(0.f, impl_->board_content_h - content.h));
                return true;
            }
            if (ev.type != InputEvent::Type::MouseDown || ev.button != 0) return false;
            if (state.route == RouteKind::Workflows) {
                const bool on_input = impl_->orch.goal_input_rect.contains(ev.pos);
                if (!on_input) {
                    impl_->orch.goal_focused = false;
                    impl_->orch.goal_selected_all = false;
                    impl_->orch.goal_marked.clear();
                    if (state.window) state.window->discard_ime_marked_text();
                }
            }
            // Hit-test against the regions registered by the most recent
            // render pass (last drawn wins, so overlapping regions resolve
            // to the topmost one).
            for (auto it = impl_->board_hits.rbegin(); it != impl_->board_hits.rend(); ++it) {
                if (!it->rect.contains(ev.pos)) continue;
                switch (it->kind) {
                    case BoardHit::Kind::OrchGoalInput:
                        impl_->orch.goal_focused = true;
                        impl_->orch.goal_selected_all = false;
                        impl_->orch.goal_error_hint = false;
                        return true;
                    case BoardHit::Kind::OrchClearGoal:
                        impl_->orch.goal_text.clear();
                        impl_->orch.goal_marked.clear();
                        impl_->orch.goal_selected_all = false;
                        impl_->orch.goal_error_hint = false;
                        impl_->orch.active_recipe_id.clear();
                        impl_->orch.goal_focused = true;
                        return true;
                    case BoardHit::Kind::OrchApplyRecipe:
                        for (const auto& rec : kStudioRecipes) {
                            if (it->payload == rec.id) {
                                impl_->orch.mode = rec.mode;
                                impl_->orch.active_recipe_id = rec.id;
                                impl_->orch.goal_text = is_ja(state) ? rec.goal_ja : rec.goal_en;
                                impl_->orch.goal_marked.clear();
                                impl_->orch.goal_selected_all = false;
                                impl_->orch.goal_error_hint = false;
                                impl_->orch.goal_focused = true;
                                impl_->orch.open_picker_slot.clear();
                                break;
                            }
                        }
                        return true;
                    case BoardHit::Kind::OrchOpenTargetPicker:
                        if (impl_->orch.open_picker_slot == it->payload) {
                            impl_->orch.open_picker_slot.clear();
                        } else {
                            impl_->orch.open_picker_slot = it->payload;
                            impl_->orch.picker_query.clear();
                            impl_->orch.picker_marked.clear();
                            impl_->orch.picker_scroll = 0.f;
                            impl_->orch.picker_active = 0;
                        }
                        return true;
                    case BoardHit::Kind::OrchPickTarget: {
                        const size_t nl = it->payload.find('\n');
                        if (nl != std::string::npos) {
                            apply_target_to_slot(impl_->orch, it->payload.substr(0, nl),
                                                 it->payload.substr(nl + 1));
                        }
                        impl_->orch.open_picker_slot.clear();
                        impl_->orch.picker_query.clear();
                        impl_->orch.picker_marked.clear();
                        return true;
                    }
                    case BoardHit::Kind::OrchRemoveFanoutSlot: {
                        const int idx = std::atoi(it->payload.c_str());
                        if (impl_->orch.fanout_specs.size() > 2 && idx >= 0 &&
                            idx < static_cast<int>(impl_->orch.fanout_specs.size())) {
                            impl_->orch.fanout_specs.erase(impl_->orch.fanout_specs.begin() + idx);
                        }
                        return true;
                    }
                    case BoardHit::Kind::OrchSyncFromChat:
                        sync_studio_from_config(impl_->orch, state.cfg, false);
                        state.push_toast(tr(state, "Synced from Chat", "チャット設定を反映しました"),
                                         orch_target_title(state.cfg, impl_->orch.stage_specs[0], is_ja(state)));
                        return true;
                    case BoardHit::Kind::OrchOpenStageMenu:
                        impl_->orch.open_picker_slot = "stage:" + it->payload;
                        impl_->orch.picker_query.clear();
                        impl_->orch.picker_scroll = 0.f;
                        impl_->orch.picker_active = 0;
                        return true;
                    case BoardHit::Kind::OrchPickStageHarness: {
                        const size_t colon = it->payload.find(':');
                        if (colon != std::string::npos) {
                            const int idx = std::atoi(it->payload.substr(0, colon).c_str());
                            if (idx >= 0 && idx < 3) {
                                impl_->orch.stage_specs[static_cast<size_t>(idx)] = it->payload.substr(colon + 1);
                            }
                        }
                        impl_->orch.open_picker_slot.clear();
                        return true;
                    }
                    case BoardHit::Kind::OrchFilterRuns:
                        impl_->orch.runs_filter = it->payload;
                        return true;
                    case BoardHit::Kind::OrchOpenProviderSettings:
                        state.settings_tab = SettingsTab::Providers;
                        state.navigate(RouteKind::Settings);
                        return true;
                    case BoardHit::Kind::OrchModeSelect:
                        impl_->orch.mode = it->payload;
                        impl_->orch.open_picker_slot.clear();
                        impl_->orch.goal_error_hint = false;
                        return true;
                    case BoardHit::Kind::OrchCycleStageHarness: {
                        const int idx = std::atoi(it->payload.c_str());
                        if (idx >= 0 && idx < 3) {
                            const auto avail = available_orch_harnesses(state.cfg);
                            if (!avail.empty()) {
                                auto fit = std::find(avail.begin(), avail.end(),
                                                     impl_->orch.stage_specs[static_cast<size_t>(idx)]);
                                const size_t next = (fit == avail.end())
                                                        ? 0
                                                        : static_cast<size_t>((fit - avail.begin() + 1) % avail.size());
                                impl_->orch.stage_specs[static_cast<size_t>(idx)] = avail[next];
                            }
                        }
                        return true;
                    }
                    case BoardHit::Kind::OrchToggleFanoutHarness:
                        if (impl_->orch.subagent_helpers.count(it->payload) != 0) {
                            if (impl_->orch.subagent_helpers.size() > 1) {
                                impl_->orch.subagent_helpers.erase(it->payload);
                            }
                        } else {
                            impl_->orch.subagent_helpers.insert(it->payload);
                        }
                        return true;
                    case BoardHit::Kind::OrchToggleSynthesize:
                        impl_->orch.include_synthesizer = !impl_->orch.include_synthesizer;
                        return true;
                    case BoardHit::Kind::OrchToggleWorktrees:
                        impl_->orch.use_worktrees = !impl_->orch.use_worktrees;
                        return true;
                    case BoardHit::Kind::OrchToggleWorkflowFiles:
                        impl_->orch.workflow_files_expanded = !impl_->orch.workflow_files_expanded;
                        return true;
                    case BoardHit::Kind::OrchLaunchStudio:
                        launch_from_studio(state, impl_->orch);
                        return true;
                    case BoardHit::Kind::OrchSelectStage:
                        if (impl_->orch.selected_stage_key == it->payload) {
                            impl_->orch.selected_stage_key.clear();
                        } else {
                            impl_->orch.selected_stage_key = it->payload;
                        }
                        return true;
                    case BoardHit::Kind::OrchOpenStageDiff: {
                        const size_t colon = it->payload.find(':');
                        auto orch = state.ensure_orchestrator();
                        if (colon != std::string::npos && orch) {
                            const std::string rid = it->payload.substr(0, colon);
                            const std::string tid = it->payload.substr(colon + 1);
                            if (auto run = orch->get_run(rid)) {
                                for (const auto& t : run->tasks) {
                                    if (t.id != tid) continue;
                                    std::error_code ec;
                                    if (!t.session_id.empty()) {
                                        state.open_thread(t.session_id);
                                        state.open_review();
                                    } else if (!t.cwd.empty() && std::filesystem::exists(t.cwd, ec)) {
                                        state.active_cwd = t.cwd;
                                        state.open_review();
                                    } else {
                                        state.open_review();
                                    }
                                    return true;
                                }
                            }
                        }
                        state.open_review();
                        return true;
                    }
                    case BoardHit::Kind::OrchLoadRunIntoStudio: {
                        auto orch = state.ensure_orchestrator();
                        if (orch) {
                            if (auto prev = orch->get_run(it->payload)) {
                                impl_->orch.goal_text = prev->goal;
                                impl_->orch.goal_marked.clear();
                                impl_->orch.goal_selected_all = false;
                                impl_->orch.goal_error_hint = false;
                                impl_->orch.active_recipe_id.clear();
                                bool is_fanout = (prev->name.find("Fan-Out") != std::string::npos);
                                for (const auto& t : prev->tasks) {
                                    if (t.role == "candidate") is_fanout = true;
                                }
                                if (is_fanout) {
                                    impl_->orch.mode = "fanout";
                                    std::vector<std::string> specs;
                                    bool has_synth = false;
                                    for (const auto& t : prev->tasks) {
                                        if (t.role == "synthesizer") {
                                            has_synth = true;
                                            impl_->orch.synth_spec = orch_run_spec_from_task(t);
                                        } else {
                                            specs.push_back(orch_run_spec_from_task(t));
                                        }
                                    }
                                    if (!specs.empty()) impl_->orch.fanout_specs = std::move(specs);
                                    impl_->orch.include_synthesizer = has_synth;
                                } else {
                                    impl_->orch.mode = "pipeline";
                                    for (size_t i = 0; i < prev->tasks.size() && i < 3; ++i) {
                                        impl_->orch.stage_specs[i] = orch_run_spec_from_task(prev->tasks[i]);
                                    }
                                }
                                impl_->board_scroll = 0.f;
                                impl_->orch.goal_focused = true;
                                state.push_toast(tr(state, "Loaded run into Studio", "設定をフォームに読み込みました"),
                                                 prev->goal.substr(0, 80));
                            }
                        }
                        return true;
                    }
                    case BoardHit::Kind::OrchRetryRun: {
                        auto orch = state.ensure_orchestrator();
                        if (orch) {
                            if (auto prev = orch->get_run(it->payload)) {
                                OrchestrationPlan plan;
                                plan.name = prev->name;
                                plan.goal = prev->goal.empty() ? "Retry run" : prev->goal;
                                plan.repo_cwd = prev->repo_cwd.empty() ? state.active_cwd : prev->repo_cwd;
                                plan.isolation = impl_->orch.use_worktrees
                                                     ? IsolationMode::PerTaskWorktree
                                                     : IsolationMode::SharedCwd;
                                if (prev->name.find("Fan-Out") != std::string::npos) {
                                    std::vector<std::pair<std::string, std::string>> pairs;
                                    std::pair<std::string, std::string> synth_target;
                                    bool has_synth = false;
                                    for (const auto& t : prev->tasks) {
                                        if (t.role == "synthesizer") {
                                            has_synth = true;
                                            synth_target = {t.backend.empty() ? "native" : t.backend, t.model};
                                            continue;
                                        }
                                        pairs.emplace_back(t.backend.empty() ? "native" : t.backend, t.model);
                                    }
                                    if (!has_synth) {
                                        const auto srt = resolve_orch_target(state.cfg, impl_->orch.synth_spec);
                                        synth_target = {srt.backend, srt.model};
                                    }
                                    plan = OrchestrationPlan::make_fanout(
                                        plan.repo_cwd, plan.goal, std::move(pairs), plan.isolation,
                                        has_synth || impl_->orch.include_synthesizer, synth_target);
                                } else {
                                    std::array<std::pair<std::string, std::string>, 3> targets = {
                                        std::make_pair(std::string("native"), state.cfg.thread_model()),
                                        std::make_pair(std::string("native"), state.cfg.thread_model()),
                                        std::make_pair(std::string("native"), state.cfg.thread_model()),
                                    };
                                    for (size_t i = 0; i < prev->tasks.size() && i < 3; ++i) {
                                        targets[i] = {prev->tasks[i].backend.empty() ? "native" : prev->tasks[i].backend,
                                                      prev->tasks[i].model};
                                    }
                                    plan = OrchestrationPlan::make_pipeline_with_backends(
                                        plan.repo_cwd, plan.goal, targets[0], targets[1], targets[2], plan.isolation);
                                }
                                (void)state.launch_orchestration_plan(plan);
                            }
                        }
                        return true;
                    }
                    case BoardHit::Kind::OrchRemoveRun: {
                        auto orch = state.ensure_orchestrator();
                        if (orch && orch->remove_run(it->payload)) {
                            if (impl_->orch.selected_stage_key.rfind(it->payload + ":", 0) == 0) {
                                impl_->orch.selected_stage_key.clear();
                            }
                            state.push_toast(tr(state, "Run removed", "実行履歴を削除しました"), it->payload);
                        }
                        return true;
                    }
                    case BoardHit::Kind::OrchClearFinished: {
                        auto orch = state.ensure_orchestrator();
                        if (orch) {
                            const size_t n = orch->clear_finished_runs();
                            impl_->orch.selected_stage_key.clear();
                            state.push_toast(
                                is_ja(state) ? std::to_string(n) + " 件の履歴を削除しました"
                                             : "Cleared " + std::to_string(n) + " finished runs");
                        }
                        return true;
                    }
                    case BoardHit::Kind::LaunchPipeline:
                        (void)state.launch_pipeline_orchestration("");
                        return true;
                    case BoardHit::Kind::LaunchFanout:
                        (void)state.launch_fanout_orchestration("");
                        return true;
                    case BoardHit::Kind::NewWorktreeThread:
                        (void)state.create_worktree_thread(state.active_cwd);
                        return true;
                    case BoardHit::Kind::PickWorkflowFile:
                        if (state.window) {
                            if (auto file = state.window->open_file_dialog()) {
                                auto wf = load_workflow_file(*file);
                                if (wf.ok) {
                                    if (std::find(impl_->orch.pinned_workflow_files.begin(),
                                                  impl_->orch.pinned_workflow_files.end(),
                                                  *file) == impl_->orch.pinned_workflow_files.end()) {
                                        impl_->orch.pinned_workflow_files.push_back(*file);
                                    }
                                    impl_->orch.workflow_files_expanded = true;
                                    state.push_toast(tr(state, "Workflow loaded", "ワークフローを読み込みました"),
                                                     wf.value().name);
                                } else {
                                    state.push_toast(tr(state, "Invalid workflow", "不正なワークフロー"), wf.err, true);
                                }
                            }
                        }
                        return true;
                    case BoardHit::Kind::RunWorkflowFile:
                        // Detached worker thread; the outcome is toasted from
                        // RoutesView::render when the worker lands it.
                        (void)dispatch_workflow_run(state, it->payload);
                        return true;
                    case BoardHit::Kind::OpenThread:
                        state.open_thread(it->payload);
                        return true;
                    case BoardHit::Kind::OpenFile:
                        state.open_preview_file(it->payload);
                        return true;
                    case BoardHit::Kind::OpenUrl:
                        state.open_link(it->payload);
                        return true;
                    case BoardHit::Kind::OpenDiff:
                        state.right_tab = RightTab::Diff;
                        state.right_dock_open = true;
                        return true;
                    case BoardHit::Kind::CopyText:
                        if (state.window) state.window->clipboard_set(it->payload);
                        state.push_toast(tr(state, "Copied to clipboard", "コピーしました"),
                                         it->payload.substr(0, 200));
                        return true;
                    case BoardHit::Kind::OrchCancelRun: {
                        auto orch = state.ensure_orchestrator();
                        if (orch) {
                            orch->cancel_run(it->payload);
                            state.push_toast(tr(state, "Orchestration cancelled", "実行を停止しました"), it->payload);
                        }
                        return true;
                    }
                    case BoardHit::Kind::OrchCleanupRun: {
                        auto orch = state.ensure_orchestrator();
                        if (orch) {
                            auto res = orch->cleanup_run_worktrees(it->payload, true);
                            if (res) {
                                impl_->orch.cleaned_worktree_runs.insert(it->payload);
                                state.push_toast(tr(state, "Worktrees removed", "Worktree を削除しました"), it->payload);
                            } else {
                                state.push_toast(tr(state, "Cleanup notice", "削除時の通知"), res.err, true);
                            }
                        }
                        return true;
                    }
                }
            }
            return false;
        }

        case RouteKind::Inbox: {
            Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                            bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
            if (ev.type == InputEvent::Type::Scroll && content.contains(ev.pos)) {
                impl_->inbox_scroll -= ev.delta.y;
                const float max_s = std::max(0.f, impl_->inbox_content_h - content.h);
                impl_->inbox_scroll = std::clamp(impl_->inbox_scroll, 0.f, max_s);
                return true;
            }
            if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
                for (const auto& [rc, sid] : impl_->inbox_hits) {
                    if (rc.contains(ev.pos)) {
                        state.open_thread(sid);
                        return true;
                    }
                }
            }
            return false;
        }

        default:
            return false;
    }
}

}  // namespace greencode::ui
