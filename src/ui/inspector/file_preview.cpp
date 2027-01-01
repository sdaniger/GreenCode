#include "internal.hpp"

#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>

#include "../chat/internal.hpp"
#include "../shell/internal.hpp"
#include "greencode/core/session.hpp"
#include "greencode/ui/app.hpp"

namespace greencode::ui::inspector {

namespace {

constexpr float kFontSize = 12.f;
constexpr float kLineHeight = 18.f;
constexpr float kLineNumWidth = 44.f;
constexpr float kConflictH = 36.f;
constexpr size_t kMaxFileBytes = 4 * 1024 * 1024;  // 4MB cap

// Very lightweight syntax tinting: returns a color for a line based on simple heuristics.
Color syntax_tint_color(std::string_view line, const Theme& th) {
    // Strip leading whitespace.
    size_t start = line.find_first_not_of(" \t");
    if (start == std::string_view::npos) return th.text_secondary;
    std::string_view trimmed = line.substr(start);

    if (trimmed.rfind("//", 0) == 0 || trimmed.rfind("#", 0) == 0 ||
        trimmed.rfind("/*", 0) == 0 || trimmed.rfind("*", 0) == 0) {
        return th.text_tertiary;  // comments
    }
    if (trimmed.rfind("\"", 0) == 0 || trimmed.rfind("'", 0) == 0) {
        return th.success;  // strings
    }
    // Keywords (very small set for tinting).
    static const char* kKeywords[] = {
        "int ", "void ", "return ", "if ", "else ", "for ", "while ",
        "class ", "struct ", "namespace ", "template", "typename ",
        "const ", "static ", "auto ", "bool ", "true", "false",
        "nullptr", "void", "char ", "float ", "double ", "uint",
        "import ", "from ", "def ", "function ", "let ", "var ",
        "func ", "package ", "public ", "private ", "protected ",
    };
    for (const char* kw : kKeywords) {
        if (trimmed.rfind(kw, 0) == 0) return th.purple;
    }
    if (trimmed.rfind("#include", 0) == 0 || trimmed.rfind("#define", 0) == 0 ||
        trimmed.rfind("#ifdef", 0) == 0 || trimmed.rfind("#ifndef", 0) == 0 ||
        trimmed.rfind("#pragma", 0) == 0) {
        return th.warning;  // preprocessor
    }
    return th.foreground;
}

bool word_byte(char c) {
    const auto u = static_cast<unsigned char>(c);
    return u >= 0x80 || std::isalnum(u) != 0 || c == '_';
}

std::vector<std::string> split_lines(std::string_view text) {
    std::vector<std::string> out;
    size_t pos = 0;
    for (size_t nl; (nl = text.find('\n', pos)) != std::string_view::npos; pos = nl + 1)
        out.emplace_back(text.substr(pos, nl - pos));
    out.emplace_back(text.substr(pos));
    return out;
}

// What the disk held when the text was read; any difference means someone
// else (usually an agent) wrote the file since.
struct DiskStamp {
    std::filesystem::file_time_type time{};
    std::uintmax_t size = 0;
    bool exists = false;
    bool operator==(const DiskStamp&) const = default;

    static DiskStamp of(const std::filesystem::path& path) {
        DiskStamp s;
        std::error_code ec;
        s.size = std::filesystem::file_size(path, ec);
        if (ec) return {};
        s.time = std::filesystem::last_write_time(path, ec);
        s.exists = !ec;
        return s;
    }
};

}  // namespace

struct FilePreview::Impl {
    // Content-space position: line index + byte offset within the line, so
    // scrolling never invalidates it.
    struct Pos {
        int line = 0;
        size_t off = 0;
        auto operator<=>(const Pos&) const = default;
    };
    struct Edit {
        Pos at;
        std::string removed;
        std::string inserted;
    };
    struct Buffer {
        std::vector<std::string> lines;  // split at '\n'; joins back losslessly
        uint64_t disk_hash = 0;          // FNV-1a hash of contents as last read or written
        size_t disk_size = 0;
        DiskStamp stamp;
        bool crlf = false;  // every line ends \r\n; mixed files keep '\r' in the text
        bool loaded = false;
        bool readable = false;
        bool dirty = false;
        bool conflict = false;
        std::string notice;
        float scroll_y = 0.f;
        float scroll_x = 0.f;
        size_t max_line_len = 0;
        Pos anchor;
        Pos cursor;
        std::vector<Edit> undo;
        std::vector<Edit> redo;
    };

