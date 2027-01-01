#pragma once

// Internal declarations shared across inspector widgets (PTY, VT100, terminal view,
// file explorer, diff viewer, file preview). Keep this header cleanly includable:
// it must not depend on any other src/ui tree so tests can include it directly.

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/ui/engine.hpp"

namespace greencode::ui {
class AppState;
}

namespace greencode::ui::inspector {

// Tree-row indent clamped so the disclosure chevron, file icon and label
// always stay inside a row of width `row_w`. Without the clamp, deep rows
// push the chevron towards the panel's right edge while the label rect
// shrinks to zero/negative width and disappears — leaving a column of stray
// ">" glyphs detached from any row content. Kept here so tests can include
// this header and verify the geometry directly.
inline float clamp_tree_indent(int depth, float row_w, float indent_width, float icon_size) {
    const float max_indent = std::max(0.f, row_w - 8.f - 14.f - icon_size - 6.f - 60.f - 4.f);
    return std::min(static_cast<float>(depth) * indent_width, max_indent);
}

// ---------------------------------------------------------------------------
// PtySession: POSIX pseudo-terminal running the user's shell.
// ---------------------------------------------------------------------------

class PtySession {
public:
    PtySession();
    ~PtySession();

    PtySession(const PtySession&) = delete;
    PtySession& operator=(const PtySession&) = delete;

    // Spawns $SHELL (default /bin/zsh) in `cwd` with TERM=xterm-256color.
    bool spawn(const std::filesystem::path& cwd, int cols, int rows);
    void close();

    bool is_open() const noexcept { return master_fd_ >= 0; }
    bool child_exited() const noexcept;

    // Non-blocking read of available bytes. Returns bytes read (0 = nothing).
    size_t read_available(char* buf, size_t cap);
    // Queue bytes to the child stdin.
    bool write_bytes(const char* data, size_t len);
    bool write_string(std::string_view s) { return write_bytes(s.data(), s.size()); }

    void resize(int cols, int rows);

    int cols() const noexcept { return cols_; }
    int rows() const noexcept { return rows_; }

private:
    int master_fd_ = -1;
    pid_t child_pid_ = -1;
    int cols_ = 80;
    int rows_ = 24;
};

// ---------------------------------------------------------------------------
// Vt100Screen: VT100/ANSI screen buffer + parser with bounded scrollback.
// ---------------------------------------------------------------------------

struct Vt100Cell {
    char32_t ch = U' ';
    uint8_t fg_mode = 0;  // 0=default, 1=indexed16, 2=indexed256, 3=rgb
    uint8_t bg_mode = 0;
    uint8_t fg_idx = 7;
    uint8_t bg_idx = 0;
    uint32_t fg_rgb = 0;
    uint32_t bg_rgb = 0;
    bool bold = false;
    bool dim = false;
    bool italic = false;
    bool underline = false;
    bool reverse = false;

    bool operator==(const Vt100Cell& o) const noexcept {
        return ch == o.ch && fg_mode == o.fg_mode && bg_mode == o.bg_mode &&
               fg_idx == o.fg_idx && bg_idx == o.bg_idx && fg_rgb == o.fg_rgb &&
               bg_rgb == o.bg_rgb && bold == o.bold && dim == o.dim &&
               italic == o.italic && underline == o.underline && reverse == o.reverse;
    }
    bool operator!=(const Vt100Cell& o) const noexcept { return !(*this == o); }

    // Resolve foreground to 0xRRGGBB. default_fg used when fg_mode == 0.
    uint32_t resolved_fg(uint32_t default_fg) const noexcept;
    uint32_t resolved_bg(uint32_t default_bg) const noexcept;
};

// Resolve an ANSI-256 palette index to 0xRRGGBB.
uint32_t vt100_ansi256_color(int idx) noexcept;

class Vt100Screen {
public:
    static constexpr size_t kMaxScrollback = 2000;

    Vt100Screen(int cols, int rows);

    void resize(int cols, int rows);
    void feed(const char* data, size_t len);
    void feed_string(std::string_view s) { feed(s.data(), s.size()); }

