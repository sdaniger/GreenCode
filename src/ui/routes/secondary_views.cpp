#include "internal.hpp"

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <thread>

#include "greencode/core/git.hpp"
#include "greencode/core/workspace_meta.hpp"
#include "greencode/ui/app.hpp"

namespace greencode::ui {

namespace {

constexpr float kHeaderHeight = 52.f;
constexpr float kCardGap = 12.f;
constexpr float kCardPadding = 16.f;
constexpr float kRowHeight = 36.f;

// Non-blocking async git snapshot cache so render_*() never blocks the UI thread.
struct AsyncGitCache {
    struct Entry {
        git::GitStatus status;
        bool has_status = false;
        std::vector<git::GitCommitInfo> log;
        uint64_t fetched_ms = 0;
        bool fetching = false;
    };
    std::mutex mu;
    std::map<std::string, Entry> entries;

    Entry snapshot_or_fetch(const std::filesystem::path& cwd, bool want_log, PlatformWindow* win) {
        const std::string key = cwd.string();
        const uint64_t now = unix_time_ms();
        Entry snap;
        bool launch = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            auto& e = entries[key];
            snap = e;
            if (!e.fetching && (e.fetched_ms == 0 || now - e.fetched_ms > 5000)) {
                e.fetching = true;
                launch = true;
            }
        }
        if (launch) {
            std::thread([this, key, cwd, want_log, win]() {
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

void render_inbox(IRenderer& r, Rect bounds, AppState& state) {
    auto& th = r.theme();
    draw_page_header(r, bounds, "Inbox", "Unread and recent threads", th);

    Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                    bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
    r.push_clip(content);

    float y = content.y;
    int shown = 0;
    for (const auto& meta : state.sessions) {
        if (shown >= 30) break;
        if (!meta.unread && shown > 0 && meta.updated < state.sessions[0].updated - 86400000) {
            // Skip old read threads beyond the first few.
            continue;
        }
        Rect row = {content.x, y, content.w, 56.f};
        r.push_quad(row, th.card_bg, metrics::RADIUS_MD);

        // Unread dot.
        if (meta.unread) {
            r.push_quad({row.x + 12.f, row.y + 24.f, 8.f, 8.f}, th.accent, 4.f);
        }

        r.push_text(meta.title.empty() ? "Untitled" : meta.title,
                    {row.x + 28.f, row.y + 8.f}, metrics::TEXT_UI_SM,
                    th.foreground, FontStyle::UiMedium);
        std::string detail = meta.cwd.filename().string() + "  ·  " + meta.model;
        r.push_text(detail, {row.x + 28.f, row.y + 28.f},
                    metrics::TEXT_UI_XS, th.text_tertiary);

        y += 56.f + 8.f;
        ++shown;
    }

    if (shown == 0) {
        r.push_text("No threads yet", {content.x, content.y + 20.f},
                    metrics::TEXT_UI_SM, th.text_tertiary);
    }

    r.pop_clip();
}

// ---- Projects ------------------------------------------------------------

void render_projects(IRenderer& r, Rect bounds, AppState& state) {
    auto& th = r.theme();
    draw_page_header(r, bounds, "Projects", "Workspace folders", th);

    Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                    bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
    r.push_clip(content);

    float card_w = (content.w - kCardGap) * 0.5f;
    float y = content.y;
    float x = content.x;
    int col = 0;

    for (const auto& proj : state.projects) {
        Rect card = {x, y, card_w, 100.f};
        r.push_quad(card, th.card_bg, metrics::RADIUS_LG);

        std::string name = proj.filename().string();
        if (name.empty()) name = proj.string();
        r.push_text(name, {card.x + kCardPadding, card.y + 12.f},
                    metrics::TEXT_UI_SM, th.foreground, FontStyle::UiSemiBold);

        // Git info (async cached so render never blocks the UI thread).
        auto entry = git_cache().snapshot_or_fetch(proj, false, state.window);
        std::string branch = entry.has_status ? "not a repo" : "loading...";
        std::string changes;
        if (entry.has_status && entry.status.is_repo) {
            branch = entry.status.branch;
            size_t n = entry.status.files.size();
            changes = std::to_string(n) + " changed";
        }
        r.draw_icon(IconId::GitBranch,
                    {card.x + kCardPadding, card.y + 36.f, 14.f, 14.f},
                    th.text_tertiary);
        r.push_text(branch, {card.x + kCardPadding + 18.f, card.y + 36.f},
                    metrics::TEXT_UI_XS, th.text_secondary);
        if (!changes.empty()) {
            r.push_text(changes, {card.x + kCardPadding, card.y + 54.f},
                        metrics::TEXT_UI_XS, th.warning);
        }

        // Open button.
        Rect open_btn = {card.x + kCardPadding, card.y + 70.f, 80.f, 22.f};
        r.push_quad(open_btn, th.btn_secondary_bg, metrics::RADIUS_SM);
        r.push_clipped_text("Open Thread", open_btn, metrics::TEXT_UI_XS,
                            th.foreground, FontStyle::UiMedium, true);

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
    r.push_clipped_text("Add Folder", add_card.inset(0.f, 56.f),
                        metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::Ui, true);

    r.pop_clip();
}

// ---- Tasks ---------------------------------------------------------------

void render_tasks(IRenderer& r, Rect bounds, AppState& state) {
    auto& th = r.theme();
    draw_page_header(r, bounds, "Tasks", "Cross-session todo checklist", th);

    Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                    bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
    r.push_clip(content);

    float y = content.y;
    bool any = false;

    if (state.db) {
        for (const auto& meta : state.sessions) {
            auto todos = state.db->load_todos(meta.id);
            if (!todos.ok || todos.value().empty()) continue;
            any = true;

            r.push_text(meta.title.empty() ? meta.id : meta.title,
                        {content.x, y}, metrics::TEXT_UI_SM,
                        th.text_tertiary, FontStyle::UiSemiBold);
            y += 24.f;

            for (const auto& todo : todos.value()) {
                Rect row = {content.x, y, content.w, kRowHeight};
                bool done = (todo.status == "completed" || todo.status == "cancelled");

                Color box_color = done ? th.success : th.border_heavy;
                r.push_quad({row.x, row.y + 10.f, 16.f, 16.f},
                            done ? th.success.with_alpha(0.2f) : Color{},
                            metrics::RADIUS_SM, 1.5f, box_color);
                if (done) {
                    r.draw_icon(IconId::Check, {row.x + 2.f, row.y + 12.f, 12.f, 12.f},
                                th.success);
                }

                Color text_color = done ? th.text_tertiary : th.foreground;
                r.push_clipped_text(todo.content,
                                    {row.x + 26.f, row.y, row.w - 30.f, row.h},
                                    metrics::TEXT_UI_SM, text_color,
                                    FontStyle::Ui, true);
                y += kRowHeight + 2.f;
            }
            y += 12.f;
        }
    }

    if (!any) {
        r.push_text("No tasks yet — todos appear here as agents work",
                    {content.x, content.y + 20.f},
                    metrics::TEXT_UI_SM, th.text_tertiary);
    }

    r.pop_clip();
}

// ---- Workflows & Orchestration Board -------------------------------------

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

void render_workflows(IRenderer& r, Rect bounds, AppState& state) {
    auto& th = r.theme();
    draw_page_header(r, bounds, "Orchestration & Workflows",
                     "Multi-agent DAG pipelines, fan-out & isolated Git worktrees", th);

    Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                    bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
    r.push_clip(content);

    // Top Action Bar: 4 buttons (Pipeline, Fan-Out, New Worktree Thread, Open Workflow File)
    const float btn_h = 32.f;
    const float btn_gap = 8.f;
    float bx = content.x;

    Rect pipe_btn = {bx, content.y, 195.f, btn_h};
    r.push_quad(pipe_btn, th.btn_primary_bg, metrics::RADIUS_MD);
    r.draw_icon(IconId::Workflows, {pipe_btn.x + 8.f, pipe_btn.y + 8.f, 16.f, 16.f}, th.btn_primary_fg);
    r.push_clipped_text("Planner → Worker → Reviewer",
                        {pipe_btn.x + 28.f, pipe_btn.y, pipe_btn.w - 32.f, btn_h},
                        metrics::TEXT_UI_XS, th.btn_primary_fg, FontStyle::UiMedium, true);
    bx += pipe_btn.w + btn_gap;

    Rect fan_btn = {bx, content.y, 155.f, btn_h};
    r.push_quad(fan_btn, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
    r.draw_icon(IconId::Sparkles, {fan_btn.x + 8.f, fan_btn.y + 8.f, 16.f, 16.f}, th.accent);
    r.push_clipped_text("Multi-Agent Fan-Out",
                        {fan_btn.x + 28.f, fan_btn.y, fan_btn.w - 32.f, btn_h},
                        metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);
    bx += fan_btn.w + btn_gap;

    Rect wt_btn = {bx, content.y, 155.f, btn_h};
    r.push_quad(wt_btn, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
    r.draw_icon(IconId::GitBranch, {wt_btn.x + 8.f, wt_btn.y + 8.f, 16.f, 16.f}, th.accent);
    r.push_clipped_text("New Worktree Thread",
                        {wt_btn.x + 28.f, wt_btn.y, wt_btn.w - 32.f, btn_h},
                        metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);
    bx += wt_btn.w + btn_gap;

    Rect pick_btn = {bx, content.y, 150.f, btn_h};
    r.push_quad(pick_btn, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
    r.draw_icon(IconId::FolderOpen, {pick_btn.x + 8.f, pick_btn.y + 8.f, 16.f, 16.f}, th.text_secondary);
    r.push_clipped_text("Open Workflow File",
                        {pick_btn.x + 28.f, pick_btn.y, pick_btn.w - 32.f, btn_h},
                        metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);

    float y = content.y + btn_h + 10.f;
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
            if (shown >= 6 || y > content.y + content.h - 40.f) break;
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
            r.push_clipped_text(act_lbl, act_btn, metrics::TEXT_UI_XS, th.text_secondary,
                                FontStyle::UiMedium, true);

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
            if (y > content.y + content.h - 48.f) break;
            auto ext = it->path().extension().string();
            if (ext == ".yaml" || ext == ".yml" || ext == ".json" || ext == ".toml") {
                auto wf = load_workflow_file(it->path());
                if (wf.ok) {
                    any_wf = true;
                    Rect row = {content.x, y, content.w, 46.f};
                    r.push_quad(row, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
                    r.draw_icon(IconId::Workflows, {row.x + 12.f, row.y + 13.f, 20.f, 20.f}, th.accent);
                    r.push_text(wf.value().name, {row.x + 40.f, row.y + 7.f},
                                metrics::TEXT_UI_SM, th.foreground, FontStyle::UiMedium);
                    std::string steps = std::to_string(wf.value().steps.size()) + " steps";
                    r.push_text(steps, {row.x + 40.f, row.y + 25.f},
                                metrics::TEXT_UI_XS, th.text_tertiary);
                    y += 54.f;
                }
            }
        }
        if (!any_wf) {
            r.push_text("Place YAML/JSON/TOML workflow files in the project root to see them here.",
                        {content.x, y}, metrics::TEXT_UI_SM, th.text_tertiary);
        }
    }

    r.pop_clip();
}

// ---- Pull Requests -------------------------------------------------------

void render_pull_requests(IRenderer& r, Rect bounds, AppState& state) {
    auto& th = r.theme();
    draw_page_header(r, bounds, "Pull Requests", "Branch & diff summary", th);

    Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                    bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
    r.push_clip(content);

    float y = content.y;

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
    r.push_quad(branch_card, th.card_bg, metrics::RADIUS_LG);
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

    std::string changes = std::to_string(entry.status.files.size()) + " files changed";
    r.push_text(changes, {branch_card.x + kCardPadding, branch_card.y + 56.f},
                metrics::TEXT_UI_XS, th.warning);

    y += 72.f + kCardGap;

    // Recent commits.
    r.push_text("Recent Commits", {content.x, y},
                metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::UiSemiBold);
    y += 24.f;

    for (const auto& commit : entry.log) {
        Rect row = {content.x, y, content.w, 40.f};
        r.push_quad(row, th.card_bg, metrics::RADIUS_SM);
        r.push_text(commit.short_hash, {row.x + 10.f, row.y + 10.f},
                    metrics::TEXT_UI_XS, th.accent, FontStyle::Mono);
        r.push_clipped_text(commit.subject,
                            {row.x + 70.f, row.y, row.w - 180.f, row.h},
                            metrics::TEXT_UI_SM, th.foreground,
                            FontStyle::Ui, true);
        r.push_text(commit.relative_time,
                    {row.right() - 100.f, row.y + 10.f},
                    metrics::TEXT_UI_XS, th.text_tertiary);
        y += 40.f + 4.f;
    }

    r.pop_clip();
}

// ---- Plugins -------------------------------------------------------------

void render_plugins(IRenderer& r, Rect bounds, AppState& state) {
    auto& th = r.theme();
    draw_page_header(r, bounds, "Plugins", "Discovered skills and rules", th);

    Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                    bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
    r.push_clip(content);

    float y = content.y;
    std::filesystem::path cwd = state.active_cwd.empty()
        ? std::filesystem::current_path()
        : state.active_cwd;

    // Skills section.
    r.push_text("Skills", {content.x, y},
                metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::UiSemiBold);
    y += 24.f;

    auto skills = discover_skills(cwd);
    if (skills.empty()) {
        r.push_text("No skills discovered", {content.x + 8.f, y},
                    metrics::TEXT_UI_SM, th.text_tertiary);
        y += 24.f;
    } else {
        for (const auto& skill : skills) {
            Rect row = {content.x, y, content.w, 44.f};
            r.push_quad(row, th.card_bg, metrics::RADIUS_MD);
            r.draw_icon(IconId::Sparkles,
                        {row.x + 12.f, row.y + 12.f, 20.f, 20.f},
                        th.purple);
            r.push_text(skill.name, {row.x + 40.f, row.y + 6.f},
                        metrics::TEXT_UI_SM, th.foreground, FontStyle::UiMedium);
            r.push_clipped_text(skill.description,
                                {row.x + 40.f, row.y + 24.f, row.w - 50.f, 16.f},
                                metrics::TEXT_UI_XS, th.text_tertiary,
                                FontStyle::Ui, true);
            y += 44.f + 6.f;
        }
    }

    y += kCardGap;

    // Rules section.
    r.push_text("Rules", {content.x, y},
                metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::UiSemiBold);
    y += 24.f;

    auto rules = discover_rules(cwd);
    if (rules.empty()) {
        r.push_text("No rules discovered", {content.x + 8.f, y},
                    metrics::TEXT_UI_SM, th.text_tertiary);
        y += 24.f;
    } else {
        for (const auto& rule : rules) {
            Rect row = {content.x, y, content.w, 36.f};
            r.push_quad(row, th.card_bg, metrics::RADIUS_MD);
            r.draw_icon(IconId::Shield,
                        {row.x + 12.f, row.y + 8.f, 20.f, 20.f},
                        th.blue);
            r.push_clipped_text(rule.name,
                                {row.x + 40.f, row.y, row.w - 50.f, row.h},
                                metrics::TEXT_UI_SM, th.foreground,
                                FontStyle::Ui, true);
            y += 36.f + 4.f;
        }
    }

    r.pop_clip();
}

}  // namespace

// ---------------------------------------------------------------------------
// RoutesView PIMPL — dispatches to the correct secondary route renderer.
// ---------------------------------------------------------------------------

struct RoutesView::Impl {
    AppState& state;
    float scroll_y = 0.f;

    explicit Impl(AppState& s) : state(s) {}
};

RoutesView::RoutesView(AppState& state) : impl_(std::make_unique<Impl>(state)) {}
RoutesView::~RoutesView() = default;

void RoutesView::render(IRenderer& r, Rect bounds) {
    if (bounds.empty()) return;
    auto& state = impl_->state;

    switch (state.route) {
        case RouteKind::Inbox:
            render_inbox(r, bounds, state);
            break;
        case RouteKind::Projects:
            render_projects(r, bounds, state);
            break;
        case RouteKind::Tasks:
            render_tasks(r, bounds, state);
            break;
        case RouteKind::Workflows:
            render_workflows(r, bounds, state);
            break;
        case RouteKind::PullRequests:
            render_pull_requests(r, bounds, state);
            break;
        case RouteKind::Plugins:
            render_plugins(r, bounds, state);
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

    switch (state.route) {
        case RouteKind::Settings:
            return handle_settings_event(ev, bounds, state);

        case RouteKind::Projects: {
            if (ev.type == InputEvent::Type::MouseDown) {
                Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                                bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
                if (content.contains(ev.pos)) {
                    float card_w = (content.w - kCardGap) * 0.5f;
                    float local_x = ev.pos.x - content.x;
                    float local_y = ev.pos.y - content.y;
                    int col = static_cast<int>(local_x / (card_w + kCardGap));
                    int row_idx = static_cast<int>(local_y / (100.f + kCardGap));
                    int idx = row_idx * 2 + col;
                    if (idx >= 0 && idx < static_cast<int>(state.projects.size())) {
                        // Open thread for this project.
                        state.create_new_thread(state.projects[static_cast<size_t>(idx)]);
                        return true;
                    }
                    // Check "Add Folder" card.
                    if (idx == static_cast<int>(state.projects.size())) {
                        if (auto dir = state.window->open_folder_dialog()) {
                            state.add_project(*dir);
                        }
                        return true;
                    }
                }
            }
            return false;
        }

        case RouteKind::Workflows: {
            if (ev.type == InputEvent::Type::MouseDown) {
                Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                                bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
                const float btn_h = 32.f;
                const float btn_gap = 8.f;
                float bx = content.x;
                Rect pipe_btn = {bx, content.y, 195.f, btn_h};
                bx += pipe_btn.w + btn_gap;
                Rect fan_btn = {bx, content.y, 155.f, btn_h};
                bx += fan_btn.w + btn_gap;
                Rect wt_btn = {bx, content.y, 155.f, btn_h};
                bx += wt_btn.w + btn_gap;
                Rect pick_btn = {bx, content.y, 150.f, btn_h};

                if (pipe_btn.contains(ev.pos)) {
                    (void)state.launch_pipeline_orchestration("");
                    return true;
                }
                if (fan_btn.contains(ev.pos)) {
                    (void)state.launch_fanout_orchestration("");
                    return true;
                }
                if (wt_btn.contains(ev.pos)) {
                    (void)state.create_worktree_thread(state.active_cwd);
                    return true;
                }
                if (pick_btn.contains(ev.pos)) {
                    if (auto file = state.window->open_file_dialog()) {
                        auto wf = load_workflow_file(*file);
                        if (wf.ok) {
                            state.push_toast("Workflow loaded", wf.value().name);
                        } else {
                            state.push_toast("Invalid workflow", wf.err, true);
                        }
                    }
                    return true;
                }

                // Check Cancel / Cleanup button on orchestration run cards
                auto orch = state.ensure_orchestrator();
                auto runs = orch ? orch->list_runs() : std::vector<OrchestrationRun>{};
                float y = content.y + btn_h + 20.f + 22.f;
                for (size_t i = 0; i < runs.size() && i < 6; ++i) {
                    Rect act_btn = {content.x + content.w - 92.f, y + 8.f, 82.f, 24.f};
                    if (act_btn.contains(ev.pos)) {
                        if (runs[i].status == TaskStatus::Running) {
                            orch->cancel_run(runs[i].run_id);
                            state.push_toast("Orchestration cancelled", runs[i].run_id);
                        } else {
                            auto res = orch->cleanup_run_worktrees(runs[i].run_id, true);
                            if (res) state.push_toast("Worktrees cleaned up", runs[i].run_id);
                            else state.push_toast("Cleanup notice", res.err, true);
                        }
                        return true;
                    }
                    y += 84.f + 10.f;
                }
            }
            return false;
        }

        case RouteKind::Inbox: {
            if (ev.type == InputEvent::Type::MouseDown) {
                Rect content = {bounds.x + 24.f, bounds.y + kHeaderHeight,
                                bounds.w - 48.f, bounds.h - kHeaderHeight - 24.f};
                if (content.contains(ev.pos)) {
                    float local_y = ev.pos.y - content.y;
                    int idx = static_cast<int>(local_y / 64.f);
                    if (idx >= 0 && idx < static_cast<int>(state.sessions.size())) {
                        state.open_thread(state.sessions[static_cast<size_t>(idx)].id);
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