    static uint64_t fnv1a_bytes(std::string_view s) noexcept {
        uint64_t h = 1469598103934665603ull;
        for (unsigned char c : s) {
            h ^= c;
            h *= 1099511628211ull;
        }
        return h;
    }

    static std::pair<uint64_t, size_t> buffer_sig(const Buffer& buf) noexcept {
        uint64_t h = 1469598103934665603ull;
        size_t total = 0;
        const std::string_view sep = buf.crlf ? "\r\n" : "\n";
        for (size_t i = 0; i < buf.lines.size(); ++i) {
            if (i > 0) {
                for (unsigned char c : sep) {
                    h ^= c;
                    h *= 1099511628211ull;
                }
                total += sep.size();
            }
            for (unsigned char c : buf.lines[i]) {
                h ^= c;
                h *= 1099511628211ull;
            }
            total += buf.lines[i].size();
        }
        return {h, total};
    }

    AppState& state;
    std::filesystem::path cwd;
    std::filesystem::path file_path;
    Buffer b;
    std::map<std::filesystem::path, Buffer> parked;  // unsaved files in other tabs
    float char_w = 7.2f;
    MediaKind media = MediaKind::None;
    bool selecting = false;
    bool focused = false;
    bool reveal = false;      // scroll the caret into view on the next frame
    bool merge_typing = false;
    float goal_x = -1.f;      // column kept across vertical moves
    int page_lines = 20;
    std::string marked;       // IME composition
    IRenderer* renderer = nullptr;  // set by render(); used for hit-testing
    Rect hit_reload{};
    Rect hit_overwrite{};

    explicit Impl(AppState& s) : state(s) {}

    bool has_selection() const { return b.anchor != b.cursor; }
    Pos lo() const { return std::min(b.anchor, b.cursor); }
    Pos hi() const { return std::max(b.anchor, b.cursor); }
    const std::string& line(int i) const { return b.lines[static_cast<size_t>(i)]; }
    int last_line() const { return static_cast<int>(b.lines.size()) - 1; }
    bool editable() const { return b.readable && media == MediaKind::None; }

    Rect code_area(Rect bounds) const {
        const float top = 4.f + (b.conflict ? kConflictH : 0.f);
        return {bounds.x, bounds.y + top, bounds.w, std::max(0.f, bounds.h - top)};
    }

    Pos clamp(Pos p) const {
        p.line = std::clamp(p.line, 0, std::max(0, last_line()));
        p.off = b.lines.empty() ? 0 : std::min(p.off, line(p.line).size());
        return p;
    }

    Pos hit_test(Point pos, Rect area) const {
        if (b.lines.empty() || !renderer) return {};
        Pos out;
        out.line = std::clamp(static_cast<int>((pos.y - area.y + b.scroll_y) / kLineHeight), 0,
                              last_line());
        const float text_x = area.x + kLineNumWidth - b.scroll_x + 8.f;
        out.off = renderer->char_offset_at_x(line(out.line), kFontSize, FontStyle::Mono,
                                             pos.x - text_x);
        return out;
    }

    float x_of(Pos p) const {
        if (!renderer) return 0.f;
        return renderer->measure_text(std::string_view(line(p.line)).substr(0, p.off), kFontSize,
                                      FontStyle::Mono).w;
    }

    std::string range_text(Pos a, Pos z) const {
        if (a.line == z.line) return line(a.line).substr(a.off, z.off - a.off);
        std::string out = line(a.line).substr(a.off);
        for (int i = a.line + 1; i < z.line; ++i) out += '\n' + line(i);
        return out + '\n' + line(z.line).substr(0, z.off);
    }

    std::string serialize() const {
        std::string out;
        out.reserve(b.disk_size + 64);
        for (size_t i = 0; i < b.lines.size(); ++i) {
            if (i > 0) out += b.crlf ? "\r\n" : "\n";
            out += b.lines[i];
        }
        return out;
    }

