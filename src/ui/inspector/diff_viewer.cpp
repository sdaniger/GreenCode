#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include "../shell/internal.hpp"
#include "greencode/core/git.hpp"
#include "greencode/ui/app.hpp"

namespace greencode::ui::inspector {

namespace {

constexpr float kToolbarH = 34.f;
constexpr float kBannerH = 30.f;
constexpr float kCardHdrH = 28.f;
constexpr float kRowH = 20.f;
constexpr float kMinimapW = 8.f;
constexpr size_t kPartialByteLimit = 512 * 1024;
constexpr size_t kPartialFileLimit = 80;

// Lightweight syntax color hint for code tokens (comments/strings).
Color diff_add_color(const Theme& th) {
    return (th.variant == ThemeVariant::Dark)
               ? Color::mix(th.success, Color::hex(0x4ade80), 0.78f)
               : Color::hex(0x16a34a);
}

Color diff_del_color(const Theme& th) {
    return (th.variant == ThemeVariant::Dark)
               ? Color::mix(th.destructive, Color::hex(0xf87171), 0.75f)
               : Color::hex(0xdc2626);
}

Color line_syntax_fg(const std::string& text, Color base, const Theme& th) {
    size_t i = 0;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
    if (i < text.size()) {
        if ((i + 1 < text.size() && text[i] == '/' && text[i + 1] == '/') || text[i] == '#') {
            return th.text_tertiary;
        }
    }
    return base;
}

bool contains_ci(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
                          [](unsigned char a, unsigned char b) {
                              return std::tolower(a) == std::tolower(b);
                          });
    return it != hay.end();
}

const char* scope_label(const AppState& st, DiffScope scope) {
    switch (scope) {
        case DiffScope::Uncommitted: return tr(st, "Uncommitted", "未コミット");
        case DiffScope::Staged: return tr(st, "Staged", "ステージ済み");
        case DiffScope::LastCommit: return tr(st, "HEAD~1..HEAD", "直近コミット");
    }
    return tr(st, "Uncommitted", "未コミット");
}

Color status_color(char ch, const Theme& th) {
    switch (ch) {
        case 'M': return th.warning;
        case 'A': return th.success;
        case 'D': return th.destructive;
        case '?': return th.success;  // a new file
        default: return th.text_tertiary;
    }
}

std::vector<std::string> read_file_lines_range(const std::filesystem::path& path,
                                               int start_1based, int count) {
    std::vector<std::string> out;
    if (start_1based <= 0 || count <= 0) return out;
    std::ifstream in(path);
    if (!in) return out;
    std::string line;
    int ln = 0;
    while (std::getline(in, line)) {
        ++ln;
        if (ln < start_1based) continue;
        if (static_cast<int>(out.size()) >= count) break;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(std::move(line));
    }
    return out;
}

}  // namespace

std::vector<DiffLine> parse_unified_diff_lines(const std::string& diff_text) {
    std::vector<DiffLine> lines;
    std::istringstream stream(diff_text);
    std::string line;
    int old_ln = 0, new_ln = 0;
    int prev_new_end = 0;
    bool seen_hunk = false;

    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        DiffLine dl;
        if (line.rfind("diff --git", 0) == 0 || line.rfind("index ", 0) == 0 ||
            line.rfind("--- ", 0) == 0 || line.rfind("+++ ", 0) == 0) {
            continue;
        } else if (line.rfind("new file", 0) == 0 || line.rfind("deleted file", 0) == 0 ||
                   line.rfind("similarity", 0) == 0 || line.rfind("rename", 0) == 0 ||
                   line.rfind("Binary files", 0) == 0) {
            dl.kind = DiffLine::Kind::Meta;
            dl.text = line;
        } else if (line.rfind("@@", 0) == 0) {
            int next_old = old_ln, next_new = new_ln;
            size_t minus = line.find('-');
            size_t plus = line.find('+');
            if (minus != std::string::npos && plus != std::string::npos) {
                next_old = std::atoi(line.c_str() + minus + 1);
                next_new = std::atoi(line.c_str() + plus + 1);
            }
            if (!seen_hunk && next_new > 1) {
                DiffLine gap;
                gap.kind = DiffLine::Kind::Gap;
                gap.gap_start = 1;
                gap.gap_count = next_new - 1;
                lines.push_back(std::move(gap));
            } else if (seen_hunk && prev_new_end > 0 && next_new > prev_new_end) {
                DiffLine gap;
                gap.kind = DiffLine::Kind::Gap;
                gap.gap_start = prev_new_end;
                gap.gap_count = next_new - prev_new_end;
                lines.push_back(std::move(gap));
            }
            seen_hunk = true;
            old_ln = next_old;
            new_ln = next_new;
            dl.kind = DiffLine::Kind::Hunk;
            dl.text = line;
        } else if (line[0] == '+') {
            dl.kind = DiffLine::Kind::Added;
            dl.new_lineno = new_ln++;
            prev_new_end = new_ln;
            dl.text = line.substr(1);
        } else if (line[0] == '-') {
            dl.kind = DiffLine::Kind::Removed;
            dl.old_lineno = old_ln++;
            dl.text = line.substr(1);
        } else {
            dl.kind = DiffLine::Kind::Context;
            dl.old_lineno = old_ln++;
            dl.new_lineno = new_ln++;
            prev_new_end = new_ln;
            dl.text = line.size() > 1 ? line.substr(1) : std::string();
        }
        lines.push_back(std::move(dl));
    }
    return lines;
}

std::vector<SplitRow> build_split_rows(const std::vector<DiffLine>& lines) {
    std::vector<SplitRow> out;
    size_t i = 0;
    while (i < lines.size()) {
        const DiffLine& dl = lines[i];
        if (dl.kind == DiffLine::Kind::Removed) {
            size_t rem_start = i;
            while (i < lines.size() && lines[i].kind == DiffLine::Kind::Removed) ++i;
            size_t rem_end = i;
            size_t add_start = i;
            while (i < lines.size() && lines[i].kind == DiffLine::Kind::Added) ++i;
            size_t add_end = i;
            const size_t n_rem = rem_end - rem_start;
            const size_t n_add = add_end - add_start;
            const size_t n = std::max(n_rem, n_add);
            for (size_t k = 0; k < n; ++k) {
                SplitRow row;
                const bool has_l = k < n_rem;
                const bool has_r = k < n_add;
                if (has_l && has_r) {
                    row.kind = SplitRow::Kind::Changed;
                    row.old_line = lines[rem_start + k].old_lineno;
                    row.left = lines[rem_start + k].text;
                    row.new_line = lines[add_start + k].new_lineno;
                    row.right = lines[add_start + k].text;
                } else if (has_l) {
                    row.kind = SplitRow::Kind::Removed;
                    row.old_line = lines[rem_start + k].old_lineno;
                    row.left = lines[rem_start + k].text;
                } else {
                    row.kind = SplitRow::Kind::Added;
                    row.new_line = lines[add_start + k].new_lineno;
                    row.right = lines[add_start + k].text;
                }
                out.push_back(std::move(row));
            }
            continue;
        }
        SplitRow row;
        switch (dl.kind) {
            case DiffLine::Kind::Added:
                row.kind = SplitRow::Kind::Added;
                row.new_line = dl.new_lineno;
                row.right = dl.text;
                break;
            case DiffLine::Kind::Context:
                row.kind = SplitRow::Kind::Context;
                row.old_line = dl.old_lineno;
                row.new_line = dl.new_lineno;
                row.left = dl.text;
                row.right = dl.text;
                break;
            case DiffLine::Kind::Hunk:
                row.kind = SplitRow::Kind::Hunk;
                row.left = dl.text;
                break;
            case DiffLine::Kind::Gap:
                row.kind = SplitRow::Kind::Gap;
                row.gap_start = dl.gap_start;
                row.gap_count = dl.gap_count;
                break;
            case DiffLine::Kind::Header:
            case DiffLine::Kind::Meta:
            case DiffLine::Kind::Removed:
                row.kind = SplitRow::Kind::Meta;
                row.left = dl.text;
                break;
        }
        out.push_back(std::move(row));
        ++i;
    }
    return out;
}

