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

#include "greencode/core/git.hpp"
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
        if (state.is_ephemeral_draft(meta.id) || meta.archived) continue;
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
    r.push_quad(menu, th.popover_bg, metrics::RADIUS_LG, 1.f, th.popover_border, 12.f);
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

void render_workflows(IRenderer& r, Rect bounds, AppState& state, std::vector<BoardHit>& hits,
                      float scroll, float& content_h) {
    auto& th = r.theme();
    draw_page_header(r, bounds, "Orchestration & Workflows",
                     "Multi-agent DAG pipelines, fan-out & isolated Git worktrees", th);

    Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                    bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
    r.push_clip(content);

    // Top Action Bar: 4 buttons (Pipeline, Fan-Out, New Worktree Thread, Open
    // Workflow File). They WRAP onto additional rows when the content area is
    // narrow (e.g. the Explorer panel is open) so no button ever clips at the
    // right edge. Hit regions are registered during render and dispatched
    // from RoutesView::handle_event.
    const float btn_h = 32.f;
    const float btn_gap = 8.f;
    float bx = content.x;
    float by = content.y - scroll;
    auto place_button = [&](float w) {
        if (bx > content.x && bx + w > content.x + content.w) {
            bx = content.x;  // wrap to a second row
            by += btn_h + btn_gap;
        }
        Rect b = {bx, by, w, btn_h};
        bx += w + btn_gap;
        return b;
    };

    Rect pipe_btn = place_button(195.f);
    r.push_quad(pipe_btn, th.btn_primary_bg, metrics::RADIUS_MD);
    r.draw_icon(IconId::Workflows, {pipe_btn.x + 8.f, pipe_btn.y + 8.f, 16.f, 16.f}, th.btn_primary_fg);
    r.push_clipped_text("Planner → Worker → Reviewer",
                        {pipe_btn.x + 28.f, pipe_btn.y, pipe_btn.w - 32.f, btn_h},
                        metrics::TEXT_UI_XS, th.btn_primary_fg, FontStyle::UiMedium, true);
    hits.push_back({BoardHit::Kind::LaunchPipeline, pipe_btn, ""});

    Rect fan_btn = place_button(155.f);
    r.push_quad(fan_btn, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
    r.draw_icon(IconId::Sparkles, {fan_btn.x + 8.f, fan_btn.y + 8.f, 16.f, 16.f}, th.accent);
    r.push_clipped_text("Multi-Agent Fan-Out",
                        {fan_btn.x + 28.f, fan_btn.y, fan_btn.w - 32.f, btn_h},
                        metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);
    hits.push_back({BoardHit::Kind::LaunchFanout, fan_btn, ""});

    Rect wt_btn = place_button(155.f);
    r.push_quad(wt_btn, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
    r.draw_icon(IconId::GitBranch, {wt_btn.x + 8.f, wt_btn.y + 8.f, 16.f, 16.f}, th.accent);
    r.push_clipped_text("New Worktree Thread",
                        {wt_btn.x + 28.f, wt_btn.y, wt_btn.w - 32.f, btn_h},
                        metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);
    hits.push_back({BoardHit::Kind::NewWorktreeThread, wt_btn, ""});

    Rect pick_btn = place_button(150.f);
    r.push_quad(pick_btn, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
    r.draw_icon(IconId::FolderOpen, {pick_btn.x + 8.f, pick_btn.y + 8.f, 16.f, 16.f}, th.text_secondary);
    r.push_clipped_text("Open Workflow File",
                        {pick_btn.x + 28.f, pick_btn.y, pick_btn.w - 32.f, btn_h},
                        metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);
    hits.push_back({BoardHit::Kind::PickWorkflowFile, pick_btn, ""});

    float y = by + btn_h + 10.f;
    r.push_text("Tip: press Cmd+K, type a goal, then choose \"Launch pipeline/fan-out with goal\". The buttons above use a default goal.",
                {content.x, y}, metrics::TEXT_UI_XS, th.text_tertiary);
    y += 20.f;

    // Active & Recent Orchestration Runs
    r.push_text("ORCHESTRATION RUNS", {content.x, y}, metrics::TEXT_UI_XS, th.text_tertiary,
                FontStyle::UiSemiBold);
    y += 22.f;

    auto orch = state.ensure_orchestrator();
    auto runs = orch ? orch->list_runs() : std::vector<OrchestrationRun>{};
    if (runs.empty()) {
        Rect empty_card = {content.x, y, content.w, 54.f};
        r.push_quad(empty_card, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
        r.push_text("No orchestration runs yet. Launch a Planner → Worker → Reviewer pipeline or Multi-Agent Fan-Out above.",
                    {empty_card.x + 14.f, empty_card.y + 19.f}, metrics::TEXT_UI_SM, th.text_tertiary);
        y += 66.f;
    } else {
        size_t shown = 0;
        for (const auto& run : runs) {
            if (shown >= 20) break;
            ++shown;
            const float card_h = 84.f;
            Rect card = {content.x, y, content.w, card_h};
            r.push_quad(card, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);

            Color sc = orch_status_color(run.status, th);
            r.push_quad({card.x + 12.f, card.y + 14.f, 8.f, 8.f}, sc, 4.f);
            r.push_text(run.name + "  (" + run.run_id + ")", {card.x + 28.f, card.y + 10.f},
                        metrics::TEXT_UI_SM, th.foreground, FontStyle::UiSemiBold);
            r.push_text(task_status_to_str(run.status), {card.x + card.w - 170.f, card.y + 10.f},
                        metrics::TEXT_UI_XS, sc, FontStyle::UiMedium);

            // Action button on right: Cancel if running, Cleanup Worktrees if finished
            Rect act_btn = {card.x + card.w - 92.f, card.y + 8.f, 82.f, 24.f};
            r.push_quad(act_btn, th.btn_secondary_bg, metrics::RADIUS_SM, 1.f, th.border);
            const char* act_lbl = (run.status == TaskStatus::Running) ? "Cancel" : "Cleanup";
            routes_centered_text(r, act_btn, act_lbl, metrics::TEXT_UI_XS, th.text_secondary,
                                 FontStyle::UiMedium);
            hits.push_back({run.status == TaskStatus::Running ? BoardHit::Kind::OrchCancelRun
                                                             : BoardHit::Kind::OrchCleanupRun,
                            act_btn, run.run_id});

            // Step chips row
            float sx = card.x + 12.f;
            const float sy = card.y + 42.f;
            for (const auto& t : run.tasks) {
                if (sx > card.x + card.w - 110.f) break;
                std::string chip_txt = t.title + " · " + task_status_to_str(t.status);
                float cw = std::min(190.f, r.measure_text(chip_txt, metrics::TEXT_UI_2XS, FontStyle::Ui).w + 20.f);
                Rect chip = {sx, sy, cw, 26.f};
                Color tsc = orch_status_color(t.status, th);
                r.push_quad(chip, th.btn_secondary_bg, 6.f, 1.f, tsc.with_alpha(0.55f));
                r.push_clipped_text(chip_txt, {chip.x + 8.f, chip.y, chip.w - 16.f, chip.h},
                                    metrics::TEXT_UI_2XS, th.foreground, FontStyle::Ui, true);
                if (!t.session_id.empty())
                    hits.push_back({BoardHit::Kind::OpenThread, chip, t.session_id});
                sx += cw + 8.f;
            }
            y += card_h + 10.f;
        }
    }

    // Workflow files discovered in active workspace
    y += 6.f;
    r.push_text("WORKSPACE WORKFLOW FILES", {content.x, y}, metrics::TEXT_UI_XS, th.text_tertiary,
                FontStyle::UiSemiBold);
    y += 22.f;
    if (!state.active_cwd.empty()) {
        std::error_code ec;
        bool any_wf = false;
        for (auto it = std::filesystem::directory_iterator(state.active_cwd, ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            auto ext = it->path().extension().string();
            if (ext == ".yaml" || ext == ".yml" || ext == ".json" || ext == ".toml") {
                auto wf = load_workflow_file(it->path());
                if (wf.ok) {
                    any_wf = true;
                    Rect row = {content.x, y, content.w, 46.f};
                    r.push_quad(row, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
                    r.draw_icon(IconId::Workflows, {row.x + 12.f, row.y + 13.f, 20.f, 20.f}, th.accent);
                    // Name clipped so it never runs under the Run button.
                    r.push_clipped_text(wf.value().name,
                                        {row.x + 40.f, row.y + 7.f, row.w - 40.f - 96.f, 18.f},
                                        metrics::TEXT_UI_SM, th.foreground, FontStyle::UiMedium, false);
                    const size_t n_steps = wf.value().steps.size();
                    std::string steps =
                        std::to_string(n_steps) + (n_steps == 1 ? " step" : " steps");
                    r.push_text(steps, {row.x + 40.f, row.y + 25.f},
                                metrics::TEXT_UI_XS, th.text_tertiary);

                    // Run button: executes the workflow on a detached worker
                    // thread (execute_workflow_persisted can call providers,
                    // so never on the UI thread). Greyed and inert while a
                    // run for this file is in flight.
                    const std::string file_key = it->path().string();
                    Rect run_btn = {row.x + row.w - 84.f, row.y + 11.f, 72.f, 24.f};
                    if (workflow_run_in_flight(state, file_key)) {
                        r.push_quad(run_btn, th.btn_secondary_bg.with_alpha(0.45f),
                                    metrics::RADIUS_SM, 1.f, th.border.with_alpha(0.5f));
                        routes_centered_text(r, run_btn, "Running…", metrics::TEXT_UI_XS,
                                             th.text_tertiary, FontStyle::UiMedium);
                    } else {
                        r.push_quad(run_btn, th.btn_secondary_bg, metrics::RADIUS_SM, 1.f,
                                    th.border);
                        routes_centered_text(r, run_btn, "Run", metrics::TEXT_UI_XS,
                                             th.foreground, FontStyle::UiMedium);
                        hits.push_back({BoardHit::Kind::RunWorkflowFile, run_btn, file_key});
                    }
                    y += 54.f;
                }
            }
        }
        if (!any_wf) {
            r.push_text("Place YAML/JSON/TOML workflow files in the project root to see them here.",
                        {content.x, y}, metrics::TEXT_UI_SM, th.text_tertiary);
            y += 24.f;
        }
    }

    // Workflow run history (wfrun-* records), newest first. Read-only.
    y += 6.f;
    r.push_text("WORKFLOW RUNS", {content.x, y}, metrics::TEXT_UI_XS, th.text_tertiary,
                FontStyle::UiSemiBold);
    y += 22.f;
    const auto wf_runs = workflow_runs_snapshot(state);
    if (wf_runs.empty()) {
        r.push_text("No workflow runs yet — press Run on a workflow file above.",
                    {content.x, y}, metrics::TEXT_UI_SM, th.text_tertiary);
    } else {
        constexpr size_t kMaxRunRows = 8;
        size_t shown = 0;
        for (const auto& rec : wf_runs) {
            if (shown >= kMaxRunRows) break;
            ++shown;
            const bool show_error = !rec.error.empty();
            const float row_h = show_error ? 54.f : 40.f;
            Rect row = {content.x, y, content.w, row_h};
            r.push_quad(row, th.card_bg, metrics::RADIUS_SM, 1.f, th.border);

            Color sc = workflow_run_status_color(rec.status, th);
            r.push_quad({row.x + 10.f, row.y + 16.f, 8.f, 8.f}, sc, 4.f);
            std::string head = short_run_id(rec.run_id) + "  " + rec.workflow_name;
            r.push_clipped_text(head, {row.x + 26.f, row.y + 5.f, row.w - 26.f - 16.f, 16.f},
                                metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, false);
            std::string meta = workflow_run_status_to_str(rec.status);
            meta += " · " + (rec.trigger.empty() ? "manual" : rec.trigger);
            const std::string rel = format_run_relative_time(rec.created_at, unix_time_ms());
            if (!rel.empty()) meta += " · " + rel;
            r.push_clipped_text(meta, {row.x + 26.f, row.y + 21.f, row.w - 26.f - 16.f, 14.f},
                                metrics::TEXT_UI_2XS, sc, FontStyle::Ui, false);
            if (show_error) {
                r.push_clipped_text(workflow_error_snippet(rec.error),
                                    {row.x + 26.f, row.y + 36.f, row.w - 26.f - 16.f, 14.f},
                                    metrics::TEXT_UI_2XS, th.destructive, FontStyle::Ui, false);
                hits.push_back({BoardHit::Kind::CopyText, row, rec.error});
            }
            y += row_h + 4.f;
        }
        if (shown < wf_runs.size()) {
            r.push_text("...", {content.x, y}, metrics::TEXT_UI_XS, th.text_tertiary);
            y += 20.f;
        }
    }
    content_h = y + scroll - content.y;

    r.pop_clip();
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
        r.push_text("Loading git status...", {content.x, y},
                    metrics::TEXT_UI_SM, th.text_tertiary);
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
    impl_->board_scroll = std::clamp(impl_->board_scroll, 0.f,
                                     std::max(0.f, impl_->board_content_h - (bounds.h - kHeaderHeight - 24.f)));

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
                             impl_->board_content_h);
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
        auto over = [&](const auto& hits, auto rect_of) {
            return std::any_of(hits.begin(), hits.end(),
                               [&](const auto& h) { return rect_of(h).contains(ev.pos); });
        };
        const bool hand =
            state.route == RouteKind::Tasks   ? over(impl_->tasks.hits, [](const auto& h) { return h.rect; })
            : state.route == RouteKind::Inbox ? over(impl_->inbox_hits, [](const auto& h) { return h.first; })
                                              : over(impl_->board_hits, [](const auto& h) { return h.rect; });
        state.window->set_cursor(hand ? CursorStyle::PointingHand : CursorStyle::Arrow);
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
            const Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                                  bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
            if (!content.contains(ev.pos)) return false;  // scrolled-out rows are not clickable
            if (ev.type == InputEvent::Type::Scroll) {
                impl_->board_scroll = std::clamp(impl_->board_scroll - ev.delta.y, 0.f,
                                                 std::max(0.f, impl_->board_content_h - content.h));
                return true;
            }
            if (ev.type != InputEvent::Type::MouseDown || ev.button != 0) return false;
            // Hit-test against the regions registered by the most recent
            // render pass (last drawn wins, so overlapping regions resolve
            // to the topmost one).
            for (auto it = impl_->board_hits.rbegin(); it != impl_->board_hits.rend(); ++it) {
                if (!it->rect.contains(ev.pos)) continue;
                switch (it->kind) {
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
                                    state.push_toast("Workflow loaded", wf.value().name);
                                } else {
                                    state.push_toast("Invalid workflow", wf.err, true);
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
                        state.push_toast("Copied to clipboard", it->payload.substr(0, 200));
                        return true;
                    case BoardHit::Kind::OrchCancelRun: {
                        auto orch = state.ensure_orchestrator();
                        if (orch) {
                            orch->cancel_run(it->payload);
                            state.push_toast("Orchestration cancelled", it->payload);
                        }
                        return true;
                    }
                    case BoardHit::Kind::OrchCleanupRun: {
                        auto orch = state.ensure_orchestrator();
                        if (orch) {
                            auto res = orch->cleanup_run_worktrees(it->payload, true);
                            if (res) state.push_toast("Worktrees cleaned up", it->payload);
                            else state.push_toast("Cleanup notice", res.err, true);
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
