#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <thread>

#include "../shell/internal.hpp"
#include "greencode/core/git.hpp"
#include "greencode/ui/app.hpp"

namespace greencode::ui::inspector {
namespace {

constexpr float kBarH = 38.f;
constexpr float kCommitH = 78.f;
constexpr float kSectionH = 26.f;
constexpr float kRowH = 26.f;
constexpr float kPad = 10.f;

bool is_staged_change(const git::GitFileChange& f) {
    return !f.untracked && f.index_status != ' ' && f.index_status != '?';
}

bool is_unstaged_change(const git::GitFileChange& f) {
    return f.untracked || f.worktree_status != ' ';
}

std::string generate_commit_message(const git::GitStatus& st) {
    std::vector<std::string> names;
    for (const auto& f : st.files) {
        if (is_staged_change(f)) names.push_back(std::filesystem::path(f.path).filename().string());
    }
    if (names.empty()) {
        for (const auto& f : st.files) names.push_back(std::filesystem::path(f.path).filename().string());
    }
    if (names.empty()) return "chore: update workspace";
    if (names.size() == 1) return "chore: update " + names[0];
    if (names.size() == 2) return "chore: update " + names[0] + " and " + names[1];
    return "chore: update " + names[0] + " and " + std::to_string(names.size() - 1) + " files";
}

Color status_color(char ch, const Theme& th) {
    switch (ch) {
        case 'M': return th.warning;
        case 'A': return th.success;
        case 'D': return th.destructive;
        case '?': return th.purple;
        default: return th.text_tertiary;
    }
}

void draw_small_btn(IRenderer& r, Rect rc, const char* label, const Theme& th,
                    bool primary, bool enabled, bool hovered) {
    const Color bg = !enabled ? th.btn_secondary_bg
                              : (primary ? Color::mix(th.accent, th.on_accent(), hovered ? 0.10f : 0.f)
                                         : (hovered ? th.list_hover : th.btn_secondary_bg));
    const Color fg = !enabled ? th.text_tertiary
                              : (primary ? th.on_accent() : th.foreground);
    r.push_quad(rc, bg, metrics::RADIUS_SM, primary ? 0.f : 1.f, th.border);
    const float tw = r.measure_text(label, metrics::TEXT_UI_XS, FontStyle::UiMedium).w;
    r.push_clipped_text(label, {rc.x + std::max(3.f, (rc.w - tw) * 0.5f), rc.y, rc.w - 4.f, rc.h},
                        metrics::TEXT_UI_XS, fg, FontStyle::UiMedium, true);
}

}  // namespace

struct SourceControl::Impl {
    AppState& state;
    std::filesystem::path cwd;
    git::GitStatus status;
    bool has_status = false;
    std::string status_error;
    bool staged_open = true;
    bool changes_open = true;
    std::string commit_msg;
    std::string commit_marked;
    bool msg_focused = false;
    float scroll = 0.f;
    Point mouse{};
    std::function<void(const std::string&)> on_open_diff;

    // Git and gh work that may wait for hooks or the network runs off the UI thread.
    enum class Op { Commit, Pull, Push, Sync, PullRequest, Lookup };
    struct Job {
        std::mutex mu;
        bool done = false;
        Op op{};
        std::filesystem::path cwd;
        bool committed = false;
        std::string detail;
        std::string error;
        std::optional<git::PullRequest> pr;
    };
    std::shared_ptr<Job> job;     // what the user asked for; one at a time
    std::shared_ptr<Job> lookup;  // quiet search for the branch's pull request
    std::string lookup_key;
    uint64_t lookup_ms = 0;
    std::string last_error;       // stays until the next action; a toast is gone too soon
    std::optional<git::PullRequest> pr;
    bool has_remote = false;
    std::string base_branch;

    Rect hit_pull{};
    Rect hit_push{};
    Rect hit_sync{};
    Rect hit_merge_back{};
    Rect hit_input{};
    Rect hit_generate{};
    Rect hit_commit{};
    Rect hit_request{};
    Rect hit_pr{};
    Rect hit_staged_hdr{};
    Rect hit_changes_hdr{};
    std::vector<std::pair<Rect, std::string>> hit_unstage;
    std::vector<std::pair<Rect, std::string>> hit_stage;
    std::vector<std::pair<Rect, std::string>> hit_row_open;

    explicit Impl(AppState& s) : state(s) {}