struct DiffViewer::Impl {
    struct FileCard {
        std::string path;
        char status_char = 'M';
        int additions = 0;
        int deletions = 0;
        bool collapsed = false;
        std::vector<DiffLine> lines;
        mutable std::vector<SplitRow> split_rows;
        float top_y = 0.f;  // content-space Y
    };

    AppState& state;
    std::filesystem::path cwd;
    git::GitStatus status;
    bool has_status = false;
    DiffScope scope = DiffScope::Uncommitted;
    bool split_mode = true;
    bool load_all = false;
    bool is_partial = false;
    std::vector<FileCard> cards;
    std::string selected_file;
    std::vector<DiffLine> empty_diff;
    std::vector<SplitRow> empty_split;

    bool jumper_open = false;
    bool scope_open = false;
    bool find_open = false;
    bool find_focused = false;
    std::string find_query;
    std::string find_marked;
    float scroll_y = 0.f;
    float max_scroll_y = 0.f;
    Point mouse{};
    bool focused = false;
    bool selecting = false;
    bool has_selection = false;

    // Toolbar & dynamic hits
    Rect hit_summary{};
    Rect hit_find_toggle{};
    Rect hit_find_input{};
    Rect hit_prev_hunk{};
    Rect hit_next_hunk{};
    Rect hit_mode_toggle{};
    Rect hit_scope{};
    Rect hit_commit{};
    Rect hit_refresh{};
    Rect hit_load_all{};
    Rect hit_jumper_card{};
    std::vector<std::pair<Rect, std::string>> hit_jumper_rows;
    Rect hit_scope_card{};
    std::vector<std::pair<Rect, DiffScope>> hit_scope_rows;
    std::vector<std::pair<Rect, std::string>> hit_card_headers;
    struct GapHit {
        Rect rc;
        std::string path;
        int start = 0;
        int count = 0;
    };
    std::vector<GapHit> hit_gaps;
    struct RowHit {
        Rect rc;
        std::string path;
        int row = 0;
    };
    std::vector<RowHit> hit_rows;  // code rows on screen
    // Selected rows: indices into the card's split_rows or lines, whichever
    // the last frame drew (`split_drawn`).
    std::string sel_path;
    int sel_anchor = 0;
    int sel_cursor = 0;
    bool split_drawn = true;
    bool chat_covered = false;  // the dock floats over the composer
    Rect hit_wide{};
    Rect hit_request{};
    Rect hit_copy{};
    Rect hit_edit{};
    std::vector<std::pair<Rect, std::string>> hit_open_files;
    std::vector<float> hunk_y_positions;

    explicit Impl(AppState& s) : state(s) {}

    void clear_selection() {
        has_selection = false;
        selecting = false;
    }

    FileCard* find_card(std::string_view path) {
        for (auto& c : cards) {
            if (c.path == path) return &c;
        }
        return nullptr;
    }

    const FileCard* find_card(std::string_view path) const {
        for (const auto& c : cards) {
            if (c.path == path) return &c;
        }
        return nullptr;
    }

    void ensure_split_rows(const FileCard& card) const {
        if (card.split_rows.empty() && !card.lines.empty()) {
            card.split_rows = build_split_rows(card.lines);
        }
    }

    void clear_all_split_rows() {
        for (auto& c : cards) {
            c.split_rows.clear();
            c.split_rows.shrink_to_fit();
        }
    }

    void do_refresh() {
        std::set<std::string> folded;
        for (const auto& c : cards)
            if (c.collapsed) folded.insert(c.path);
        clear_selection();  // row indices are about to change
        cards.clear();
        is_partial = false;
        if (cwd.empty()) {
            has_status = false;
            return;
        }
        auto st_res = git::status(cwd);
        if (!st_res.ok) {
            has_status = false;
            return;
        }
        has_status = true;
        status = std::move(st_res.value());

        size_t total_bytes = 0;
        auto add_card = [&](const std::string& path, char sc, int add, int del,
                            const std::string& raw_diff) {
            if (!load_all && (cards.size() >= kPartialFileLimit || total_bytes >= kPartialByteLimit)) {
                is_partial = true;
                return;
            }
            total_bytes += raw_diff.size();
            FileCard card;
            card.path = path;
            card.status_char = sc;
            card.additions = add;
            card.deletions = del;
            card.lines = parse_unified_diff_lines(raw_diff);
            if (split_mode) card.split_rows = build_split_rows(card.lines);
            card.collapsed = folded.count(path) != 0;
            cards.push_back(std::move(card));
        };

        if (scope == DiffScope::LastCommit) {
            auto dr = git::diff_range(cwd, "HEAD~1", "HEAD");
            if (dr.ok && !dr.value().empty()) {
                // Split multi-file diff on "diff --git "
                const std::string& full = dr.value();
                size_t pos = 0;
                while (pos < full.size()) {
                    size_t next = full.find("\ndiff --git ", pos + 1);
                    std::string chunk = (next == std::string::npos)
                                            ? full.substr(pos)
                                            : full.substr(pos, next - pos);
                    std::string fpath = "HEAD~1..HEAD";
                    if (chunk.rfind("diff --git ", 0) == 0) {
                        size_t eol = chunk.find('\n');
                        std::string hdr = chunk.substr(0, eol);
                        size_t bpos = hdr.rfind(" b/");
                        if (bpos != std::string::npos) fpath = hdr.substr(bpos + 3);
                    }
                    int a = 0, d = 0;
                    auto parsed = parse_unified_diff_lines(chunk);
                    for (const auto& l : parsed) {
                        if (l.kind == DiffLine::Kind::Added) ++a;
                        else if (l.kind == DiffLine::Kind::Removed) ++d;
                    }
                    add_card(fpath, 'M', a, d, chunk);
                    if (next == std::string::npos) break;
                    pos = next + 1;
                }
            }
        } else {
            const bool staged_only = (scope == DiffScope::Staged);
            // git names a new folder once; review needs the files inside it.
            std::vector<git::GitFileChange> files;
            for (const auto& f : status.files) {
                if (!f.untracked || f.path.empty() || f.path.back() != '/') {
                    files.push_back(f);
                    continue;
                }
                const auto listed = git::run_command(
                    cwd, {"git", "ls-files", "-z", "--others", "--exclude-standard", "--", f.path});
                std::istringstream names(listed.stdout_str);
                for (std::string name; std::getline(names, name, '\0');) {
                    if (name.empty() || name.back() == '/') continue;  // a nested repository
                    if (!load_all && files.size() >= kPartialFileLimit) {
                        is_partial = true;
                        break;
                    }
                    git::GitFileChange inner = f;
                    inner.path = name;
                    files.push_back(std::move(inner));
                }
            }
            for (const auto& f : files) {
                if (staged_only && (f.untracked || f.index_status == ' ')) continue;
                std::string raw;
                int added = f.additions;
                if (f.untracked && !staged_only) {
                    // Synthesize an added-file diff from disk.
                    std::ifstream in(cwd / f.path);
                    std::ostringstream oss;
                    int ln = 0;
                    std::string line;
                    std::string body;
                    bool binary = false;
                    while (std::getline(in, line)) {
                        if (!load_all && ln >= 400) {
                            is_partial = true;
                            break;
                        }
                        binary = binary || line.find('\0') != std::string::npos;
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        body += "+" + line + "\n";
                        ++ln;
                    }
                    if (binary) oss << "Binary files differ\n";
                    else oss << "@@ -0,0 +1," << ln << " @@\n" << body;
                    added = binary ? 0 : ln;
                    raw = oss.str();
                } else {
                    auto dr = git::diff(cwd, f.path, staged_only);
                    if (dr.ok) raw = std::move(dr.value());
                }
                const char sc = staged_only ? f.index_status
                                            : (f.untracked ? '?' : (f.worktree_status != ' ' ? f.worktree_status : f.index_status));
                add_card(f.path, sc, added, f.deletions, raw);
            }
        }

        if (!cards.empty() && (selected_file.empty() || !find_card(selected_file))) {
            selected_file = cards[0].path;
        }
    }

