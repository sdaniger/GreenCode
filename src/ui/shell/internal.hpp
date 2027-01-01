#pragma once

// Shared layout constants, hit regions, frame geometry, and the ShellView::Impl
// definition for the Synara-style desktop shell (TopStrip, Rail, Sidebar, Command
// Palette, Toast Stack, Shortcuts Modal). Included by every TU under src/ui/shell/.
//
// Rendering is immediate-mode: render_frame/render_overlays recompute `hits` every
// frame and handle_event hit-tests against the most recent frame's regions.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/hubs.hpp"      // Synara-style project hubs/coordinator core
#include "greencode/core/monitors.hpp"  // Durable local-command monitors
#include "greencode/core/side_chat.hpp" // Durable one-prompt forked side chats
#include "greencode/core/workflow.hpp"  // WorkflowApprovalChoice (rich object-form gates)
#include "greencode/ui/app.hpp"
#include "../engine/motion.hpp"

namespace greencode::ui {
namespace shell {

// ---------------------------------------------------------------------------
// Layout constants (Synara proportions; complements metrics:: in engine.hpp)
// ---------------------------------------------------------------------------

inline constexpr float kTopButtonSize = 28.f;
inline constexpr float kTopButtonGap = 4.f;
inline constexpr float kTopStripPadRight = 12.f;

// Thread tab pills (Synara: h=30, r=7, w=130..205)
inline constexpr float kTabHeight = 30.f;
inline constexpr float kTabRadius = 7.f;
inline constexpr float kTabMaxWidth = 205.f;
inline constexpr float kTabMinWidth = 130.f;
inline constexpr float kTabGap = 4.f;

// Narrow-width tab behavior: below kTabCompactWidth a pill drops the provider
// badge and keeps a stable close-button reserve, so the ellipsized title is
// always drawn and never re-clips on hover. kTabNarrowMinWidth is the shrink
// floor for inactive tabs; the active tab yields last and keeps
// kTabActiveMinWidth so it stays clearly labeled. Pills that still do not fit
// are hidden (reachable via the overflow chevron / command palette) instead of
// collapsing into unlabeled icons.
inline constexpr float kTabCompactWidth = 120.f;
inline constexpr float kTabNarrowMinWidth = 72.f;
inline constexpr float kTabActiveMinWidth = 100.f;

// Top-strip Zone B minimums, shared by compute_layout (narrow-dock width cap)
// and render_top_strip (responsive toolbar) so the right dock and the thread
// tabs never fight over the same pixels at narrow window widths.
inline constexpr float kTabStripTrailingWidth = 24.f + 2.f + kTopButtonSize + 4.f;  // overflow + new-tab
inline constexpr float kTopStripToolbarMinWidth =  // right margin + theme + gap + split + left margin
    8.f + kTopButtonSize + 2.f + kTopButtonSize + 10.f;
inline constexpr float kTopStripZoneBMinWidth =
    kTopStripToolbarMinWidth + kTabStripTrailingWidth + kTabActiveMinWidth + kTabGap +
    kTabNarrowMinWidth;

// Rail buttons (Synara: 36x36, r=8, gap=4)
inline constexpr float kRailButtonSize = 36.f;
inline constexpr float kRailButtonRadius = 8.f;
inline constexpr float kRailStackGap = 4.f;
inline constexpr float kRailPadTop = 10.f;
inline constexpr float kRailPadBottom = 10.f;
inline constexpr float kRailIconSize = 18.f;

// Usage rings (Synara: 30x30, 2.6px stroke)
inline constexpr float kUsageRingSize = 30.f;
inline constexpr float kUsageRingStroke = 2.6f;
inline constexpr float kUsageRingGap = 8.f;
inline constexpr int kUsageRingMax = 3;
inline constexpr uint64_t kUsageRefreshMs = 5000;

// Sidebar (Synara proportions)
// The chat and the right dock are separate plates resting on the window glass.
inline constexpr float kPlateGap = 8.f;
inline constexpr float kReviewChatWidth = 400.f;  // chat beside a wide review
inline constexpr float kPlateRadius = 11.f;

inline constexpr float kSidebarPadX = 10.f;
inline constexpr float kSidebarHeaderHeight = 40.f;
inline constexpr float kSidebarRowHeight = 28.f;
inline constexpr float kSidebarThreadRowHeight = 28.f;
inline constexpr float kSidebarSectionGap = 14.f;
inline constexpr float kSidebarResizeSeam = 6.f;
inline constexpr size_t kSidebarThreadPreview = 5;
inline constexpr float kSidebarThreadIndent = 14.f;

inline constexpr float kInspectorResizeSeam = 6.f;

inline constexpr float kPaletteWidth = 540.f;
inline constexpr float kPaletteRowHeight = 34.f;
inline constexpr float kPaletteInputHeight = 36.f;
inline constexpr float kPaletteListMaxHeight = 340.f;

// Project chip (top strip Zone B leading edge) + anchored project picker
// (Synara ProjectPicker parity).
inline constexpr float kProjectChipHeight = 26.f;
inline constexpr float kProjectChipMinWidth = 46.f;
inline constexpr float kProjectChipMaxWidth = 200.f;
inline constexpr float kProjectChipGap = 10.f;
inline constexpr float kProjectPickerWidth = 320.f;
inline constexpr float kProjectPickerRowHeight = 30.f;
inline constexpr float kProjectPickerInputHeight = 32.f;
inline constexpr float kProjectPickerListMaxHeight = 264.f;
// Read-only current-branch chip probe refresh throttle (matches the usage-ring
// cadence; the probe reads .git/HEAD directly and never spawns git).
inline constexpr uint64_t kBranchChipRefreshMs = 5000;

inline constexpr float kShortcutsWidth = 540.f;
inline constexpr float kShortcutsMaxHeight = 560.f;
inline constexpr float kShortcutsRowHeight = 44.f;

inline constexpr float kToastWidth = 372.f;
inline constexpr float kToastGap = 8.f;
inline constexpr float kToastMargin = 16.f;
inline constexpr size_t kToastMaxVisible = 4;

inline constexpr uint64_t kToastLifetimeMs = 4000;
inline constexpr size_t kMaxLiveRuntimes = 3;

// "Needs you" approval-list refresh throttle: list_pending_approvals() reads
// workflow-runs/*.json from disk, far too hot for the 50 ms UI tick.
inline constexpr uint64_t kApprovalRefreshMs = 3000;

// Hub list refresh throttle: list_hubs() reads hubs/hubs.json, the coordinator
// SessionMetas, and workflow-runs/*.json (for the per-hub pending-approval
// badges) from disk, far too hot for the 50 ms UI tick.
inline constexpr uint64_t kHubRefreshMs = 3000;

// Durable-monitor sweep throttle. The worker owns command execution and the
// core's existing timeout policy; the 50 ms UI tick never waits for either.
inline constexpr uint64_t kMonitorSweepIntervalMs = 1000;
inline constexpr size_t kMonitorSidebarPreview = 5;

// ---------------------------------------------------------------------------
// Synara chrome surface tokens
// The Theme struct declares these fields but theme.cpp does not populate them,
// so we derive the Synara graphite palette here from the theme variant.
// ---------------------------------------------------------------------------

struct ChromeTokens {
    Color rail_shell_bg;     // translucent graphite shell backdrop (#202020 dark)
    Color rail_panel_bg;     // sidebar inset panel surface
    Color chat_surface_bg;   // unified main+inspector card surface
    Color tab_active_bg;     // active tab pill fill (#313131 dark)
    Color chrome_divider;    // vertical hairlines in the top strip
    Color surface_divider;   // hairline between main and inspector