    void do_refresh() {
        status_error.clear();
        if (cwd.empty()) {
            has_status = false;
            status = {};
            return;
        }
        auto res = git::status(cwd);
        if (res.ok && res.value().is_repo) {
            status = std::move(res.value());
            has_status = true;
            has_remote = git::has_remote(cwd);
            base_branch = has_remote ? git::default_branch(cwd) : std::string{};
            look_up_pull_request();
        } else {
            has_status = false;
            status = {};
            if (!res.ok) status_error = res.err;
        }
    }

    bool on_base() const { return status.branch == base_branch; }

    // The request that started the thread says what the change is for: its first sentence.
    // Once that has its pull request, the latest request describes the next commit.
    std::string generate_message() const {
        const auto rt = state.runtimes.find(state.active_session_id);
        if (rt != state.runtimes.end() && rt->second) {
            const auto& turns = rt->second->turns;
            const auto asked = [](const TranscriptTurn& t) { return t.kind == TranscriptTurn::Kind::User; };
            const auto last = std::find_if(turns.rbegin(), turns.rend(), asked);
            const TranscriptTurn* turn = last == turns.rend() ? nullptr
                                         : pr                 ? &*last
                                                              : &*std::find_if(turns.begin(), turns.end(), asked);
            if (turn) {
                std::string text = turn->text.substr(0, turn->text.find('\n'));
                for (const char* stop : {"。", ". "}) text = text.substr(0, text.find(stop));
                if (!text.empty() && text.back() == '.') text.pop_back();
                // Too long for a subject line, a command, or a quoted diff: name the files instead.
                if (!text.empty() && text.size() <= 200 && text[0] != '`' && text[0] != '/') return text;
            }
        }
        return generate_commit_message(status);
    }

    void look_up_pull_request() {
        const std::string key = cwd.string() + "\n" + status.branch;
        const uint64_t now = unix_time_ms();
        if (key != lookup_key) pr.reset();
        else if (now - lookup_ms < 60000) return;
        lookup_key = key;
        lookup_ms = now;
        lookup.reset();
        if (has_remote && !on_base() && !status.upstream.empty()) lookup = launch(Op::Lookup, {});
    }

    std::shared_ptr<Job> launch(Op op, std::string message) {
        auto j = std::make_shared<Job>();
        j->op = op;
        j->cwd = cwd;
        const bool stage = staged_files().empty();
        const bool dirty = !status.files.empty();
        std::thread([j, win = state.window, branch = status.branch, message = std::move(message), stage, dirty, base = base_branch] {
            const auto& dir = j->cwd;
            std::string error, detail;
            std::optional<git::PullRequest> found;
            bool committed = false;
            auto step = [&](auto res) {
                if (!res.ok) error = res.err;
                return res.ok;
            };
            auto commit = [&] {
                if (stage && !step(git::stage_all(dir))) return false;
                return committed = step(git::commit(dir, message));
            };
            switch (j->op) {
                case Op::Commit:
                    commit();
                    detail = message;
                    break;
                case Op::Pull: step(git::pull(dir)); break;
                case Op::Push: step(git::push(dir)); break;
                case Op::Sync: (void)(step(git::pull(dir)) && step(git::push(dir))); break;
                case Op::PullRequest: {
                    if (git::current_branch(dir) == base) {  // may have changed since the last refresh
                        std::string subject = message;
                        if (!dirty) {
                            if (auto last = git::log(dir, 1); last.ok && !last.value().empty()) subject = last.value()[0].subject;
                        }
                        if (!step(git::checkout(dir, git::branch_name_for(dir, subject), true))) break;
                    }
                    if (dirty && !commit()) break;
                    auto res = git::open_pull_request(dir);
                    if (!res.ok) { error = res.err; break; }
                    found = res.value();
                    detail = found->url;
                    break;
                }
                case Op::Lookup:
                    // Quiet: without gh or a GitHub remote there is simply nothing to show.
                    if (auto res = git::find_pull_request(dir, branch); res.ok) found = res.value();
                    break;
            }
            {
                std::lock_guard lock(j->mu);
                j->error = std::move(error);
                j->detail = std::move(detail);
                j->pr = std::move(found);
                j->committed = committed;
                j->done = true;
            }
            if (win) win->request_redraw();
        }).detach();
        return j;
    }

    void start(Op op, std::string message = {}) {
        if (job || !has_status) return;
        last_error.clear();
        job = launch(op, std::move(message));
    }