    void expand_gap_in_card(std::string_view rel_path, int gap_start, int gap_count) {
        clear_selection();
        FileCard* card = find_card(rel_path);
        if (!card || gap_count <= 0) return;
        const auto file_lines = read_file_lines_range(cwd / std::string(rel_path), gap_start, gap_count);
        for (size_t i = 0; i < card->lines.size(); ++i) {
            const auto& dl = card->lines[i];
            if (dl.kind == DiffLine::Kind::Gap && dl.gap_start == gap_start && dl.gap_count == gap_count) {
                std::vector<DiffLine> expanded;
                if (file_lines.empty()) {
                    expanded.reserve(static_cast<size_t>(gap_count));
                    for (int k = 0; k < gap_count; ++k) {
                        DiffLine ctx;
                        ctx.kind = DiffLine::Kind::Context;
                        ctx.old_lineno = gap_start + k;
                        ctx.new_lineno = gap_start + k;
                        ctx.text = "";
                        expanded.push_back(std::move(ctx));
                    }
                } else {
                    for (size_t k = 0; k < file_lines.size(); ++k) {
                        DiffLine ctx;
                        ctx.kind = DiffLine::Kind::Context;
                        ctx.old_lineno = gap_start + static_cast<int>(k);
                        ctx.new_lineno = gap_start + static_cast<int>(k);
                        ctx.text = file_lines[k];
                        expanded.push_back(std::move(ctx));
                    }
                }
                card->lines.erase(card->lines.begin() + static_cast<ptrdiff_t>(i));
                card->lines.insert(card->lines.begin() + static_cast<ptrdiff_t>(i),
                                   expanded.begin(), expanded.end());
                if (split_mode) {
                    card->split_rows = build_split_rows(card->lines);
                } else {
                    card->split_rows.clear();
                    card->split_rows.shrink_to_fit();
                }
                return;
            }
        }
    }

    struct Picked {
        std::vector<std::string> diff;  // "+", "-" or " " in front
        std::vector<std::string> code;  // the new side, or the old one for pure removals
        int first = 0;
        int last = 0;
        bool old_side = false;  // only removed lines, so the numbers are the old ones
    };

    Picked picked() const {
        Picked out;
        const FileCard* card = has_selection ? find_card(sel_path) : nullptr;
        if (!card) return out;
        const size_t lo = static_cast<size_t>(std::min(sel_anchor, sel_cursor));
        const size_t hi = static_cast<size_t>(std::max(sel_anchor, sel_cursor));
        std::vector<std::string> removed, added, old_code;
        int old_first = 0, old_last = 0;
        auto flush = [&] {  // a changed block reads as all removals, then all additions
            for (auto& l : removed) out.diff.push_back("-" + l);
            for (auto& l : added) out.diff.push_back("+" + l);
            removed.clear();
            added.clear();
        };
        auto take = [&](bool has_old, int old_no, const std::string& left, bool has_new, int new_no,
                        const std::string& right) {
            if (has_old && has_new && left == right) {
                flush();
                out.diff.push_back(" " + left);
            } else {
                if (has_old) removed.push_back(left);
                if (has_new) added.push_back(right);
            }
            if (has_old) {
                old_code.push_back(left);
                if (old_first == 0) old_first = old_no;
                old_last = old_no;
            }
            if (has_new) {
                out.code.push_back(right);
                if (out.first == 0) out.first = new_no;
                out.last = new_no;
            }
        };
        if (split_drawn) {
            ensure_split_rows(*card);
            for (size_t i = lo; i <= hi && i < card->split_rows.size(); ++i) {
                const SplitRow& row = card->split_rows[i];
                if (row.old_line == 0 && row.new_line == 0) continue;  // hunk, meta, gap
                take(row.old_line > 0, row.old_line, row.left, row.new_line > 0, row.new_line, row.right);
            }
        } else {
            for (size_t i = lo; i <= hi && i < card->lines.size(); ++i) {
                const DiffLine& l = card->lines[i];
                if (l.old_lineno == 0 && l.new_lineno == 0) continue;
                take(l.old_lineno > 0, l.old_lineno, l.text, l.new_lineno > 0, l.new_lineno, l.text);
            }
        }
        flush();
        if (out.code.empty()) {
            out.code = std::move(old_code);
            out.first = old_first;
            out.last = old_last;
            out.old_side = true;
        }
        return out;
    }

    // Puts the selected lines in the composer and hands it the keyboard, so
    // the request itself is typed (and edited, and stacked) there.
    void request_fix() {
        const Picked p = picked();
        if (p.diff.empty()) return;
        std::string text = "`" + sel_path + ":" + std::to_string(p.first);
        if (p.last > p.first) text += "-" + std::to_string(p.last);
        text += "`";
        if (p.old_side) text += " (removed lines)";
        text += "\n";
        // The agent can open the file; past this size a quote only fills the composer.
        constexpr size_t kMaxQuotedLines = 40;
        if (p.diff.size() <= kMaxQuotedLines) {
            std::string fence = "```";
            for (const auto& l : p.diff)
                while (l.find(fence) != std::string::npos) fence += '`';
            text += fence + "diff\n";
            for (const auto& l : p.diff) text += l + "\n";
            text += fence + "\n";
        }
        if (state.pending_composer_insert && !state.pending_composer_insert->empty())
            *state.pending_composer_insert += "\n" + text;
        else
            state.pending_composer_insert = std::move(text);
        clear_selection();
        focused = false;
        find_focused = false;
        if (chat_covered) state.right_dock_open = false;
    }

    void copy_selection() {
        std::string text;
        for (const auto& l : picked().code) text += l + "\n";
        if (!text.empty() && state.window) state.window->clipboard_set(text);
    }

    void open_in_editor(const std::string& path, int line) {
        std::error_code ec;
        const auto file = (cwd / path).lexically_normal();
        if (std::filesystem::is_regular_file(file, ec)) state.open_preview_file(file, line);
    }

    // Registers a code row and paints its hover and selection.
    void code_row(IRenderer& r, const Rect& row, const std::string& path, int index) {
        hit_rows.push_back({row, path, index});
        const Theme& th = r.theme();
        if (has_selection && path == sel_path && index >= std::min(sel_anchor, sel_cursor) &&
            index <= std::max(sel_anchor, sel_cursor)) {
            r.push_quad(row, th.accent.with_alpha(0.20f));
        } else if (!selecting && row.contains(mouse)) {
            r.push_quad(row, th.list_hover);
        }
    }

