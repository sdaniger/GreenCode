#include "internal.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

#include "greencode/ui/app.hpp"

namespace greencode::ui::inspector {

namespace {

constexpr float kFontSize = 12.f;
constexpr float kLineHeight = 18.f;
constexpr float kLineNumWidth = 44.f;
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

}  // namespace

struct FilePreview::Impl {
    AppState& state;
    std::filesystem::path cwd;
    std::filesystem::path file_path;
    std::vector<std::string> lines;
    bool loaded = false;
    bool is_binary = false;
    float scroll_y = 0.f;
    float scroll_x = 0.f;
    float char_w = 7.2f;
    size_t max_line_len = 0;
    MediaKind media = MediaKind::None;

    explicit Impl(AppState& s) : state(s) {}

    void load() {
        lines.clear();
        loaded = false;
        is_binary = false;
        max_line_len = 0;
        media = media_kind(file_path);
        if (file_path.empty() || media != MediaKind::None) return;

        std::error_code ec;
        auto sz = std::filesystem::file_size(file_path, ec);
        if (ec || sz > kMaxFileBytes) {
            is_binary = true;
            loaded = true;
            return;
        }

        std::ifstream in(file_path, std::ios::binary);
        if (!in) {
            is_binary = true;
            loaded = true;
            return;
        }

        // Quick binary check: read first 8KB and look for NUL bytes.
        char probe[8192];
        in.read(probe, sizeof(probe));
        std::streamsize got = in.gcount();
        for (std::streamsize i = 0; i < got; ++i) {
            if (probe[i] == '\0') {
                is_binary = true;
                loaded = true;
                return;
            }
        }
        in.clear();
        in.seekg(0);

        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            max_line_len = std::max(max_line_len, line.size());
            lines.push_back(std::move(line));
        }
        loaded = true;
    }
};

FilePreview::FilePreview(AppState& state) : impl_(std::make_unique<Impl>(state)) {}
FilePreview::~FilePreview() = default;

void FilePreview::open_file(const std::filesystem::path& path) {
    impl_->file_path = path;
    impl_->scroll_y = 0.f;
    impl_->scroll_x = 0.f;
    impl_->load();
}

void FilePreview::set_cwd(const std::filesystem::path& cwd) {
    impl_->cwd = cwd;
}

MediaKind FilePreview::media() const { return impl_->media; }
const std::filesystem::path& FilePreview::file() const { return impl_->file_path; }