    bool collect() {
        bool changed = false;
        if (lookup) {
            std::lock_guard lock(lookup->mu);
            if (lookup->done) { pr = lookup->pr; changed = true; }
        }
        if (changed) lookup.reset();
        if (!job) return changed;
        {
            std::lock_guard lock(job->mu);
            if (!job->done) return changed;
        }
        const auto j = std::exchange(job, nullptr);
        const bool ok = j->error.empty();
        const char* title = "";
        switch (j->op) {
            case Op::Commit: title = ok ? tr(state, "Committed", "コミットしました") : tr(state, "Commit failed", "コミットに失敗しました"); break;
            case Op::Pull: title = ok ? tr(state, "Pulled", "Pull しました") : tr(state, "Pull failed", "Pull に失敗しました"); break;
            case Op::Push: title = ok ? tr(state, "Pushed", "Push しました") : tr(state, "Push failed", "Push に失敗しました"); break;
            case Op::Sync: title = ok ? tr(state, "Synced", "同期しました") : tr(state, "Sync failed", "同期に失敗しました"); break;
            case Op::PullRequest:
                title = ok ? tr(state, "Pull request is ready", "PR を用意しました")
                      : j->committed ? tr(state, "Committed, but no pull request", "コミット済みですが、PR は作れませんでした")
                                     : tr(state, "Could not create the pull request", "PR を作成できませんでした");
                break;
            case Op::Lookup: break;
        }
        state.push_toast(title, ok ? j->detail : j->error, !ok);
        if (j->cwd != cwd) return true;
        last_error = ok ? std::string{} : std::string(title) + "\n" + j->error;
        if (j->committed) { commit_msg.clear(); commit_marked.clear(); }
        do_refresh();
        if (j->pr) { pr = j->pr; lookup.reset(); }
        return true;
    }

    std::vector<const git::GitFileChange*> staged_files() const {
        std::vector<const git::GitFileChange*> out;
        for (const auto& f : status.files) {
            if (is_staged_change(f)) out.push_back(&f);
        }
        return out;
    }

    std::vector<const git::GitFileChange*> unstaged_files() const {
        std::vector<const git::GitFileChange*> out;
        for (const auto& f : status.files) {
            if (is_unstaged_change(f)) out.push_back(&f);
        }
        return out;
    }

    bool is_worktree_branch() const {
        return has_status && status.branch.rfind("gc/", 0) == 0;
    }