    void draw_selection_bar(IRenderer& r, const Rect& body, float bottom) {
        const Theme& th = r.theme();
        const Picked p = picked();
        if (p.diff.empty()) return;
        std::string range = std::to_string(p.first);
        if (p.last > p.first) range += "-" + std::to_string(p.last);
        const std::string where = is_ja(state) ? range + " 行" : (p.last > p.first ? "Lines " : "Line ") + range;
        const char* labels[] = {tr(state, "Copy", "コピー"), tr(state, "Edit", "編集"),
                                tr(state, "Request fix", "修正を依頼")};
        Rect* hits[] = {&hit_copy, &hit_edit, &hit_request};
        auto width = [&](std::string_view s) {
            return std::ceil(r.measure_text(s, metrics::TEXT_UI_XS, FontStyle::UiMedium).w) + 1.f;
        };
        const float where_w = width(where);
        float w = 12.f + where_w + 8.f + 6.f;
        for (const char* l : labels) w += width(l) + 20.f + 4.f;
        const float h = 34.f;
        const Rect bar{std::max(body.x + 6.f, body.right() - w - 14.f),
                       std::clamp(bottom + 5.f, body.y + 6.f, std::max(body.y + 6.f, body.bottom() - h - 8.f)),
                       w, h};
        r.push_popover(bar, 8.f, 10.f);
        r.push_clipped_text(where, {bar.x + 12.f, bar.y, where_w, h}, metrics::TEXT_UI_XS,
                            th.text_secondary, FontStyle::UiMedium, true);
        float x = bar.x + 12.f + where_w + 8.f;
        for (int i = 0; i < 3; ++i) {
            const float bw = width(labels[i]) + 20.f;
            const Rect rc{x, bar.y + 5.f, bw, h - 10.f};
            const bool main = i == 2;
            if (main) r.push_quad(rc, th.accent, 6.f);
            else if (rc.contains(mouse)) r.push_quad(rc, th.list_hover, 6.f);
            r.push_clipped_text(labels[i], {rc.x + 10.f, rc.y, bw - 20.f, rc.h}, metrics::TEXT_UI_XS,
                                main ? th.on_accent() : th.foreground, FontStyle::UiMedium, true);
            *hits[i] = rc;
            x = rc.right() + 4.f;
        }
    }
};

DiffViewer::DiffViewer(AppState& state) : impl_(std::make_unique<Impl>(state)) {}
DiffViewer::~DiffViewer() = default;

void DiffViewer::set_cwd(const std::filesystem::path& cwd) {
    if (impl_->cwd == cwd) return;
    impl_->cwd = cwd;
    impl_->selected_file.clear();
    impl_->scroll_y = 0.f;
    impl_->clear_selection();
    impl_->do_refresh();
}

void DiffViewer::refresh() { impl_->do_refresh(); }
bool DiffViewer::has_selection() const { return impl_->has_selection; }

void DiffViewer::select_file(std::string_view rel_path) {
    impl_->selected_file = std::string(rel_path);
    for (const auto& c : impl_->cards) {
        if (c.path == rel_path) {
            impl_->scroll_y = std::max(0.f, c.top_y - 8.f);
            break;
        }
    }
}

void DiffViewer::release_cached_data() {
    impl_->clear_selection();
    impl_->cards.clear();
    impl_->cards.shrink_to_fit();
    impl_->hunk_y_positions.clear();
    impl_->hunk_y_positions.shrink_to_fit();
    impl_->hit_open_files.clear();
    impl_->hit_open_files.shrink_to_fit();
}

void DiffViewer::set_split_mode(bool split) {
    impl_->split_mode = split;
    if (!split) impl_->clear_all_split_rows();
}
bool DiffViewer::split_mode() const { return impl_->split_mode; }

void DiffViewer::set_scope(DiffScope scope) {
    if (impl_->scope == scope) return;
    impl_->scope = scope;
    impl_->scroll_y = 0.f;
    impl_->do_refresh();
}

DiffScope DiffViewer::scope() const { return impl_->scope; }

void DiffViewer::set_load_all(bool load_all) {
    if (impl_->load_all == load_all) return;
    impl_->load_all = load_all;
    impl_->do_refresh();
}

bool DiffViewer::is_partial() const { return impl_->is_partial; }

size_t DiffViewer::hunk_count() const {
    size_t n = 0;
    for (const auto& c : impl_->cards) {
        for (const auto& l : c.lines) {
            if (l.kind == DiffLine::Kind::Hunk) ++n;
        }
    }
    return n;
}

void DiffViewer::expand_gap(std::string_view rel_path, int gap_start, int gap_count) {
    impl_->expand_gap_in_card(rel_path, gap_start, gap_count);
}

const std::vector<SplitRow>& DiffViewer::split_rows_for_selected() const {
    if (const auto* c = impl_->find_card(impl_->selected_file)) {
        impl_->ensure_split_rows(*c);
        return c->split_rows;
    }
    if (!impl_->cards.empty()) {
        impl_->ensure_split_rows(impl_->cards[0]);
        return impl_->cards[0].split_rows;
    }
    return impl_->empty_split;
}

const std::vector<DiffLine>& DiffViewer::diff_lines_for_selected() const {
    if (const auto* c = impl_->find_card(impl_->selected_file)) return c->lines;
    if (!impl_->cards.empty()) return impl_->cards[0].lines;
    return impl_->empty_diff;
}

bool DiffViewer::capture_input() const {
    return impl_->focused || impl_->selecting || impl_->find_focused;
}

void DiffViewer::unfocus() {
    impl_->focused = false;
    impl_->find_focused = false;
    impl_->find_marked.clear();
    impl_->clear_selection();
}

