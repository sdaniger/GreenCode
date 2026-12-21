#include "internal.hpp"

#include <algorithm>
#include <cmath>

#include "greencode/ui/app.hpp"

namespace greencode::ui::inspector {

namespace {

constexpr float kFontSize = 12.f;
constexpr float kCellPadX = 0.f;
constexpr float kTermPadTop = 8.f;
constexpr float kTermPadX = 8.f;
constexpr float kScrollbarWidth = 6.f;

// Convert a char32_t to a UTF-8 string for push_text.
std::string cell_to_utf8(char32_t cp) {
    std::string out;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return out;
}

// Map a KeyCode + modifiers to the ANSI escape sequence the shell expects.
std::string key_to_escape(KeyCode key, const Modifiers& mods) {
    bool ctrl = mods.ctrl || mods.cmd;
    switch (key) {
        case KeyCode::Enter: return "\r";
        case KeyCode::Tab: return "\t";
        case KeyCode::Backspace: return "\x7f";
        case KeyCode::Delete: return "\x1b[3~";
        case KeyCode::Escape: return "\x1b";
        case KeyCode::Left: return ctrl ? "\x1b[1;5D" : "\x1b[D";
        case KeyCode::Right: return ctrl ? "\x1b[1;5C" : "\x1b[C";
        case KeyCode::Up: return ctrl ? "\x1b[1;5A" : "\x1b[A";
        case KeyCode::Down: return ctrl ? "\x1b[1;5B" : "\x1b[B";
        case KeyCode::Home: return "\x1b[H";
        case KeyCode::End: return "\x1b[F";
        case KeyCode::PageUp: return "\x1b[5~";
        case KeyCode::PageDown: return "\x1b[6~";
        default: return "";
    }
}

}  // namespace

struct TerminalView::Impl {
    PtySession pty;
    std::unique_ptr<Vt100Screen> screen;
    std::filesystem::path cwd;
    bool focused = false;
    bool spawned = false;
    float scroll_offset = 0.f;  // lines scrolled up from bottom (0 = live tail)
    float char_w = 7.2f;
    float char_h = 16.f;
    int last_cols = 0;
    int last_rows = 0;
    Rect last_bounds{};

    explicit Impl() {
        screen = std::make_unique<Vt100Screen>(80, 24);
    }

    void ensure_spawned() {
        if (spawned && pty.is_open() && !pty.child_exited()) return;
        int cols = last_cols > 0 ? last_cols : 80;
        int rows = last_rows > 0 ? last_rows : 24;
        if (pty.spawn(cwd, cols, rows)) {
            screen->resize(cols, rows);
            screen->reset();
            spawned = true;
            scroll_offset = 0.f;
        }
    }

    // Mouse selection between two cells (absolute line = scrollback + screen row).
    // shortcut: lines are counted from the oldest kept one, so a selection drifts
    // once 2000 lines are exceeded while it is held.
    struct CellPos {
        int line = 0;
        int x = 0;
        auto operator<=>(const CellPos&) const = default;
    };
    CellPos sel_from, sel_to;
    bool selecting = false;
    bool has_selection = false;

    const Vt100Cell& cell_at(int x, int line) const {
        static const Vt100Cell blank{};
        const int history = static_cast<int>(screen->scrollback_size());
        if (line >= history) return screen->cell(x, line - history);
        const auto& cells = screen->scrollback_line(static_cast<size_t>(line));
        return x < static_cast<int>(cells.size()) ? cells[static_cast<size_t>(x)] : blank;
    }

    bool selected(int x, int line) const {
        const CellPos p{line, x};
        return has_selection && p >= std::min(sel_from, sel_to) && p <= std::max(sel_from, sel_to);
    }

    CellPos cell_under(Point p, Rect inner) const {
        const int history = static_cast<int>(screen->scrollback_size());
        const int scroll = std::clamp(static_cast<int>(scroll_offset), 0, history);
        const int row = static_cast<int>((std::clamp(p.y, inner.y, inner.bottom()) - inner.y) / char_h);
        const int col = static_cast<int>((std::clamp(p.x, inner.x, inner.right()) - inner.x) / char_w);
        return {history - scroll + std::clamp(row, 0, screen->rows() - 1), std::clamp(col, 0, screen->cols() - 1)};
    }

    void compute_cell_size(IRenderer& r) {
        Size m = r.measure_text("M", kFontSize, FontStyle::Mono);
        if (m.w > 0.f) char_w = m.w;
        float lh = r.line_height(kFontSize, FontStyle::Mono);
        if (lh > 0.f) char_h = lh;
    }

