#include "internal.hpp"

#include <algorithm>
#include <sstream>

#include "greencode/core/git.hpp"
#include "greencode/ui/app.hpp"

namespace greencode::ui::inspector {

namespace {

constexpr float kRowHeight = 22.f;
constexpr float kCommitBarHeight = 36.f;
constexpr float kBranchBarHeight = 28.f;
constexpr float kFileRowHeight = 24.f;

struct DiffLine {
    enum class Kind : uint8_t { Context, Added, Removed, Hunk, Header, Meta };
    Kind kind = Kind::Context;
    std::string text;
    int old_lineno = 0;
    int new_lineno = 0;
};

std::vector<DiffLine> parse_unified_diff(const std::string& diff_text) {
    std::vector<DiffLine> lines;
    std::istringstream stream(diff_text);
    std::string line;
    int old_ln = 0, new_ln = 0;

    while (std::getline(stream, line)) {
        if (line.empty()) continue;
        DiffLine dl;
        if (line.rfind("diff --git", 0) == 0 || line.rfind("index ", 0) == 0 ||
            line.rfind("--- ", 0) == 0 || line.rfind("+++ ", 0) == 0 ||
            line.rfind("new file", 0) == 0 || line.rfind("deleted file", 0) == 0 ||
            line.rfind("similarity", 0) == 0 || line.rfind("rename", 0) == 0) {
            dl.kind = DiffLine::Kind::Header;
            dl.text = line;
        } else if (line.rfind("@@", 0) == 0) {
            dl.kind = DiffLine::Kind::Hunk;
            dl.text = line;
            // Parse @@ -old,count +new,count @@
            size_t minus = line.find('-');
            size_t plus = line.find('+');
            if (minus != std::string::npos && plus != std::string::npos) {
                old_ln = std::atoi(line.c_str() + minus + 1);
                new_ln = std::atoi(line.c_str() + plus + 1);
            }
        } else if (line[0] == '+') {
            dl.kind = DiffLine::Kind::Added;
            dl.new_lineno = new_ln++;
            dl.text = line.substr(1);
        } else if (line[0] == '-') {
            dl.kind = DiffLine::Kind::Removed;
            dl.old_lineno = old_ln++;
            dl.text = line.substr(1);
        } else {
            dl.kind = DiffLine::Kind::Context;
            dl.old_lineno = old_ln++;
            dl.new_lineno = new_ln++;
            dl.text = line.empty() ? line : line.substr(1);
        }
        lines.push_back(std::move(dl));
    }
    return lines;
}

}  // namespace

struct DiffViewer::Impl {
    AppState& state;
    std::filesystem::path cwd;

    git::GitStatus status;
    bool has_status = false;
    std::string selected_file;
    std::vector<DiffLine> diff_lines;
    std::string commit_message;
    bool commit_focused = false;
    float file_list_scroll = 0.f;
    float diff_scroll = 0.f;
    bool loading = false;

    explicit Impl(AppState& s) : state(s) {}

    void do_refresh() {
        loading = true;
        auto result = git::status(cwd);
        if (result.ok) {
            status = std::move(result.value());
            has_status = true;
            // Auto-select first changed file.
            if (selected_file.empty() && !status.files.empty()) {
                selected_file = status.files[0].path;
            }
            load_diff_for_selected();
        } else {
            has_status = false;
        }
        loading = false;
    }