void FilePreview::render(IRenderer& r, Rect bounds) {
    if (bounds.empty()) return;
    auto& th = r.theme();
    auto& impl = *impl_;

    // Measure mono char width.
    Size m = r.measure_text("M", kFontSize, FontStyle::Mono);
    if (m.w > 0.f) impl.char_w = m.w;

    // No internal breadcrumb or toolbar — the unified 40px sub-header
    // with breadcrumb and Open button is rendered by InspectorDock.
    // Code area fills the entire pane using code_block_bg.
    Rect code_area = bounds;
    code_area.y += 4.f;  // Small top padding below sub-header hairline.
    code_area.h -= 4.f;
    if (code_area.empty()) return;

    r.push_quad(code_area, th.code_block_bg, metrics::RADIUS_SM);
    r.push_clip(code_area);

    if (impl.file_path.empty()) {
        r.push_clipped_text("Select a file from the Explorer",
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

    if (impl.is_binary) {
        r.push_clipped_text("Binary file — preview unavailable",
                            code_area.inset(16.f), metrics::TEXT_UI_SM,
                            th.text_tertiary, FontStyle::Ui, true);
        r.pop_clip();
        return;
    }

    if (!impl.loaded) impl.load();

    int total_lines = static_cast<int>(impl.lines.size());
    int visible_lines = static_cast<int>(code_area.h / kLineHeight) + 1;
    int first_line = static_cast<int>(impl.scroll_y / kLineHeight);
    first_line = std::clamp(first_line, 0, std::max(0, total_lines - 1));

    float content_w = kLineNumWidth + static_cast<float>(impl.max_line_len) * impl.char_w + 16.f;
    float max_scroll_x = std::max(0.f, content_w - code_area.w);

    for (int i = 0; i < visible_lines; ++i) {
        int line_idx = first_line + i;
        if (line_idx >= total_lines) break;

        float ly = code_area.y + i * kLineHeight - (impl.scroll_y - first_line * kLineHeight);
        if (ly + kLineHeight < code_area.y) continue;
        if (ly > code_area.bottom()) break;

        const std::string& line = impl.lines[static_cast<size_t>(line_idx)];

        // Line number (right-aligned in gutter, fixed position).
        Rect gutter = {code_area.x, ly, kLineNumWidth, kLineHeight};
        std::string num = std::to_string(line_idx + 1);
        Size ns = r.measure_text(num, metrics::TEXT_UI_2XS, FontStyle::Mono);
        r.push_text(num, {gutter.right() - ns.w - 8.f, ly + 3.f},
                    metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Mono);

        // Code text (horizontally scrolled).
        float tx = code_area.x + kLineNumWidth - impl.scroll_x;
        Rect text_clip = {code_area.x + kLineNumWidth, ly,
                          code_area.w - kLineNumWidth, kLineHeight};
        r.push_clip(text_clip);
        Color tc = syntax_tint_color(line, th);
        r.push_text(line, {tx + 8.f, ly + 2.f}, kFontSize, tc, FontStyle::Mono);
        r.pop_clip();
    }

    // Vertical scrollbar.
    if (total_lines * kLineHeight > code_area.h) {
        float track_h = code_area.h;
        float content_h = total_lines * kLineHeight;
        float bar_h = std::max(20.f, track_h * track_h / content_h);
        float max_scroll_px = track_h - bar_h;
        float max_scroll = content_h - track_h;
        float ratio = max_scroll > 0 ? impl.scroll_y / max_scroll : 0.f;
        Rect bar = {code_area.right() - 6.f, code_area.y + max_scroll_px * ratio,
                    6.f, bar_h};
        r.push_quad(bar, th.border_heavy, metrics::RADIUS_SM);
    }

    // Horizontal scrollbar.
    if (max_scroll_x > 0.f) {
        float track_w = code_area.w - kLineNumWidth;
        float bar_w = std::max(20.f, track_w * track_w / content_w);
        float max_scroll_px = track_w - bar_w;
        float ratio = max_scroll_x > 0 ? impl.scroll_x / max_scroll_x : 0.f;
        Rect bar = {code_area.x + kLineNumWidth + max_scroll_px * ratio,
                    code_area.bottom() - 6.f, bar_w, 6.f};
        r.push_quad(bar, th.border_heavy, metrics::RADIUS_SM);
    }

    r.pop_clip();
}

bool FilePreview::handle_event(const InputEvent& ev, Rect bounds) {
    if (bounds.empty()) return false;
    auto& impl = *impl_;

    Rect code_area = bounds;
    code_area.y += 4.f;
    code_area.h -= 4.f;
    if (code_area.empty()) return false;

    switch (ev.type) {
        case InputEvent::Type::Scroll: {
            if (!code_area.contains(ev.pos)) return false;
            if (ev.mods.shift || ev.mods.cmd) {
                // Horizontal scroll.
                impl.scroll_x -= ev.delta.y;
                float content_w = kLineNumWidth +
                    static_cast<float>(impl.max_line_len) * impl.char_w + 16.f;
                float max_sx = std::max(0.f, content_w - code_area.w);
                impl.scroll_x = std::clamp(impl.scroll_x, 0.f, max_sx);
            } else {
                impl.scroll_y -= ev.delta.y;
                float max_sy = std::max(0.f,
                    static_cast<float>(impl.lines.size()) * kLineHeight - code_area.h);
                impl.scroll_y = std::clamp(impl.scroll_y, 0.f, max_sy);
            }
            return true;
        }

        default:
            return false;
    }
}

}  // namespace greencode::ui::inspector
