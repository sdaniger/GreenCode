#include "internal.hpp"

#include <algorithm>
#include <cstring>

namespace greencode::ui::inspector {

// Standard 16 ANSI colors as 0xRRGGBB.
static constexpr uint32_t kAnsi16[16] = {
    0x000000,  // 0 black
    0xcd3131,  // 1 red
    0x0dbc79,  // 2 green
    0xe5e510,  // 3 yellow
    0x2472c8,  // 4 blue
    0xbc3fbc,  // 5 magenta
    0x11a8cd,  // 6 cyan
    0xe5e5e5,  // 7 white
    0x666666,  // 8 bright black
    0xf14c4c,  // 9 bright red
    0x23d18b,  // 10 bright green
    0xf5f543,  // 11 bright yellow
    0x3b8eea,  // 12 bright blue
    0xd670d6,  // 13 bright magenta
    0x29b8db,  // 14 bright cyan
    0xffffff,  // 15 bright white
};

uint32_t vt100_ansi256_color(int idx) noexcept {
    if (idx < 0) idx = 0;
    if (idx > 255) idx = 255;
    if (idx < 16) return kAnsi16[idx];
    if (idx >= 232) {
        int gray = 8 + (idx - 232) * 10;
        return (static_cast<uint32_t>(gray) << 16) |
               (static_cast<uint32_t>(gray) << 8) |
               static_cast<uint32_t>(gray);
    }
    int n = idx - 16;
    int r = n / 36;
    int g = (n % 36) / 6;
    int b = n % 6;
    auto conv = [](int v) -> uint32_t {
        return static_cast<uint32_t>(v == 0 ? 0 : 55 + v * 40);
    };
    return (conv(r) << 16) | (conv(g) << 8) | conv(b);
}

uint32_t Vt100Cell::resolved_fg(uint32_t default_fg) const noexcept {
    switch (fg_mode) {
        case 1: return vt100_ansi256_color(fg_idx);
        case 2: return vt100_ansi256_color(fg_idx);
        case 3: return fg_rgb;
        default: return default_fg;
    }
}

uint32_t Vt100Cell::resolved_bg(uint32_t default_bg) const noexcept {
    switch (bg_mode) {
        case 1: return vt100_ansi256_color(bg_idx);
        case 2: return vt100_ansi256_color(bg_idx);
        case 3: return bg_rgb;
        default: return default_bg;
    }
}

Vt100Screen::Vt100Screen(int cols, int rows)
    : cols_(std::max(1, cols)), rows_(std::max(1, rows)), margin_bottom_(rows_ - 1) {
    screen_.resize(static_cast<size_t>(cols_) * rows_);
}

void Vt100Screen::resize(int cols, int rows) {
    cols = std::max(1, cols);
    rows = std::max(1, rows);
    if (cols == cols_ && rows == rows_) return;

    // Shrinking keeps the lines around the cursor: the ones above become history.
    margin_top_ = 0;
    margin_bottom_ = rows_ - 1;
    for (int over = cursor_y_ - (rows - 1); over > 0; --over) {
        if (!alt_screen_) push_scrollback_line();
        scroll_region(0, 1);
        --cursor_y_;
    }

    std::vector<Vt100Cell> new_screen(static_cast<size_t>(cols) * rows);
    int copy_rows = std::min(rows, rows_);
    int copy_cols = std::min(cols, cols_);
    for (int y = 0; y < copy_rows; ++y) {
        for (int x = 0; x < copy_cols; ++x) {
            new_screen[static_cast<size_t>(y) * cols + x] =
                screen_[static_cast<size_t>(y) * cols_ + x];
        }
    }
    screen_ = std::move(new_screen);
    if (alt_screen_) {
        alt_screen_buf_.assign(static_cast<size_t>(cols) * rows, Vt100Cell{});
    } else {
        alt_screen_buf_.clear();
        alt_screen_buf_.shrink_to_fit();
    }
    cols_ = cols;
    rows_ = rows;
    margin_bottom_ = rows_ - 1;
    wrap_pending_ = false;
    cursor_x_ = std::min(cursor_x_, cols_ - 1);
    cursor_y_ = std::min(cursor_y_, rows_ - 1);
    mark_dirty();
}

Vt100Cell& Vt100Screen::at(int x, int y) noexcept {
    return screen_[static_cast<size_t>(y) * cols_ + x];
}

const Vt100Cell& Vt100Screen::at(int x, int y) const noexcept {
    return screen_[static_cast<size_t>(y) * cols_ + x];
}

const Vt100Cell& Vt100Screen::cell(int x, int y) const noexcept {
    static const Vt100Cell kBlank{};
    if (x < 0 || x >= cols_ || y < 0 || y >= rows_) return kBlank;
    return at(x, y);
}

const std::vector<Vt100Cell>& Vt100Screen::scrollback_line(size_t idx) const noexcept {
    static const std::vector<Vt100Cell> kEmpty;
    if (idx >= scrollback_.size()) return kEmpty;
    return scrollback_[idx];
}

void Vt100Screen::clear() {
    Vt100Cell blank;
    std::fill(screen_.begin(), screen_.end(), blank);
    cursor_x_ = 0;
    cursor_y_ = 0;
    mark_dirty();
}

void Vt100Screen::reset() {
    clear();
    scrollback_.clear();
    alt_screen_buf_.clear();
    alt_screen_buf_.shrink_to_fit();
    pen_ = Vt100Cell{};
    saved_pen_ = Vt100Cell{};
    title_.clear();
    state_ = ParseState::Ground;
    csi_params_.clear();
    csi_intermediates_.clear();
    csi_private_ = false;
    osc_buf_.clear();
    utf8_remaining_ = 0;
    utf8_codepoint_ = 0;
    alt_screen_ = false;
    cursor_visible_ = true;
    bracketed_paste_ = false;
    wrap_pending_ = false;
    margin_top_ = 0;
    margin_bottom_ = rows_ - 1;
    mark_dirty();
}

void Vt100Screen::push_scrollback_line() {
    const Vt100Cell blank{};
    size_t keep = static_cast<size_t>(cols_);
    while (keep > 1 && screen_[keep - 1] == blank) --keep;
    std::vector<Vt100Cell> line(screen_.begin(), screen_.begin() + static_cast<std::ptrdiff_t>(keep));
    if (scrollback_.size() >= kMaxScrollback) {
        scrollback_.pop_front();
    }
    scrollback_.push_back(std::move(line));
}

void Vt100Screen::scroll_region(int top, int n) {
    const int height = margin_bottom_ - top + 1;
    if (height <= 0 || n == 0) return;
    const int shift = std::min(std::abs(n), height);
    const auto first = screen_.begin() + static_cast<std::ptrdiff_t>(top) * cols_;
    const auto last = screen_.begin() + static_cast<std::ptrdiff_t>(margin_bottom_ + 1) * cols_;
    const auto step = static_cast<std::ptrdiff_t>(shift) * cols_;
    if (n > 0) {
        std::move(first + step, last, first);
    } else {
        std::move_backward(first, last - step, last);
    }
    for (int i = 0; i < shift; ++i) clear_line(n > 0 ? margin_bottom_ - i : top + i, 2);
    mark_dirty();
}

void Vt100Screen::linefeed() {
    if (cursor_y_ == margin_bottom_) {
        // Only whole-screen output is history; full-screen apps repaint theirs.
        if (margin_top_ == 0 && !alt_screen_) push_scrollback_line();
        scroll_region(margin_top_, 1);
    } else if (cursor_y_ < rows_ - 1) {
        ++cursor_y_;
    }
    mark_dirty();
}

void Vt100Screen::reverse_linefeed() {
    if (cursor_y_ == margin_top_) {
        scroll_region(margin_top_, -1);
    } else if (cursor_y_ > 0) {
        --cursor_y_;
    }
    mark_dirty();
}

void Vt100Screen::carriage_return() {
    wrap_pending_ = false;
    cursor_x_ = 0;
    mark_dirty();
}

void Vt100Screen::backspace() {
    wrap_pending_ = false;
    if (cursor_x_ > 0) --cursor_x_;
    mark_dirty();
}

void Vt100Screen::tab() {
    wrap_pending_ = false;
    cursor_x_ = (cursor_x_ + 8) & ~7;
    if (cursor_x_ >= cols_) cursor_x_ = cols_ - 1;
    mark_dirty();
}

void Vt100Screen::ensure_cursor_visible() {
    if (cursor_x_ < 0) cursor_x_ = 0;
    if (cursor_x_ >= cols_) cursor_x_ = cols_ - 1;
    if (cursor_y_ < 0) cursor_y_ = 0;
    if (cursor_y_ >= rows_) cursor_y_ = rows_ - 1;
}

namespace {

// East Asian Wide / emoji code points take two terminal columns.
bool is_wide(char32_t c) {
    return (c >= 0x1100 && c <= 0x115F) || (c >= 0x2E80 && c <= 0x303E) || (c >= 0x3041 && c <= 0x33FF) ||
           (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0xA4CF) || (c >= 0xAC00 && c <= 0xD7A3) ||
           (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE30 && c <= 0xFE6F) || (c >= 0xFF00 && c <= 0xFF60) ||
           (c >= 0xFFE0 && c <= 0xFFE6) || (c >= 0x1F300 && c <= 0x1F64F) || (c >= 0x1F680 && c <= 0x1F6FF) ||
           (c >= 0x1F900 && c <= 0x1F9FF) || (c >= 0x20000 && c <= 0x3FFFD);
}

bool is_combining(char32_t c) {
    return (c >= 0x0300 && c <= 0x036F) || c == 0x200D || (c >= 0xFE00 && c <= 0xFE0F) || c == 0x3099 ||
           c == 0x309A;
}

}  // namespace

void Vt100Screen::put_char(char32_t cp) {
    ensure_cursor_visible();
    if (is_combining(cp)) {
        // macOS file names spell a voiced kana as base + mark; compose it back.
        // shortcut: other combining marks are dropped, store clusters per cell if they matter.
        if (cp == 0x3099 || cp == 0x309A) {
            int x = wrap_pending_ ? cursor_x_ : cursor_x_ - 1;
            if (x > 0 && at(x, cursor_y_).ch == 0) --x;
            if (x >= 0) {
                char32_t& base = at(x, cursor_y_).ch;
                if (base == U'う' || base == U'ウ') base += 0x4E;
                else if (base >= 0x3041 && base <= 0x30FE) base += cp == 0x3099 ? 1 : 2;
            }
        }
        mark_dirty();
        return;
    }
    const int width = is_wide(cp) && cols_ > 1 ? 2 : 1;
    if ((wrap_pending_ && cursor_x_ == cols_ - 1) || cursor_x_ + width > cols_) {
        cursor_x_ = 0;
        linefeed();
    }
    at(cursor_x_, cursor_y_) = pen_;
    at(cursor_x_, cursor_y_).ch = cp;
    if (width == 2) {
        at(cursor_x_ + 1, cursor_y_) = pen_;
        at(cursor_x_ + 1, cursor_y_).ch = 0;  // right half
    }
    // Wrap only when the next character arrives, so a full line does not
    // leave a blank one behind (zsh's "%" marker, progress bars, TUIs).
    wrap_pending_ = cursor_x_ + width >= cols_;
    cursor_x_ = std::min(cursor_x_ + width, cols_ - 1);
    mark_dirty();
}

void Vt100Screen::set_cursor(int x, int y) {
    wrap_pending_ = false;
    cursor_x_ = std::clamp(x, 0, cols_ - 1);
    cursor_y_ = std::clamp(y, 0, rows_ - 1);
    mark_dirty();
}

void Vt100Screen::move_cursor(int dx, int dy) {
    set_cursor(cursor_x_ + dx, cursor_y_ + dy);
}

void Vt100Screen::clear_line(int y, int mode) {
    if (y < 0 || y >= rows_) return;
    int start = 0, end = cols_;
    switch (mode) {
        case 0: start = cursor_x_; break;         // cursor to end
        case 1: end = cursor_x_ + 1; break;       // start to cursor
        case 2: break;                            // entire line
        default: return;
    }
    for (int x = start; x < end && x < cols_; ++x) {
        if (x < 0) continue;
        at(x, y) = Vt100Cell{};
        at(x, y).bg_mode = pen_.bg_mode;
        at(x, y).bg_idx = pen_.bg_idx;
        at(x, y).bg_rgb = pen_.bg_rgb;
    }
    mark_dirty();
}

void Vt100Screen::clear_display(int mode) {
    switch (mode) {
        case 0:  // cursor to end of display
            clear_line(cursor_y_, 0);
            for (int y = cursor_y_ + 1; y < rows_; ++y) clear_line(y, 2);
            break;
        case 1:  // start to cursor
            for (int y = 0; y < cursor_y_; ++y) clear_line(y, 2);
            clear_line(cursor_y_, 1);
            break;
        case 2:  // entire display
        case 3:  // entire display + scrollback
            for (int y = 0; y < rows_; ++y) clear_line(y, 2);
            if (mode == 3) scrollback_.clear();
            break;
        default: return;
    }
    mark_dirty();
}

void Vt100Screen::erase_chars(int n) {
    if (n <= 0) n = 1;
    for (int i = 0; i < n && cursor_x_ + i < cols_; ++i) {
        at(cursor_x_ + i, cursor_y_) = Vt100Cell{};
        at(cursor_x_ + i, cursor_y_).bg_mode = pen_.bg_mode;
        at(cursor_x_ + i, cursor_y_).bg_idx = pen_.bg_idx;
        at(cursor_x_ + i, cursor_y_).bg_rgb = pen_.bg_rgb;
    }
    mark_dirty();
}

void Vt100Screen::delete_chars(int n) {
    if (n <= 0) n = 1;
    int y = cursor_y_;
    for (int x = cursor_x_; x < cols_ - n; ++x) {
        at(x, y) = at(x + n, y);
    }
    for (int x = std::max(cursor_x_, cols_ - n); x < cols_; ++x) {
        at(x, y) = Vt100Cell{};
        at(x, y).bg_mode = pen_.bg_mode;
        at(x, y).bg_idx = pen_.bg_idx;
        at(x, y).bg_rgb = pen_.bg_rgb;
    }
    mark_dirty();
}

void Vt100Screen::insert_chars(int n) {
    if (n <= 0) n = 1;
    int y = cursor_y_;
    for (int x = cols_ - 1; x >= cursor_x_ + n; --x) {
        at(x, y) = at(x - n, y);
    }
    for (int x = cursor_x_; x < std::min(cols_, cursor_x_ + n); ++x) {
        at(x, y) = Vt100Cell{};
        at(x, y).bg_mode = pen_.bg_mode;
        at(x, y).bg_idx = pen_.bg_idx;
        at(x, y).bg_rgb = pen_.bg_rgb;
    }
    mark_dirty();
}

void Vt100Screen::insert_lines(int n) {
    if (cursor_y_ >= margin_top_ && cursor_y_ <= margin_bottom_) scroll_region(cursor_y_, -n);
}

void Vt100Screen::delete_lines(int n) {
    if (cursor_y_ >= margin_top_ && cursor_y_ <= margin_bottom_) scroll_region(cursor_y_, n);
}

void Vt100Screen::set_alt_screen(bool enabled) {
    if (enabled == alt_screen_) return;
    alt_screen_ = enabled;
    wrap_pending_ = false;
    margin_top_ = 0;
    margin_bottom_ = rows_ - 1;
    if (enabled) {
        // Save main screen lazily into alt buffer.
        alt_screen_buf_ = std::move(screen_);
        screen_.assign(static_cast<size_t>(cols_) * rows_, Vt100Cell{});
        saved_x_ = cursor_x_;
        saved_y_ = cursor_y_;
        cursor_x_ = 0;
        cursor_y_ = 0;
    } else {
        const size_t expected = static_cast<size_t>(cols_) * rows_;
        if (alt_screen_buf_.size() == expected) {
            screen_ = std::move(alt_screen_buf_);
        } else {
            screen_.assign(expected, Vt100Cell{});
        }
        alt_screen_buf_.clear();
        alt_screen_buf_.shrink_to_fit();
        cursor_x_ = saved_x_;
        cursor_y_ = saved_y_;
    }
    mark_dirty();
}

void Vt100Screen::handle_sgr(const std::vector<int>& params) {
    if (params.empty()) {
        pen_ = Vt100Cell{};
        mark_dirty();
        return;
    }
    for (size_t i = 0; i < params.size(); ++i) {
        int p = params[i];
        switch (p) {
            case 0:
                pen_ = Vt100Cell{};
                break;
            case 1: pen_.bold = true; break;
            case 2: pen_.dim = true; break;
            case 3: pen_.italic = true; break;
            case 4: pen_.underline = true; break;
            case 7: pen_.reverse = true; break;
            case 22:
                pen_.bold = false;
                pen_.dim = false;
                break;
            case 23: pen_.italic = false; break;
            case 24: pen_.underline = false; break;
            case 27: pen_.reverse = false; break;
            case 39:
                pen_.fg_mode = 0;
                break;
            case 49:
                pen_.bg_mode = 0;
                break;
            default:
                if (p >= 30 && p <= 37) {
                    pen_.fg_mode = 1;
                    pen_.fg_idx = static_cast<uint8_t>(p - 30);
                } else if (p >= 40 && p <= 47) {
                    pen_.bg_mode = 1;
                    pen_.bg_idx = static_cast<uint8_t>(p - 40);
                } else if (p >= 90 && p <= 97) {
                    pen_.fg_mode = 1;
                    pen_.fg_idx = static_cast<uint8_t>(p - 90 + 8);
                } else if (p >= 100 && p <= 107) {
                    pen_.bg_mode = 1;
                    pen_.bg_idx = static_cast<uint8_t>(p - 100 + 8);
                } else if (p == 38 || p == 48) {
                    bool is_fg = (p == 38);
                    if (i + 1 < params.size()) {
                        int mode = params[i + 1];
                        if (mode == 5 && i + 2 < params.size()) {
                            // 256-color: 38;5;n
                            if (is_fg) {
                                pen_.fg_mode = 2;
                                pen_.fg_idx = static_cast<uint8_t>(params[i + 2]);
                            } else {
                                pen_.bg_mode = 2;
                                pen_.bg_idx = static_cast<uint8_t>(params[i + 2]);
                            }
                            i += 2;
                        } else if (mode == 2 && i + 4 < params.size()) {
                            // 24-bit RGB: 38;2;r;g;b
                            uint32_t rgb = (static_cast<uint32_t>(params[i + 2] & 0xff) << 16) |
                                           (static_cast<uint32_t>(params[i + 3] & 0xff) << 8) |
                                           static_cast<uint32_t>(params[i + 4] & 0xff);
                            if (is_fg) {
                                pen_.fg_mode = 3;
                                pen_.fg_rgb = rgb;
                            } else {
                                pen_.bg_mode = 3;
                                pen_.bg_rgb = rgb;
                            }
                            i += 4;
                        }
                    }
                }
                break;
        }
    }
    mark_dirty();
}

void Vt100Screen::handle_csi(const std::vector<int>& params, char final,
                             const std::vector<int>& intermediates, bool private_marker) {
    int p1 = params.empty() ? 0 : params[0];
    int p2 = params.size() > 1 ? params[1] : 0;

    if (private_marker) {
        // Private mode sequences (DECSET/DECRST).
        if (final == 'h' || final == 'l') {
            bool set = (final == 'h');
            for (int p : params) {
                switch (p) {
                    case 25: cursor_visible_ = set; break;
                    case 2004: bracketed_paste_ = set; break;
                    case 1049:
                    case 47:
                    case 1047:
                        set_alt_screen(set);
                        break;
                    default: break;
                }
            }
            mark_dirty();
        }
        return;
    }

    switch (final) {
        case 'A': move_cursor(0, -(p1 > 0 ? p1 : 1)); break;
        case 'B': move_cursor(0, p1 > 0 ? p1 : 1); break;
        case 'C': move_cursor(p1 > 0 ? p1 : 1, 0); break;
        case 'D': move_cursor(-(p1 > 0 ? p1 : 1), 0); break;
        case 'E': move_cursor(0, p1 > 0 ? p1 : 1); cursor_x_ = 0; break;
        case 'F': move_cursor(0, -(p1 > 0 ? p1 : 1)); cursor_x_ = 0; break;
        case 'G': set_cursor((p1 > 0 ? p1 : 1) - 1, cursor_y_); break;
        case 'H':
        case 'f':
            // CSI row ; column H — set_cursor takes (x=column, y=row).
            set_cursor((p2 > 0 ? p2 : 1) - 1, (p1 > 0 ? p1 : 1) - 1);
            break;
        case 'J': clear_display(p1); break;
        case 'K': clear_line(cursor_y_, p1); break;
        case 'L': insert_lines(p1 > 0 ? p1 : 1); break;
        case 'M': delete_lines(p1 > 0 ? p1 : 1); break;
        case 'P': delete_chars(p1 > 0 ? p1 : 1); break;
        case 'X': erase_chars(p1 > 0 ? p1 : 1); break;
        case '@': insert_chars(p1 > 0 ? p1 : 1); break;
        case 'S':  // scroll up
            scroll_region(margin_top_, p1 > 0 ? p1 : 1);
            break;
        case 'T':  // scroll down
            scroll_region(margin_top_, -(p1 > 0 ? p1 : 1));
            break;
        case 'r': {  // scroll region
            const int top = (p1 > 0 ? p1 : 1) - 1;
            const int bottom = (p2 > 0 ? std::min(p2, rows_) : rows_) - 1;
            if (top < bottom) {
                margin_top_ = top;
                margin_bottom_ = bottom;
                set_cursor(0, 0);
            }
            break;
        }
        case 'm': handle_sgr(params); break;
        case 's': saved_x_ = cursor_x_; saved_y_ = cursor_y_; saved_pen_ = pen_; break;
        case 'u': set_cursor(saved_x_, saved_y_); pen_ = saved_pen_; break;
        case 'd': set_cursor(cursor_x_, (p1 > 0 ? p1 : 1) - 1); break;
        case '`': set_cursor((p1 > 0 ? p1 : 1) - 1, cursor_y_); break;
        default: break;
    }
}

void Vt100Screen::handle_osc(std::string_view payload) {
    // OSC Ps ; Pt BEL/ST — we only care about title (Ps = 0, 1, 2).
    size_t semi = payload.find(';');
    if (semi == std::string_view::npos) return;
    int code = 0;
    for (size_t i = 0; i < semi; ++i) {
        if (payload[i] >= '0' && payload[i] <= '9') {
            code = code * 10 + (payload[i] - '0');
        }
    }
    if (code == 0 || code == 1 || code == 2) {
        title_ = std::string(payload.substr(semi + 1));
        mark_dirty();
    }
    // All other OSC sequences are silently ignored.
}

void Vt100Screen::feed(const char* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        uint8_t byte = static_cast<uint8_t>(data[i]);

        // UTF-8 continuation handling.
        if (utf8_remaining_ > 0) {
            if ((byte & 0xC0) == 0x80) {
                utf8_codepoint_ = (utf8_codepoint_ << 6) | (byte & 0x3F);
                if (--utf8_remaining_ == 0) {
                    put_char(utf8_codepoint_);
                }
                continue;
            }
            // Invalid continuation; reset and fall through.
            utf8_remaining_ = 0;
            utf8_codepoint_ = 0;
        }

        if (state_ == ParseState::Ground) {
            if (byte == 0x1B) {
                state_ = ParseState::Escape;
            } else if (byte == '\r') {
                carriage_return();
            } else if (byte == '\n' || byte == '\v' || byte == '\f') {
                linefeed();
            } else if (byte == '\b') {
                backspace();
            } else if (byte == '\t') {
                tab();
            } else if (byte == 0x07) {
                // BEL - ignore
            } else if (byte < 0x20) {
                // Other control chars - ignore
            } else if (byte < 0x80) {
                put_char(byte);
            } else if ((byte & 0xE0) == 0xC0) {
                utf8_remaining_ = 1;
                utf8_codepoint_ = byte & 0x1F;
            } else if ((byte & 0xF0) == 0xE0) {
                utf8_remaining_ = 2;
                utf8_codepoint_ = byte & 0x0F;
            } else if ((byte & 0xF8) == 0xF0) {
                utf8_remaining_ = 3;
                utf8_codepoint_ = byte & 0x07;
            }
        } else if (state_ == ParseState::Escape) {
            if (byte == '[') {
                state_ = ParseState::Csi;
                csi_params_.clear();
                csi_intermediates_.clear();
                csi_private_ = false;
                csi_params_.push_back(0);  // sentinel for "no param yet"
            } else if (byte == ']') {
                state_ = ParseState::Osc;
                osc_buf_.clear();
            } else if (byte == '(' || byte == ')') {
                state_ = ParseState::Charset;
            } else if (byte == '7') {
                saved_x_ = cursor_x_;
                saved_y_ = cursor_y_;
                saved_pen_ = pen_;
                state_ = ParseState::Ground;
            } else if (byte == '8') {
                set_cursor(saved_x_, saved_y_);
                pen_ = saved_pen_;
                state_ = ParseState::Ground;
            } else if (byte == 'D') {
                linefeed();
                state_ = ParseState::Ground;
            } else if (byte == 'M') {
                reverse_linefeed();
                state_ = ParseState::Ground;
            } else if (byte == 'E') {
                cursor_x_ = 0;
                linefeed();
                state_ = ParseState::Ground;
            } else if (byte == 'c') {
                reset();
                state_ = ParseState::Ground;
            } else {
                state_ = ParseState::Ground;
            }
        } else if (state_ == ParseState::Csi) {
            if (byte >= '0' && byte <= '9') {
                if (csi_params_.empty()) csi_params_.push_back(0);
                if (csi_params_.size() == 1 && csi_params_[0] == 0) {
                    csi_params_[0] = byte - '0';
                } else if (csi_params_.back() < 1000000) {
                    csi_params_.back() = csi_params_.back() * 10 + (byte - '0');
                }
            } else if (byte == ';') {
                if (csi_params_.size() < 32) {
                    csi_params_.push_back(0);
                }
            } else if (byte == '?') {
                csi_private_ = true;
            } else if (byte >= 0x20 && byte <= 0x2F) {
                if (csi_intermediates_.size() < 16) {
                    csi_intermediates_.push_back(byte);
                }
            } else if (byte >= 0x40 && byte <= 0x7E) {
                // Final byte.
                // Remove sentinel if it's the only param and still 0.
                std::vector<int> params = csi_params_;
                if (params.size() == 1 && params[0] == 0) {
                    params.clear();
                }
                handle_csi(params, static_cast<char>(byte), csi_intermediates_, csi_private_);
                state_ = ParseState::Ground;
            } else {
                state_ = ParseState::Ground;
            }
        } else if (state_ == ParseState::Osc) {
            if (byte == 0x07) {
                handle_osc(osc_buf_);
                state_ = ParseState::Ground;
            } else if (byte == 0x1B) {
                state_ = ParseState::OscEscape;
            } else {
                osc_buf_.push_back(static_cast<char>(byte));
                // Prevent unbounded growth on malformed input.
                if (osc_buf_.size() > 4096) {
                    state_ = ParseState::Ground;
                    osc_buf_.clear();
                }
            }
        } else if (state_ == ParseState::OscEscape) {
            if (byte == '\\') {
                handle_osc(osc_buf_);
            }
            state_ = ParseState::Ground;
        } else if (state_ == ParseState::Charset) {
            // ESC ( X — charset selection; consume one byte and return to ground.
            state_ = ParseState::Ground;
        }
    }
}

}  // namespace greencode::ui::inspector