    void load_diff_for_selected() {
        diff_lines.clear();
        if (selected_file.empty()) return;
        auto result = git::diff(cwd, selected_file);
        if (result.ok) {
            diff_lines = parse_unified_diff(result.value());
        }
    }
};

DiffViewer::DiffViewer(AppState& state) : impl_(std::make_unique<Impl>(state)) {}
DiffViewer::~DiffViewer() = default;

void DiffViewer::set_cwd(const std::filesystem::path& cwd) {
    if (impl_->cwd == cwd) return;
    impl_->cwd = cwd;
    impl_->selected_file.clear();
    impl_->diff_lines.clear();
    impl_->has_status = false;
    impl_->do_refresh();
}

void DiffViewer::refresh() {
    impl_->do_refresh();
}

void DiffViewer::render(IRenderer& r, Rect bounds) {
    if (bounds.empty()) return;
    auto& th = r.theme();
    auto& impl = *impl_;

    float y = bounds.y;

    // --- Branch badge bar ---
    Rect branch_bar = {bounds.x, y, bounds.w, kBranchBarHeight};
    r.push_quad(branch_bar, th.content_bg);
    y += kBranchBarHeight;

    if (impl.has_status) {
        // Branch pill.
        std::string branch_label = impl.status.branch.empty() ? "detached" : impl.status.branch;
        Size branch_size = r.measure_text(branch_label, metrics::TEXT_UI_XS, FontStyle::UiMedium);
        Rect branch_pill = {bounds.x + 8.f, branch_bar.y + 4.f,
                            branch_size.w + 24.f, kBranchBarHeight - 8.f};
        r.push_quad(branch_pill, th.accent.with_alpha(0.15f), metrics::RADIUS_SM);
        r.draw_icon(IconId::GitBranch,
                    {branch_pill.x + 4.f, branch_pill.y + 3.f, 14.f, 14.f},
                    th.accent);
        r.push_clipped_text(branch_label,
                            {branch_pill.x + 20.f, branch_pill.y, branch_pill.w - 22.f, branch_pill.h},
                            metrics::TEXT_UI_XS, th.accent, FontStyle::UiMedium, true);

        // Ahead/behind.
        float ax = branch_pill.right() + 8.f;
        if (impl.status.ahead > 0) {
            std::string ahead = "+" + std::to_string(impl.status.ahead);
            r.push_text(ahead, {ax, branch_bar.y + 6.f}, metrics::TEXT_UI_XS, th.success);
            ax += r.measure_text(ahead, metrics::TEXT_UI_XS).w + 6.f;
        }
        if (impl.status.behind > 0) {
            std::string behind = "-" + std::to_string(impl.status.behind);
            r.push_text(behind, {ax, branch_bar.y + 6.f}, metrics::TEXT_UI_XS, th.destructive);
        }

        // Refresh button (right-aligned).
        Rect refresh_btn = {bounds.right() - 68.f, branch_bar.y + 4.f, 60.f, kBranchBarHeight - 8.f};
        r.push_quad(refresh_btn, th.btn_secondary_bg, metrics::RADIUS_SM);
        r.draw_icon(IconId::Refresh,
                    {refresh_btn.x + 4.f, refresh_btn.y + 3.f, 14.f, 14.f},
                    th.text_secondary);
        r.push_clipped_text("Refresh",
                            {refresh_btn.x + 20.f, refresh_btn.y, refresh_btn.w - 22.f, refresh_btn.h},
                            metrics::TEXT_UI_XS, th.text_secondary, FontStyle::Ui, true);
    }

    // --- Commit bar ---
    Rect commit_bar = {bounds.x, y, bounds.w, kCommitBarHeight};
    r.push_quad(commit_bar, th.content_bg);
    y += kCommitBarHeight;

    float cx = bounds.x + 8.f;
    float input_w = bounds.w - 16.f - 64.f - 48.f - 16.f;
    Rect input_rect = {cx, commit_bar.y + 6.f, input_w, kCommitBarHeight - 12.f};
    r.push_quad(input_rect, impl.commit_focused ? th.editor_bg : th.card_bg,
                metrics::RADIUS_SM, 1.f,
                impl.commit_focused ? th.border_focus : th.border);
    if (impl.commit_message.empty() && !impl.commit_focused) {
        r.push_clipped_text("Commit message...",
                            input_rect.inset(8.f, 0.f), metrics::TEXT_UI_SM,
                            th.text_tertiary, FontStyle::Ui, true);
    } else {
        r.push_clipped_text(impl.commit_message,
                            input_rect.inset(8.f, 0.f), metrics::TEXT_UI_SM,
                            th.foreground, FontStyle::Ui, true);
    }
    cx = input_rect.right() + 6.f;

    Rect commit_btn = {cx, commit_bar.y + 6.f, 64.f, kCommitBarHeight - 12.f};
    bool can_commit = !impl.commit_message.empty() && impl.has_status &&
                      !impl.status.files.empty();
    r.push_quad(commit_btn,
                can_commit ? th.btn_primary_bg : th.btn_secondary_bg,
                metrics::RADIUS_SM);
    r.push_clipped_text("Commit", commit_btn, metrics::TEXT_UI_XS,
                        can_commit ? th.btn_primary_fg : th.text_tertiary,
                        FontStyle::UiMedium, true);
    cx = commit_btn.right() + 6.f;

    Rect push_btn = {cx, commit_bar.y + 6.f, 48.f, kCommitBarHeight - 12.f};
    bool can_push = impl.has_status && impl.status.ahead > 0;
    r.push_quad(push_btn,
                can_push ? th.btn_primary_bg : th.btn_secondary_bg,
                metrics::RADIUS_SM);
    r.push_clipped_text("Push", push_btn, metrics::TEXT_UI_XS,
                        can_push ? th.btn_primary_fg : th.text_tertiary,
                        FontStyle::UiMedium, true);

    // --- Body: file list + diff ---
    Rect body = {bounds.x, y, bounds.w, bounds.bottom() - y};
    if (body.empty()) return;

    if (!impl.has_status) {
        r.push_clipped_text("Not a git repository",
                            body.inset(16.f), metrics::TEXT_UI_SM,
                            th.text_tertiary, FontStyle::Ui, true);
        return;
    }

    // File list (top portion, max 40% of body).
    float file_list_h = std::min(body.h * 0.4f,
        static_cast<float>(impl.status.files.size()) * kFileRowHeight + 4.f);
    Rect file_list = {body.x, body.y, body.w, file_list_h};
    r.push_clip(file_list);

    float fy = file_list.y - impl.file_list_scroll;
    for (const auto& f : impl.status.files) {
        Rect row = {file_list.x, fy, file_list.w, kFileRowHeight};
        if (row.bottom() < file_list.y) { fy += kFileRowHeight; continue; }
        if (row.y > file_list.bottom()) break;

        bool selected = (f.path == impl.selected_file);
        if (selected) {
            r.push_quad(row, th.list_active);
        }

        // Status pill.
        char status_char = f.untracked ? '?' :
            (f.worktree_status != ' ' ? f.worktree_status : f.index_status);
        Color pill_color = th.text_tertiary;
        switch (status_char) {
            case 'M': pill_color = th.warning; break;
            case 'A': pill_color = th.success; break;
            case 'D': pill_color = th.destructive; break;
            case '?': pill_color = th.purple; break;
            default: break;
        }
        Rect pill = {row.x + 6.f, row.y + 4.f, 16.f, kFileRowHeight - 8.f};
        r.push_quad(pill, pill_color.with_alpha(0.2f), metrics::RADIUS_SM);
        std::string sc(1, status_char);
        r.push_clipped_text(sc, pill, metrics::TEXT_UI_2XS, pill_color,
                            FontStyle::UiBold, true);

        // File path.
        Rect path_rect = {pill.right() + 6.f, row.y, row.w - 90.f, kFileRowHeight};
        r.push_clipped_text(f.path, path_rect, metrics::TEXT_UI_SM,
                            selected ? th.foreground : th.text_secondary,
                            FontStyle::Ui, true);

        // +/- counts.
        if (f.additions > 0 || f.deletions > 0) {
            std::string counts;
            if (f.additions > 0) counts += "+" + std::to_string(f.additions);
            if (f.deletions > 0) {
                if (!counts.empty()) counts += " ";
                counts += "-" + std::to_string(f.deletions);
            }
            Size cs = r.measure_text(counts, metrics::TEXT_UI_2XS, FontStyle::Mono);
            r.push_text(counts, {row.right() - cs.w - 8.f, row.y + 5.f},
                        metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Mono);
        }

        fy += kFileRowHeight;
    }
    r.pop_clip();

    // Divider.
    Rect divider = {body.x, file_list.bottom(), body.w, 1.f};
    r.push_quad(divider, th.border);

    // Diff area.
    Rect diff_area = {body.x, divider.bottom(), body.w, body.bottom() - divider.bottom()};
    if (diff_area.empty()) return;

    r.push_clip(diff_area);

    float dy = diff_area.y - impl.diff_scroll;
    for (const auto& dl : impl.diff_lines) {
        Rect row = {diff_area.x, dy, diff_area.w, kRowHeight};
        if (row.bottom() < diff_area.y) { dy += kRowHeight; continue; }
        if (row.y > diff_area.bottom()) break;

        Color bg;
        Color fg = th.text_secondary;
        switch (dl.kind) {
            case DiffLine::Kind::Added:
                bg = th.diff_added_bg;
                fg = th.success;
                break;
            case DiffLine::Kind::Removed:
                bg = th.diff_deleted_bg;
                fg = th.destructive;
                break;
            case DiffLine::Kind::Hunk:
                bg = th.accent.with_alpha(0.08f);
                fg = th.accent;
                break;
            case DiffLine::Kind::Header:
                fg = th.text_tertiary;
                break;
            default:
                break;
        }
        if (bg.a > 0.f) {
            r.push_quad(row, bg);
        }

        // Line numbers.
        float lx = row.x + 4.f;
        if (dl.old_lineno > 0) {
            std::string ln = std::to_string(dl.old_lineno);
            r.push_text(ln, {lx, row.y + 3.f}, metrics::TEXT_UI_2XS,
                        th.text_tertiary, FontStyle::Mono);
            lx += 32.f;
        } else {
            lx += 32.f;
        }
        if (dl.new_lineno > 0) {
            std::string ln = std::to_string(dl.new_lineno);
            r.push_text(ln, {lx, row.y + 3.f}, metrics::TEXT_UI_2XS,
                        th.text_tertiary, FontStyle::Mono);
            lx += 32.f;
        } else {
            lx += 32.f;
        }

        // Diff text.
        Rect text_rect = {lx, row.y, row.right() - lx - 4.f, kRowHeight};
        r.push_clipped_text(dl.text, text_rect, metrics::TEXT_CHAT_CODE,
                            fg, FontStyle::Mono, true);

        dy += kRowHeight;
    }

    r.pop_clip();
}

bool DiffViewer::handle_event(const InputEvent& ev, Rect bounds) {
    if (bounds.empty()) return false;
    auto& impl = *impl_;
    auto& th_state = impl.state;

    float y = bounds.y;
    Rect branch_bar = {bounds.x, y, bounds.w, kBranchBarHeight};
    y += kBranchBarHeight;
    Rect commit_bar = {bounds.x, y, bounds.w, kCommitBarHeight};
    y += kCommitBarHeight;
    Rect body = {bounds.x, y, bounds.w, bounds.bottom() - y};

    switch (ev.type) {
        case InputEvent::Type::MouseDown: {
            // Refresh button.
            if (impl.has_status) {
                Rect refresh_btn = {bounds.right() - 68.f, branch_bar.y + 4.f,
                                    60.f, kBranchBarHeight - 8.f};
                if (refresh_btn.contains(ev.pos)) {
                    refresh();
                    return true;
                }
            }

            // Commit message input.
            float cx = bounds.x + 8.f;
            float input_w = bounds.w - 16.f - 64.f - 48.f - 16.f;
            Rect input_rect = {cx, commit_bar.y + 6.f, input_w, kCommitBarHeight - 12.f};
            if (input_rect.contains(ev.pos)) {
                impl.commit_focused = true;
                return true;
            }
            impl.commit_focused = false;

            cx = input_rect.right() + 6.f;
            Rect commit_btn = {cx, commit_bar.y + 6.f, 64.f, kCommitBarHeight - 12.f};
            if (commit_btn.contains(ev.pos)) {
                if (!impl.commit_message.empty() && impl.has_status) {
                    git::stage_all(impl.cwd);
                    auto result = git::commit(impl.cwd, impl.commit_message);
                    if (result.ok) {
                        th_state.push_toast("Committed", impl.commit_message);
                        impl.commit_message.clear();
                        refresh();
                    } else {
                        th_state.push_toast("Commit failed", result.err, true);
                    }
                }
                return true;
            }

            cx = commit_btn.right() + 6.f;
            Rect push_btn = {cx, commit_bar.y + 6.f, 48.f, kCommitBarHeight - 12.f};
            if (push_btn.contains(ev.pos)) {
                auto result = git::push(impl.cwd);
                if (result.ok) {
                    th_state.push_toast("Pushed", result.value());
                    refresh();
                } else {
                    th_state.push_toast("Push failed", result.err, true);
                }
                return true;
            }

            // File list selection.
            float file_list_h = std::min(body.h * 0.4f,
                static_cast<float>(impl.status.files.size()) * kFileRowHeight + 4.f);
            Rect file_list = {body.x, body.y, body.w, file_list_h};
            if (file_list.contains(ev.pos)) {
                float local_y = ev.pos.y - file_list.y + impl.file_list_scroll;
                int idx = static_cast<int>(local_y / kFileRowHeight);
                if (idx >= 0 && idx < static_cast<int>(impl.status.files.size())) {
                    impl.selected_file = impl.status.files[static_cast<size_t>(idx)].path;
                    impl.load_diff_for_selected();
                    impl.diff_scroll = 0.f;
                }
                return true;
            }
            return false;
        }

        case InputEvent::Type::Scroll: {
            float file_list_h = std::min(body.h * 0.4f,
                static_cast<float>(impl.status.files.size()) * kFileRowHeight + 4.f);
            Rect file_list = {body.x, body.y, body.w, file_list_h};
            Rect diff_area = {body.x, file_list.bottom() + 1.f, body.w,
                              body.bottom() - file_list.bottom() - 1.f};

            if (file_list.contains(ev.pos)) {
                impl.file_list_scroll -= ev.delta.y;
                float max_s = std::max(0.f,
                    static_cast<float>(impl.status.files.size()) * kFileRowHeight -
                    file_list.h);
                impl.file_list_scroll = std::clamp(impl.file_list_scroll, 0.f, max_s);
                return true;
            }
            if (diff_area.contains(ev.pos)) {
                impl.diff_scroll -= ev.delta.y;
                float max_s = std::max(0.f,
                    static_cast<float>(impl.diff_lines.size()) * kRowHeight -
                    diff_area.h);
                impl.diff_scroll = std::clamp(impl.diff_scroll, 0.f, max_s);
                return true;
            }
            return false;
        }

        case InputEvent::Type::KeyDown: {
            if (!impl.commit_focused) return false;
            if (ev.key == KeyCode::Backspace) {
                if (!impl.commit_message.empty()) impl.commit_message.pop_back();
                return true;
            }
            if (ev.key == KeyCode::Enter) {
                impl.commit_focused = false;
                return true;
            }
            if (ev.key == KeyCode::Escape) {
                impl.commit_focused = false;
                return true;
            }
            return false;
        }

        case InputEvent::Type::TextInput: {
            if (!impl.commit_focused) return false;
            impl.commit_message += ev.text;
            return true;
        }

        default:
            return false;
    }
}

}  // namespace greencode::ui::inspector