    void set_dirty(bool dirty) {
        b.dirty = dirty;
        if (dirty) state.unsaved_files.insert(file_path);
        else state.unsaved_files.erase(file_path);
    }

    // The one place text changes. Returns the end of the inserted text.
    Pos splice(Pos a, Pos z, std::string_view text) {
        std::vector<std::string> parts = split_lines(text);
        const size_t end_off = parts.back().size() + (parts.size() == 1 ? a.off : 0);
        const Pos end{a.line + static_cast<int>(parts.size()) - 1, end_off};
        parts.front().insert(0, line(a.line), 0, a.off);
        parts.back() += line(z.line).substr(z.off);
        for (const auto& part : parts) b.max_line_len = std::max(b.max_line_len, part.size());
        const auto first = b.lines.begin() + a.line;
        b.lines.insert(b.lines.erase(first, b.lines.begin() + z.line + 1),
                       std::make_move_iterator(parts.begin()), std::make_move_iterator(parts.end()));
        return end;
    }

    void edit(Pos a, Pos z, std::string text, bool typing = false) {
        if (a == z && text.empty()) return;
        std::string removed = range_text(a, z);
        const Pos end = splice(a, z, text);
        const bool merge = typing && merge_typing && removed.empty() && !b.undo.empty();
        if (merge) b.undo.back().inserted += text;
        else b.undo.push_back({a, std::move(removed), std::move(text)});
        b.redo.clear();
        merge_typing = typing;
        b.anchor = b.cursor = end;
        goal_x = -1.f;
        reveal = true;
        set_dirty(true);
    }