void DiffViewer::render(IRenderer& r, Rect bounds) {
    if (bounds.empty()) return;
    auto& impl = *impl_;
    const Theme& th = r.theme();
    const AppState& st = impl.state;

    impl.hit_summary = impl.hit_find_toggle = impl.hit_find_input = Rect{};
    impl.hit_prev_hunk = impl.hit_next_hunk = impl.hit_mode_toggle = Rect{};
    impl.hit_commit = impl.hit_scope = impl.hit_refresh = impl.hit_load_all = Rect{};
    impl.hit_jumper_card = impl.hit_scope_card = Rect{};
    impl.hit_jumper_rows.clear();
    impl.hit_scope_rows.clear();
    impl.hit_card_headers.clear();
    impl.hit_gaps.clear();
    impl.hit_rows.clear();
    impl.hit_open_files.clear();
    impl.hit_wide = impl.hit_request = impl.hit_copy = impl.hit_edit = Rect{};
    impl.chat_covered = shell::compute_layout(st, r.viewport()).inspector_overlay;
    impl.hunk_y_positions.clear();

    float y = bounds.y;
    // --- Toolbar ---
    const Rect tb{bounds.x, y, bounds.w, kToolbarH};
    y += kToolbarH;
    r.push_quad({tb.x, tb.bottom() - 1.f, tb.w, 1.f}, th.surface_divider);

    int total_add = 0, total_del = 0;
    for (const auto& c : impl.cards) {
        total_add += c.additions;
        total_del += c.deletions;
    }
    const std::string n_str = std::to_string(impl.cards.size());
    const std::string files_lbl = impl.cards.size() == 1 ? tr(st, " file", " ファイル")
                                                         : tr(st, " files", " ファイル");
    const std::string add_str = "+" + std::to_string(total_add);
    const std::string del_str = total_del > 0 ? "-" + std::to_string(total_del) : "";
    const float nw = r.measure_text(n_str + files_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w;
    const float aw = r.measure_text(add_str, metrics::TEXT_UI_XS, FontStyle::Mono).w;
    const float dw = r.measure_text(del_str, metrics::TEXT_UI_XS, FontStyle::Mono).w;
    const float full_sum_w = 8.f + nw + 6.f + aw + 5.f + dw + 18.f;
    const float sum_w = std::min(bounds.w * 0.48f, full_sum_w);
    impl.hit_summary = {tb.x + 8.f, tb.y + 5.f, sum_w, 24.f};
    r.push_quad(impl.hit_summary,
                impl.jumper_open ? th.list_active : (impl.hit_summary.contains(impl.mouse) ? th.list_hover : th.btn_secondary_bg),
                7.f);
    r.push_clip({impl.hit_summary.x + 6.f, impl.hit_summary.y, std::max(0.f, sum_w - 22.f), 24.f});
    float sx = impl.hit_summary.x + 8.f;
    const float sy_mid = impl.hit_summary.y + (24.f - r.line_height(metrics::TEXT_UI_XS, FontStyle::UiMedium)) * 0.5f;
    r.push_text(n_str + files_lbl, {sx, sy_mid}, metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium);
    sx += nw + 6.f;
    if (sx < impl.hit_summary.right() - 18.f) {
        r.push_text(add_str, {sx, sy_mid}, metrics::TEXT_UI_XS, diff_add_color(th), FontStyle::Mono);
        sx += aw + 5.f;
    }
    if (sx < impl.hit_summary.right() - 18.f) {
        r.push_text(del_str, {sx, sy_mid}, metrics::TEXT_UI_XS, diff_del_color(th), FontStyle::Mono);
    }
    r.pop_clip();
    r.draw_icon(IconId::ChevronDown, {impl.hit_summary.right() - 15.f, impl.hit_summary.y + 7.f, 10.f, 10.f},
                th.text_tertiary);

    // Right toolbar: scope pill + grouped middle action pill [Refresh ↑ ↓ Search Split].
    float rx = tb.right() - 8.f;
    // Reviewing ends in a commit, so the way there is always in reach.
    if (const char* label = tr(st, "Commit…", "コミット…"); !impl.cards.empty() && impl.scope == DiffScope::Uncommitted) {
        const float w = r.measure_text(label, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 17.f;
        if (rx - w > impl.hit_summary.right() + 164.f) {
            impl.hit_commit = {rx - w, tb.y + 5.f, w, 24.f};
            r.push_quad(impl.hit_commit, impl.hit_commit.contains(impl.mouse) ? th.list_active : th.btn_secondary_bg, 7.f);
            r.push_clipped_text(label, {impl.hit_commit.x + 8.f, impl.hit_commit.y, w - 8.f, 24.f},
                                metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);
            rx = impl.hit_commit.x - 6.f;
        }
    }
    const char* sc_lbl = scope_label(st, impl.scope);
    const float sc_w = std::min(104.f, r.measure_text(sc_lbl, metrics::TEXT_UI_XS, FontStyle::Ui).w + 22.f);
    if (rx - sc_w > impl.hit_summary.right() + 158.f) {
        impl.hit_scope = {rx - sc_w, tb.y + 5.f, sc_w, 24.f};
        r.push_quad(impl.hit_scope, impl.scope_open ? th.list_active : th.btn_secondary_bg,
                    7.f);
        r.push_clipped_text(sc_lbl, {impl.hit_scope.x + 8.f, impl.hit_scope.y, sc_w - 20.f, 24.f},
                            metrics::TEXT_UI_XS, th.text_secondary, FontStyle::Ui, true);
        r.draw_icon(IconId::ChevronDown, {impl.hit_scope.right() - 14.f, impl.hit_scope.y + 7.f, 10.f, 10.f},
                    th.text_tertiary);
        rx = impl.hit_scope.x - 6.f;
    }
    const int group_buttons = impl.chat_covered ? 5 : 6;  // no room to widen into
    constexpr float kGrpBtnW = 24.f;
    constexpr float kGrpBtnGap = 2.f;
    constexpr float kGrpPad = 3.f;
    const float grp_w = static_cast<float>(group_buttons) * kGrpBtnW +
                        static_cast<float>(group_buttons - 1) * kGrpBtnGap + 2.f * kGrpPad;
    const Rect grp_pill{rx - grp_w, tb.y + 5.f, grp_w, 24.f};
    float gx = grp_pill.x + kGrpPad;
    auto icon_btn = [&](IconId icon, bool active, Rect& out) {
        out = {gx, grp_pill.y + 2.f, kGrpBtnW, 20.f};
        const bool hov = out.contains(impl.mouse);
        if (active) r.push_quad(out, th.list_active, 6.f);
        else if (hov) r.push_quad(out, th.list_hover, 6.f);
        r.draw_icon(icon, {out.x + 5.f, out.y + 3.f, 14.f, 14.f},
                    active ? th.foreground : (hov ? th.foreground : th.text_secondary));
        gx = out.right() + kGrpBtnGap;
    };
    icon_btn(IconId::Refresh, false, impl.hit_refresh);
    icon_btn(IconId::ChevronUp, false, impl.hit_prev_hunk);
    icon_btn(IconId::ChevronDown, false, impl.hit_next_hunk);
    icon_btn(IconId::Search, impl.find_open, impl.hit_find_toggle);
    icon_btn(IconId::Columns, impl.split_mode, impl.hit_mode_toggle);
    if (!impl.chat_covered) icon_btn(IconId::Expand, st.review_wide, impl.hit_wide);

    // Inline find bar
    if (impl.find_open) {
        const Rect fb{bounds.x, y, bounds.w, 30.f};
        y += 30.f;
        r.push_quad(fb, th.sidebar_bg);
        r.push_quad({fb.x, fb.bottom() - 1.f, fb.w, 1.f}, th.surface_divider);
        impl.hit_find_input = {fb.x + 10.f, fb.y + 4.f, fb.w - 20.f, 22.f};
        r.push_quad(impl.hit_find_input, th.editor_bg, 5.f, 1.f,
                    impl.find_focused ? th.border_focus : th.border);
        const std::string find_disp = impl.find_query + impl.find_marked;
        const std::string show = find_disp.empty() && !impl.find_focused
                                     ? std::string(tr(st, "Find in diff…", "差分内を検索…"))
                                     : find_disp;
        r.push_clipped_text(show, impl.hit_find_input.inset(7.f, 0.f), metrics::TEXT_UI_XS,
                            find_disp.empty() ? th.text_tertiary : th.foreground,
                            FontStyle::Ui, true);
        if (impl.find_focused && impl.state.window) {
            impl.state.window->set_ime_rect(impl.hit_find_input);
        }
    }

    // Partial diff banner (rounded dark-amber card inset from edges)
    if (impl.is_partial) {
        const Rect card_slot{bounds.x, y, bounds.w, kBannerH + 12.f};
        y += card_slot.h;
        const Rect banner{card_slot.x + 10.f, card_slot.y + 6.f,
                          std::max(80.f, card_slot.w - 20.f), kBannerH};
        r.push_quad(banner, th.warning.with_alpha(0.08f), 8.f, 1.f, th.warning.with_alpha(0.32f));
        const char* p_title = tr(st, "Partial diff", "部分差分");
        const float p_tw = r.measure_text(p_title, metrics::TEXT_UI_XS, FontStyle::UiBold).w;
        r.push_clipped_text(p_title, {banner.x + 10.f, banner.y, p_tw + 4.f, banner.h},
                            metrics::TEXT_UI_XS, th.warning, FontStyle::UiBold, true);
        impl.hit_load_all = {banner.right() - 88.f, banner.y + (banner.h - 22.f) * 0.5f, 78.f, 22.f};
        const float sub_x = banner.x + 10.f + p_tw + 8.f;
        const float sub_w = std::max(0.f, impl.hit_load_all.x - 8.f - sub_x);
        if (sub_w > 24.f) {
            r.push_clipped_text(tr(st, "Showing partial diff for large changeset",
                                   "大きな変更のため一部のみ表示中"),
                                {sub_x, banner.y, sub_w, banner.h},
                                metrics::TEXT_UI_XS, th.text_secondary, FontStyle::Ui, true);
        }
        r.push_quad(impl.hit_load_all, th.btn_secondary_bg, 6.f, 1.f, th.warning.with_alpha(0.35f));
        const char* load_lbl = tr(st, "Load all", "すべて読込");
        const float load_w = r.measure_text(load_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w;
        r.push_clipped_text(load_lbl,
                            {impl.hit_load_all.x + std::max(4.f, (impl.hit_load_all.w - load_w) * 0.5f),
                             impl.hit_load_all.y, impl.hit_load_all.w - 4.f, impl.hit_load_all.h},
                            metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);
    }

    const Rect body{bounds.x, y, std::max(0.f, bounds.w - kMinimapW),
                    std::max(0.f, bounds.bottom() - y)};
    const Rect minimap{body.right(), y, kMinimapW, body.h};
    if (body.empty()) return;

    if (!impl.has_status) {
        r.push_clipped_text(tr(st, "Not a git repository", "Git リポジトリではありません"),
                            body.inset(16.f), metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui, true);
        return;
    }
    if (impl.cards.empty()) {
        r.push_clipped_text(tr(st, "No changes to review", "レビューする変更はありません"),
                            body.inset(16.f), metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui, true);
        return;
    }

    r.push_clip(body);

    const bool use_split = impl.split_mode && body.w >= 340.f;
    if (use_split != impl.split_drawn) impl.clear_selection();
    impl.split_drawn = use_split;
    std::optional<float> selection_bottom;
    float content_y = 6.f;
    const float draw_base = body.y - impl.scroll_y;
    std::vector<std::pair<float, Color>> minimap_marks;

    for (auto& card : impl.cards) {
        card.top_y = content_y;
        const float cx = body.x + 8.f;
        const float cw = std::max(60.f, body.w - 16.f);
        const Rect hdr{cx, draw_base + content_y, cw, kCardHdrH};
        impl.hit_card_headers.emplace_back(hdr, card.path);
        if (hdr.bottom() >= body.y && hdr.y <= body.bottom()) {
            r.push_quad(hdr, th.btn_secondary_bg, metrics::RADIUS_SM);
            r.draw_icon(card.collapsed ? IconId::ChevronRight : IconId::ChevronDown,
                        {hdr.x + 6.f, hdr.y + 8.f, 12.f, 12.f}, th.text_tertiary);
            const Color sc_col = status_color(card.status_char, th);
            const Rect pill{hdr.x + 22.f, hdr.y + 6.f, 16.f, 16.f};
            const std::string sc_text(1, card.status_char == '?' ? 'A' : card.status_char);
            const float sc_text_w = r.measure_text(sc_text, metrics::TEXT_UI_2XS, FontStyle::UiBold).w;
            r.push_clipped_text(sc_text, {pill.x + (pill.w - sc_text_w) * 0.5f, pill.y, pill.w, pill.h}, metrics::TEXT_UI_2XS,
                                sc_col, FontStyle::UiBold, true);
            float right_edge = hdr.right() - 8.f;
            if (card.status_char != 'D') {
                const Rect open{right_edge - 20.f, hdr.y + 4.f, 20.f, 20.f};
                const bool hov = open.contains(impl.mouse);
                if (hov) r.push_quad(open, th.list_hover, 5.f);
                r.draw_icon(IconId::File, open.inset(4.f), hov ? th.foreground : th.text_tertiary);
                impl.hit_open_files.emplace_back(open, card.path);
                right_edge = open.x - 8.f;
            }
            if (card.deletions > 0) {
                const std::string ds = "-" + std::to_string(card.deletions);
                const float dw = r.measure_text(ds, metrics::TEXT_UI_2XS, FontStyle::Mono).w;
                r.push_text(ds, {right_edge - dw, hdr.y + 8.f}, metrics::TEXT_UI_2XS,
                            diff_del_color(th), FontStyle::Mono);
                right_edge -= dw + 6.f;
            }
            if (card.additions > 0) {
                const std::string as = "+" + std::to_string(card.additions);
                const float aw = r.measure_text(as, metrics::TEXT_UI_2XS, FontStyle::Mono).w;
                r.push_text(as, {right_edge - aw, hdr.y + 8.f}, metrics::TEXT_UI_2XS,
                            diff_add_color(th), FontStyle::Mono);
                right_edge -= aw + 8.f;
            }
            const float px = pill.right() + 7.f;
            r.push_clipped_text(shell::ellipsize(r, card.path, std::max(16.f, right_edge - px),
                                                 metrics::TEXT_UI_XS, FontStyle::UiMedium),
                                {px, hdr.y, std::max(16.f, right_edge - px), hdr.h},
                                metrics::TEXT_UI_XS, th.foreground, FontStyle::UiMedium, true);
        }
        content_y += kCardHdrH;

        if (!card.collapsed) {
            if (use_split) {
                impl.ensure_split_rows(card);
                const float half_w = cw * 0.5f;
                for (size_t row_i = 0; row_i < card.split_rows.size(); ++row_i) {
                    const SplitRow& sr = card.split_rows[row_i];
                    if (!impl.find_query.empty() && sr.kind != SplitRow::Kind::Gap &&
                        !contains_ci(sr.left, impl.find_query) && !contains_ci(sr.right, impl.find_query)) {
                        continue;
                    }
                    const Rect row{cx, draw_base + content_y, cw, kRowH};
                    if (impl.has_selection && card.path == impl.sel_path &&
                        static_cast<int>(row_i) == std::max(impl.sel_anchor, impl.sel_cursor))
                        selection_bottom = row.bottom();
                    if (sr.kind == SplitRow::Kind::Hunk) impl.hunk_y_positions.push_back(content_y);
                    if (sr.kind == SplitRow::Kind::Added) minimap_marks.emplace_back(content_y, diff_add_color(th));
                    else if (sr.kind == SplitRow::Kind::Removed) minimap_marks.emplace_back(content_y, diff_del_color(th));
                    else if (sr.kind == SplitRow::Kind::Changed) minimap_marks.emplace_back(content_y, th.warning);

                    if (row.bottom() >= body.y && row.y <= body.bottom()) {
                        if (sr.kind == SplitRow::Kind::Gap) {
                            const std::string gl = std::to_string(sr.gap_count) +
                                                   tr(st, " unmodified lines — click to expand",
                                                      " 行の変更なし — クリックで展開");
                            r.push_clipped_text(gl, row.inset(12.f, 0.f), metrics::TEXT_UI_2XS,
                                                th.text_tertiary, FontStyle::Ui, true);
                            impl.hit_gaps.push_back({row, card.path, sr.gap_start, sr.gap_count});
                        } else if (sr.kind == SplitRow::Kind::Hunk || sr.kind == SplitRow::Kind::Meta) {
                            r.push_clipped_text(sr.left, row.inset(8.f, 0.f), metrics::TEXT_UI_2XS,
                                                th.text_tertiary, FontStyle::Mono, true);
                        } else {
                            const Rect left_rc{cx, row.y, half_w, kRowH};
                            const Rect right_rc{cx + half_w, row.y, half_w, kRowH};
                            if (sr.kind == SplitRow::Kind::Removed || sr.kind == SplitRow::Kind::Changed) {
                                r.push_quad(left_rc, th.diff_deleted_bg);
                                r.push_quad({left_rc.x, row.y, 2.f, kRowH}, diff_del_color(th).with_alpha(0.75f));
                            }
                            if (sr.kind == SplitRow::Kind::Added || sr.kind == SplitRow::Kind::Changed) {
                                r.push_quad(right_rc, th.diff_added_bg);
                                r.push_quad({right_rc.x, row.y, 2.f, kRowH}, diff_add_color(th).with_alpha(0.75f));
                            }
                            r.push_quad({right_rc.x, row.y, 1.f, kRowH}, th.surface_divider);
                            impl.code_row(r, row, card.path, static_cast<int>(row_i));
                            if (sr.old_line > 0) {
                                r.push_text(std::to_string(sr.old_line), {left_rc.x + 4.f, row.y + 3.f},
                                            metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Mono);
                            }
                            const Color lfg = (sr.kind == SplitRow::Kind::Removed || sr.kind == SplitRow::Kind::Changed)
                                                  ? diff_del_color(th) : th.text_secondary;
                            r.push_clipped_text(sr.left, {left_rc.x + 34.f, row.y, half_w - 38.f, kRowH},
                                                metrics::TEXT_UI_XS, line_syntax_fg(sr.left, lfg, th),
                                                FontStyle::Mono, true);
                            if (sr.new_line > 0) {
                                r.push_text(std::to_string(sr.new_line), {right_rc.x + 4.f, row.y + 3.f},
                                            metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Mono);
                            }
                            const Color rfg = (sr.kind == SplitRow::Kind::Added || sr.kind == SplitRow::Kind::Changed)
                                                  ? diff_add_color(th) : th.text_secondary;
                            r.push_clipped_text(sr.right, {right_rc.x + 34.f, row.y, half_w - 38.f, kRowH},
                                                metrics::TEXT_UI_XS, line_syntax_fg(sr.right, rfg, th),
                                                FontStyle::Mono, true);
                        }
                    }
                    content_y += kRowH;
                }
            } else {
                for (size_t row_i = 0; row_i < card.lines.size(); ++row_i) {
                    const DiffLine& dl = card.lines[row_i];
                    if (!impl.find_query.empty() && dl.kind != DiffLine::Kind::Gap &&
                        !contains_ci(dl.text, impl.find_query)) {
                        continue;
                    }
                    const Rect row{cx, draw_base + content_y, cw, kRowH};
                    if (impl.has_selection && card.path == impl.sel_path &&
                        static_cast<int>(row_i) == std::max(impl.sel_anchor, impl.sel_cursor))
                        selection_bottom = row.bottom();
                    if (dl.kind == DiffLine::Kind::Hunk) impl.hunk_y_positions.push_back(content_y);
                    if (dl.kind == DiffLine::Kind::Added) minimap_marks.emplace_back(content_y, diff_add_color(th));
                    else if (dl.kind == DiffLine::Kind::Removed) minimap_marks.emplace_back(content_y, diff_del_color(th));
                    if (row.bottom() >= body.y && row.y <= body.bottom()) {
                        if (dl.kind == DiffLine::Kind::Gap) {
                            const std::string gl = std::to_string(dl.gap_count) +
                                                   tr(st, " unmodified lines — click to expand",
                                                      " 行の変更なし — クリックで展開");
                            r.push_clipped_text(gl, row.inset(12.f, 0.f), metrics::TEXT_UI_2XS,
                                                th.text_tertiary, FontStyle::Ui, true);
                            impl.hit_gaps.push_back({row, card.path, dl.gap_start, dl.gap_count});
                        } else if (dl.kind == DiffLine::Kind::Hunk || dl.kind == DiffLine::Kind::Meta) {
                            r.push_clipped_text(dl.text, row.inset(8.f, 0.f), metrics::TEXT_UI_2XS,
                                                th.text_tertiary, FontStyle::Mono, true);
                        } else {
                            Color bg;
                            Color fg = th.text_secondary;
                            const char* sign = " ";
                            if (dl.kind == DiffLine::Kind::Added) {
                                bg = th.diff_added_bg; fg = diff_add_color(th); sign = "+";
                            } else if (dl.kind == DiffLine::Kind::Removed) {
                                bg = th.diff_deleted_bg; fg = diff_del_color(th); sign = "-";
                            }
                            if (bg.a > 0.f) {
                                r.push_quad(row, bg);
                                r.push_quad({row.x, row.y, 2.f, kRowH},
                                            (dl.kind == DiffLine::Kind::Added ? diff_add_color(th) : diff_del_color(th))
                                                .with_alpha(0.75f));
                            }
                            impl.code_row(r, row, card.path, static_cast<int>(row_i));
                            if (dl.old_lineno > 0) {
                                r.push_text(std::to_string(dl.old_lineno), {row.x + 4.f, row.y + 3.f},
                                            metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Mono);
                            }
                            if (dl.new_lineno > 0) {
                                r.push_text(std::to_string(dl.new_lineno), {row.x + 34.f, row.y + 3.f},
                                            metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Mono);
                            }
                            r.push_text(sign, {row.x + 64.f, row.y + 3.f}, metrics::TEXT_UI_XS,
                                        fg, FontStyle::Mono);
                            r.push_clipped_text(dl.text, {row.x + 76.f, row.y, std::max(16.f, cw - 80.f), kRowH},
                                                metrics::TEXT_UI_XS, line_syntax_fg(dl.text, fg, th),
                                                FontStyle::Mono, true);
                        }
                    }
                    content_y += kRowH;
                }
            }
        }
        content_y += 10.f;
    }

    impl.max_scroll_y = std::max(0.f, content_y - body.h);
    impl.scroll_y = std::clamp(impl.scroll_y, 0.f, impl.max_scroll_y);
    if (selection_bottom && !impl.selecting) impl.draw_selection_bar(r, body, *selection_bottom);
    r.pop_clip();

    // Right-edge 8px minimap
    if (content_y > 0.f) {
        for (const auto& [my, col] : minimap_marks) {
            const float py = minimap.y + (my / content_y) * minimap.h;
            r.push_quad({minimap.x + 1.f, py, minimap.w - 2.f, 2.f}, col.with_alpha(0.85f));
        }
        const float thumb_h = std::max(16.f, (body.h / content_y) * minimap.h);
        const float thumb_y = minimap.y + (impl.scroll_y / content_y) * minimap.h;
        r.push_quad({minimap.x, thumb_y, minimap.w, thumb_h}, th.foreground.with_alpha(0.14f));
    }

    // Popovers (drawn last inside DiffViewer bounds)
    if (impl.jumper_open) {
        const float pw = std::min(320.f, bounds.w - 16.f);
        const float ph = std::min(260.f, 10.f + static_cast<float>(impl.cards.size()) * 24.f);
        impl.hit_jumper_card = {impl.hit_summary.x, impl.hit_summary.bottom() + 4.f, pw, ph};
        r.push_popover(impl.hit_jumper_card, 8.f, 14.f);
        float py = impl.hit_jumper_card.y + 5.f;
        for (const auto& c : impl.cards) {
            if (py + 24.f > impl.hit_jumper_card.bottom()) break;
            const Rect jr{impl.hit_jumper_card.x + 4.f, py, pw - 8.f, 24.f};
            if (jr.contains(impl.mouse)) r.push_quad(jr, th.list_hover, 4.f);
            r.push_clipped_text(shell::ellipsize(r, c.path, pw - 64.f, metrics::TEXT_UI_XS, FontStyle::Ui),
                                {jr.x + 8.f, jr.y, pw - 64.f, jr.h}, metrics::TEXT_UI_XS,
                                th.foreground, FontStyle::Ui, true);
            impl.hit_jumper_rows.emplace_back(jr, c.path);
            py += 24.f;
        }
    }
    if (impl.scope_open && !impl.hit_scope.empty()) {
        const float pw = 148.f;
        const float ph = 10.f + 3.f * 26.f;
        impl.hit_scope_card = {std::max(bounds.x + 4.f, impl.hit_scope.right() - pw),
                               impl.hit_scope.bottom() + 4.f, pw, ph};
        r.push_popover(impl.hit_scope_card, 8.f, 14.f);
        const DiffScope scopes[] = {DiffScope::Uncommitted, DiffScope::Staged, DiffScope::LastCommit};
        float py = impl.hit_scope_card.y + 5.f;
        for (DiffScope sc : scopes) {
            const Rect sr{impl.hit_scope_card.x + 4.f, py, pw - 8.f, 26.f};
            if (sc == impl.scope) r.push_quad(sr, th.list_active, 5.f);
            else if (sr.contains(impl.mouse)) r.push_quad(sr, th.list_hover, 5.f);
            r.push_clipped_text(scope_label(st, sc), sr.inset(8.f, 0.f), metrics::TEXT_UI_XS,
                                th.foreground, FontStyle::Ui, true);
            impl.hit_scope_rows.emplace_back(sr, sc);
            py += 26.f;
        }
    }
}

bool DiffViewer::handle_event(const InputEvent& ev, Rect bounds) {
    if (bounds.empty()) return false;
    auto& impl = *impl_;

    if (ev.type == InputEvent::Type::MouseMove) {
        impl.mouse = ev.pos;
        if (!impl.selecting) return false;
        // Dragging past an edge scrolls; the nearest row of the same file wins.
        if (ev.pos.y < bounds.y + kToolbarH) impl.scroll_y = std::max(0.f, impl.scroll_y - kRowH);
        else if (ev.pos.y > bounds.bottom())
            impl.scroll_y = std::min(impl.max_scroll_y, impl.scroll_y + kRowH);
        float best = 1e9f;
        for (const auto& hit : impl.hit_rows) {
            if (hit.path != impl.sel_path) continue;
            const float d = std::fabs(hit.rc.y + kRowH * 0.5f - ev.pos.y);
            if (d < best) {
                best = d;
                impl.sel_cursor = hit.row;
            }
        }
        return true;
    }
    if (ev.type == InputEvent::Type::MouseUp && ev.button == 0 && impl.selecting) {
        impl.selecting = false;
        return true;
    }
    if (ev.type == InputEvent::Type::Scroll) {
        impl.scroll_y = std::clamp(impl.scroll_y - ev.delta.y, 0.f, impl.max_scroll_y);
        return true;
    }
    if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
        if (impl.jumper_open) {
            for (const auto& [rc, path] : impl.hit_jumper_rows) {
                if (rc.contains(ev.pos)) {
                    select_file(path);
                    impl.jumper_open = false;
                    return true;
                }
            }
            if (!impl.hit_jumper_card.contains(ev.pos)) impl.jumper_open = false;
            return true;
        }
        if (impl.scope_open) {
            for (const auto& [rc, sc] : impl.hit_scope_rows) {
                if (rc.contains(ev.pos)) {
                    set_scope(sc);
                    impl.scope_open = false;
                    return true;
                }
            }
            if (!impl.hit_scope_card.contains(ev.pos)) impl.scope_open = false;
            return true;
        }
        impl.focused = true;
        impl.find_focused = impl.find_open && impl.hit_find_input.contains(ev.pos);
        if (impl.find_focused) return true;
        if (impl.hit_summary.contains(ev.pos)) {
            impl.jumper_open = !impl.jumper_open;
            impl.scope_open = false;
            return true;
        }
        if (impl.hit_commit.contains(ev.pos)) {
            impl.state.open_right_tab(RightTab::SourceControl);
            return true;
        }
        if (impl.hit_scope.contains(ev.pos)) {
            impl.scope_open = !impl.scope_open;
            impl.jumper_open = false;
            return true;
        }
        if (impl.hit_find_toggle.contains(ev.pos)) {
            impl.find_open = !impl.find_open;
            impl.find_focused = impl.find_open;
            return true;
        }
        if (impl.hit_mode_toggle.contains(ev.pos)) {
            impl.split_mode = !impl.split_mode;
            if (!impl.split_mode) impl.clear_all_split_rows();
            return true;
        }
        if (impl.hit_wide.contains(ev.pos)) {
            impl.state.review_wide = !impl.state.review_wide;
            return true;
        }
        if (impl.hit_refresh.contains(ev.pos)) {
            impl.do_refresh();
            return true;
        }
        if (impl.hit_load_all.contains(ev.pos)) {
            set_load_all(true);
            return true;
        }
        if (impl.hit_prev_hunk.contains(ev.pos)) {
            for (auto it = impl.hunk_y_positions.rbegin(); it != impl.hunk_y_positions.rend(); ++it) {
                if (*it < impl.scroll_y - 4.f) {
                    impl.scroll_y = std::max(0.f, *it - 8.f);
                    break;
                }
            }
            return true;
        }
        if (impl.hit_next_hunk.contains(ev.pos)) {
            for (float hy : impl.hunk_y_positions) {
                if (hy > impl.scroll_y + 12.f) {
                    impl.scroll_y = std::min(impl.max_scroll_y, hy - 8.f);
                    break;
                }
            }
            return true;
        }
        if (impl.hit_request.contains(ev.pos)) {
            impl.request_fix();
            return true;
        }
        if (impl.hit_copy.contains(ev.pos)) {
            impl.copy_selection();
            return true;
        }
        if (impl.hit_edit.contains(ev.pos)) {
            const auto p = impl.picked();
            impl.open_in_editor(impl.sel_path, p.old_side ? 0 : p.first);
            return true;
        }
        for (const auto& [rc, path] : impl.hit_open_files) {
            if (rc.contains(ev.pos)) {
                impl.open_in_editor(path, 0);
                return true;
            }
        }
        for (const auto& hit : impl.hit_rows) {
            if (!hit.rc.contains(ev.pos)) continue;
            const bool same = impl.has_selection && impl.sel_path == hit.path;
            if (same && !ev.mods.shift && impl.sel_anchor == hit.row && impl.sel_cursor == hit.row) {
                impl.clear_selection();  // clicking the one selected line again lets go
                return true;
            }
            if (!(same && ev.mods.shift)) impl.sel_anchor = hit.row;
            impl.sel_cursor = hit.row;
            impl.sel_path = hit.path;
            impl.has_selection = true;
            impl.selecting = true;
            return true;
        }
        for (const auto& gh : impl.hit_gaps) {
            if (gh.rc.contains(ev.pos)) {
                impl.expand_gap_in_card(gh.path, gh.start, gh.count);
                return true;
            }
        }
        for (const auto& [rc, path] : impl.hit_card_headers) {
            if (rc.contains(ev.pos)) {
                if (auto* c = impl.find_card(path)) c->collapsed = !c->collapsed;
                return true;
            }
        }
        return true;
    }
    if (ev.type == InputEvent::Type::KeyDown && impl.find_focused) {
        if (!impl.find_marked.empty()) {
            if (ev.key == KeyCode::Escape) impl.find_marked.clear();
            return true;
        }
        if (ev.key == KeyCode::Backspace && !impl.find_query.empty()) {
            size_t sz = impl.find_query.size() - 1;
            while (sz > 0 && (static_cast<unsigned char>(impl.find_query[sz]) & 0xC0) == 0x80) --sz;
            impl.find_query.resize(sz);
            return true;
        }
        if (ev.key == KeyCode::Escape) {
            impl.find_focused = false;
            impl.find_open = false;
            impl.find_query.clear();
            impl.find_marked.clear();
            return true;
        }
        if (ev.key == KeyCode::Enter) {
            impl.find_focused = false;
            impl.find_marked.clear();
            return true;
        }
    }
    if (ev.type == InputEvent::Type::KeyDown && impl.focused) {
        if (ev.key == KeyCode::Escape) {
            if (impl.has_selection) impl.clear_selection();
            else if (impl.state.review_wide) impl.state.review_wide = false;
            else return false;
            return true;
        }
        if (impl.has_selection && ev.key == KeyCode::Enter && !ev.mods.cmd && !ev.mods.ctrl) {
            impl.request_fix();
            return true;
        }
        if (impl.has_selection && ev.mods.cmd && ev.key == KeyCode::Char && ev.codepoint == 'c') {
            impl.copy_selection();
            return true;
        }
    }
    if (ev.type == InputEvent::Type::ImeMarkedText && impl.find_focused) {
        impl.find_marked = ev.text;
        return true;
    }
    if (ev.type == InputEvent::Type::ImeUnmark && impl.find_focused) {
        impl.find_query += impl.find_marked;
        impl.find_marked.clear();
        return true;
    }
    if (ev.type == InputEvent::Type::TextInput && impl.find_focused) {
        impl.find_marked.clear();
        impl.find_query += ev.text;
        return true;
    }
    return false;
}

}  // namespace greencode::ui::inspector