    int cols() const noexcept { return cols_; }
    int rows() const noexcept { return rows_; }
    int cursor_x() const noexcept { return cursor_x_; }
    int cursor_y() const noexcept { return cursor_y_; }
    bool cursor_visible() const noexcept { return cursor_visible_; }
    bool bracketed_paste() const noexcept { return bracketed_paste_; }
    size_t scrollback_size() const noexcept { return scrollback_.size(); }
    const std::string& title() const noexcept { return title_; }
    bool dirty() const noexcept { return dirty_; }
    void clear_dirty() noexcept { dirty_ = false; }

    // Access a cell on the visible screen (0,0 = top-left).
    const Vt100Cell& cell(int x, int y) const noexcept;
    // Access a scrollback line (0 = oldest retained).
    const std::vector<Vt100Cell>& scrollback_line(size_t idx) const noexcept;

    void clear();
    void reset();

private:
    enum class ParseState : uint8_t {
        Ground,
        Escape,
        Csi,
        Osc,
        OscEscape,
        Charset,
    };

    void put_char(char32_t cp);
    void linefeed();
    void reverse_linefeed();
    void scroll_region(int top, int n);  // shift [top, margin_bottom_] up n (down if n < 0)
    void carriage_return();
    void backspace();
    void tab();
    void ensure_cursor_visible();
    void push_scrollback_line();
    void clear_line(int y, int mode);
    void clear_display(int mode);
    void set_cursor(int x, int y);
    void move_cursor(int dx, int dy);
    void handle_csi(const std::vector<int>& params, char final,
                    const std::vector<int>& intermediates, bool private_marker);
    void handle_sgr(const std::vector<int>& params);
    void handle_osc(std::string_view payload);
    void set_alt_screen(bool enabled);
    void erase_chars(int n);
    void delete_chars(int n);
    void insert_chars(int n);
    void insert_lines(int n);
    void delete_lines(int n);

    Vt100Cell& at(int x, int y) noexcept;
    const Vt100Cell& at(int x, int y) const noexcept;
    void mark_dirty() noexcept { dirty_ = true; }

    int cols_ = 80;
    int rows_ = 24;
    int cursor_x_ = 0;
    int cursor_y_ = 0;
    int saved_x_ = 0;
    int saved_y_ = 0;
    bool cursor_visible_ = true;
    bool dirty_ = true;
    bool alt_screen_ = false;
    bool bracketed_paste_ = false;
    bool wrap_pending_ = false;  // last column written; the next character wraps
    int margin_top_ = 0;         // scroll region (DECSTBM), inclusive rows
    int margin_bottom_ = 23;

    Vt100Cell pen_;
    Vt100Cell saved_pen_;

    std::vector<Vt100Cell> screen_;
    std::vector<Vt100Cell> alt_screen_buf_;
    std::deque<std::vector<Vt100Cell>> scrollback_;
    std::string title_;

    ParseState state_ = ParseState::Ground;
    std::vector<int> csi_params_;
    std::vector<int> csi_intermediates_;
    bool csi_private_ = false;
    std::string osc_buf_;
    uint8_t utf8_remaining_ = 0;
    char32_t utf8_codepoint_ = 0;
};

// ---------------------------------------------------------------------------
// TerminalView: renders a Vt100Screen + forwards input to a PtySession.
// ---------------------------------------------------------------------------

class TerminalView {
public:
    TerminalView();
    ~TerminalView();

    void set_cwd(const std::filesystem::path& cwd);
    void restart();
    void clear_screen();
    size_t tab_count() const;
    size_t active_tab_index() const;
    void new_tab();
    void close_tab(size_t idx);
    void select_tab(size_t idx);
    void set_send_to_chat_callback(std::function<void(const std::string&)> cb);

    void render(IRenderer& r, Rect bounds);
    // `window` supplies the clipboard for Cmd+C / Cmd+V.
    bool handle_event(const InputEvent& ev, Rect bounds, PlatformWindow* window = nullptr);
    // Text under the mouse selection ("" when nothing is selected).
    std::string selected_text() const;
    // Poll PTY for new output; returns true if screen changed.
    bool poll();

    bool focused() const noexcept;
    void set_focused(bool f) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// FileExplorer: lazy directory tree pane.
// ---------------------------------------------------------------------------

class FileExplorer {
public:
    explicit FileExplorer(greencode::ui::AppState& state);
    ~FileExplorer();

    void set_cwd(const std::filesystem::path& cwd);
    void refresh();

