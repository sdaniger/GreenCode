#include "internal.hpp"

#include <algorithm>
#include <filesystem>

#include "../shell/internal.hpp"
#include "greencode/core/git.hpp"
#include "greencode/ui/app.hpp"

namespace greencode::ui::inspector {
namespace {

constexpr float kBarH = 38.f;
constexpr float kCommitH = 66.f;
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
    const Color bg = !enabled ? th.btn_secondary_bg.with_alpha(0.5f)
                              : (primary ? (hovered ? th.accent : th.btn_primary_bg)
                                         : (hovered ? th.list_hover : th.btn_secondary_bg));
    const Color fg = !enabled ? th.text_tertiary
                              : (primary ? th.btn_primary_fg : th.foreground);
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

    Rect hit_pull{};
    Rect hit_push{};
    Rect hit_sync{};
    Rect hit_merge_back{};
    Rect hit_input{};
    Rect hit_generate{};
    Rect hit_commit{};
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
        } else {
            has_status = false;
            status = {};
            if (!res.ok) status_error = res.err;
        }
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
    impl_->do_refresh();
}

void SourceControl::refresh() { impl_->do_refresh(); }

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
    if (impl_->staged_files().empty()) {
        auto st = git::stage_all(impl_->cwd);
        if (!st.ok) {
            impl_->state.push_toast(tr(impl_->state, "Stage failed", "ステージに失敗しました"), st.err, true);
            return false;
        }
    }
    auto res = git::commit(impl_->cwd, message);
    if (!res.ok) {
        impl_->state.push_toast(tr(impl_->state, "Commit failed", "コミットに失敗しました"), res.err, true);
        return false;
    }
    impl_->state.push_toast(tr(impl_->state, "Committed", "コミットしました"), std::string(message));
    impl_->commit_msg.clear();
    impl_->commit_marked.clear();
    impl_->do_refresh();
    return true;
}

void SourceControl::render(IRenderer& r, Rect bounds) {
    if (bounds.empty()) return;
    auto& impl = *impl_;
    const Theme& th = r.theme();
    const AppState& st = impl.state;

    impl.hit_pull = impl.hit_push = impl.hit_sync = impl.hit_merge_back = Rect{};
    impl.hit_input = impl.hit_generate = impl.hit_commit = Rect{};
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
    r.push_quad(bp, th.accent.with_alpha(0.14f), metrics::RADIUS_SM);
    r.draw_icon(IconId::GitBranch, {bp.x + 5.f, bp.y + 4.f, 13.f, 13.f}, th.accent);
    r.push_clipped_text(branch, {bp.x + 21.f, bp.y, std::max(8.f, bp.w - 25.f), bp.h},
                        metrics::TEXT_UI_XS, th.accent, FontStyle::UiMedium, true);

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

    float rx = bounds.right() - kPad;
    const float sync_w = 46.f, push_w = 46.f, pull_w = 42.f;
    if (bounds.w >= 260.f) {
        impl.hit_sync = {rx - sync_w, bar.y + 7.f, sync_w, 24.f};
        draw_small_btn(r, impl.hit_sync, tr(st, "Sync", "同期"), th, false, true,
                       impl.hit_sync.contains(impl.mouse));
        rx = impl.hit_sync.x - 4.f;
    }
    impl.hit_push = {rx - push_w, bar.y + 7.f, push_w, 24.f};
    draw_small_btn(r, impl.hit_push, tr(st, "Push", "Push"), th, impl.status.ahead > 0, true,
                   impl.hit_push.contains(impl.mouse));
    rx = impl.hit_push.x - 4.f;
    impl.hit_pull = {rx - pull_w, bar.y + 7.f, pull_w, 24.f};
    draw_small_btn(r, impl.hit_pull, tr(st, "Pull", "Pull"), th, impl.status.behind > 0, true,
                   impl.hit_pull.contains(impl.mouse));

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
    impl.hit_input = {bounds.x + kPad, commit_area.y + 8.f, bounds.w - 2.f * kPad, 28.f};
    r.push_quad(impl.hit_input, impl.msg_focused ? th.editor_bg : th.code_block_bg,
                metrics::RADIUS_SM, 1.f, impl.msg_focused ? th.border_focus : th.border);
    const std::string commit_disp = impl.commit_msg + impl.commit_marked;
    if (commit_disp.empty() && !impl.msg_focused) {
        r.push_clipped_text(tr(st, "Commit message…", "コミットメッセージ…"),
                            impl.hit_input.inset(8.f, 0.f), metrics::TEXT_UI_SM,
                            th.text_tertiary, FontStyle::Ui, true);
    } else {
        r.push_clipped_text(commit_disp, impl.hit_input.inset(8.f, 0.f),
                            metrics::TEXT_UI_SM, th.foreground, FontStyle::Ui, true);
    }
    if (impl.msg_focused && impl.state.window) {
        impl.state.window->set_ime_rect(impl.hit_input);
    }

    const auto staged = impl.staged_files();
    const auto unstaged = impl.unstaged_files();
    const bool can_commit = !impl.commit_msg.empty() && !impl.status.files.empty();
    const float gen_w = 72.f;
    impl.hit_generate = {bounds.x + kPad, commit_area.y + 40.f, gen_w, 22.f};
    draw_small_btn(r, impl.hit_generate, tr(st, "Generate", "生成"), th, false,
                   !impl.status.files.empty(), impl.hit_generate.contains(impl.mouse));
    const float commit_w = std::max(80.f, bounds.w - 2.f * kPad - gen_w - 6.f);
    impl.hit_commit = {impl.hit_generate.right() + 6.f, commit_area.y + 40.f, commit_w, 22.f};
    const char* commit_lbl = staged.empty()
                                 ? tr(st, "Commit all", "すべてコミット")
                                 : tr(st, "Commit staged", "ステージ済みをコミット");
    draw_small_btn(r, impl.hit_commit, commit_lbl, th, can_commit, can_commit,
                   impl.hit_commit.contains(impl.mouse));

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
            r.push_quad(pill, col.with_alpha(0.18f), 4.f);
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
        if (impl.hit_pull.contains(ev.pos)) {
            auto res = git::pull(impl.cwd);
            if (res.ok) {
                impl.state.push_toast(tr(impl.state, "Pulled", "Pull しました"), res.value());
                impl.do_refresh();
            } else {
                impl.state.push_toast(tr(impl.state, "Pull failed", "Pull に失敗しました"), res.err, true);
            }
            return true;
        }
        if (impl.hit_push.contains(ev.pos)) {
            auto res = git::push(impl.cwd);
            if (res.ok) {
                impl.state.push_toast(tr(impl.state, "Pushed", "Push しました"), res.value());
                impl.do_refresh();
            } else {
                impl.state.push_toast(tr(impl.state, "Push failed", "Push に失敗しました"), res.err, true);
            }
            return true;
        }
        if (impl.hit_sync.contains(ev.pos)) {
            auto pl = git::pull(impl.cwd);
            if (!pl.ok) {
                impl.state.push_toast(tr(impl.state, "Sync failed", "同期に失敗しました"), pl.err, true);
                return true;
            }
            auto ps = git::push(impl.cwd);
            if (ps.ok) {
                impl.state.push_toast(tr(impl.state, "Synced", "同期しました"));
                impl.do_refresh();
            } else {
                impl.state.push_toast(tr(impl.state, "Push failed", "Push に失敗しました"), ps.err, true);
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
            impl.commit_msg = generate_commit_message(impl.status);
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