    void type(std::string_view text, bool typing = false) {
        std::string clean;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\r') {
                if (i + 1 >= text.size() || text[i + 1] != '\n') clean += '\n';
            } else {
                clean += text[i];
            }
        }
        if (has_selection()) typing = false;
        edit(lo(), hi(), std::move(clean), typing);
    }

    static Pos end_of(Pos at, std::string_view text) {
        const auto last = text.rfind('\n');
        if (last == std::string_view::npos) return {at.line, at.off + text.size()};
        return {at.line + static_cast<int>(std::count(text.begin(), text.end(), '\n')),
                text.size() - last - 1};
    }

    void step_history(std::vector<Edit>& from, std::vector<Edit>& to) {
        if (from.empty()) return;
        Edit e = std::move(from.back());
        from.pop_back();
        b.cursor = splice(e.at, end_of(e.at, e.inserted), e.removed);
        b.anchor = b.cursor;
        std::swap(e.removed, e.inserted);
        to.push_back(std::move(e));
        merge_typing = false;
        goal_x = -1.f;
        reveal = true;
        const auto sig = buffer_sig(b);
        set_dirty(sig.first != b.disk_hash || sig.second != b.disk_size);
    }

    Pos step(Pos p, int dir, bool by_word) const {
        if (dir < 0) {
            if (p.off == 0) return p.line == 0 ? p : Pos{p.line - 1, line(p.line - 1).size()};
            const std::string& s = line(p.line);
            if (!by_word) return {p.line, chat::utf8_prev(s, p.off)};
            while (p.off > 0 && !word_byte(s[p.off - 1])) --p.off;
            while (p.off > 0 && word_byte(s[p.off - 1])) --p.off;
            return p;
        }
        const std::string& s = line(p.line);
        if (p.off >= s.size()) return p.line == last_line() ? p : Pos{p.line + 1, 0};
        if (!by_word) return {p.line, chat::utf8_next(s, p.off)};
        while (p.off < s.size() && !word_byte(s[p.off])) ++p.off;
        while (p.off < s.size() && word_byte(s[p.off])) ++p.off;
        return p;
    }

    void move_to(Pos p, bool extend) {
        b.cursor = clamp(p);
        if (!extend) b.anchor = b.cursor;
        merge_typing = false;
        goal_x = -1.f;
        reveal = true;
    }

    void move_lines(int delta, bool extend) {
        if (!renderer) return;
        const float x = goal_x >= 0.f ? goal_x : x_of(b.cursor);
        const int target = b.cursor.line + delta;
        if (target < 0) return move_to({0, 0}, extend);
        if (target > last_line()) return move_to({last_line(), line(last_line()).size()}, extend);
        move_to({target, renderer->char_offset_at_x(line(target), kFontSize, FontStyle::Mono, x)},
                extend);
        goal_x = x;
    }

    void discard_marked() {
        if (marked.empty()) return;
        marked.clear();
        if (state.window) state.window->discard_ime_marked_text();
    }

    void load() {
        b = Buffer{};
        merge_typing = false;
        marked.clear();
        media = media_kind(file_path);
        set_dirty(false);
        if (file_path.empty() || media != MediaKind::None) return;
        b.loaded = true;
        b.stamp = DiskStamp::of(file_path);
        if (!b.stamp.exists) {
            b.notice = tr(state, "Unable to read file", "ファイルを読み込めません");
            return;
        }
        if (b.stamp.size > kMaxFileBytes) {
            b.notice = tr(state, "File too large to preview (4 MB limit)",
                          "ファイルが大きすぎてプレビューできません（上限 4 MB）");
            return;
        }
        std::ifstream in(file_path, std::ios::binary);
        std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (!in && !in.eof()) {
            b.notice = tr(state, "Unable to read file", "ファイルを読み込めません");
            return;
        }
        if (raw.find('\0') != std::string::npos) {
            b.notice = tr(state, "Binary file — preview unavailable",
                          "バイナリファイルのためプレビューできません");
            return;
        }
        b.lines = split_lines(raw);
        b.crlf = b.lines.size() > 1 &&
                 std::all_of(b.lines.begin(), b.lines.end() - 1, [](const std::string& l) {
                     return !l.empty() && l.back() == '\r';
                 });
        if (b.crlf)
            for (size_t i = 0; i + 1 < b.lines.size(); ++i) b.lines[i].pop_back();
        for (const auto& l : b.lines) b.max_line_len = std::max(b.max_line_len, l.size());
        b.disk_hash = fnv1a_bytes(raw);
        b.disk_size = raw.size();
        b.readable = true;
    }

    // Picks up writes by agents: clean text reloads in place, edited text asks.
    void check_disk() {
        // Closing a tab with its edits discarded only clears the shared set.
        if (b.dirty && state.unsaved_files.count(file_path) == 0) load();
        if (!b.loaded || b.conflict) return;
        const DiskStamp now = DiskStamp::of(file_path);
        if (now == b.stamp) return;
        if (b.dirty) {
            b.conflict = true;
            return;
        }
        const Pos cursor = b.cursor;
        const float sx = b.scroll_x, sy = b.scroll_y;
        load();
        b.scroll_x = sx;
        b.scroll_y = sy;
        b.anchor = b.cursor = clamp(cursor);
    }

    bool handle_key(const InputEvent& ev);
};

FilePreview::FilePreview(AppState& state) : impl_(std::make_unique<Impl>(state)) {}
FilePreview::~FilePreview() = default;

void FilePreview::open_file(const std::filesystem::path& path) {
    auto& impl = *impl_;
    const bool keep = impl.b.dirty && impl.state.unsaved_files.count(impl.file_path) != 0;
    if (keep && path == impl.file_path) return;  // never reload over unsaved edits
    if (keep) impl.parked[impl.file_path] = std::move(impl.b);
    std::erase_if(impl.parked, [&](const auto& entry) {
        return impl.state.unsaved_files.count(entry.first) == 0;
    });
    impl.discard_marked();
    impl.selecting = false;
    impl.focused = false;
    impl.merge_typing = false;
    impl.goal_x = -1.f;
    impl.file_path = path;
    if (auto it = impl.parked.find(path); it != impl.parked.end()) {
        impl.b = std::move(it->second);
        impl.parked.erase(it);
        impl.media = MediaKind::None;
    } else {
        impl.load();
    }
}

void FilePreview::show_line(int line_1based) {
    if (line_1based <= 0 || !impl_->editable()) return;
    impl_->move_to({line_1based - 1, 0}, false);
    impl_->b.scroll_y = std::max(0.f, static_cast<float>(line_1based - 6) * kLineHeight);
}

std::string FilePreview::text() const { return impl_->serialize(); }
bool FilePreview::dirty() const { return impl_->b.dirty; }

