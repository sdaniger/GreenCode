#include "internal.hpp"

#include <algorithm>
#include <cmath>

#include "greencode/ui/app.hpp"

namespace greencode::ui::inspector {

namespace {

constexpr float kFontSize = 12.f;
constexpr float kCellPadX = 0.f;
constexpr float kToolbarHeight = 32.f;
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
        case KeyCode::Space: return " ";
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

    // Toolbar.
    Rect toolbar = {bounds.x, bounds.y, bounds.w, kToolbarHeight};
    r.push_quad(toolbar, th.content_bg);

    float bx = toolbar.x + 8.f;
    float by = toolbar.y + (kToolbarHeight - 20.f) * 0.5f;

    // Clear button.
    Rect clear_btn = {bx, by, 44.f, 20.f};
    r.push_quad(clear_btn, th.btn_secondary_bg, metrics::RADIUS_SM);
    r.push_clipped_text("Clear", clear_btn, metrics::TEXT_UI_XS,
                        th.text_secondary, FontStyle::Ui, true);
    bx += 50.f;

    // Restart button.
    Rect restart_btn = {bx, by, 88.f, 20.f};
    r.push_quad(restart_btn, th.btn_secondary_bg, metrics::RADIUS_SM);
    r.push_clipped_text("Restart shell", restart_btn, metrics::TEXT_UI_XS,
                        th.text_secondary, FontStyle::Ui, true);

    // Title (from OSC).
    if (!impl_->screen->title().empty()) {
        Rect title_rect = {bx + 96.f, by, bounds.w - (bx - bounds.x) - 100.f, 20.f};
        r.push_clipped_text(impl_->screen->title(), title_rect, metrics::TEXT_UI_XS,
                            th.text_tertiary, FontStyle::Ui, true);
    }

    // Terminal area.
    Rect term_area = {
        bounds.x,
        bounds.y + kToolbarHeight,
        bounds.w,
        bounds.h - kToolbarHeight
    };
    if (term_area.empty()) return;

    r.push_quad(term_area, th.editor_bg);
    r.push_clip(term_area);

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
    uint32_t default_bg_rgb = (static_cast<uint32_t>(th.editor_bg.r * 255.f) << 16) |
                              (static_cast<uint32_t>(th.editor_bg.g * 255.f) << 8) |
                              static_cast<uint32_t>(th.editor_bg.b * 255.f);

    float start_y = term_area.y;
    int first_visual_line = scroll_lines;  // 0 = top of scrollback

    for (int vis_y = 0; vis_y < rows; ++vis_y) {
        int abs_line = first_visual_line + vis_y;
        float py = start_y + vis_y * impl_->char_h;
        if (py + impl_->char_h < term_area.y) continue;
        if (py > term_area.bottom()) break;

        const std::vector<Vt100Cell>* line_cells = nullptr;
        if (abs_line < static_cast<int>(scrollback)) {
            line_cells = &impl_->screen->scrollback_line(static_cast<size_t>(abs_line));
        } else {
            int screen_y = abs_line - static_cast<int>(scrollback);
            if (screen_y >= 0 && screen_y < rows) {
                // Render directly from screen.
                for (int x = 0; x < cols; ++x) {
                    const Vt100Cell& c = impl_->screen->cell(x, screen_y);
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
                        // Slight brightening for bold.
                        fg = Color::mix(fg, Color::rgba(1, 1, 1, 1), 0.3f);
                    }

                    bool is_cursor = impl_->focused && impl_->screen->cursor_visible() &&
                                     x == impl_->screen->cursor_x() &&
                                     screen_y == impl_->screen->cursor_y() &&
                                     scroll_lines == 0;

                    if (is_cursor) {
                        r.push_quad({px, py, impl_->char_w, impl_->char_h},
                                    th.foreground, 0.f);
                        fg = th.editor_bg;
                    } else if (c.bg_mode != 0 || c.reverse) {
                        r.push_quad({px, py, impl_->char_w, impl_->char_h}, bg, 0.f);
                    }

                    if (c.ch != U' ' && c.ch != 0) {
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
                continue;
            } else {
                continue;
            }
        }

        // Render scrollback line.
        for (int x = 0; x < cols && x < static_cast<int>(line_cells->size()); ++x) {
            const Vt100Cell& c = (*line_cells)[static_cast<size_t>(x)];
            float px = term_area.x + x * impl_->char_w;

            uint32_t fg_rgb = c.resolved_fg(default_fg_rgb);
            uint32_t bg_rgb = c.resolved_bg(default_bg_rgb);
            if (c.reverse) std::swap(fg_rgb, bg_rgb);

            Color fg = Color::hex(fg_rgb);
            Color bg = Color::hex(bg_rgb);
            if (c.dim) fg = fg.mul_alpha(0.6f);
            if (c.bold) fg = Color::mix(fg, Color::rgba(1, 1, 1, 1), 0.3f);

            if (c.bg_mode != 0 || c.reverse) {
                r.push_quad({px, py, impl_->char_w, impl_->char_h}, bg, 0.f);
            }
            if (c.ch != U' ' && c.ch != 0) {
                std::string utf8 = cell_to_utf8(c.ch);
                r.push_text(utf8, {px + kCellPadX, py}, kFontSize, fg,
                            c.bold ? FontStyle::MonoBold : FontStyle::Mono);
            }
        }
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

bool TerminalView::handle_event(const InputEvent& ev, Rect bounds) {
    if (bounds.empty()) return false;
    auto& impl = *impl_;

    Rect toolbar = {bounds.x, bounds.y, bounds.w, kToolbarHeight};
    Rect term_area = {bounds.x, bounds.y + kToolbarHeight,
                      bounds.w, bounds.h - kToolbarHeight};

    switch (ev.type) {
        case InputEvent::Type::MouseDown: {
            if (toolbar.contains(ev.pos)) {
                float bx = toolbar.x + 8.f;
                float by = toolbar.y + (kToolbarHeight - 20.f) * 0.5f;
                Rect clear_btn = {bx, by, 44.f, 20.f};
                if (clear_btn.contains(ev.pos)) {
                    clear_screen();
                    return true;
                }
                bx += 50.f;
                Rect restart_btn = {bx, by, 88.f, 20.f};
                if (restart_btn.contains(ev.pos)) {
                    restart();
                    return true;
                }
                return true;
            }
            if (term_area.contains(ev.pos)) {
                impl.focused = true;
                // Click below content snaps to tail.
                impl.scroll_offset = 0.f;
                return true;
            }
            impl.focused = false;
            return false;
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
            // Snap to tail on any keypress.
            impl.scroll_offset = 0.f;
            std::string seq = key_to_escape(ev.key, ev.mods);
            if (!seq.empty()) {
                impl.pty.write_string(seq);
                return true;
            }
            if (ev.key == KeyCode::Char && ev.codepoint >= 0x20) {
                // Ctrl+letter -> control code.
                if ((ev.mods.ctrl || ev.mods.cmd) && ev.codepoint >= 'a' &&
                    ev.codepoint <= 'z') {
                    char ctrl = static_cast<char>(ev.codepoint - 'a' + 1);
                    impl.pty.write_bytes(&ctrl, 1);
                    return true;
                }
                std::string utf8 = cell_to_utf8(ev.codepoint);
                impl.pty.write_string(utf8);
                return true;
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
