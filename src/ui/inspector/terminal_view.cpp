#include "internal.hpp"

#include <algorithm>
#include <cmath>

#include "greencode/ui/app.hpp"

namespace greencode::ui::inspector {

namespace {

constexpr float kFontSize = 12.f;
constexpr float kCellPadX = 0.f;
constexpr float kTabBarH = 28.f;
constexpr float kTermPadTop = 8.f;
constexpr float kTermPadX = 8.f;
constexpr float kScrollbarWidth = 6.f;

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

struct CellPos {
    int line = 0;
    int x = 0;
    auto operator<=>(const CellPos&) const = default;
};

struct TerminalTab {
    std::string title;
    PtySession pty;
    std::unique_ptr<Vt100Screen> screen;
    std::filesystem::path cwd;
    bool spawned = false;
    std::string spawn_error;
    float scroll_offset = 0.f;
    int last_cols = 0;
    int last_rows = 0;
    CellPos sel_from{};
    CellPos sel_to{};
    bool selecting = false;
    bool has_selection = false;

    explicit TerminalTab(std::string t, std::filesystem::path dir)
        : title(std::move(t)),
          screen(std::make_unique<Vt100Screen>(80, 24)),
          cwd(std::move(dir)) {}

    void ensure_spawned() {
        if (!spawn_error.empty()) return;
        if (spawned && pty.is_open() && !pty.child_exited()) return;
        const int cols = last_cols > 0 ? last_cols : 80;
        const int rows = last_rows > 0 ? last_rows : 24;
        if (pty.spawn(cwd, cols, rows)) {
            screen->resize(cols, rows);
            screen->reset();
            spawned = true;
            scroll_offset = 0.f;
        } else {
            spawned = false;
            spawn_error = "Failed to start shell. Check $SHELL and restart the terminal.";
        }
    }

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

    std::string selected_text() const {
        std::string out;
        if (!has_selection) return out;
        const auto from = std::min(sel_from, sel_to);
        const auto to = std::max(sel_from, sel_to);
        for (int line = from.line; line <= to.line; ++line) {
            std::string row;
            const int last = line == to.line ? to.x : screen->cols() - 1;
            for (int x = line == from.line ? from.x : 0; x <= last; ++x) {
                const char32_t ch = cell_at(x, line).ch;
                if (ch != 0) row += cell_to_utf8(ch);
            }
            const auto pos = row.find_last_not_of(' ');
            if (pos == std::string::npos) row.clear();
            else row.erase(pos + 1);
            if (line > from.line) out += '\n';
            out += row;
        }
        return out;
    }

    bool poll_once() {
        ensure_spawned();
        if (!pty.is_open()) return false;
        char buf[8192];
        size_t total = 0;
        while (true) {
            const size_t n = pty.read_available(buf, sizeof(buf));
            if (n == 0) break;
            screen->feed(buf, n);
            total += n;
            if (total > 65536) break;
        }
        if (total > 0) {
            if (scroll_offset <= 0.f) scroll_offset = 0.f;
            return true;
        }
        if (pty.child_exited()) {
            spawned = false;
            return true;
        }
        return false;
    }
};

}  // namespace

struct TerminalView::Impl {
    std::vector<std::unique_ptr<TerminalTab>> tabs;
    size_t active_tab = 0;
    int next_tab_id = 2;
    std::filesystem::path cwd;
    bool focused = false;
    float char_w = 7.2f;
    float char_h = 16.f;
    Point mouse{};
    std::function<void(const std::string&)> on_send_to_chat;

    std::vector<std::pair<Rect, size_t>> hit_tabs;
    std::vector<std::pair<Rect, size_t>> hit_tab_close;
    Rect hit_add_tab{};
    Rect hit_send_chat{};

    Impl() {
        tabs.push_back(std::make_unique<TerminalTab>("Shell 1", std::filesystem::path()));
    }

    TerminalTab& cur() {
        if (tabs.empty()) {
            tabs.push_back(std::make_unique<TerminalTab>("Shell 1", cwd));
            active_tab = 0;
        }
        if (active_tab >= tabs.size()) active_tab = tabs.size() - 1;
        return *tabs[active_tab];
    }

    const TerminalTab& cur() const {
        const size_t idx = active_tab < tabs.size() ? active_tab : 0;
        return *tabs[idx];
    }