bool FilePreview::save(bool overwrite) {
    auto& impl = *impl_;
    auto& b = impl.b;
    if (!impl.editable()) return false;
    if (!impl.marked.empty()) return false;
    if (!b.dirty) return true;
    if (!overwrite && !(DiskStamp::of(impl.file_path) == b.stamp)) {
        b.conflict = true;
        return false;
    }
    // Write through a symlink instead of replacing the link itself.
    std::error_code ec;
    std::filesystem::path target = std::filesystem::canonical(impl.file_path, ec);
    if (ec) target = impl.file_path;
    std::string out = impl.serialize();
    if (!replace_file_contents(target, out)) {
        impl.state.push_toast(tr(impl.state, "Could not save", "保存できませんでした"),
                              impl.file_path.filename().string(), true);
        return false;
    }
    b.disk_hash = Impl::fnv1a_bytes(out);
    b.disk_size = out.size();
    b.stamp = DiskStamp::of(impl.file_path);
    b.conflict = false;
    impl.merge_typing = false;
    impl.set_dirty(false);
    ++impl.state.files_revision;
    return true;
}

bool FilePreview::capture_input() const { return impl_->focused || impl_->selecting; }

void FilePreview::unfocus() {
    impl_->focused = false;
    impl_->selecting = false;
    impl_->discard_marked();
    impl_->b.anchor = impl_->b.cursor;
}

void FilePreview::set_cwd(const std::filesystem::path& cwd) { impl_->cwd = cwd; }

MediaKind FilePreview::media() const { return impl_->media; }
const std::filesystem::path& FilePreview::file() const { return impl_->file_path; }

