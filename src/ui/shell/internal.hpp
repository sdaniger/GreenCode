#pragma once

// Shared layout constants, hit regions, frame geometry, and the ShellView::Impl
// definition for the Synara-style desktop shell (TopStrip, Rail, Sidebar, Command
// Palette, Toast Stack, Shortcuts Modal). Included by every TU under src/ui/shell/.
//
// Rendering is immediate-mode: render_frame/render_overlays recompute `hits` every
// frame and handle_event hit-tests against the most recent frame's regions.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/ui/app.hpp"

namespace greencode::ui {
namespace shell {

// ---------------------------------------------------------------------------
// Layout constants (Synara proportions; complements metrics:: in engine.hpp)
// ---------------------------------------------------------------------------

inline constexpr float kTopButtonSize = 28.f;
inline constexpr float kTopButtonGap = 4.f;
inline constexpr float kTopStripPadRight = 12.f;

inline constexpr float kTabHeight = 28.f;
inline constexpr float kTabRadius = 8.f;
inline constexpr float kTabMaxWidth = 200.f;
inline constexpr float kTabMinWidth = 120.f;
inline constexpr float kTabGap = 4.f;

inline constexpr float kRailButtonSize = 36.f;
inline constexpr float kRailButtonRadius = 8.f;
inline constexpr float kRailStackGap = 10.f;
inline constexpr float kRailPadTop = 10.f;
inline constexpr float kRailPadBottom = 10.f;
inline constexpr float kRailIconSize = 18.f;

inline constexpr float kUsageRingSize = 28.f;
inline constexpr float kUsageRingGap = 8.f;
inline constexpr int kUsageRingMax = 3;
inline constexpr uint64_t kUsageRefreshMs = 5000;

inline constexpr float kSidebarPadX = 10.f;
inline constexpr float kSidebarHeaderHeight = 30.f;
inline constexpr float kSidebarRowHeight = 28.f;
inline constexpr float kSidebarThreadRowHeight = 26.f;
inline constexpr float kSidebarSectionGap = 14.f;
inline constexpr float kSidebarResizeSeam = 4.f;
inline constexpr size_t kSidebarThreadPreview = 5;

inline constexpr float kInspectorResizeSeam = 4.f;

inline constexpr float kPaletteWidth = 540.f;
inline constexpr float kPaletteRowHeight = 34.f;
inline constexpr float kPaletteInputHeight = 36.f;
inline constexpr float kPaletteListMaxHeight = 340.f;

inline constexpr float kShortcutsWidth = 540.f;
inline constexpr float kShortcutsMaxHeight = 560.f;
inline constexpr float kShortcutsRowHeight = 44.f;

inline constexpr float kToastWidth = 372.f;
inline constexpr float kToastGap = 8.f;
inline constexpr float kToastMargin = 16.f;
inline constexpr size_t kToastMaxVisible = 4;

inline constexpr uint64_t kToastLifetimeMs = 4000;
inline constexpr size_t kMaxLiveRuntimes = 6;

// ---------------------------------------------------------------------------
// Small utilities
// ---------------------------------------------------------------------------

inline Rect centered_rect(Rect rc, float w, float h) noexcept {
    return {rc.x + (rc.w - w) * 0.5f, rc.y + (rc.h - h) * 0.5f, w, h};
}

inline bool is_cmd_key(const InputEvent& ev, char ch) noexcept {
    return ev.type == InputEvent::Type::KeyDown && ev.key == KeyCode::Char && ev.mods.cmd &&
           !ev.mods.ctrl && ev.codepoint == static_cast<uint32_t>(ch);
}

inline void utf8_pop_back(std::string& s) {
    if (s.empty()) return;
    size_t cut = s.size() - 1;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xc0) == 0x80) --cut;
    s.erase(cut);
}

inline void utf8_cut_to(std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return;
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xc0) == 0x80) --cut;
    s.erase(cut);
}