    void update_pty_size(Rect terminal_area) {
        if (char_w <= 0.f || char_h <= 0.f) return;
        int cols = static_cast<int>((terminal_area.w - kScrollbarWidth) / char_w);
        int rows = static_cast<int>(terminal_area.h / char_h);
        cols = std::max(2, cols);
        rows = std::max(1, rows);
        if (cols != last_cols || rows != last_rows) {
            last_cols = cols;
            last_rows = rows;
            screen->resize(cols, rows);
            if (pty.is_open()) {
                pty.resize(cols, rows);
            }
        }
    }
};

TerminalView::TerminalView() : impl_(std::make_unique<Impl>()) {}
TerminalView::~TerminalView() = default;

bool TerminalView::focused() const noexcept {
    return impl_->focused;
}

void TerminalView::set_focused(bool f) noexcept {
    impl_->focused = f;
}

void TerminalView::set_cwd(const std::filesystem::path& cwd) {
    if (impl_->cwd == cwd) return;
    impl_->cwd = cwd;
    impl_->spawned = false;
    impl_->pty.close();
}

void TerminalView::restart() {
    impl_->pty.close();
    impl_->spawned = false;
    impl_->scroll_offset = 0.f;
    impl_->screen->reset();
    impl_->ensure_spawned();
}

void TerminalView::clear_screen() {
    impl_->screen->clear();
    // Send SIGINT + clear command to shell.
    impl_->pty.write_string("\x0c");  // Ctrl+L
}

bool TerminalView::poll() {
    impl_->ensure_spawned();
    if (!impl_->pty.is_open()) return false;

    char buf[8192];
    size_t total = 0;
    while (true) {
        size_t n = impl_->pty.read_available(buf, sizeof(buf));
        if (n == 0) break;
        impl_->screen->feed(buf, n);
        total += n;
        if (total > 65536) break;  // prevent infinite loop on massive output
    }
    if (total > 0) {
        // Snap to tail if we were at the bottom.
        if (impl_->scroll_offset <= 0.f) impl_->scroll_offset = 0.f;
        return true;
    }
    // Check if child exited.
    if (impl_->pty.child_exited()) {
        impl_->spawned = false;
        return true;
    }
    return false;
}

void TerminalView::render(IRenderer& r, Rect bounds) {
    if (bounds.empty()) return;
    auto& th = r.theme();
    impl_->last_bounds = bounds;
    impl_->compute_cell_size(r);

    // No internal toolbar — the unified 40px sub-header with Refresh
    // (restart) and Open buttons is rendered by InspectorDock above.
    // Terminal viewport fills the entire pane using code_block_bg.
    Rect term_area = bounds;
    term_area.y += 4.f;  // Small top padding below sub-header hairline.
    term_area.h -= 4.f;
    if (term_area.empty()) return;

    r.push_quad(term_area, th.code_block_bg, metrics::RADIUS_SM);
    r.push_clip(term_area);

    term_area = {term_area.x + kTermPadX, term_area.y + kTermPadTop,
                 std::max(0.f, term_area.w - 2.f * kTermPadX),
                 std::max(0.f, term_area.h - kTermPadTop)};
    impl_->update_pty_size(term_area);
    impl_->ensure_spawned();

    int cols = impl_->screen->cols();
    int rows = impl_->screen->rows();
    size_t scrollback = impl_->screen->scrollback_size();

    // Calculate visible line range including scrollback.
    int total_lines = static_cast<int>(scrollback) + rows;
    int max_scroll = static_cast<int>(scrollback);
    int scroll_lines = static_cast<int>(impl_->scroll_offset);
    scroll_lines = std::clamp(scroll_lines, 0, max_scroll);

    uint32_t default_fg_rgb = (static_cast<uint32_t>(th.foreground.r * 255.f) << 16) |
                              (static_cast<uint32_t>(th.foreground.g * 255.f) << 8) |
                              static_cast<uint32_t>(th.foreground.b * 255.f);
    uint32_t default_bg_rgb = (static_cast<uint32_t>(th.code_block_bg.r * 255.f) << 16) |
                              (static_cast<uint32_t>(th.code_block_bg.g * 255.f) << 8) |
                              static_cast<uint32_t>(th.code_block_bg.b * 255.f);

    float start_y = term_area.y;
    const int first_visual_line = max_scroll - scroll_lines;  // scroll_lines 0 = live tail

    for (int vis_y = 0; vis_y < rows; ++vis_y) {
        int abs_line = first_visual_line + vis_y;
        float py = start_y + vis_y * impl_->char_h;
        if (py + impl_->char_h < term_area.y) continue;
        if (py > term_area.bottom()) break;

        if (abs_line >= total_lines) break;
        const int screen_y = abs_line - static_cast<int>(scrollback);
        // Batch contiguous cells with identical color & bold into one CoreText call.
        std::string run_text;
        run_text.reserve(static_cast<size_t>(cols));
        float run_start_x = 0.f;
        Color run_fg{};
        bool run_bold = false;
        auto flush_run = [&]() {
            if (!run_text.empty()) {
                r.push_text(run_text, {run_start_x + kCellPadX, py}, kFontSize, run_fg,
                            run_bold ? FontStyle::MonoBold : FontStyle::Mono);
                run_text.clear();
            }
        };
        for (int x = 0; x < cols; ++x) {
            const Vt100Cell& c = impl_->cell_at(x, abs_line);
            float px = term_area.x + x * impl_->char_w;

            uint32_t fg_rgb = c.resolved_fg(default_fg_rgb);
            uint32_t bg_rgb = c.resolved_bg(default_bg_rgb);
            if (c.reverse) std::swap(fg_rgb, bg_rgb);

            Color fg = Color::hex(fg_rgb);
            Color bg = Color::hex(bg_rgb);
            if (c.dim) {
                fg = fg.mul_alpha(0.6f);
            }
            if (c.bold) {
                fg = Color::mix(fg, Color::rgba(1, 1, 1, 1), 0.3f);
            }

            bool is_cursor = impl_->focused && impl_->screen->cursor_visible() &&
                             x == impl_->screen->cursor_x() &&
                             screen_y == impl_->screen->cursor_y() &&
                             scroll_lines == 0;

            if (impl_->selected(x, abs_line)) {
                r.push_quad({px, py, impl_->char_w, impl_->char_h}, th.accent.with_alpha(0.35f), 0.f);
            } else if (is_cursor) {
                r.push_quad({px, py, impl_->char_w, impl_->char_h},
                            th.foreground, 0.f);
                fg = th.code_block_bg;
            } else if (c.bg_mode != 0 || c.reverse) {
                r.push_quad({px, py, impl_->char_w, impl_->char_h}, bg, 0.f);
            }

            const bool is_space = (c.ch == U' ' || c.ch == 0);
            const bool is_ascii_printable = (c.ch >= 0x20 && c.ch < 0x7F);
            if (is_space) {
                if (!run_text.empty()) run_text.push_back(' ');
            } else if (is_ascii_printable) {
                const bool same_style = !run_text.empty() &&
                                        run_bold == c.bold &&
                                        run_fg.r == fg.r && run_fg.g == fg.g &&
                                        run_fg.b == fg.b && run_fg.a == fg.a;
                if (!same_style) {
                    flush_run();
                    run_start_x = px;
                    run_fg = fg;
                    run_bold = c.bold;
                }
                run_text.push_back(static_cast<char>(c.ch));
            } else {
                // Non-ASCII / wide glyph: flush run and draw at exact cell position
                flush_run();
                std::string utf8 = cell_to_utf8(c.ch);
                r.push_text(utf8, {px + kCellPadX, py}, kFontSize, fg,
                            c.bold ? FontStyle::MonoBold : FontStyle::Mono);
            }
            if (c.underline) {
                r.push_line({px, py + impl_->char_h - 1.f},
                            {px + impl_->char_w, py + impl_->char_h - 1.f},
                            1.f, fg);
            }
        }
        flush_run();
    }

    // Scrollbar.
    if (scrollback > 0) {
        float track_h = term_area.h;
        float total_content = static_cast<float>(total_lines);
        float visible_ratio = static_cast<float>(rows) / total_content;
        float bar_h = std::max(20.f, track_h * visible_ratio);
        float max_scroll_px = track_h - bar_h;
        float scroll_ratio = max_scroll > 0
            ? static_cast<float>(scroll_lines) / static_cast<float>(max_scroll)
            : 0.f;
        float bar_y = term_area.y + max_scroll_px * (1.f - scroll_ratio);
        Rect bar = {term_area.right() - kScrollbarWidth, bar_y,
                    kScrollbarWidth, bar_h};
        r.push_quad(bar, th.border_heavy, metrics::RADIUS_SM);
    }

    r.pop_clip();

    impl_->screen->clear_dirty();
}

std::string TerminalView::selected_text() const {
    std::string out;
    if (!impl_->has_selection) return out;
    const auto from = std::min(impl_->sel_from, impl_->sel_to);
    const auto to = std::max(impl_->sel_from, impl_->sel_to);
    for (int line = from.line; line <= to.line; ++line) {
        std::string row;
        const int last = line == to.line ? to.x : impl_->screen->cols() - 1;
        for (int x = line == from.line ? from.x : 0; x <= last; ++x) {
            const char32_t ch = impl_->cell_at(x, line).ch;
            if (ch != 0) row += cell_to_utf8(ch);  // 0 = right half of a wide character
        }
        row.erase(row.find_last_not_of(' ') + 1);
        if (line > from.line) out += '\n';
        out += row;
    }
    return out;
}

bool TerminalView::handle_event(const InputEvent& ev, Rect bounds, PlatformWindow* window) {
    if (bounds.empty()) return false;
    auto& impl = *impl_;

    Rect term_area = bounds;
    term_area.y += 4.f;
    term_area.h -= 4.f;
    if (term_area.empty()) return false;
    Rect inner_area = {term_area.x + kTermPadX, term_area.y + kTermPadTop,
                       std::max(0.f, term_area.w - 2.f * kTermPadX),
                       std::max(0.f, term_area.h - kTermPadTop)};

    switch (ev.type) {
        case InputEvent::Type::MouseDown: {
            if (term_area.contains(ev.pos) || inner_area.contains(ev.pos)) {
                impl.focused = true;
                impl.has_selection = false;
                if (ev.button == 0) {
                    impl.selecting = true;
                    impl.sel_from = impl.sel_to = impl.cell_under(ev.pos, inner_area);
                }
                return true;
            }
            impl.focused = false;
            return false;
        }

        case InputEvent::Type::MouseMove: {
            if (!impl.selecting) return false;
            const auto at = impl.cell_under(ev.pos, inner_area);
            if (at != impl.sel_to) impl.has_selection = true;
            impl.sel_to = at;
            return true;
        }

        case InputEvent::Type::MouseUp: {
            const bool was = impl.selecting;
            impl.selecting = false;
            return was;
        }

        case InputEvent::Type::Scroll: {
            if (!term_area.contains(ev.pos)) return false;
            float delta_lines = ev.delta.y / impl.char_h;
            impl.scroll_offset += delta_lines;
            size_t max_sb = impl.screen->scrollback_size();
            if (impl.scroll_offset < 0.f) impl.scroll_offset = 0.f;
            if (impl.scroll_offset > static_cast<float>(max_sb)) {
                impl.scroll_offset = static_cast<float>(max_sb);
            }
            return true;
        }

        case InputEvent::Type::KeyDown: {
            if (!impl.focused) return false;
            if (ev.mods.cmd && ev.key == KeyCode::Char && window) {
                if (ev.codepoint == 'c' && impl.has_selection) {
                    window->clipboard_set(selected_text());
                    return true;
                }
                if (ev.codepoint == 'v') {
                    // Pasted escape codes must not reach the shell as key presses.
                    std::string clip = window->clipboard_get();
                    std::erase_if(clip, [](char c) { return c == '\x1b'; });
                    std::replace(clip.begin(), clip.end(), '\n', '\r');
                    impl.scroll_offset = 0.f;
                    impl.pty.write_string(impl.screen->bracketed_paste() ? "\x1b[200~" + clip + "\x1b[201~" : clip);
                    return true;
                }
            }
            if (!ev.mods.cmd) impl.has_selection = false;
            // Snap to tail on any keypress.
            impl.scroll_offset = 0.f;
            std::string seq = key_to_escape(ev.key, ev.mods);
            if (!seq.empty()) {
                impl.pty.write_string(seq);
                return true;
            }
            if (ev.key == KeyCode::Space) {
                if (ev.mods.cmd) return false;
                if (ev.mods.ctrl) {
                    const char nul = '\0';
                    impl.pty.write_bytes(&nul, 1);
                    return true;
                }
                // Printable space arrives via TextInput.
                return true;
            }
            if (ev.key == KeyCode::Char) {
                if (ev.mods.cmd) return false;
                // Ctrl+letter -> control code.
                if (ev.mods.ctrl && ev.codepoint >= 'a' && ev.codepoint <= 'z') {
                    char ctrl = static_cast<char>(ev.codepoint - 'a' + 1);
                    impl.pty.write_bytes(&ctrl, 1);
                    return true;
                }
                // Printable input arrives via TextInput; consume the key so the
                // shell does not treat it as a shortcut while focused.
                if (ev.codepoint >= 0x20 && !ev.mods.ctrl) {
                    return true;
                }
            }
            return false;
        }

        case InputEvent::Type::TextInput: {
            if (!impl.focused) return false;
            impl.scroll_offset = 0.f;
            impl.pty.write_string(ev.text);
            return true;
        }

        default:
            return false;
    }
}

}  // namespace greencode::ui::inspector