    static ChromeTokens from(const Theme& tk) noexcept {
        ChromeTokens c;
        c.rail_shell_bg = tk.rail_shell_bg;
        c.rail_panel_bg = tk.rail_panel_bg;
        c.chat_surface_bg = tk.chat_surface_bg;
        c.tab_active_bg = tk.tab_active_bg;
        c.chrome_divider = tk.chrome_divider;
        c.surface_divider = tk.surface_divider;
        return c;
    }
};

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

// Badge of a thread: the agent running it, else its native model's provider.
inline std::string provider_of_thread(const SessionMeta& meta) {
    if (!meta.backend.empty() && meta.backend != "native") return meta.backend;
    return provider_of_model(meta.model);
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
    std::string s = first_string_field(input, {"command", "CommandLine", "cmd"});
    if (!s.empty()) return one_line(std::move(s));
    s = first_string_field(input, {"path", "Path", "file_path", "TargetFile", "file"});
    if (!s.empty()) return one_line(std::move(s));
    s = first_string_field(input, {"pattern", "query", "Query", "url", "Url", "glob"});
    if (!s.empty()) return one_line(std::move(s));
    s = first_string_field(
        input, {"toolSummary", "prompt", "Prompt", "task", "text", "description", "Role", "name", "key"});
    if (!s.empty()) return one_line(std::move(s));
    return one_line(first_string_field(input, {"message", "content", "Content", "value"}));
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

// Shortens an absolute path inside the thread's folder. macOS reports /tmp and
// /var as /private/..., so both spellings count.
inline std::string relative_to(std::string text, const std::filesystem::path& cwd) {
    if (cwd.empty() || text.empty() || text.front() != '/') return text;
    std::string base = path_key(cwd);
    if (base.back() != '/') base += '/';
    for (const std::string& prefix : {base, "/private" + base}) {
        if (text.size() > prefix.size() && text.rfind(prefix, 0) == 0) return text.substr(prefix.size());
    }
    return text;
}

inline std::string path_basename(const std::filesystem::path& p) {
    std::string s = p.filename().string();
    if (s.empty()) s = p.parent_path().filename().string();
    if (s.empty()) s = p.string();
    return s;
}

// ---------------------------------------------------------------------------
// Frame geometry — Synara flush unified container model
//
//   ┌──────────────────────────────────────────────────────────────┐
//   │  TopStrip (44px)                                             │
//   ├──────┬───────────────────┬───────────────────────────────────┤
//   │ Rail │ Sidebar (opt)     │ Unified Main + Inspector Card     │
//   │ 51px │ Rounded TL+BL only│ Rounded TR+BR (or all when no SB) │
//   │      │ Flush seam →      │ Zero-gap split + 1px hairline     │
//   └──────┴───────────────────┴───────────────────────────────────┘
// ---------------------------------------------------------------------------

struct FrameLayout {
    Size viewport{};
    Rect top_strip{};
    Rect rail{};
    Rect sidebar{};         // empty when the sidebar is closed
    Rect sidebar_seam{};    // 6px drag seam centered on the sidebar/card boundary
    Rect card{};            // unified main+inspector flush container
    Rect main{};            // left portion of card handed to Chat/Routes views
    Rect inspector{};       // right portion of card; empty when dock closed
    Rect inspector_seam{};  // 6px drag seam centered on the main/inspector split
    bool sidebar_open = false;
    bool inspector_open = false;
    // True when the dock floats OVER the main column (narrow windows): the
    // inspector keeps a usable width and main keeps the full card rect, with
    // the dock painting an opaque surface on top. Hit-testing must prefer the
    // inspector inside its rect (see main.cpp).
    bool inspector_overlay = false;
};

inline FrameLayout compute_layout(const AppState& st, Size viewport) {
    FrameLayout L;
    L.viewport = viewport;
    L.top_strip = {0.f, 0.f, viewport.w, metrics::TOP_BAR_HEIGHT};
    L.rail = {0.f, metrics::TOP_BAR_HEIGHT, metrics::RAIL_WIDTH,
              viewport.h - metrics::TOP_BAR_HEIGHT};
    L.sidebar_open = st.sidebar_open;
    L.inspector_open = st.right_dock_open;

    const float card_y = metrics::TOP_BAR_HEIGHT;
    const float card_h = viewport.h - metrics::TOP_BAR_HEIGHT - kPlateGap;

    // Sidebar: flush against the rail, rounded TL+BL only, INSET_GAP at bottom.
    float sidebar_w = 0.f;
    if (st.sidebar_open) {
        sidebar_w = std::clamp(st.sidebar_width, metrics::SIDEBAR_MIN_WIDTH,
                               metrics::SIDEBAR_MAX_WIDTH);
        L.sidebar = {metrics::RAIL_WIDTH, card_y, sidebar_w, card_h};
        // Drag seam centered on the sidebar/card boundary (zero-gap flush seam).
        L.sidebar_seam = {metrics::RAIL_WIDTH + sidebar_w - kSidebarResizeSeam * 0.5f, card_y,
                          kSidebarResizeSeam, card_h};
    }

    // Unified card: starts exactly where the sidebar ends (zero gap).
    const float card_x = metrics::RAIL_WIDTH + (st.sidebar_open ? sidebar_w : 0.f);
    const float card_w = viewport.w - card_x - kPlateGap;
    L.card = {card_x, card_y, std::max(0.f, card_w), card_h};

    // Split into main + inspector plates with the window glass showing between.
    if (st.right_dock_open && card_w > 0.f) {
        float inspector_w = std::clamp(st.right_dock_width, metrics::INSPECTOR_MIN_WIDTH,
                                       metrics::INSPECTOR_MAX_WIDTH);
        const float card_right = card_x + card_w;
        const float max_split = card_w - metrics::MAIN_CONTENT_MIN_WIDTH - kPlateGap;
        const float review_w = card_w - kReviewChatWidth - kPlateGap;
        const bool wide_review = st.review_wide && st.right_tab == RightTab::Diff &&
                                 review_w > metrics::INSPECTOR_DEFAULT_WIDTH;
        if (wide_review) {
            L.inspector = {card_right - review_w, card_y, review_w, card_h};
        } else if (max_split >= metrics::INSPECTOR_MIN_WIDTH) {
            // Wide enough for a side-by-side split; the dock keeps at least its
            // usable min width (identical to the legacy behavior whenever the
            // legacy clamp stayed >= INSPECTOR_MIN_WIDTH).
            inspector_w = std::min(inspector_w, max_split);
            L.inspector = {card_right - inspector_w, card_y, inspector_w, card_h};
        } else {
            // Narrow window: never squeeze the dock below its usable min width
            // into an unreadable sliver (clipped file names, lost header).
            // Float it OVER the main column instead; main keeps the full card
            // rect and the dock paints an opaque surface on top.
            const float min_w = std::min(metrics::INSPECTOR_MIN_WIDTH, card_w);
            // Cap the width so the top strip keeps its thread-tab zone (Zone B)
            // alive; when the window is too narrow for both, the dock's usable
            // min width wins and the tabs yield (overflow chevron / cmd+k).
            const float zone_a_end =
                metrics::TRAFFIC_LIGHT_GUTTER + 3.f * kTopButtonSize + 2.f * 2.f;
            const float zone_b_x =
                st.sidebar_open ? metrics::RAIL_WIDTH + sidebar_w : zone_a_end + 14.f;
            const float min_zone_c_x = zone_b_x + 14.f + kTopStripZoneBMinWidth;
            const float cap = std::max(min_w, card_right - min_zone_c_x);
            inspector_w = std::clamp(inspector_w, min_w, std::min(cap, card_w));
            L.inspector = {card_right - inspector_w, card_y, inspector_w, card_h};
            L.inspector_overlay = true;
        }
        const float seam_center = L.inspector.x - (L.inspector_overlay ? 0.f : kPlateGap * 0.5f);
        L.inspector_seam = {seam_center - kInspectorResizeSeam * 0.5f, card_y,
                            kInspectorResizeSeam, card_h};
    }

    const float main_right =
        (L.inspector.empty() || L.inspector_overlay) ? card_x + card_w : L.inspector.x - kPlateGap;
    L.main = {card_x, card_y, std::max(0.f, main_right - card_x), card_h};
    return L;
}

// ---------------------------------------------------------------------------
// Hit regions (recomputed every frame)
// ---------------------------------------------------------------------------

struct ShellHits {
    struct KeyedHit {
        Rect rect{};
        std::string key;
    };

    // Top strip
    Rect top_strip{};
    // Zone A: leading nav cluster
    Rect sidebar_toggle{};
    Rect nav_back{};
    Rect nav_forward{};
    // Zone B: thread tabs + trailing toolbar
    struct TabHit {
        Rect pill{};
        Rect close{};
        size_t index = 0;
        std::string session_id;
    };
    std::vector<TabHit> tabs{};
    Rect tab_overflow{};       // ChevronDown overflow button
    Rect new_tab{};
    Rect toolbar_git{};
    Rect toolbar_diff{};
    Rect toolbar_terminal{};
    Rect toolbar_split_pane{}; // toggle right dock
    Rect theme_toggle{};
    Rect project_chip{};       // current-project chip (Zone B leading edge)
    // Zone C: right dock tabs (only when right_dock_open)
    Rect dock_tab_explorer{};
    Rect dock_tab_diff{};
    Rect dock_tab_terminal{};
    Rect dock_close{};
    Rect dock_add_tab{};
    Rect dock_overflow{};
    Rect dock_switcher_card{};
    std::vector<KeyedHit> dock_switcher_rows{};
    std::vector<KeyedHit> dock_open_tabs{};
    std::vector<KeyedHit> dock_open_tab_close{};
    // Legacy (kept for over_shell_button compat)
    Rect inspector_explorer{};
    Rect inspector_diff{};
    Rect inspector_terminal{};
    Rect top_help{};

    // Rail
    struct RailHit {
        Rect rect{};
        RouteKind route = RouteKind::Home;
    };
    std::vector<RailHit> rail_routes{};
    Rect rail_palette{};   // MoreDots → command palette
    Rect rail_help{};      // HelpCircle → shortcuts modal
    Rect rail_account{};   // UserCircle → settings general
    std::vector<KeyedHit> usage_rings{};
    std::vector<KeyedHit> dock_file_tabs{};       // key = file path
    std::vector<KeyedHit> dock_file_tab_close{};

    // Rail usage popover
    Rect usage_popover_card{};
    Rect usage_popover_settings{};
    Rect usage_popover_refresh{};

    // Sidebar
    Rect sidebar_panel{};
    Rect sidebar_seam{};
    Rect sidebar_search{};
    Rect sidebar_add_folder{};
    Rect sidebar_new_thread{};
    Rect sidebar_filter{};
    Rect sidebar_header_chevron{};
    std::vector<KeyedHit> sidebar_projects{};
    std::vector<KeyedHit> sidebar_project_new{};       // hover button, key = project path
    std::vector<KeyedHit> sidebar_project_terminal{};  // hover button: new thread + Terminal tab
    std::vector<KeyedHit> sidebar_project_review{};    // hover button: new thread + Diff tab
    std::vector<KeyedHit> sidebar_project_pin{};       // hover button: toggle pinned project
    std::vector<KeyedHit> sidebar_threads{};  // key = session id
    std::vector<KeyedHit> sidebar_thread_pin{};
    std::vector<KeyedHit> sidebar_thread_archive{};
    std::vector<KeyedHit> sidebar_thread_unsnooze{};  // hover wake action on snoozed rows
    Rect sidebar_rename_field{};
    Rect sidebar_snoozed_header{};     // collapsible "Snoozed" section header
    Rect sidebar_needs_you_header{};   // collapsible "Needs you" section header
    Rect sidebar_hubs_header{};        // collapsible "Hubs" section header
    std::vector<KeyedHit> sidebar_hubs{};        // key = hub id (row click switches to the coordinator)
    std::vector<KeyedHit> sidebar_hub_remove{};  // key = hub id (hover remove button)
    Rect sidebar_monitors_header{};       // durable-monitor Working/status section
    std::vector<KeyedHit> sidebar_monitors{};  // key = monitor id; click = explicit Mark read
    Rect sidebar_side_chat_header{};      // one current/last forked side-chat operation
    std::vector<KeyedHit> sidebar_side_chat_rows{};  // key = stable UI operation id
    std::vector<KeyedHit> sidebar_side_chat_bring_back{};  // key = stable UI operation id
    std::vector<KeyedHit> sidebar_approval_approve{};  // key = workflow run id
    std::vector<KeyedHit> sidebar_approval_reject{};   // hover actions on "Needs you" rows
    std::vector<KeyedHit> sidebar_approval_cancel{};
    // Rich object-form gates: one hit per declared choice pill, plus the
    // inline reason input while a requireReason answer is being edited.
    struct ApprovalChoiceHit {
        Rect rect{};
        std::string run_id;
        std::string choice_value;
        bool require_reason = false;
    };
    std::vector<ApprovalChoiceHit> sidebar_approval_choices{};
    Rect sidebar_approval_reason_field{};  // inline reason input (requireReason)
    Rect thread_menu_card{};
    std::vector<KeyedHit> thread_menu_items{};  // key = action id
    Rect thread_menu_custom_field{};            // custom snooze duration input
    std::vector<KeyedHit> sidebar_show_more{};
    Rect sidebar_chats_header{};
    Rect sidebar_chats_list{};  // scrollable rows inside the pinned Chats footer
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

    // Hub removal confirmation overlay (sidebar.cpp)
    Rect hub_confirm_card{};
    Rect hub_confirm_remove{};
    Rect hub_confirm_cancel{};

    // Project picker popover (anchored below the project chip)
    Rect project_picker_card{};
    Rect project_picker_input{};
    std::vector<KeyedHit> project_picker_rows{};  // aligned 1:1 with the filtered rows; key = full path
    Rect project_picker_open_folder{};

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
        Rect action{};  // optional action button (snooze-toast Undo); empty when none
    };
    std::vector<ToastHit> toasts{};
};

// Key of the first keyed hit containing p, or nullptr.
inline const std::string* hit_key(const std::vector<ShellHits::KeyedHit>& hits, Point p) {
    for (const auto& h : hits) {
        if (h.rect.contains(p)) return &h.key;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Thread-tab strip geometry (top-strip Zone B), factored out of
// render_top_strip so the narrow-width layout logic is verifiable headlessly.
// All pill widths/positions/labels are computed here; rendering and hit
// registration consume the result. Defined in top_strip.cpp.
// ---------------------------------------------------------------------------
struct TabStripEntry {
    Rect pill{};
    Rect close{};
    size_t index = 0;
    std::string session_id;
    std::string title;        // full thread title
    std::string shown_title;  // ellipsized label actually drawn ("" when none fits)
    bool active = false;
    bool hidden = false;      // no room in the strip; reachable via overflow/cmd+k
    bool compact = false;     // narrow rendering: no badge, stable close reserve
};

// Computes the thread-tab pills between tabs_left and tabs_right (the toolbar
// edge). strip_y/strip_h position the pills vertically within the top strip.
std::vector<TabStripEntry> layout_thread_tabs(const AppState& st, IRenderer& r,
                                              float tabs_left, float tabs_right,
                                              float strip_y, float strip_h);

// ---------------------------------------------------------------------------
// Command palette model
// ---------------------------------------------------------------------------

enum class PaletteAction : uint8_t {
    NewThread,
    NewWorktreeThread,
    ForkThread,
    OpenOrchestration,
    LaunchPipeline,
    LaunchFanout,
    ToggleSidebar,
    ToggleInspector,
    ToggleTheme,
    OpenFolder,
    OpenSettings,
    OpenShortcuts,
    OpenThread,
    // Rail routes that previously had no palette action (rail.cpp kRailRoutes:
    // Home, Inbox, Projects, Tasks, PullRequests, Plugins). Appended after the
    // existing enumerators so their values stay stable.
    OpenHome,
    OpenInbox,
    OpenProjects,
    OpenTasks,
    OpenPullRequests,
    OpenPlugins,
    // Appended after the existing enumerators so their values stay stable.
    SwitchProject,  // opens the top-strip project picker (keyboard activation)
    SelectProject,  // id = project path; runs the shared select_project helper
    // Synara-style hubs/coordinator. Appended after the existing enumerators
    // (including the project-picker actions) so their values stay stable.
    CreateHubForCurrentProject,
    BindActiveThreadAsHub,
    OpenHub,    // id = hub id; switches to the designated coordinator thread
    RemoveHub,  // id = hub id; opens the confirmation overlay, never removes directly
    NewChat,
    ImportProjects,
    ImportThread,
    SelectColorTheme,  // id = preset id from Theme::presets()
    SetGlassStyle,     // id = solid | frosted | liquid
};

struct PaletteEntry {
    PaletteAction action = PaletteAction::NewThread;
    std::string id;        // session id for OpenThread, hub id for OpenHub/RemoveHub, project path for SelectProject
    std::string label;
    std::string hint;      // right-aligned meta (shortcut or project name)
    std::string section;   // "Actions" | "Projects" | "Threads" | "Hubs" | "Launch"
    IconId icon = IconId::Command;
    std::string provider;  // provider id for thread rows (badge)
    // Hub rows: the coordinator color as packed 0xRRGGBB (nullopt for
    // "default"/unknown keys -> the normal selected/secondary tint).
    std::optional<uint32_t> accent_rgb;
};

struct UsageLimitRow {
    std::string label;           // e.g. "5h", "Weekly", "7d Opus"
    float remaining_pct = 0.f;   // 0..100
    uint64_t resets_at_s = 0;    // Unix seconds, 0 when unknown
    uint64_t window_secs = 0;    // Total window duration (e.g. 18000 for 5h, 604800 for Weekly)
};

struct UsagePace {
    bool has_pace = false;
    float time_remaining_frac = 0.f;  // 0..1 position of vertical pace tick
    bool in_deficit = false;
    std::string left_label;           // e.g. "18% in deficit" / "15% in reserve" / "Limit reached"
    std::string right_label;          // e.g. "Runs out in 1h 33m" / "Lasts until reset"
};

UsagePace compute_usage_pace(const UsageLimitRow& row, uint64_t now_s);

struct UsageModelRow {
    std::string model;
    Usage usage;
    double cost_usd = 0.0;
};

struct UsageRingInfo {
    std::string provider_id;
    std::string display_name;
    std::string plan_badge;      // e.g. "OAuth", "API Key", "Local", "Pro"
    Color accent{};
    float progress = 0.12f;      // 0..1 ring arc
    bool has_live_quota = false;
    float live_remaining_pct = 100.f;
    uint64_t tokens = 0;         // 30d (or all-time fallback) total tokens
    double cost_30d_usd = 0.0;
    bool using_all_time_fallback = false;
    Usage usage_today{};
    double cost_today_usd = 0.0;
    Usage usage_30d{};
    std::vector<UsageModelRow> models_30d;
    std::vector<UsageLimitRow> limits;
    std::string status_note;     // error / hint if any
    bool loading_quota = false;
};

struct QuotaEntry {
    std::vector<UsageLimitRow> limits;
    std::string plan_name;
    std::string status_note;
    bool loading = false;
    uint64_t fetched_ms = 0;
};

struct QuotaCache {
    std::mutex mu;
    std::map<std::string, QuotaEntry> entries;
    std::atomic<bool> dirty{false};
    std::atomic<bool> destroyed{false};
};

}  // namespace shell

// ---------------------------------------------------------------------------
// Queued follow-up strip actions (defined in app_state.cpp)
//
// Free functions on the active thread's runtime, modeled on
// AppState::recall_last_queued: each removes the queue item, drops its
// optimistic transcript bubble (when present) and unwinds the commit
// bookkeeping. Declared here because the AppState header is frozen; the chat
// TUs see matching declarations via chat/internal.hpp.
//   steer_queued  — promote item `index` into the running turn now; shows a
//                   toast and returns false when no turn is running.
//   edit_queued   — remove item `index` and return its text for the composer
//                   draft (nullopt when there is no such item).
//   delete_queued — remove item `index`.
//   send_oldest_queued — t3code's "send oldest queued message now"
//                   (thread.steerQueuedMessage): steers item 0 into a running
//                   turn, or — when the queue is paused (stopped turn /
//                   restart, nothing running) — starts item 0 as the next turn
//                   now (the strip header's "Resume" button). Silent no-op
//                   (false) when there is no active thread or an empty queue.
// ---------------------------------------------------------------------------
bool steer_queued(AppState& st, size_t index);
std::optional<QueuedTurn> edit_queued(AppState& st, size_t index);
bool delete_queued(AppState& st, size_t index);
bool send_oldest_queued(AppState& st);

// ---------------------------------------------------------------------------
// Failed-turn TRUE RETRY (defined in app_state.cpp)
//
// The "Retry" button on the last error annotation's hover strip
// (chat/transcript.cpp + chat_view.cpp): rewinds the persisted transcript to
// the user message that produced the last failed turn
// (AgentSession::rewind_to truncates from that message onward, error
// annotation included, and resets the backend so the next send restarts from
// the truncated transcript) and resends the same prompt text through
// AppState::send_user_prompt, so the failed turn re-runs in place without
// duplicating the user message. The runtime's display-turn cache is reloaded
// from the truncated store before the resend, so the UI drops the truncated
// turns (no stale error box, no duplicated bubble, no ghost messages).
// Refuses with a clear toast — never silently — when (a) the agent is
// running, (b) no failed turn / no preceding user message exists, or
// (c) queued or steering turns are pending (the rewind truncates EVERYTHING
// after the index; a pending queue must never be wiped from under the user).
// Declared here because the AppState header is frozen; the chat TUs see a
// matching declaration via chat/internal.hpp. `sid` must be the active
// thread (the button only exists on the active thread's transcript, and the
// resend lands in the active thread). Returns true when a new turn started.
// ---------------------------------------------------------------------------
bool retry_failed_turn(AppState& st, const std::string& sid);
bool edit_and_resend_user_turn(AppState& st, const std::string& sid, size_t user_turn_ordinal,
                               const std::string& new_text, std::vector<ImageAttachment> images);

// ---------------------------------------------------------------------------
// Model-picker fan-out launch (defined in app_state.cpp)
//
// t3code parity ("same prompt, multiple models"): the desktop model picker's
// shift-click multi-select collects picker payloads; this launches an
// orchestration fan-out run with one candidate task per (backend, model)
// pair plus the preset's synthesizer. Declared here because the AppState
// header is frozen; chat TUs see a matching declaration via chat/internal.hpp.
//   goal           — fan-out goal; empty falls back to the preset default.
//   backend_models — (backend, model) pairs, routed like set_active_model:
//                    "native" + full "provider/model" spec, or an external
//                    backend name + its model id ("" = backend default).
// Shows the launch toast with the run id; returns the run id ("" when no
// run was launched). Runs persist to <home>/orchestrations/<run_id>.json and
// appear on the Workflows board via Orchestrator::list_runs().
// ---------------------------------------------------------------------------
std::string launch_model_fanout(
    AppState& st, const std::string& goal,
    const std::vector<std::pair<std::string, std::string>>& backend_models);

// ---------------------------------------------------------------------------
// Thread snooze (t3code / Synara parity; defined in app_state.cpp + sidebar.cpp)
//
// A thread with SessionMeta::snoozed_until != 0 is "snoozed": hidden from the
// active sidebar lists and parked in a collapsed "Snoozed" section until its
// wake time arrives (auto-wake sweep runs in AppState::poll_agent_events on
// the 50 ms UI tick and in reload_sessions) or the user unsnoozes it.
// snoozed_until is a unix-ms timestamp, same units as created/updated.
//   snooze_preset_until_ms  — wall-clock preset math (local time; "tonight" =
//                             21:00 today, "tomorrow" = 09:00 next day).
//   parse_snooze_duration   — "90m" / "3h" / "1h30m" / "2d" / bare minutes.
//   snooze_thread           — set snoozed_until + store->save_meta + toast.
//   unsnooze_thread         — clear snoozed_until + save_meta + toast.
//   sweep_expired_snoozes   — wake every thread whose time arrived (clears,
//                             persists, marks unread, toasts); returns count.
//   snooze_action_apply     — thread_action dispatch for "unsnooze" and
//                             "snooze:<preset>" action ids.
//   partition_snoozed_sessions — sidebar list split: active vs snoozed
//                             (snoozed sorted by soonest wake first).
// ---------------------------------------------------------------------------
enum class SnoozePreset : uint8_t { OneHour, ThreeHours, Tonight, TomorrowMorning, NextWeek };

// True while the snooze is still in effect at now_ms. Boundary: a snooze whose
// time has arrived counts as awake even before the sweep persists the clear.
inline bool thread_is_snoozed(const SessionMeta& m, uint64_t now_ms) {
    return m.snoozed_until != 0 && m.snoozed_until > now_ms;
}

// "in 45m" / "in 3h" / "in 2d" trailing label for snoozed rows ("" when awake).
inline std::string format_snooze_until(uint64_t until_ms, uint64_t now_ms) {
    if (until_ms == 0 || until_ms <= now_ms) return {};
    const uint64_t sec = (until_ms - now_ms) / 1000;
    if (sec < 60) return "in <1m";
    const uint64_t min = sec / 60;
    if (min < 60) return "in " + std::to_string(min) + "m";
    const uint64_t hr = min / 60;
    if (hr < 24) return "in " + std::to_string(hr) + "h";
    return "in " + std::to_string(hr / 24) + "d";
}

uint64_t snooze_preset_until_ms(SnoozePreset preset, uint64_t now_ms);
bool parse_snooze_duration(std::string_view text, uint64_t now_ms, uint64_t& out_until_ms);
bool snooze_thread(AppState& st, const std::string& id, uint64_t until_ms);
bool unsnooze_thread(AppState& st, const std::string& id);
size_t sweep_expired_snoozes(AppState& st, uint64_t now_ms);
bool snooze_action_apply(AppState& st, const std::string& id, const std::string& action);
void partition_snoozed_sessions(const AppState& st, uint64_t now_ms,
                                std::vector<const SessionMeta*>& active,
                                std::vector<const SessionMeta*>& snoozed);

// ---------------------------------------------------------------------------
// Sidebar draft filtering (L14; defined in sidebar.cpp)
//
// New-thread creation is memory-only. session_is_empty_draft is the exact
// predicate the sidebar render applies: true only for an AppState-owned
// ephemeral ID with no title and no live turns that is not active. Inactive
// empty drafts are hidden from Projects / Chats / Snoozed but remain reachable
// via tabs and the palette's merged session list. They have no disk record and
// are discarded on close/app exit. Already-persisted empty threads never match
// this predicate: they are not deleted or hidden based on disk emptiness.
// ---------------------------------------------------------------------------
bool session_is_empty_draft(const AppState& st, const SessionMeta& meta);

// ---------------------------------------------------------------------------
// Toast actions (L15: snooze-toast Undo; defined in app_state.cpp)
//
// ToastItem lives in the frozen AppState header (include/greencode/ui/app.hpp)
// and carries no action field, so the optional per-toast action lives in a
// file-local registry keyed by AppState* + toast id (the same frozen-header
// pattern as the runtime/approval books). snooze_thread attaches an
// UnsnoozeThread action to its "Thread snoozed" toast; toasts.cpp renders the
// action button next to the close button and dispatches it from event_toasts
// (unsnooze_thread for the target thread; the action's own "Thread awake"
// toast confirms). Toasts without a registered action render and behave
// exactly as before.
// ---------------------------------------------------------------------------
enum class ToastActionKind : uint8_t { UnsnoozeThread, OpenThread };

struct ToastAction {
    ToastActionKind kind = ToastActionKind::UnsnoozeThread;
    std::string label;      // button label ("Undo")
    std::string target_id;  // session id
};

void toast_set_action(AppState& st, uint64_t toast_id, ToastAction action);
std::optional<ToastAction> toast_get_action(const AppState& st, uint64_t toast_id);
void toast_clear_action(AppState& st, uint64_t toast_id);
// Drops registry entries whose toast is no longer in st.toasts (auto-expiry or
// the push_toast cap trim); called from those paths in app_state.cpp.
void toast_prune_actions(AppState& st);

// ---------------------------------------------------------------------------
// "Needs you" — durable workflow runs waiting on human approval
// (t3code "Needs you" / workflow questions parity; defined in app_state.cpp +
// sidebar.cpp)
//
// The CORE owns the durable state (include/greencode/core/workflow.hpp):
// list_pending_approvals() reads home_dir()/workflow-runs/*.json, and
// answer_workflow_approval() resumes a run SYNCHRONOUSLY (provider calls), so
// the UI never calls it on the UI thread:
//   PendingApprovalRow        — one cached sidebar row (copied record fields,
//                               incl. the gate's choices + timeout).
//   ApprovalAction            — Approve / Reject / Cancel / Choice dispatch kinds.
//   ApprovalAnswerResult      — worker-thread outcome, drained on the UI tick.
//   refresh_pending_approvals — disk refresh; force=false throttles to
//                               shell::kApprovalRefreshMs. Returns true when
//                               the visible row set changed (redraw hint).
//   pending_approval_rows     — copy of the cached rows (longest-waiting first).
//   approval_answer_in_flight — true while a run's answer is on a worker.
//   answer_approval_async     — dispatch Approve/Reject on a detached worker;
//                               the outcome is toasted from poll_agent_events.
//   answer_approval_choice_async — same for an object-form gate choice
//                               (answer_workflow_approval_choice); the caller
//                               validates requireReason before dispatching.
//   cancel_approval_async     — same for Cancel (withdraws a waiting run).
//   poll_pending_approvals    — UI-tick integration: drain finished answers
//                               into toasts + throttled refresh; called from
//                               AppState::poll_agent_events. Reload paths
//                               (reload_sessions) call refresh force=true.
//   format_waiting_since      — "waiting 5m" trailing label for rows.
//   format_approval_timeout_left — "times out in 25m" trailing label for rows
//                               whose gate declared a timeout.
// ---------------------------------------------------------------------------
struct PendingApprovalRow {
    std::string run_id;
    std::string workflow_name;
    std::string question;               // pending_approval_question ("" when unset)
    std::string step;                   // pending_approval_step (fallback label)
    uint64_t approval_requested_at = 0;  // unix ms
    // Object-form gate extras, captured at pause time (empty choices =
    // binary yes/no gate, which keeps the hover ✓/✗/■ actions).
    std::vector<WorkflowApprovalChoice> choices;  // declared answers
    uint64_t approval_timeout_ms = 0;             // gate timeout; 0 = none
    // Hand-written (not defaulted): WorkflowApprovalChoice declares no
    // operator== and the core header is frozen for this feature.
    bool operator==(const PendingApprovalRow& o) const {
        if (run_id != o.run_id || workflow_name != o.workflow_name || question != o.question ||
            step != o.step || approval_requested_at != o.approval_requested_at ||
            approval_timeout_ms != o.approval_timeout_ms ||
            choices.size() != o.choices.size()) {
            return false;
        }
        for (size_t i = 0; i < choices.size(); ++i) {
            const WorkflowApprovalChoice& a = choices[i];
            const WorkflowApprovalChoice& b = o.choices[i];
            if (a.value != b.value || a.description != b.description ||
                a.require_reason != b.require_reason) {
                return false;
            }
        }
        return true;
    }
};

enum class ApprovalAction : uint8_t { Approve, Reject, Cancel, Choice };

struct ApprovalAnswerResult {
    std::string run_id;
    std::string workflow_name;
    ApprovalAction action = ApprovalAction::Approve;
    std::string choice_value;  // the picked choice when action == Choice
    std::string reason;        // reason text submitted with the answer ("" when none)
    bool ok = false;        // the core call itself succeeded
    std::string status;     // resulting run status (when ok)
    std::string error;      // call failure, or the record error when status is "failed"
};

// "waiting <1m" / "waiting 5m" / "waiting 3h" / "waiting 2d" trailing label
// for approval rows ("" when the timestamp is missing or in the future).
// Floor semantics mirror format_snooze_until / format_relative_time.
inline std::string format_waiting_since(uint64_t since_ms, uint64_t now_ms) {
    if (since_ms == 0 || since_ms > now_ms) return {};
    const uint64_t sec = (now_ms - since_ms) / 1000;
    if (sec < 60) return "waiting <1m";
    const uint64_t min = sec / 60;
    if (min < 60) return "waiting " + std::to_string(min) + "m";
    const uint64_t hr = min / 60;
    if (hr < 24) return "waiting " + std::to_string(hr) + "h";
    return "waiting " + std::to_string(hr / 24) + "d";
}

// "times out in <1m" / "times out in 25m" / "times out in 2h" trailing label
// for approval rows whose gate declared a timeout ("": no timeout, or the
// requested-at timestamp is missing). "timeout due" once the deadline has
// passed — sweep_timed_out_approvals cancels the run; the label flags the
// overdue row until the next refresh drops it. Floor semantics mirror
// format_waiting_since / format_snooze_until.
inline std::string format_approval_timeout_left(uint64_t requested_at_ms, uint64_t timeout_ms,
                                                uint64_t now_ms) {
    if (timeout_ms == 0 || requested_at_ms == 0) return {};
    const uint64_t due = requested_at_ms + timeout_ms;
    if (due <= now_ms) return "timeout due";
    const uint64_t sec = (due - now_ms) / 1000;
    if (sec < 60) return "times out in <1m";
    const uint64_t min = sec / 60;
    if (min < 60) return "times out in " + std::to_string(min) + "m";
    const uint64_t hr = min / 60;
    if (hr < 24) return "times out in " + std::to_string(hr) + "h";
    return "times out in " + std::to_string(hr / 24) + "d";
}

bool refresh_pending_approvals(AppState& st, bool force = false);
std::vector<PendingApprovalRow> pending_approval_rows(const AppState& st);
bool approval_answer_in_flight(const AppState& st, const std::string& run_id);
bool answer_approval_async(AppState& st, const std::string& run_id, bool approve);
bool cancel_approval_async(AppState& st, const std::string& run_id);
// Object-form gate answer: dispatches answer_workflow_approval_choice(run_id,
// choice_value, reason) on a detached worker (same in-flight guard + toast
// drain as the binary path). The caller validates requireReason before
// dispatching — an empty reason must never reach the worker.
bool answer_approval_choice_async(AppState& st, const std::string& run_id,
                                  const std::string& choice_value, const std::string& reason);
bool poll_pending_approvals(AppState& st);

// ---------------------------------------------------------------------------
// Synara-style project hubs (defined in app_state.cpp + sidebar.cpp +
// palette.cpp)
//
// The CORE owns all durable state (include/greencode/core/hubs.hpp): hub
// records live in home_dir()/hubs/hubs.json and coordinator transcripts stay
// in the existing SessionStore. This frontend only calls the real core API
// (create_hub / bind_hub / list_hubs / find_hub_by_id / remove_hub_by_id); it
// keeps no second persistence store and never bypasses core validation or
// locking. The cached list below is a read-through UI cache only.
//
// Per-AppState state lives in a file-local book (the same pattern as the
// approval/monitor books), so the public AppState header needs no new field.
//   refresh_hubs           — disk refresh via list_hubs(); force=false
//                            throttles to shell::kHubRefreshMs. On failure the
//                            last good rows are kept and the error is recorded
//                            for inline display. Returns true when the visible
//                            row set changed (redraw hint).
//   hub_rows               — copy of the cached HubSummary rows (oldest first).
//   hub_last_error         — last list_hubs() failure ("" when healthy); the
//                            sidebar renders it inline instead of bricking the
//                            valid rows.
//   hub_quarantined_count  — read-only count of artifacts the core preserved
//                            under hubs/quarantine. The core's list API reports
//                            quarantines silently, so the UI inspects the
//                            directory (read-only) to show a visible notice
//                            rather than silently dropping rows.
//   poll_hubs              — UI-tick integration (throttled refresh); called
//                            from AppState::poll_agent_events alongside the
//                            approval and PR-watch hooks. Reload paths
//                            (reload_sessions) call refresh_hubs force=true,
//                            and an approval-list change force-refreshes so a
//                            hub's pending-approval badge never lags an answer.
//   hub_context_project    — project root for create/bind: the enclosing known
//                            project of the active thread (or active_cwd).
//   hub_create_for_project — create_hub() + toast + book/session refresh.
//   hub_bind_thread        — bind_hub() + toast + book refresh. Coexists with
//                            the ephemeral-draft system: an un-promoted draft
//                            is first persisted through the draft system's own
//                            AppState::persist_ephemeral_draft (the core
//                            resolves coordinators through the SessionStore);
//                            promotion failure leaves the draft untouched and
//                            is surfaced visibly.
//   hub_remove_by_id       — remove_hub_by_id() + toast + book refresh.
//                            NON-DESTRUCTIVE: never deletes the coordinator
//                            SessionMeta or its transcript (core guarantee).
//   hub_open_coordinator   — switch to the hub: open_thread() on the
//                            designated coordinator; a visible error toast
//                            when the thread cannot be loaded (stale record).
//   hub_icon_for_key       — maps a core coordinator icon key to an IconId;
//                            unknown keys fall back to the "hub" glyph (the
//                            core tolerates unknown keys on reads).
//   hub_color_for_key      — packed 0xRRGGBB for a core color key (nullopt
//                            for "default"/unknown -> theme default tint).
// ---------------------------------------------------------------------------
bool refresh_hubs(AppState& st, bool force = false);
std::vector<HubSummary> hub_rows(const AppState& st);
std::string hub_last_error(const AppState& st);
size_t hub_quarantined_count(const AppState& st);
bool poll_hubs(AppState& st);
std::filesystem::path hub_context_project(const AppState& st);
std::optional<HubSummary> hub_create_for_project(AppState& st,
                                                 const std::filesystem::path& project,
                                                 const HubAppearance& appearance);
std::optional<HubSummary> hub_bind_thread(AppState& st, const std::filesystem::path& project,
                                          const std::string& thread_id,
                                          const HubAppearance& appearance);
bool hub_remove_by_id(AppState& st, const std::string& hub_id);
bool hub_open_coordinator(AppState& st, const std::string& hub_id);
IconId hub_icon_for_key(std::string_view key);
std::optional<uint32_t> hub_color_for_key(std::string_view key);

// ---------------------------------------------------------------------------
// Durable local-command monitors (minimal desktop vertical slice)
//
// The real core owns definitions, locking, execution, timeout and persistence.
// A file-local per-AppState book caches display rows and in-memory unread bits;
// detached workers retain only that book and its thread-safe EventQueue, never
// AppState or PlatformWindow. poll_monitors drains real monitor.wake /
// monitor.notification events and completions on the UI thread, then launches
// at most one throttled run_due_monitors sweep. It is called after PR-watch and
// hubs so every existing poll hook keeps its order.
//
// monitor.wake presents Working; monitor.notification presents success/error,
// a bounded toast and an unread monitor row. No session or tab is inferred
// from a monitor id. Clicking the row's normal hit region is an explicit Mark
// read: it clears only that row and shows its bounded detail in a toast.
// ---------------------------------------------------------------------------
struct MonitorStatusRow {
    std::string id;
    std::string name;
    std::string status;       // scheduled | Working | success | failed | stopped | file error
    std::string detail;       // bounded last output/error for the row and Mark read toast
    std::string stop_reason;  // one-shot | expired | success | failure-threshold
    bool running = false;
    bool unread = false;
    bool file_issue = false;
};

std::vector<MonitorStatusRow> monitor_status_rows(const AppState& st);
bool monitor_sweep_in_flight(const AppState& st);
bool poll_monitors(AppState& st, uint64_t now_ms);
bool mark_monitor_read(AppState& st, const std::string& id);

// ---------------------------------------------------------------------------
// Forked one-prompt side chats (minimal desktop vertical slice)
//
// /side and /btw intercept before ordinary parent send. One outstanding
// operation per AppState keeps completion correlation and double-submit behavior
// deterministic. The worker uses the real core registry/fork/run/bring-back APIs
// with tools and compaction disabled and SideChatPermissionPolicy::Deny; no
// permission callback crosses the core lock contract. Workers retain only the
// book, Config and SessionStore, never AppState or PlatformWindow.
//
// Completed forks reload into the existing flat session sidebar. Bring back is
// explicit, core-revalidated, and delivers composer_text at most once per
// operation to the parent composer without auto-send. A thread/location change
// after the click refuses delivery without navigating. Interactive permission
// prompts and parent-link nesting are outside this slice.
// ---------------------------------------------------------------------------
struct SideChatStatusRow {
    std::string operation_id;
    std::string parent_id;
    std::string side_chat_id;
    std::string prompt;
    std::string status = "Working";  // Working | completed | failed | cancelled | timeout
    std::string error;
    std::string answer;
    std::string quote;
    std::string composer_text;
    std::string permission_policy = "deny";
    uint64_t started_at = 0;
    bool answer_complete = false;
    bool worker_in_flight = false;
    bool bring_back_in_flight = false;
    bool composer_pending = false;
    bool delivered = false;  // successful composer delivery is one-shot per operation
};

std::optional<SideChatStatusRow> side_chat_status(const AppState& st);
bool poll_side_chats(AppState& st, uint64_t now_ms);
bool side_chat_bring_back(AppState& st, const std::string& operation_id);

// ---------------------------------------------------------------------------
// Last pointer-event modifiers (defined in top_strip.cpp)
//
// The shell's event handler records the mods of every MouseMove/MouseDown/
// MouseUp it sees. The model picker's shift-click fan-out consults this
// because the frozen chat dispatch drops a click's own mods and synthetic
// input (UI automation) never updates the window-server modifier state.
//   out_ms — optional receipt of the unix-ms timestamp of those mods.
// ---------------------------------------------------------------------------
Modifiers last_pointer_mods(uint64_t* out_ms = nullptr);

// ---------------------------------------------------------------------------
// Project chip & picker (Synara ProjectPicker parity; defined in top_strip.cpp)
//
// The current-project chip lives at the leading edge of the top strip's
// Zone B (and as the directory pill on the centered empty-draft hero in the
// chat view). It opens a searchable picker anchored below the chip listing
// st.projects with name + full path, a checkmark on the current project,
// case-insensitive name/path filtering (UTF-8 safe, incl. Japanese),
// Up/Down/Enter/Escape + mouse behavior, an empty state, and an
// "Open folder..." action through PlatformWindow::open_folder_dialog.
//
// The AppState header is frozen and ShellView::Impl is private to the shell,
// while the empty-draft pill lives in the chat view — so the picker state
// lives in a file-local registry keyed by AppState* (the same frozen-header
// pattern as the runtime/approval/toast books). UI thread only; ~AppState
// tears the entry down via project_picker_forget.
// ---------------------------------------------------------------------------

enum class ProjectSelectResult : uint8_t {
    Selected,    // active_cwd switched, projects rebuilt, navigated to Home
    Unchanged,   // same project: strict no-op (no navigation, no persistence)
    Missing,     // directory no longer exists: error toasted, state untouched
};

struct ProjectPickerState {
    bool open = false;
    std::string query;         // committed search text (UTF-8)
    std::string marked;        // interim IME composition (not filtered until committed)
    bool ime_active = false;   // IME owns keys until commit/cancel
    size_t selected = 0;       // filtered-row index; == row count -> "Open folder..."
    float scroll = 0.f;
    float content_height = 0.f;
    float list_height = 0.f;
    std::string error;         // footer error line (missing project, dialog failure)
    Rect chip_rect{};          // last-frame top-strip chip geometry (AX landmark)
    Rect card_rect{};          // last-frame picker card geometry (AX landmark)
    // Current-frame AX children. Rows are published only for visible hit rects,
    // so an AX press follows the same normal mouse path without stale geometry.
    AccessibilityNode ax_input;
    std::vector<AccessibilityNode> ax_rows;
    AccessibilityNode ax_open_folder;
    // Anchor override for non-top-strip triggers (chat heading / composer
    // tray). Empty -> anchor below the top-strip chip. above=true flips the
    // card above the anchor (composer tray, Synara side="top"); center=true
    // centers the card on the anchor (heading trigger, Synara align="center").
    Rect anchor_rect{};
    bool anchor_above = false;
    bool anchor_center = false;
    // Read-only current-branch chip cache (TTL-refreshed from .git/HEAD).
    std::string branch;
    std::string branch_cwd_key;
    uint64_t branch_fetched_ms = 0;
};

ProjectPickerState& project_picker_state(AppState& st);
bool project_picker_is_open(const AppState& st);
// Opens/closes the picker. Opening resets query/selection/scroll/error, clears
// any anchor override (default: below the top-strip chip) and pre-selects the
// current project row. Never persists anything by itself.
void project_picker_set_open(AppState& st, bool open);
// Default entry point: opens the picker anchored below the top-strip chip
// (declared again in chat/internal.hpp for the chat views).
void open_project_picker(AppState& st);
// Chat trigger entry point: opens the picker anchored to an arbitrary trigger
// rect (heading: below+centered; composer tray: above+start-aligned).
void open_project_picker_at(AppState& st, Rect anchor, bool above, bool center);
void project_picker_forget(AppState& st);

// Read-only current-branch chip text for active_cwd ("" when not a git repo or
// unavailable). Reads .git/HEAD directly — git::current_branch spawns a
// process and is NOT safe per frame — walking up from active_cwd (bounded)
// and handling worktree .git files. Cached per AppState with
// kBranchChipRefreshMs TTL; no checkout, no remote behavior. Defined in
// top_strip.cpp; declared again in chat/internal.hpp.
std::string current_branch_chip_text(AppState& st);

// Project selection shared by the picker rows, the "Open folder..." action,
// and the greencode://open deep link (AppState::open_link) so the paths never
// diverge. persist_add=true is the explicit, intentional config persistence
// (add_project); merely opening the picker or selecting an already-registered
// project never writes config. On Selected: active_cwd updates, projects are
// rebuilt (active first) WITHOUT a session reload, and the state navigates to
// the Home/new-draft context (active_session_id cleared) — existing tabs,
// thread cwds, running turns, queues and unsaved drafts are untouched, and
// the existing main.cpp tick syncs inspector.set_cwd from active_cwd.
ProjectSelectResult select_project(AppState& st, const std::filesystem::path& dir,
                                   bool persist_add);

// Stable accessibility landmark for the chip + open picker, computed from the
// last-frame geometry in the picker registry. main.cpp appends these nodes to
// the workspace landmark tree (parent-owned integration hook).
std::vector<AccessibilityNode> project_picker_accessibility(AppState& st);

namespace shell {

// One filtered picker row (name + full path + current-check).
struct ProjectPickerRow {
    std::filesystem::path path;
    std::string name;      // basename
    bool current = false;  // path == active_cwd
};

// st.projects filtered by case-insensitive substring on name OR full path
// (UTF-8 safe: ASCII case folding, byte-substring match works for Japanese).
// Empty query returns every project in list order.
std::vector<ProjectPickerRow> project_picker_rows(const AppState& st, const std::string& query);

}  // namespace shell

// Rebuilds st.projects (active_cwd first, then configured projects, then
// session cwds; deduped by normalized path). Defined in app_state.cpp and
// exposed here so project selection can reorder the list WITHOUT a full
// reload_sessions() — which must stay free to merge other in-memory state
// (e.g. the parallel ephemeral-draft work) without side effects.
void rebuild_projects(AppState& st);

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

    // Hover tooltip (full thread title on truncated tabs, full question text
    // on "Needs you" rows). Set during render passes, drawn by
    // render_overlays via render_tooltip; cleared at the start of every
    // render_frame.
    std::string tooltip_text;
    Rect tooltip_anchor{};
    std::string tooltip_last_text;
    Rect tooltip_last_anchor{};

    // Pane resize drag state.
    bool dragging_sidebar = false;
    bool dragging_inspector = false;
    bool dock_switcher_open = false;

    // Sidebar scroll offset (px).
    float sidebar_scroll = 0.f;
    float chats_scroll = 0.f;  // pinned Chats footer list

    // Command palette state.
    std::string palette_query;
    std::string palette_marked;
    size_t palette_selected = 0;
    float palette_scroll = 0.f;
    float palette_content_height = 0.f;
    float palette_list_height = 0.f;
    bool palette_was_open = false;
    bool palette_dirty = true;
    std::vector<shell::PaletteEntry> palette_entries;
    AppearTransition palette_appear;

    // Shortcuts modal state.
    std::string shortcuts_query;
    float shortcuts_scroll = 0.f;
    float shortcuts_list_height = 0.f;
    bool shortcuts_was_open = false;
    AppearTransition shortcuts_appear;

    // Entrance transitions for transient shell overlays (epoch bumps per open).
    AppearTransition thread_menu_appear;
    AppearTransition usage_appear;
    AppearTransition project_picker_appear;
    AppearTransition hub_confirm_appear;
    AppearTransition dock_switcher_appear;
    AppearTransition tooltip_appear;

    // Provider usage rings & popover (rail.cpp).
    uint64_t usage_refreshed_ms = 0;
    std::vector<shell::UsageRingInfo> usage_rings;
    std::string open_usage_provider;

    // Sidebar thread context menu & inline rename (sidebar.cpp).
    std::string menu_thread_id;
    Point menu_pos{};
    bool menu_confirm_delete = false;
    bool menu_snooze_mode = false;    // menu drilled into the snooze preset list
    bool menu_snooze_custom = false;  // ... and then into the custom duration input
    bool menu_handoff_mode = false;
    bool menu_fork_mode = false;
    bool menu_copy_mode = false;
    std::string snooze_buf;
    std::string renaming_id;
    std::string rename_buf;
    // Inline approval-reason input (sidebar.cpp): opened by clicking a
    // requireReason choice pill on a "Needs you" row; Enter submits the
    // choice + reason, Esc cancels. approval_reason_run_id == "" = closed.
    std::string approval_reason_run_id;
    std::string approval_reason_choice;
    std::string approval_reason_buf;
    std::string sidebar_ime_marked;

    // Hub removal confirmation overlay (sidebar.cpp): empty = closed. Set by
    // the sidebar hover remove button and the palette "Remove hub" action;
    // Enter/click Remove confirms, Esc/Cancel/outside click aborts. Removal
    // itself always goes through hub_remove_by_id (the real core API) and is
    // non-destructive to the coordinator thread. The name/project are display
    // caches captured at open time so rendering never hits disk per frame.
    std::string hub_confirm_remove_id;
    std::string hub_confirm_remove_name;
    std::string hub_confirm_remove_project;
    void open_hub_confirm(const std::string& hub_id);
    void close_hub_confirm();
    Rect open_usage_anchor{};
    std::shared_ptr<shell::QuotaCache> quota_cache = std::make_shared<shell::QuotaCache>();

    // Frame sections (top_strip.cpp / rail.cpp / sidebar.cpp).
    void render_top_strip(IRenderer& r);
    void render_rail(IRenderer& r);
    void render_sidebar(IRenderer& r);
    void render_sidebar_workspace(IRenderer& r, float x, float& y, float w);
    void render_sidebar_settings(IRenderer& r, float x, float& y, float w);

    // Overlays (rail.cpp / palette.cpp / toasts.cpp / shortcuts_modal.cpp /
    // top_strip.cpp project picker / sidebar.cpp hub confirm).
    void render_usage_popover(IRenderer& r);
    void render_project_picker(IRenderer& r);
    void render_thread_menu(IRenderer& r);
    void render_palette(IRenderer& r);
    void render_toasts(IRenderer& r);
    void render_shortcuts_modal(IRenderer& r);
    void render_hub_confirm(IRenderer& r);  // sidebar.cpp — hub removal confirmation
    void render_dock_switcher(IRenderer& r);  // top_strip.cpp — right-panel switcher popover
    void render_tooltip(IRenderer& r);  // top_strip.cpp — hover tooltip (M7/M8)

    // Event handling per region.
    bool event_top_strip(const InputEvent& ev);
    bool event_rail(const InputEvent& ev);
    bool event_usage_popover(const InputEvent& ev);
    bool event_project_picker(const InputEvent& ev);
    void activate_project_picker_row(size_t row);
    void activate_project_picker_open_folder();
    bool event_thread_menu(const InputEvent& ev);
    void thread_action(const std::string& id, const std::string& action);
    void close_thread_menu();
    void commit_rename();
    void close_approval_reason();
    bool event_sidebar(const InputEvent& ev);
    bool event_palette(const InputEvent& ev);
    bool event_toasts(const InputEvent& ev);
    bool event_shortcuts(const InputEvent& ev);
    bool event_hub_confirm(const InputEvent& ev);  // sidebar.cpp — modal capture
    bool event_dock_switcher(const InputEvent& ev);  // top_strip.cpp — popover capture

    // Palette support (palette.cpp).
    std::vector<shell::PaletteEntry> build_palette_entries() const;
    void ensure_palette_entries();
    void run_palette_action(const shell::PaletteEntry& entry);
    void move_palette_selection(int delta);

    // Shared chrome helpers (top_strip.cpp / rail.cpp).
    void refresh_usage_rings(const Theme& tk, bool force = false);
    void trigger_quota_fetch(const std::string& provider_id, bool force = false);
    void update_cursor();
    bool over_shell_button(Point p) const;
};

}  // namespace greencode::ui