    void render(IRenderer& r, Rect bounds);
    bool handle_event(const InputEvent& ev, Rect bounds);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// DiffViewer: Synara-style Review workbench (side-by-side / unified diff).
// ---------------------------------------------------------------------------

enum class DiffScope : uint8_t { Uncommitted, Staged, LastCommit };

struct DiffLine {
    enum class Kind : uint8_t { Context, Added, Removed, Hunk, Header, Meta, Gap };
    Kind kind = Kind::Context;
    std::string text;
    int old_lineno = 0;
    int new_lineno = 0;
    int gap_start = 0;  // 1-based new line number where gap starts
    int gap_count = 0;  // number of omitted unmodified lines
};

struct SplitRow {
    enum class Kind : uint8_t { Context, Added, Removed, Changed, Hunk, Meta, Gap };
    Kind kind = Kind::Context;
    int old_line = 0;
    int new_line = 0;
    std::string left;
    std::string right;
    int gap_start = 0;
    int gap_count = 0;
};

std::vector<DiffLine> parse_unified_diff_lines(const std::string& diff_text);
std::vector<SplitRow> build_split_rows(const std::vector<DiffLine>& lines);

class DiffViewer {
public:
    explicit DiffViewer(greencode::ui::AppState& state);
    ~DiffViewer();

    void set_cwd(const std::filesystem::path& cwd);
    void refresh();
    void release_cached_data();
    bool has_selection() const;
    void select_file(std::string_view rel_path);
    void set_split_mode(bool split);
    bool split_mode() const;
    void set_scope(DiffScope scope);
    DiffScope scope() const;
    void set_load_all(bool load_all);
    bool is_partial() const;
    size_t hunk_count() const;
    void expand_gap(std::string_view rel_path, int gap_start, int gap_count);
    const std::vector<SplitRow>& split_rows_for_selected() const;
    const std::vector<DiffLine>& diff_lines_for_selected() const;

    void render(IRenderer& r, Rect bounds);
    bool handle_event(const InputEvent& ev, Rect bounds);

    // Text selection keeps capturing drag/key events outside the pane.
    bool capture_input() const;
    void unfocus();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// SourceControl: dedicated git workbench (stage/unstage/commit/sync/worktree).
// ---------------------------------------------------------------------------

class SourceControl {
public:
    explicit SourceControl(greencode::ui::AppState& state);
    ~SourceControl();

    void set_cwd(const std::filesystem::path& cwd);
    void refresh();
    bool poll();  // picks up finished git work; true when something changed
    void set_open_diff_callback(std::function<void(const std::string&)> cb);

    size_t staged_count() const;
    size_t unstaged_count() const;
    bool stage_file(std::string_view rel_path);
    bool unstage_file(std::string_view rel_path);
    bool commit(std::string_view message);

    void render(IRenderer& r, Rect bounds);
    bool handle_event(const InputEvent& ev, Rect bounds);
    bool capture_input() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// FilePreview: source viewer with line numbers and plain-text editing.
// ---------------------------------------------------------------------------

// Files the dock shows with a native image/video view instead of as text.
enum class MediaKind { None, Image, Video };
inline MediaKind media_kind(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static const char* kImage[] = {".png", ".jpg", ".jpeg", ".gif", ".webp", ".heic",
                                   ".bmp", ".tif", ".tiff", ".ico"};
    static const char* kVideo[] = {".mp4", ".mov", ".m4v",
                                   ".mp3", ".m4a", ".wav", ".aac", ".flac"};
    for (const char* e : kImage) if (ext == e) return MediaKind::Image;
    for (const char* e : kVideo) if (ext == e) return MediaKind::Video;
    return MediaKind::None;
}

class FilePreview {
public:
    explicit FilePreview(greencode::ui::AppState& state);
    ~FilePreview();

    void open_file(const std::filesystem::path& path);
    void set_cwd(const std::filesystem::path& cwd);
    MediaKind media() const;
    const std::filesystem::path& file() const;
    void show_line(int line_1based);
    std::string text() const;
    bool dirty() const;
    // Writes the edits. When the file changed on disk since it was read this
    // writes nothing and shows a choice instead, unless `overwrite` is set.
    bool save(bool overwrite = false);

    void render(IRenderer& r, Rect bounds);
    bool handle_event(const InputEvent& ev, Rect bounds);

    // Text selection keeps capturing drag/key events outside the pane.
    bool capture_input() const;
    void unfocus();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace greencode::ui::inspector