    CellPos cell_under(const TerminalTab& tab, Point p, Rect inner) const {
        const int history = static_cast<int>(tab.screen->scrollback_size());
        const int scroll = std::clamp(static_cast<int>(tab.scroll_offset), 0, history);
        const int row = static_cast<int>((std::clamp(p.y, inner.y, inner.bottom()) - inner.y) / char_h);
        const int col = static_cast<int>((std::clamp(p.x, inner.x, inner.right()) - inner.x) / char_w);
        return {history - scroll + std::clamp(row, 0, tab.screen->rows() - 1),
                std::clamp(col, 0, tab.screen->cols() - 1)};
    }

    void compute_cell_size(IRenderer& r) {
        Size m = r.measure_text("M", kFontSize, FontStyle::Mono);
        if (m.w > 0.f) char_w = m.w;
        float lh = r.line_height(kFontSize, FontStyle::Mono);
        if (lh > 0.f) char_h = lh;
    }

    void update_pty_size(TerminalTab& tab, Rect terminal_area) {
        if (char_w <= 0.f || char_h <= 0.f) return;
        int cols = std::max(2, static_cast<int>((terminal_area.w - kScrollbarWidth) / char_w));
        int rows = std::max(1, static_cast<int>(terminal_area.h / char_h));
        if (cols != tab.last_cols || rows != tab.last_rows) {
            tab.last_cols = cols;
            tab.last_rows = rows;
            tab.screen->resize(cols, rows);
            if (tab.pty.is_open()) tab.pty.resize(cols, rows);
        }
    }
};

TerminalView::TerminalView() : impl_(std::make_unique<Impl>()) {}
TerminalView::~TerminalView() = default;

bool TerminalView::focused() const noexcept { return impl_->focused; }
void TerminalView::set_focused(bool f) noexcept { impl_->focused = f; }

size_t TerminalView::tab_count() const { return impl_->tabs.size(); }
size_t TerminalView::active_tab_index() const { return impl_->active_tab; }

void TerminalView::new_tab() {
    const std::string title = "Shell " + std::to_string(impl_->next_tab_id++);
    impl_->tabs.push_back(std::make_unique<TerminalTab>(title, impl_->cwd));
    impl_->active_tab = impl_->tabs.size() - 1;
}

void TerminalView::close_tab(size_t idx) {
    if (impl_->tabs.size() <= 1 || idx >= impl_->tabs.size()) return;
    impl_->tabs.erase(impl_->tabs.begin() + static_cast<ptrdiff_t>(idx));
    if (impl_->active_tab >= impl_->tabs.size()) {
        impl_->active_tab = impl_->tabs.size() - 1;
    }
}

void TerminalView::select_tab(size_t idx) {
    if (idx < impl_->tabs.size()) impl_->active_tab = idx;
}

void TerminalView::set_send_to_chat_callback(std::function<void(const std::string&)> cb) {
    impl_->on_send_to_chat = std::move(cb);
}

void TerminalView::set_cwd(const std::filesystem::path& cwd) {
    if (impl_->cwd == cwd) return;
    impl_->cwd = cwd;
    for (auto& tab : impl_->tabs) {
        if (!tab->spawned) {
            tab->cwd = cwd;
            tab->spawn_error.clear();
        }
    }
    if (impl_->tabs.size() == 1 && !impl_->tabs[0]->spawned) {
        impl_->tabs[0]->cwd = cwd;
    }
}

void TerminalView::restart() {
    auto& tab = impl_->cur();
    tab.cwd = impl_->cwd;
    tab.pty.close();
    tab.spawned = false;
    tab.spawn_error.clear();
    tab.scroll_offset = 0.f;
    tab.screen->reset();
    tab.ensure_spawned();
}

void TerminalView::clear_screen() {
    auto& tab = impl_->cur();
    tab.screen->clear();
    tab.pty.write_string("\x0c");
}

bool TerminalView::poll() {
    bool changed = false;
    for (size_t i = 0; i < impl_->tabs.size(); ++i) {
        auto& tab = *impl_->tabs[i];
        if (i == impl_->active_tab || tab.spawned) {
            if (tab.poll_once()) changed = true;
        }
    }
    return changed;
}

void TerminalView::render(IRenderer& r, Rect bounds) {
    if (bounds.empty()) return;
    auto& th = r.theme();
    auto& impl = *impl_;
    impl.compute_cell_size(r);

    impl.hit_tabs.clear();
    impl.hit_tab_close.clear();
    impl.hit_add_tab = Rect{};
    impl.hit_send_chat = Rect{};

    // --- 28px terminal tab strip ---
    const Rect tab_bar{bounds.x, bounds.y, bounds.w, kTabBarH};
    r.push_quad(tab_bar, th.chat_surface_bg);
    r.push_quad({tab_bar.x, tab_bar.bottom() - 1.f, tab_bar.w, 1.f}, th.surface_divider);

    const bool has_sel = !impl.tabs.empty() && impl.cur().has_selection;
    const float send_w = 88.f;
    impl.hit_send_chat = {tab_bar.right() - 8.f - send_w, tab_bar.y + 4.f, send_w, 20.f};
    const bool send_hov = has_sel && impl.hit_send_chat.contains(impl.mouse);
    r.push_quad(impl.hit_send_chat,
                has_sel ? (send_hov ? th.accent : th.btn_primary_bg) : th.btn_secondary_bg.with_alpha(0.5f),
                5.f, has_sel ? 0.f : 1.f, th.border);
    r.push_clipped_text("Send to chat", impl.hit_send_chat.inset(4.f, 0.f), metrics::TEXT_UI_2XS,
                        has_sel ? th.btn_primary_fg : th.text_tertiary, FontStyle::UiMedium, true);

    const float tabs_max_x = impl.hit_send_chat.x - 8.f;
    float tx = tab_bar.x + 8.f;
    const bool show_close = impl.tabs.size() > 1;
    for (size_t i = 0; i < impl.tabs.size(); ++i) {
        const std::string& t = impl.tabs[i]->title;
        const float tw = r.measure_text(t, metrics::TEXT_UI_XS, FontStyle::Ui).w;
        const float pw = std::min(120.f, 8.f + tw + (show_close ? 20.f : 8.f));
        if (tx + pw > tabs_max_x - 26.f) break;
        const Rect pill{tx, tab_bar.y + 4.f, pw, 20.f};
        const bool active = (i == impl.active_tab);
        const bool hov = pill.contains(impl.mouse);
        if (active) {
            r.push_quad(pill, th.tab_active_bg, 5.f, 1.f, th.border);
        } else if (hov) {
            r.push_quad(pill, th.list_hover, 5.f);
        }
        r.push_clipped_text(t, {pill.x + 7.f, pill.y, pw - (show_close ? 22.f : 10.f), pill.h},
                            metrics::TEXT_UI_XS, active ? th.foreground : th.text_secondary,
                            active ? FontStyle::UiMedium : FontStyle::Ui, true);
        impl.hit_tabs.emplace_back(pill, i);
        if (show_close) {
            const Rect cr{pill.right() - 16.f, pill.y + 4.f, 12.f, 12.f};
            if (active || hov) {
                r.draw_icon(IconId::Close, cr, cr.contains(impl.mouse) ? th.foreground : th.text_tertiary);
            }
            impl.hit_tab_close.emplace_back(cr, i);
        }
        tx += pw + 4.f;
    }
    impl.hit_add_tab = {tx, tab_bar.y + 4.f, 20.f, 20.f};
    if (impl.hit_add_tab.right() <= tabs_max_x) {
        if (impl.hit_add_tab.contains(impl.mouse)) r.push_quad(impl.hit_add_tab, th.list_hover, 5.f);
        r.draw_icon(IconId::Plus, {impl.hit_add_tab.x + 4.f, impl.hit_add_tab.y + 4.f, 12.f, 12.f},
                    th.text_secondary);
    }

    // --- Active terminal viewport ---
    auto& tab = impl.cur();
    Rect term_area{bounds.x, tab_bar.bottom() + 2.f, bounds.w,
                   std::max(0.f, bounds.bottom() - tab_bar.bottom() - 2.f)};
    if (term_area.empty()) return;

    r.push_quad(term_area, th.code_block_bg, metrics::RADIUS_SM);
    r.push_clip(term_area);

    term_area = {term_area.x + kTermPadX, term_area.y + kTermPadTop,
                 std::max(0.f, term_area.w - 2.f * kTermPadX),
                 std::max(0.f, term_area.h - kTermPadTop)};
    impl.update_pty_size(tab, term_area);
    tab.ensure_spawned();
    if (!tab.spawn_error.empty() && !tab.spawned) {
        r.push_clipped_text(tab.spawn_error, term_area.inset(4.f, 0.f),
                            metrics::TEXT_UI_SM, th.destructive, FontStyle::Mono, true);
        r.pop_clip();
        return;
    }

    const int cols = tab.screen->cols();
    const int rows = tab.screen->rows();
    const size_t scrollback = tab.screen->scrollback_size();
    const int total_lines = static_cast<int>(scrollback) + rows;
    const int max_scroll = static_cast<int>(scrollback);
    const int scroll_lines = std::clamp(static_cast<int>(tab.scroll_offset), 0, max_scroll);

    const uint32_t default_fg_rgb = (static_cast<uint32_t>(th.foreground.r * 255.f) << 16) |
                                    (static_cast<uint32_t>(th.foreground.g * 255.f) << 8) |
                                    static_cast<uint32_t>(th.foreground.b * 255.f);
    const uint32_t default_bg_rgb = (static_cast<uint32_t>(th.code_block_bg.r * 255.f) << 16) |
                                    (static_cast<uint32_t>(th.code_block_bg.g * 255.f) << 8) |
                                    static_cast<uint32_t>(th.code_block_bg.b * 255.f);

    const int first_visual_line = max_scroll - scroll_lines;
    for (int vis_y = 0; vis_y < rows; ++vis_y) {
        const int abs_line = first_visual_line + vis_y;
        const float py = term_area.y + vis_y * impl.char_h;
        if (py + impl.char_h < term_area.y) continue;
        if (py > term_area.bottom()) break;
        if (abs_line >= total_lines) break;
        const int screen_y = abs_line - static_cast<int>(scrollback);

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
            const Vt100Cell& c = tab.cell_at(x, abs_line);
            const float px = term_area.x + x * impl.char_w;
            uint32_t fg_rgb = c.resolved_fg(default_fg_rgb);
            uint32_t bg_rgb = c.resolved_bg(default_bg_rgb);
            if (c.reverse) std::swap(fg_rgb, bg_rgb);
            Color fg = Color::hex(fg_rgb);
            Color bg = Color::hex(bg_rgb);
            if (c.dim) fg = fg.mul_alpha(0.6f);
            if (c.bold) fg = Color::mix(fg, Color::rgba(1, 1, 1, 1), 0.3f);
            const bool is_cursor = impl.focused && tab.screen->cursor_visible() &&
                                   x == tab.screen->cursor_x() &&
                                   screen_y == tab.screen->cursor_y() &&
                                   scroll_lines == 0;
            if (tab.selected(x, abs_line)) {
                r.push_quad({px, py, impl.char_w, impl.char_h}, th.accent.with_alpha(0.35f), 0.f);
            } else if (is_cursor) {
                r.push_quad({px, py, impl.char_w, impl.char_h}, th.foreground, 0.f);
                fg = th.code_block_bg;
            } else if (c.bg_mode != 0 || c.reverse) {
                r.push_quad({px, py, impl.char_w, impl.char_h}, bg, 0.f);
            }
            const bool is_space = (c.ch == U' ' || c.ch == 0);
            const bool is_ascii_printable = (c.ch >= 0x20 && c.ch < 0x7F);
            if (is_space) {
                if (!run_text.empty()) run_text.push_back(' ');
            } else if (is_ascii_printable) {
                const bool same_style = !run_text.empty() && run_bold == c.bold &&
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
                flush_run();
                r.push_text(cell_to_utf8(c.ch), {px + kCellPadX, py}, kFontSize, fg,
                            c.bold ? FontStyle::MonoBold : FontStyle::Mono);
            }
            if (c.underline) {
                r.push_line({px, py + impl.char_h - 1.f},
                            {px + impl.char_w, py + impl.char_h - 1.f}, 1.f, fg);
            }
        }
        flush_run();
    }