void FilePreview::render(IRenderer& r, Rect bounds) {
    if (bounds.empty()) return;
    auto& th = r.theme();
    auto& impl = *impl_;
    impl.renderer = &r;
    impl.hit_reload = impl.hit_overwrite = Rect{};
    impl.check_disk();
    auto& b = impl.b;

    Size m = r.measure_text("M", kFontSize, FontStyle::Mono);
    if (m.w > 0.f) impl.char_w = m.w;

    if (b.conflict) {
        const Rect bar{bounds.x, bounds.y, bounds.w, kConflictH};
        const char* keep = tr(impl.state, "Keep mine", "自分の版で保存");
        const char* load = tr(impl.state, "Load theirs", "読み込み直す");
        float x = bar.right() - 10.f;
        auto button = [&](const char* label, bool main) {
            const float w = r.measure_text(label, metrics::TEXT_UI_XS, FontStyle::UiMedium).w;
            const Rect rc{x - w - 18.f, bar.y + 6.f, w + 18.f, 24.f};
            r.push_quad(rc, main ? th.accent : th.btn_secondary_bg, 6.f);
            r.push_clipped_text(label, {rc.x + 9.f, rc.y, w + 2.f, rc.h}, metrics::TEXT_UI_XS,
                                main ? th.on_accent() : th.foreground, FontStyle::UiMedium, true);
            x = rc.x - 6.f;
            return rc;
        };
        impl.hit_overwrite = button(keep, false);
        impl.hit_reload = button(load, false);
        r.draw_icon(IconId::AlertCircle, {bar.x + 12.f, bar.y + 11.f, 14.f, 14.f}, th.warning);
        const float w = std::max(0.f, x - bar.x - 34.f);
        r.push_clipped_text(shell::ellipsize(r, tr(impl.state, "Changed on disk", "ディスク上で変更されました"),
                                             w, metrics::TEXT_UI_XS, FontStyle::Ui),
                            {bar.x + 32.f, bar.y, w, bar.h}, metrics::TEXT_UI_XS, th.foreground,
                            FontStyle::Ui, true);
    }

    const Rect code_area = impl.code_area(bounds);
    if (code_area.empty()) return;

    r.push_clip(code_area);

    if (impl.file_path.empty()) {
        r.push_clipped_text(tr(impl.state, "Select a file from Files", "ファイルを選んでください"),
                            code_area.inset(16.f), metrics::TEXT_UI_SM,
                            th.text_tertiary, FontStyle::Ui, true);
        r.pop_clip();
        return;
    }

    if (impl.media != MediaKind::None) {
        // Checkerboard backdrop; the native image/video view is placed on top
        // of this rect by the platform layer (see InspectorDock::media_view).
        constexpr float kCell = 10.f;
        const Color light = th.surface_divider;
        for (float y = code_area.y; y < code_area.bottom(); y += kCell) {
            const int row = static_cast<int>((y - code_area.y) / kCell);
            for (float x = code_area.x + ((row & 1) ? kCell : 0.f); x < code_area.right();
                 x += kCell * 2.f) {
                r.push_quad({x, y, kCell, kCell}, light);
            }
        }
        r.pop_clip();
        return;
    }

    if (!b.readable) {
        r.push_clipped_text(b.notice, code_area.inset(16.f), metrics::TEXT_UI_SM,
                            th.text_tertiary, FontStyle::Ui, true);
        r.pop_clip();
        return;
    }

    const int total_lines = static_cast<int>(b.lines.size());
    const float text_w = code_area.w - kLineNumWidth;
    const float content_w =
        kLineNumWidth + static_cast<float>(b.max_line_len) * impl.char_w + 16.f;
    const float content_h = static_cast<float>(total_lines) * kLineHeight;
    const float max_scroll_x = std::max(0.f, content_w - code_area.w);
    const float max_scroll_y = std::max(0.f, content_h - code_area.h);
    impl.page_lines = std::max(1, static_cast<int>(code_area.h / kLineHeight) - 1);

    const float caret_x = impl.x_of(b.cursor) +
        (impl.marked.empty() ? 0.f : r.measure_text(impl.marked, kFontSize, FontStyle::Mono).w);
    if (impl.reveal) {
        impl.reveal = false;
        const float top = static_cast<float>(b.cursor.line) * kLineHeight;
        b.scroll_y = std::clamp(b.scroll_y, top + kLineHeight - code_area.h, top);
        b.scroll_x = std::clamp(b.scroll_x, caret_x + 24.f - text_w, caret_x);
    }
    b.scroll_y = std::clamp(b.scroll_y, 0.f, max_scroll_y);
    b.scroll_x = std::clamp(b.scroll_x, 0.f, std::max(max_scroll_x, caret_x + 24.f - text_w));

    const int visible_lines = static_cast<int>(code_area.h / kLineHeight) + 2;
    const int first_line = std::clamp(static_cast<int>(b.scroll_y / kLineHeight), 0, total_lines - 1);
    const float tx = code_area.x + kLineNumWidth - b.scroll_x + 8.f;
    const auto lo = impl.lo();
    const auto hi = impl.hi();

    for (int line_idx = first_line; line_idx < std::min(total_lines, first_line + visible_lines);
         ++line_idx) {
        const float ly = code_area.y + static_cast<float>(line_idx) * kLineHeight - b.scroll_y;
        const std::string& line = impl.line(line_idx);
        const bool current = impl.focused && line_idx == b.cursor.line;

        // Line number (right-aligned in gutter, fixed position).
        const std::string num = std::to_string(line_idx + 1);
        const Size ns = r.measure_text(num, metrics::TEXT_UI_2XS, FontStyle::Mono);
        r.push_text(num, {code_area.x + kLineNumWidth - ns.w - 8.f, ly + 3.f}, metrics::TEXT_UI_2XS,
                    current ? th.text_secondary : th.text_tertiary, FontStyle::Mono);

        // Code text (horizontally scrolled).
        r.push_clip({code_area.x + kLineNumWidth, ly, text_w, kLineHeight});
        if (impl.has_selection() && line_idx >= lo.line && line_idx <= hi.line) {
            const float x0 = line_idx == lo.line ? impl.x_of(lo) : 0.f;
            // A selected line break shows as a short stub past the text.
            const float x1 = line_idx == hi.line ? impl.x_of(hi)
                                                 : impl.x_of({line_idx, line.size()}) + 5.f;
            if (x1 > x0) {
                r.push_quad({tx + x0, ly, x1 - x0, kLineHeight}, th.accent.with_alpha(0.25f));
            }
        }
        const Color tc = syntax_tint_color(line, th);
        if (current && !impl.marked.empty()) {
            std::string shown = line;
            shown.insert(b.cursor.off, impl.marked);
            r.push_text(shown, {tx, ly + 2.f}, kFontSize, tc, FontStyle::Mono);
            const float mx = impl.x_of(b.cursor);
            r.push_quad({tx + mx, ly + kLineHeight - 2.f, caret_x - mx, 1.f}, th.foreground);
        } else {
            r.push_text(line, {tx, ly + 2.f}, kFontSize, tc, FontStyle::Mono);
        }
        if (current) {
            // Steady, not blinking: an idle editor must not keep redrawing.
            const Rect caret{tx + caret_x, ly + 1.f, 1.5f, kLineHeight - 2.f};
            r.push_quad(caret, th.foreground);
            if (impl.state.window) impl.state.window->set_ime_rect(caret);
        }
        r.pop_clip();
    }

    if (max_scroll_y > 0.f) {
        const float bar_h = std::max(20.f, code_area.h * code_area.h / content_h);
        r.push_quad({code_area.right() - 6.f,
                     code_area.y + (code_area.h - bar_h) * b.scroll_y / max_scroll_y, 6.f, bar_h},
                    th.border_heavy, metrics::RADIUS_SM);
    }
    if (max_scroll_x > 0.f) {
        const float bar_w = std::max(20.f, text_w * text_w / content_w);
        const float ratio = std::min(1.f, b.scroll_x / max_scroll_x);
        r.push_quad({code_area.x + kLineNumWidth + (text_w - bar_w) * ratio,
                     code_area.bottom() - 6.f, bar_w, 6.f},
                    th.border_heavy, metrics::RADIUS_SM);
    }

    r.pop_clip();
}