    std::optional<std::filesystem::path> main_repo_root() const {
        if (!is_worktree_branch()) return std::nullopt;
        auto wts = git::list_worktrees(cwd);
        if (!wts.ok || wts.value().empty()) return std::nullopt;
        const auto& main_wt = wts.value().front();
        if (main_wt.path == status.root || main_wt.path.empty()) return std::nullopt;
        return main_wt.path;
    }
};

SourceControl::SourceControl(AppState& state) : impl_(std::make_unique<Impl>(state)) {}
SourceControl::~SourceControl() = default;

void SourceControl::set_cwd(const std::filesystem::path& cwd) {
    if (impl_->cwd == cwd) return;
    impl_->cwd = cwd;
    impl_->scroll = 0.f;
    impl_->last_error.clear();
    impl_->commit_msg.clear();  // written for the other folder's changes
    impl_->do_refresh();
}

void SourceControl::refresh() { impl_->do_refresh(); }
bool SourceControl::poll() { return impl_->collect(); }

void SourceControl::set_open_diff_callback(std::function<void(const std::string&)> cb) {
    impl_->on_open_diff = std::move(cb);
}

size_t SourceControl::staged_count() const { return impl_->staged_files().size(); }
size_t SourceControl::unstaged_count() const { return impl_->unstaged_files().size(); }

bool SourceControl::stage_file(std::string_view rel_path) {
    auto res = git::stage_file(impl_->cwd, rel_path);
    if (!res.ok) {
        impl_->state.push_toast(tr(impl_->state, "Stage failed", "ステージに失敗しました"), res.err, true);
        return false;
    }
    impl_->do_refresh();
    return true;
}

bool SourceControl::unstage_file(std::string_view rel_path) {
    auto res = git::unstage_file(impl_->cwd, rel_path);
    if (!res.ok) {
        impl_->state.push_toast(tr(impl_->state, "Unstage failed", "アンステージに失敗しました"), res.err, true);
        return false;
    }
    impl_->do_refresh();
    return true;
}

bool SourceControl::commit(std::string_view message) {
    if (!impl_->has_status) return false;
    if (message.find_first_not_of(" \t\r\n") == std::string_view::npos) {
        impl_->state.push_toast(
            tr(impl_->state, "Commit message required", "コミットメッセージを入力してください"),
            tr(impl_->state, "Type a message or use the generate button first",
               "メッセージを入力するか、生成ボタンを押してください"),
            true);
        return false;
    }
    impl_->start(Impl::Op::Commit, std::string(message));
    return true;
}

void SourceControl::render(IRenderer& r, Rect bounds) {
    if (bounds.empty()) return;
    auto& impl = *impl_;
    const Theme& th = r.theme();
    const AppState& st = impl.state;

    impl.hit_pull = impl.hit_push = impl.hit_sync = impl.hit_merge_back = Rect{};
    impl.hit_input = impl.hit_generate = impl.hit_commit = impl.hit_request = impl.hit_pr = Rect{};
    impl.hit_staged_hdr = impl.hit_changes_hdr = Rect{};
    impl.hit_unstage.clear();
    impl.hit_stage.clear();
    impl.hit_row_open.clear();

    if (!impl.has_status) {
        if (!impl.status_error.empty()) {
            r.push_clipped_text(tr(st, "Could not read Git status", "Git の状態を取得できません"),
                                bounds.inset(16.f), metrics::TEXT_UI_SM, th.destructive,
                                FontStyle::Ui, true);
            r.push_clipped_text(impl.status_error, {bounds.x + 16.f, bounds.y + 38.f,
                                                    std::max(0.f, bounds.w - 32.f), 16.f},
                                metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Ui, true);
        } else {
            r.push_clipped_text(tr(st, "Not a git repository", "Git リポジトリではありません"),
                                bounds.inset(16.f), metrics::TEXT_UI_SM, th.text_tertiary,
                                FontStyle::Ui, true);
        }
        return;
    }

    float y = bounds.y;
    // Branch & Sync bar
    const Rect bar{bounds.x, y, bounds.w, kBarH};
    y += kBarH;
    r.push_quad({bar.x, bar.bottom() - 1.f, bar.w, 1.f}, th.surface_divider);

    const std::string branch = impl.status.branch.empty() ? "detached" : impl.status.branch;
    const float bw = std::min(bounds.w * 0.44f,
                              r.measure_text(branch, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 24.f);
    const Rect bp{bounds.x + kPad, bar.y + 8.f, bw, 22.f};
    r.draw_icon(IconId::GitBranch, {bp.x + 2.f, bp.y + 4.f, 13.f, 13.f}, th.text_tertiary);
    r.push_clipped_text(branch, {bp.x + 21.f, bp.y, std::max(8.f, bp.w - 25.f), bp.h},
                        metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);

    float ax = bp.right() + 6.f;
    if (impl.status.ahead > 0) {
        const std::string s = "\xE2\x86\x91" + std::to_string(impl.status.ahead);
        r.push_text(s, {ax, bar.y + 12.f}, metrics::TEXT_UI_XS, th.success, FontStyle::Mono);
        ax += r.measure_text(s, metrics::TEXT_UI_XS, FontStyle::Mono).w + 6.f;
    }
    if (impl.status.behind > 0) {
        const std::string s = "\xE2\x86\x93" + std::to_string(impl.status.behind);
        r.push_text(s, {ax, bar.y + 12.f}, metrics::TEXT_UI_XS, th.warning, FontStyle::Mono);
    }

    // One filled button at a time: whichever step comes next.
    const bool dirty = !impl.status.files.empty();
    const bool busy = impl.job != nullptr;
    const bool can_push = impl.has_remote && !busy;
    float rx = bounds.right() - kPad;
    const float sync_w = 46.f, push_w = 46.f, pull_w = 42.f;
    if (bounds.w >= 260.f) {
        impl.hit_sync = {rx - sync_w, bar.y + 7.f, sync_w, 24.f};
        draw_small_btn(r, impl.hit_sync, tr(st, "Sync", "同期"), th, false, can_push,
                       impl.hit_sync.contains(impl.mouse));
        rx = impl.hit_sync.x - 4.f;
    }
    impl.hit_push = {rx - push_w, bar.y + 7.f, push_w, 24.f};
    draw_small_btn(r, impl.hit_push, tr(st, "Push", "Push"), th,
                   !dirty && impl.status.ahead > 0 && (impl.pr || impl.on_base()), can_push,
                   impl.hit_push.contains(impl.mouse));
    rx = impl.hit_push.x - 4.f;
    impl.hit_pull = {rx - pull_w, bar.y + 7.f, pull_w, 24.f};
    draw_small_btn(r, impl.hit_pull, tr(st, "Pull", "Pull"), th, false, can_push,
                   impl.hit_pull.contains(impl.mouse));

    if (impl.pr) {
        impl.hit_pr = {bounds.x, y, bounds.w, 28.f};
        if (impl.hit_pr.contains(impl.mouse)) r.push_quad(impl.hit_pr, th.list_hover);
        const std::string num = "PR #" + std::to_string(impl.pr->number);
        const float nw = r.measure_text(num, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 1.f;
        r.push_clipped_text(num, {bounds.x + kPad + 2.f, y, nw, 28.f}, metrics::TEXT_UI_XS, th.foreground,
                            FontStyle::UiMedium, true);
        const float tx = bounds.x + kPad + nw + 10.f;
        const float tw = std::max(0.f, bounds.right() - kPad - 18.f - tx);
        r.push_clipped_text(shell::ellipsize(r, impl.pr->title, tw, metrics::TEXT_UI_XS, FontStyle::Ui), {tx, y, tw, 28.f},
                            metrics::TEXT_UI_XS, th.text_secondary, FontStyle::Ui, true);
        r.draw_icon(IconId::ExternalOpen, {bounds.right() - kPad - 13.f, y + 8.f, 12.f, 12.f}, th.text_tertiary);
        y += 28.f;
        r.push_quad({bounds.x, y - 1.f, bounds.w, 1.f}, th.surface_divider);
    }

    // Worktree merge-back banner
    if (impl.is_worktree_branch()) {
        const Rect banner{bounds.x + kPad, y + 8.f, bounds.w - 2.f * kPad, 30.f};
        r.push_quad(banner, th.accent.with_alpha(0.10f), metrics::RADIUS_SM, 1.f,
                    th.accent.with_alpha(0.3f));
        r.draw_icon(IconId::GitBranch, {banner.x + 8.f, banner.y + 8.f, 13.f, 13.f}, th.accent);
        r.push_clipped_text(tr(st, "Worktree branch", "Worktree ブランチ"),
                            {banner.x + 26.f, banner.y, banner.w - 118.f, banner.h},
                            metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);
        impl.hit_merge_back = {banner.right() - 84.f, banner.y + 4.f, 78.f, 22.f};
        draw_small_btn(r, impl.hit_merge_back, tr(st, "Merge back", "マージ"), th, true, true,
                       impl.hit_merge_back.contains(impl.mouse));
        y += 44.f;
    }

    // Commit box
    const Rect commit_area{bounds.x, y, bounds.w, kCommitH};
    y += kCommitH;
    const float gen_w = r.measure_text(tr(st, "Generate", "生成"), metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 16.f;
    impl.hit_generate = {bounds.right() - kPad - gen_w, commit_area.y + 8.f, gen_w, 28.f};
    impl.hit_input = {bounds.x + kPad, commit_area.y + 8.f, impl.hit_generate.x - 6.f - bounds.x - kPad, 28.f};
    r.push_quad(impl.hit_input, impl.msg_focused ? th.editor_bg : th.code_block_bg,
                metrics::RADIUS_SM, 1.f, impl.msg_focused ? th.border_focus : th.border);
    const std::string commit_disp = impl.commit_msg + impl.commit_marked;
    const Rect msg = impl.hit_input.inset(8.f, 0.f);
    if (commit_disp.empty() && !impl.msg_focused) {
        r.push_clipped_text(tr(st, "Commit message…", "コミットメッセージ…"), msg, metrics::TEXT_UI_SM,
                            th.text_tertiary, FontStyle::Ui, true);
    } else {
        // While typing, a long message keeps its end (the caret) in view.
        const float tw = r.measure_text(commit_disp, metrics::TEXT_UI_SM, FontStyle::Ui).w + 2.f;
        const float shift = impl.msg_focused ? std::max(0.f, tw - msg.w) : 0.f;
        r.push_clip(msg);
        r.push_clipped_text(commit_disp, {msg.x - shift, msg.y, tw + 4.f, msg.h}, metrics::TEXT_UI_SM,
                            th.foreground, FontStyle::Ui, true);
        if (impl.msg_focused) r.push_quad({msg.x - shift + tw - 1.f, msg.y + 7.f, 1.f, msg.h - 14.f}, th.foreground);
        r.pop_clip();
    }
    if (impl.msg_focused && impl.state.window) {
        impl.state.window->set_ime_rect(impl.hit_input);
    }

    const auto staged = impl.staged_files();
    const auto unstaged = impl.unstaged_files();
    const bool can_commit = !busy && !impl.commit_msg.empty() && dirty;
    draw_small_btn(r, impl.hit_generate, tr(st, "Generate", "生成"), th, false, dirty,
                   impl.hit_generate.contains(impl.mouse));
    // Clean and already proposed, or clean on the base branch with nothing unpushed: no request to make.
    const bool can_request = impl.has_remote && impl.status.branch != "(detached)" &&
                             (dirty || (!impl.pr && (!impl.on_base() || impl.status.ahead > 0)));
    const Rect actions{bounds.x + kPad, commit_area.y + 42.f, bounds.w - 2.f * kPad, 28.f};
    const float commit_w = can_request ? (dirty ? std::floor((actions.w - 6.f) * 0.42f) : 0.f) : actions.w;
    impl.hit_commit = {actions.x, actions.y, commit_w, actions.h};
    if (can_request) {
        const float rx0 = commit_w > 0.f ? impl.hit_commit.right() + 6.f : actions.x;
        impl.hit_request = {rx0, actions.y, actions.right() - rx0, actions.h};
    }
    const bool requesting = busy && impl.job->op == Impl::Op::PullRequest;
    if (commit_w > 0.f) {
        const char* commit_lbl = busy && !requesting ? tr(st, "Working…", "実行中…")
                                 : staged.empty()    ? tr(st, "Commit all", "すべてコミット")
                                                     : tr(st, "Commit staged", "ステージ済みをコミット");
        draw_small_btn(r, impl.hit_commit, commit_lbl, th, can_commit && !can_request, can_commit,
                       impl.hit_commit.contains(impl.mouse));
    }
    if (can_request) {
        const char* label = requesting ? tr(st, "Working…", "実行中…")
                            : !dirty   ? tr(st, "Push and create PR", "プッシュして PR を作成")
                            : impl.pr  ? tr(st, "Commit and update PR", "コミットして PR を更新")
                                       : tr(st, "Commit and create PR", "コミットして PR を作成");
        const bool ready = !busy && (can_commit || !dirty);
        draw_small_btn(r, impl.hit_request, label, th, ready, ready, impl.hit_request.contains(impl.mouse));
    }

    if (!impl.last_error.empty()) {
        size_t from = 0;
        int rows = 6;
        for (int n = 0; rows > 0 && from < impl.last_error.size(); ++n) {
            const size_t nl = std::min(impl.last_error.find('\n', from), impl.last_error.size());
            const std::string_view line = std::string_view(impl.last_error).substr(from, nl - from);
            for (const ByteSpan& part : r.wrap_text(line, bounds.w - 2.f * kPad, metrics::TEXT_UI_XS, FontStyle::Ui)) {
                if (rows-- <= 0) break;
                r.push_clipped_text(line.substr(part.start, part.end - part.start), {bounds.x + kPad, y, bounds.w - 2.f * kPad, 18.f},
                                    metrics::TEXT_UI_XS, n == 0 ? th.destructive : th.text_secondary, FontStyle::Ui, true);
                y += 18.f;
            }
            from = nl + 1;
        }
        y += 6.f;
    }
    r.push_quad({bounds.x, y, bounds.w, 1.f}, th.surface_divider);
    y += 1.f;

    // Scrollable file sections
    const Rect list_area{bounds.x, y, bounds.w, std::max(0.f, bounds.bottom() - y)};
    if (list_area.empty()) return;
    r.push_clip(list_area);
    float ry = list_area.y + 4.f - impl.scroll;

    auto draw_section = [&](const char* title, const std::vector<const git::GitFileChange*>& files,
                            bool open, Rect& hdr_hit, bool is_staged) {
        const Rect hdr{bounds.x, ry, bounds.w, kSectionH};
        hdr_hit = hdr;
        if (hdr.contains(impl.mouse)) r.push_quad(hdr, th.list_hover);
        r.draw_icon(open ? IconId::ChevronDown : IconId::ChevronRight,
                    {hdr.x + 8.f, hdr.y + 7.f, 12.f, 12.f}, th.text_tertiary);
        const std::string text = std::string(title) + " (" + std::to_string(files.size()) + ")";
        r.push_clipped_text(text, {hdr.x + 24.f, hdr.y, hdr.w - 34.f, hdr.h},
                            metrics::TEXT_UI_XS, th.text_secondary, FontStyle::UiMedium, true);
        ry += kSectionH;
        if (!open) return;
        for (const git::GitFileChange* f : files) {
            const Rect row{bounds.x, ry, bounds.w, kRowH};
            ry += kRowH;
            if (row.bottom() < list_area.y || row.y > list_area.bottom()) continue;
            if (row.contains(impl.mouse)) r.push_quad(row, th.list_hover);
            const char sc = is_staged ? f->index_status
                                      : (f->untracked ? '?' : f->worktree_status);
            const Color col = status_color(sc, th);
            const Rect pill{row.x + 12.f, row.y + 5.f, 16.f, 16.f};
            r.push_clipped_text(std::string(1, sc), pill, metrics::TEXT_UI_2XS, col,
                                FontStyle::UiBold, true);
            const Rect act{row.right() - 28.f, row.y + 3.f, 20.f, 20.f};
            const bool act_hov = act.contains(impl.mouse);
            if (act_hov) r.push_quad(act, th.btn_secondary_bg, 4.f);
            r.push_clipped_text(is_staged ? "\xE2\x88\x92" : "+", act, metrics::TEXT_UI_SM,
                                act_hov ? th.foreground : th.text_secondary,
                                FontStyle::UiBold, true);
            if (is_staged) impl.hit_unstage.emplace_back(act, f->path);
            else impl.hit_stage.emplace_back(act, f->path);

            float right_edge = act.x - 6.f;
            if (f->deletions > 0) {
                const std::string ds = "-" + std::to_string(f->deletions);
                const float dw = r.measure_text(ds, metrics::TEXT_UI_2XS, FontStyle::Mono).w;
                r.push_text(ds, {right_edge - dw, row.y + 7.f}, metrics::TEXT_UI_2XS,
                            th.destructive, FontStyle::Mono);
                right_edge -= dw + 5.f;
            }
            if (f->additions > 0) {
                const std::string as = "+" + std::to_string(f->additions);
                const float aw = r.measure_text(as, metrics::TEXT_UI_2XS, FontStyle::Mono).w;
                r.push_text(as, {right_edge - aw, row.y + 7.f}, metrics::TEXT_UI_2XS,
                            th.success, FontStyle::Mono);
                right_edge -= aw + 6.f;
            }
            const float px = pill.right() + 7.f;
            const Rect open_rc{px, row.y, std::max(16.f, right_edge - px), row.h};
            r.push_clipped_text(shell::ellipsize(r, f->path, open_rc.w, metrics::TEXT_UI_SM, FontStyle::Ui),
                                open_rc, metrics::TEXT_UI_SM, th.foreground, FontStyle::Ui, true);
            impl.hit_row_open.emplace_back(Rect{row.x, row.y, act.x - row.x, row.h}, f->path);
        }
    };

    draw_section(tr(st, "Staged Changes", "ステージ済みの変更"), staged, impl.staged_open,
                 impl.hit_staged_hdr, true);
    ry += 4.f;
    draw_section(tr(st, "Changes", "変更"), unstaged, impl.changes_open,
                 impl.hit_changes_hdr, false);

    if (staged.empty() && unstaged.empty()) {
        r.push_clipped_text(tr(st, "Working tree clean", "作業ツリーはクリーンです"),
                            {bounds.x + 14.f, ry + 10.f, bounds.w - 28.f, 24.f},
                            metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui, true);
    }

    r.pop_clip();
}

bool SourceControl::handle_event(const InputEvent& ev, Rect bounds) {
    if (bounds.empty()) return false;
    auto& impl = *impl_;
    if (ev.type == InputEvent::Type::MouseMove) {
        impl.mouse = ev.pos;
        return false;
    }
    if (ev.type == InputEvent::Type::Scroll) {
        impl.scroll = std::max(0.f, impl.scroll - ev.delta.y);
        return true;
    }
    if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
        impl.msg_focused = impl.hit_input.contains(ev.pos);
        if (!impl.msg_focused) impl.commit_marked.clear();
        if (impl.msg_focused) return true;
        if (impl.hit_pr.contains(ev.pos)) {
            if (impl.pr && impl.state.window) impl.state.window->open_url_external(impl.pr->url);
            return true;
        }
        if (impl.has_remote) {
            if (impl.hit_pull.contains(ev.pos)) { impl.start(Impl::Op::Pull); return true; }
            if (impl.hit_push.contains(ev.pos)) { impl.start(Impl::Op::Push); return true; }
            if (impl.hit_sync.contains(ev.pos)) { impl.start(Impl::Op::Sync); return true; }
        }
        if (impl.hit_request.contains(ev.pos)) {
            if (!impl.status.files.empty() && impl.commit_msg.find_first_not_of(" \t\r\n") == std::string::npos) {
                (void)commit({});  // says that a message is needed
            } else {
                impl.start(Impl::Op::PullRequest, impl.commit_msg);
            }
            return true;
        }
        if (impl.hit_merge_back.contains(ev.pos)) {
            auto main_root = impl.main_repo_root();
            if (!main_root) {
                impl.state.push_toast(tr(impl.state, "Merge failed", "マージに失敗しました"),
                                      tr(impl.state, "Main worktree not found", "メイン Worktree が見つかりません"),
                                      true);
                return true;
            }
            auto res = git::merge_branch(*main_root, impl.status.branch);
            if (res.ok && res.value().merged) {
                impl.state.push_toast(tr(impl.state, "Merged branch", "ブランチをマージしました"),
                                      impl.status.branch);
                impl.do_refresh();
            } else {
                impl.state.push_toast(tr(impl.state, "Merge failed", "マージに失敗しました"),
                                      res.ok ? res.value().output : res.err, true);
            }
            return true;
        }
        if (impl.hit_generate.contains(ev.pos)) {
            impl.commit_msg = impl.generate_message();
            return true;
        }
        if (impl.hit_commit.contains(ev.pos)) {
            (void)commit(impl.commit_msg);
            return true;
        }
        if (impl.hit_staged_hdr.contains(ev.pos)) {
            impl.staged_open = !impl.staged_open;
            return true;
        }
        if (impl.hit_changes_hdr.contains(ev.pos)) {
            impl.changes_open = !impl.changes_open;
            return true;
        }
        for (const auto& [rc, path] : impl.hit_unstage) {
            if (rc.contains(ev.pos)) {
                (void)unstage_file(path);
                return true;
            }
        }
        for (const auto& [rc, path] : impl.hit_stage) {
            if (rc.contains(ev.pos)) {
                (void)stage_file(path);
                return true;
            }
        }
        for (const auto& [rc, path] : impl.hit_row_open) {
            if (rc.contains(ev.pos)) {
                if (impl.on_open_diff) impl.on_open_diff(path);
                return true;
            }
        }
        return true;
    }
    if (ev.type == InputEvent::Type::KeyDown && impl.msg_focused) {
        if (!impl.commit_marked.empty()) {
            if (ev.key == KeyCode::Escape) impl.commit_marked.clear();
            return true;
        }
        if (ev.key == KeyCode::Backspace && !impl.commit_msg.empty()) {
            size_t sz = impl.commit_msg.size() - 1;
            while (sz > 0 && (static_cast<unsigned char>(impl.commit_msg[sz]) & 0xC0) == 0x80) --sz;
            impl.commit_msg.resize(sz);
            return true;
        }
        if (ev.key == KeyCode::Enter && (ev.mods.cmd || ev.mods.ctrl)) {
            (void)commit(impl.commit_msg);
            return true;
        }
        if (ev.key == KeyCode::Escape || ev.key == KeyCode::Enter) {
            impl.msg_focused = false;
            impl.commit_marked.clear();
            return true;
        }
    }
    if (ev.type == InputEvent::Type::ImeMarkedText && impl.msg_focused) {
        impl.commit_marked = ev.text;
        return true;
    }
    if (ev.type == InputEvent::Type::ImeUnmark && impl.msg_focused) {
        impl.commit_msg += impl.commit_marked;
        impl.commit_marked.clear();
        return true;
    }
    if (ev.type == InputEvent::Type::TextInput && impl.msg_focused) {
        impl.commit_marked.clear();
        impl.commit_msg += ev.text;
        return true;
    }
    return false;
}

bool SourceControl::capture_input() const {
    return impl_->msg_focused;
}

}  // namespace greencode::ui::inspector