    if (scrollback > 0) {
        const float track_h = term_area.h;
        const float visible_ratio = static_cast<float>(rows) / static_cast<float>(total_lines);
        const float bar_h = std::max(20.f, track_h * visible_ratio);
        const float max_scroll_px = track_h - bar_h;
        const float scroll_ratio = max_scroll > 0
                                       ? static_cast<float>(scroll_lines) / static_cast<float>(max_scroll)
                                       : 0.f;
        const Rect bar{term_area.right() - kScrollbarWidth,
                       term_area.y + max_scroll_px * (1.f - scroll_ratio),
                       kScrollbarWidth, bar_h};
        r.push_quad(bar, th.border_heavy, metrics::RADIUS_SM);
    }

    r.pop_clip();
    tab.screen->clear_dirty();
}

std::string TerminalView::selected_text() const {
    if (impl_->tabs.empty()) return {};
    return impl_->cur().selected_text();
}

bool TerminalView::handle_event(const InputEvent& ev, Rect bounds, PlatformWindow* window) {
    if (bounds.empty()) return false;
    auto& impl = *impl_;
    auto& tab = impl.cur();

    if (ev.type == InputEvent::Type::MouseMove) {
        impl.mouse = ev.pos;
        if (!tab.selecting) return false;
        const Rect inner{bounds.x + kTermPadX, bounds.y + kTabBarH + 2.f + kTermPadTop,
                         std::max(0.f, bounds.w - 2.f * kTermPadX),
                         std::max(0.f, bounds.h - kTabBarH - 2.f - kTermPadTop)};
        const auto at = impl.cell_under(tab, ev.pos, inner);
        if (at != tab.sel_to) tab.has_selection = true;
        tab.sel_to = at;
        return true;
    }

    if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
        if (impl.hit_send_chat.contains(ev.pos) && tab.has_selection) {
            const std::string sel = tab.selected_text();
            if (!sel.empty() && impl.on_send_to_chat) {
                impl.on_send_to_chat("```text\n" + sel + "\n```\n");
            }
            return true;
        }
        for (const auto& [rc, idx] : impl.hit_tab_close) {
            if (rc.contains(ev.pos)) {
                close_tab(idx);
                return true;
            }
        }
        for (const auto& [rc, idx] : impl.hit_tabs) {
            if (rc.contains(ev.pos)) {
                select_tab(idx);
                return true;
            }
        }
        if (impl.hit_add_tab.contains(ev.pos)) {
            new_tab();
            return true;
        }
    }

    Rect term_area{bounds.x, bounds.y + kTabBarH + 2.f, bounds.w,
                   std::max(0.f, bounds.h - kTabBarH - 2.f)};
    if (term_area.empty()) return false;
    Rect inner_area{term_area.x + kTermPadX, term_area.y + kTermPadTop,
                    std::max(0.f, term_area.w - 2.f * kTermPadX),
                    std::max(0.f, term_area.h - kTermPadTop)};

    switch (ev.type) {
        case InputEvent::Type::MouseDown:
            if (term_area.contains(ev.pos) || inner_area.contains(ev.pos)) {
                impl.focused = true;
                tab.has_selection = false;
                if (ev.button == 0) {
                    tab.selecting = true;
                    tab.sel_from = tab.sel_to = impl.cell_under(tab, ev.pos, inner_area);
                }
                return true;
            }
            impl.focused = false;
            return false;

        case InputEvent::Type::MouseUp: {
            const bool was = tab.selecting;
            tab.selecting = false;
            return was;
        }

        case InputEvent::Type::Scroll:
            if (!term_area.contains(ev.pos)) return false;
            tab.scroll_offset = std::clamp(tab.scroll_offset + ev.delta.y / impl.char_h,
                                           0.f, static_cast<float>(tab.screen->scrollback_size()));
            return true;

        case InputEvent::Type::KeyDown:
            if (!impl.focused) return false;
            if (ev.mods.cmd && ev.key == KeyCode::Char && window) {
                if (ev.codepoint == 'c' && tab.has_selection) {
                    window->clipboard_set(tab.selected_text());
                    return true;
                }
                if (ev.codepoint == 'v') {
                    std::string clip = window->clipboard_get();
                    std::erase_if(clip, [](char c) { return c == '\x1b'; });
                    std::replace(clip.begin(), clip.end(), '\n', '\r');
                    tab.scroll_offset = 0.f;
                    tab.pty.write_string(tab.screen->bracketed_paste() ? "\x1b[200~" + clip + "\x1b[201~" : clip);
                    return true;
                }
            }
            if (!ev.mods.cmd) tab.has_selection = false;
            tab.scroll_offset = 0.f;
            if (const std::string seq = key_to_escape(ev.key, ev.mods); !seq.empty()) {
                tab.pty.write_string(seq);
                return true;
            }
            if (ev.key == KeyCode::Space) {
                if (ev.mods.cmd) return false;
                if (ev.mods.ctrl) {
                    const char nul = '\0';
                    tab.pty.write_bytes(&nul, 1);
                }
                return true;
            }
            if (ev.key == KeyCode::Char) {
                if (ev.mods.cmd) return false;
                if (ev.mods.ctrl && ev.codepoint >= 'a' && ev.codepoint <= 'z') {
                    const char ctrl = static_cast<char>(ev.codepoint - 'a' + 1);
                    tab.pty.write_bytes(&ctrl, 1);
                    return true;
                }
                if (ev.codepoint >= 0x20 && !ev.mods.ctrl) return true;
            }
            return false;

        case InputEvent::Type::TextInput:
            if (!impl.focused) return false;
            tab.scroll_offset = 0.f;
            tab.pty.write_string(ev.text);
            return true;

        default:
            return false;
    }
}

}  // namespace greencode::ui::inspector