bool FilePreview::Impl::handle_key(const InputEvent& ev) {
    const Modifiers& m = ev.mods;
    if (!marked.empty()) {  // the IME owns the keys while composing
        if (ev.key == KeyCode::Escape) discard_marked();
        return true;
    }
    if (m.cmd && ev.key == KeyCode::Char) {
        switch (ev.codepoint) {
            case 'a':
                b.anchor = {0, 0};
                b.cursor = {last_line(), line(last_line()).size()};
                return true;
            case 'c':
            case 'x':
                if (has_selection()) {
                    if (state.window) state.window->clipboard_set(range_text(lo(), hi()));
                    if (ev.codepoint == 'x') edit(lo(), hi(), "");
                }
                return true;
            case 'v':
                if (state.window) {
                    const std::string clip = state.window->clipboard_get();
                    if (!clip.empty()) type(clip);
                }
                return true;
            case 'z':
                if (m.shift) step_history(b.redo, b.undo);
                else step_history(b.undo, b.redo);
                return true;
            default:
                return true;  // not for the composer either while editing here
        }
    }
    if (m.ctrl) return true;

    const int end = last_line();
    switch (ev.key) {
        case KeyCode::Enter: {
            const std::string& cur = line(lo().line);
            const size_t indent = std::min(cur.find_first_not_of(" \t"), cur.size());
            type("\n" + cur.substr(0, std::min(indent, lo().off)));
            return true;
        }
        case KeyCode::Tab: {
            const bool tabs = std::any_of(b.lines.begin(), b.lines.end(), [](const std::string& l) {
                return !l.empty() && l[0] == '\t';
            });
            if (!m.shift && !m.cmd && !m.alt) type(tabs ? "\t" : "    ");
            return true;
        }
        case KeyCode::Backspace:
        case KeyCode::Delete: {
            Pos to = b.cursor;
            const int dir = ev.key == KeyCode::Backspace ? -1 : 1;
            if (!has_selection()) {
                to = m.cmd ? Pos{to.line, dir < 0 ? 0 : line(to.line).size()} : step(to, dir, m.alt);
                edit(std::min(to, b.cursor), std::max(to, b.cursor), "");
            } else {
                edit(lo(), hi(), "");
            }
            return true;
        }
        case KeyCode::Left:
        case KeyCode::Right: {
            const int dir = ev.key == KeyCode::Left ? -1 : 1;
            if (m.cmd) move_to({b.cursor.line, dir < 0 ? 0 : line(b.cursor.line).size()}, m.shift);
            else if (has_selection() && !m.shift && !m.alt) move_to(dir < 0 ? lo() : hi(), false);
            else move_to(step(b.cursor, dir, m.alt), m.shift);
            return true;
        }
        case KeyCode::Up:
        case KeyCode::Down:
            if (m.cmd) move_to(ev.key == KeyCode::Up ? Pos{0, 0} : Pos{end, line(end).size()}, m.shift);
            else move_lines(ev.key == KeyCode::Up ? -1 : 1, m.shift);
            return true;
        case KeyCode::PageUp: move_lines(-page_lines, m.shift); return true;
        case KeyCode::PageDown: move_lines(page_lines, m.shift); return true;
        case KeyCode::Home: move_to({b.cursor.line, 0}, m.shift); return true;
        case KeyCode::End: move_to({b.cursor.line, line(b.cursor.line).size()}, m.shift); return true;
        case KeyCode::Escape:
            if (has_selection()) b.anchor = b.cursor;
            else focused = false;
            return true;
        default:
            return true;  // printable keys arrive again as TextInput
    }
}