inline std::string url_decode(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    auto hex = [](char h) -> int {
        if (h >= '0' && h <= '9') return h - '0';
        if (h >= 'a' && h <= 'f') return h - 'a' + 10;
        if (h >= 'A' && h <= 'F') return h - 'A' + 10;
        return 0;
    };
    for (size_t i = 0; i < in.size(); ++i) {
        const char c = in[i];
        if (c == '%' && i + 2 < in.size() &&
            std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
            out.push_back(static_cast<char>(hex(in[i + 1]) * 16 + hex(in[i + 2])));
            i += 2;
        } else if (c == '+') {
            out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    return out;
}

inline std::string to_lower(std::string_view in) {
    std::string out(in);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

inline bool contains_case_insensitive(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return true;
    return to_lower(haystack).find(to_lower(needle)) != std::string::npos;
}

// Collapse whitespace runs and cap length; used for tool-call summaries.
inline std::string one_line(std::string s, size_t max_bytes = 120) {
    for (auto& c : s) {
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    }
    if (s.size() > max_bytes) {
        utf8_cut_to(s, max_bytes);
        s += "...";
    }
    return s;
}

// Truncate with a trailing "..." so the text fits max_width pixels.
inline std::string ellipsize(IRenderer& r, std::string_view text, float max_width, float size_px,
                             FontStyle style = FontStyle::Ui) {
    if (text.empty()) return {};
    if (max_width <= 0.f) return {};
    if (r.measure_text(text, size_px, style).w <= max_width) return std::string(text);
    static const std::string kEllipsis = "...";
    const float ell_w = r.measure_text(kEllipsis, size_px, style).w;
    if (max_width <= ell_w + 2.f) return {};
    std::string cut(text);
    while (!cut.empty()) {
        utf8_pop_back(cut);
        if (r.measure_text(cut, size_px, style).w + ell_w <= max_width) break;
    }
    cut += kEllipsis;
    return cut;
}

inline std::string format_relative_time(uint64_t then_ms, uint64_t now_ms) {
    if (then_ms == 0 || now_ms <= then_ms) return {};
    const uint64_t sec = (now_ms - then_ms) / 1000;
    if (sec < 60) return "just now";
    const uint64_t min = sec / 60;
    if (min < 60) return std::to_string(min) + "m ago";
    const uint64_t hr = min / 60;
    if (hr < 24) return std::to_string(hr) + "h ago";
    const uint64_t days = hr / 24;
    if (days < 30) return std::to_string(days) + "d ago";
    return std::to_string(days / 30) + "mo ago";
}

// ---------------------------------------------------------------------------
// Provider helpers
// ---------------------------------------------------------------------------

inline std::string provider_of_model(const std::string& model) {
    if (model.empty()) return "native";
    return ProviderRegistry::split_model_spec(model).first;
}

// Synara signature accents: native #00a240, Claude #d97757, Mistral #f2612d.
inline Color provider_accent_color(std::string_view provider, const Theme& tk) noexcept {
    if (provider == "anthropic" || provider == "claude") return tk.claude_accent;
    if (provider == "mistral") return Color::hex(0xf2612d);
    if (provider == "native" || provider == "greencode") return tk.success;
    if (provider == "openai") return Color::hex(0x10a37f);
    if (provider == "google" || provider == "gemini") return tk.blue;
    if (provider == "bedrock") return tk.warning;
    return tk.accent;
}

// ---------------------------------------------------------------------------
// Tool-call summaries (work log rows)
// ---------------------------------------------------------------------------

inline std::string first_string_field(const Json& input,
                                      std::initializer_list<std::string_view> keys) {
    for (const auto key : keys) {
        const Json& v = input[key];
        if (v.is_string() && !v.as_string().empty()) return v.as_string();
    }
    return {};
}

inline std::string summarize_tool_input(const Json& input) {
    if (!input.is_object()) return {};
    std::string s = first_string_field(input, {"command", "cmd"});
    if (!s.empty()) return one_line(std::move(s));
    s = first_string_field(input, {"path", "file_path", "file"});
    if (!s.empty()) return one_line(std::move(s));
    s = first_string_field(input, {"pattern", "query", "url", "glob"});
    if (!s.empty()) return one_line(std::move(s));
    s = first_string_field(input, {"prompt", "task", "text", "description", "name", "key"});
    if (!s.empty()) return one_line(std::move(s));
    return one_line(first_string_field(input, {"message", "content", "value"}));
}

// ---------------------------------------------------------------------------
// Path helpers
// ---------------------------------------------------------------------------

inline std::string path_key(const std::filesystem::path& p) {
    return p.lexically_normal().generic_string();
}

inline bool path_within(const std::filesystem::path& p, const std::filesystem::path& base) {
    const std::string ps = path_key(p);
    const std::string bs = path_key(base);
    if (bs.empty() || ps.empty()) return false;
    if (ps == bs) return true;
    return ps.size() > bs.size() && ps.compare(0, bs.size(), bs) == 0 && ps[bs.size()] == '/';
}

inline std::string path_basename(const std::filesystem::path& p) {
    std::string s = p.filename().string();
    if (s.empty()) s = p.parent_path().filename().string();
    if (s.empty()) s = p.string();
    return s;
}

// ---------------------------------------------------------------------------
// Frame geometry
// ---------------------------------------------------------------------------

struct FrameLayout {
    Size viewport{};
    Rect top_strip{};
    Rect rail{};
    Rect sidebar{};         // empty when the sidebar is closed
    Rect sidebar_seam{};    // 4px drag seam on the sidebar's right edge
    Rect main{};            // inset card area handed to Chat/Routes views
    Rect inspector{};       // empty when the inspector dock is closed
    Rect inspector_seam{};  // 4px drag seam between main and inspector
    bool sidebar_open = false;
    bool inspector_open = false;
};

inline FrameLayout compute_layout(const AppState& st, Size viewport) {
    FrameLayout L;
    L.viewport = viewport;
    L.top_strip = {0.f, 0.f, viewport.w, metrics::TOP_BAR_HEIGHT};
    L.rail = {0.f, metrics::TOP_BAR_HEIGHT, metrics::RAIL_WIDTH,
              viewport.h - metrics::TOP_BAR_HEIGHT};
    L.sidebar_open = st.sidebar_open;
    L.inspector_open = st.right_dock_open;

    const float bottom = viewport.h - metrics::INSET_GAP;
    const float column_h = bottom - metrics::TOP_BAR_HEIGHT;

    float sidebar_w = 0.f;
    if (st.sidebar_open) {
        sidebar_w = std::clamp(st.sidebar_width, metrics::SIDEBAR_MIN_WIDTH,
                               metrics::SIDEBAR_MAX_WIDTH);
        L.sidebar = {metrics::RAIL_WIDTH, metrics::TOP_BAR_HEIGHT, sidebar_w, column_h};
        L.sidebar_seam = {metrics::RAIL_WIDTH + sidebar_w - kSidebarResizeSeam * 0.5f,
                          metrics::TOP_BAR_HEIGHT, kSidebarResizeSeam, column_h};
    }

    const float main_x =
        metrics::RAIL_WIDTH + (st.sidebar_open ? sidebar_w + metrics::INSET_GAP : metrics::INSET_GAP);
    float main_right = viewport.w - metrics::INSET_GAP;

    if (st.right_dock_open) {
        float inspector_w = std::clamp(st.right_dock_width, metrics::INSPECTOR_MIN_WIDTH,
                                       metrics::INSPECTOR_MAX_WIDTH);
        // Never squeeze the main column below a usable width when space is tight.
        const float max_inspector =
            std::max(0.f, viewport.w - metrics::INSET_GAP - main_x - metrics::INSET_GAP - 240.f);
        inspector_w = std::min(inspector_w, max_inspector);
        L.inspector = {viewport.w - metrics::INSET_GAP - inspector_w, metrics::TOP_BAR_HEIGHT,
                       inspector_w, column_h};
        main_right = L.inspector.x - metrics::INSET_GAP;
        L.inspector_seam = {L.inspector.x - metrics::INSET_GAP - kInspectorResizeSeam * 0.5f,
                            metrics::TOP_BAR_HEIGHT, kInspectorResizeSeam, column_h};
    }

    L.main = {main_x, metrics::TOP_BAR_HEIGHT, std::max(0.f, main_right - main_x), column_h};
    return L;
}

// ---------------------------------------------------------------------------
// Hit regions (recomputed every frame)
// ---------------------------------------------------------------------------

struct ShellHits {
    // Top strip
    Rect top_strip{};
    Rect sidebar_toggle{};
    Rect nav_back{};
    Rect nav_forward{};
    struct TabHit {
        Rect pill{};
        Rect close{};
        size_t index = 0;
        std::string session_id;
    };
    std::vector<TabHit> tabs{};
    Rect new_tab{};
    Rect inspector_explorer{};
    Rect inspector_diff{};
    Rect inspector_terminal{};
    Rect theme_toggle{};
    Rect top_help{};

    // Rail
    struct RailHit {
        Rect rect{};
        RouteKind route = RouteKind::Home;
    };
    std::vector<RailHit> rail_routes{};
    Rect rail_help{};
    Rect rail_settings{};
    std::vector<Rect> usage_rings{};

    // Sidebar
    Rect sidebar_panel{};
    Rect sidebar_seam{};
    Rect sidebar_search{};
    Rect sidebar_add_folder{};
    Rect sidebar_new_thread{};
    Rect sidebar_filter{};
    struct KeyedHit {
        Rect rect{};
        std::string key;
    };
    std::vector<KeyedHit> sidebar_projects{};
    std::vector<KeyedHit> sidebar_threads{};  // key = session id
    std::vector<KeyedHit> sidebar_show_more{};
    Rect sidebar_chats_header{};
    Rect settings_back{};
    struct SettingsHit {
        Rect rect{};
        SettingsTab tab = SettingsTab::General;
    };
    std::vector<SettingsHit> settings_rows{};
    float sidebar_content_height = 0.f;

    // Inspector seam
    Rect inspector_seam{};

    // Command palette
    Rect palette_card{};
    Rect palette_input{};
    std::vector<Rect> palette_rows{};  // aligned with Impl::palette_entries

    // Shortcuts modal
    Rect shortcuts_card{};
    Rect shortcuts_input{};
    Rect shortcuts_close{};
    float shortcuts_content_height = 0.f;

    // Toasts
    struct ToastHit {
        Rect card{};
        Rect close{};
        uint64_t id = 0;
    };
    std::vector<ToastHit> toasts{};
};

// ---------------------------------------------------------------------------
// Command palette model
// ---------------------------------------------------------------------------

enum class PaletteAction : uint8_t {
    NewThread,
    ToggleSidebar,
    ToggleInspector,
    ToggleTheme,
    OpenFolder,
    OpenSettings,
    OpenShortcuts,
    OpenThread,
};

struct PaletteEntry {
    PaletteAction action = PaletteAction::NewThread;
    std::string id;        // session id for OpenThread
    std::string label;
    std::string hint;      // right-aligned meta (shortcut or project name)
    std::string section;   // "Actions" | "Threads"
    IconId icon = IconId::Command;
    std::string provider;  // provider id for thread rows (badge)
};

struct UsageRingInfo {
    std::string provider_id;
    Color accent{};
    float progress = 0.f;  // 0..1 activity share
    uint64_t tokens = 0;
};

}  // namespace shell

// ---------------------------------------------------------------------------
// ShellView::Impl — shared state; section methods are defined across the
// shell/*.cpp translation units (top_strip, rail, sidebar, palette, toasts,
// shortcuts_modal). ShellView's own methods live in top_strip.cpp.
// ---------------------------------------------------------------------------

struct ShellView::Impl {
    explicit Impl(AppState& s) : state(s) {}

    AppState& state;

    // Last-frame geometry (written by render passes, read by handle_event).
    shell::FrameLayout layout{};
    shell::ShellHits hits{};
    Point mouse{-10000.f, -10000.f};
    CursorStyle last_cursor = CursorStyle::Arrow;

    // Pane resize drag state.
    bool dragging_sidebar = false;
    bool dragging_inspector = false;

    // Sidebar scroll offset (px).
    float sidebar_scroll = 0.f;

    // Command palette state.
    std::string palette_query;
    size_t palette_selected = 0;
    float palette_scroll = 0.f;
    float palette_content_height = 0.f;
    float palette_list_height = 0.f;
    bool palette_was_open = false;
    bool palette_dirty = true;
    std::vector<shell::PaletteEntry> palette_entries;

    // Shortcuts modal state.
    std::string shortcuts_query;
    float shortcuts_scroll = 0.f;
    float shortcuts_list_height = 0.f;
    bool shortcuts_was_open = false;

    // Provider usage rings (refreshed at most every few seconds).
    uint64_t usage_refreshed_ms = 0;
    std::vector<shell::UsageRingInfo> usage_rings;

    // Frame sections (top_strip.cpp / rail.cpp / sidebar.cpp).
    void render_top_strip(IRenderer& r);
    void render_rail(IRenderer& r);
    void render_sidebar(IRenderer& r);
    void render_sidebar_workspace(IRenderer& r, float x, float& y, float w);
    void render_sidebar_settings(IRenderer& r, float x, float& y, float w);

    // Overlays (palette.cpp / toasts.cpp / shortcuts_modal.cpp).
    void render_palette(IRenderer& r);
    void render_toasts(IRenderer& r);
    void render_shortcuts_modal(IRenderer& r);

    // Event handling per region.
    bool event_top_strip(const InputEvent& ev);
    bool event_rail(const InputEvent& ev);
    bool event_sidebar(const InputEvent& ev);
    bool event_palette(const InputEvent& ev);
    bool event_toasts(const InputEvent& ev);
    bool event_shortcuts(const InputEvent& ev);

    // Palette support (palette.cpp).
    std::vector<shell::PaletteEntry> build_palette_entries() const;
    void ensure_palette_entries();
    void run_palette_action(const shell::PaletteEntry& entry);
    void move_palette_selection(int delta);

    // Shared chrome helpers (top_strip.cpp / rail.cpp).
    void refresh_usage_rings(const Theme& tk);
    void update_cursor();
    bool over_shell_button(Point p) const;
};

}  // namespace greencode::ui