bool FilePreview::handle_event(const InputEvent& ev, Rect bounds) {
    if (bounds.empty()) return false;
    auto& impl = *impl_;
    auto& b = impl.b;
    const Rect code_area = impl.code_area(bounds);

    switch (ev.type) {
        case InputEvent::Type::MouseDown: {
            if (ev.button != 0) return false;
            if (impl.hit_reload.contains(ev.pos)) {
                impl.load();
                return true;
            }
            if (impl.hit_overwrite.contains(ev.pos)) {
                (void)save(true);
                return true;
            }
            if (!code_area.contains(ev.pos)) {
                impl.focused = false;
                return false;
            }
            if (impl.file_path.empty() || !impl.editable()) return false;
            impl.discard_marked();
            impl.focused = true;
            impl.selecting = ev.click_count < 2;
            impl.merge_typing = false;
            impl.goal_x = -1.f;
            b.cursor = impl.hit_test(ev.pos, code_area);
            if (!ev.mods.shift) b.anchor = b.cursor;
            if (ev.click_count >= 2) {  // double-click takes the word
                const std::string& s = impl.line(b.cursor.line);
                while (b.anchor.off > 0 && word_byte(s[b.anchor.off - 1])) --b.anchor.off;
                while (b.cursor.off < s.size() && word_byte(s[b.cursor.off])) ++b.cursor.off;
            }
            return true;
        }

        case InputEvent::Type::MouseMove:
            if (!impl.selecting) return false;
            b.cursor = impl.hit_test(ev.pos, code_area);
            if (!code_area.contains(ev.pos)) impl.reveal = true;
            return true;

        case InputEvent::Type::MouseUp: {
            const bool was = impl.selecting;
            impl.selecting = false;
            return was;
        }

        case InputEvent::Type::KeyDown:
            if (!impl.focused || !impl.editable()) return false;
            if (ev.mods.cmd && ev.key == KeyCode::Char && ev.codepoint == 's') {
                (void)save();
                return true;
            }
            return impl.handle_key(ev);

        case InputEvent::Type::TextInput:
            if (!impl.focused || !impl.editable()) return false;
            impl.marked.clear();
            impl.type(ev.text, /*typing=*/true);
            return true;

        case InputEvent::Type::ImeMarkedText:
            if (!impl.focused || !impl.editable()) return false;
            if (!ev.text.empty() && impl.has_selection()) impl.edit(impl.lo(), impl.hi(), "");
            impl.marked = ev.text;
            impl.reveal = true;
            return true;

        case InputEvent::Type::ImeUnmark: {
            if (!impl.focused || !impl.editable()) return false;
            const std::string text = std::exchange(impl.marked, {});
            if (!text.empty()) impl.type(text, /*typing=*/true);
            return true;
        }

        case InputEvent::Type::Scroll:
            if (!code_area.contains(ev.pos)) return false;
            // render() clamps both against the current content.
            if (ev.mods.shift || ev.mods.cmd) b.scroll_x -= ev.delta.y;
            else {
                b.scroll_y -= ev.delta.y;
                b.scroll_x -= ev.delta.x;
            }
            return true;

        default:
            return false;
    }
}

}  // namespace greencode::ui::inspector
