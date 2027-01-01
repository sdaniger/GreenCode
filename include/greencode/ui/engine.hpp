#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/types.hpp"

namespace greencode::ui {

struct Point {
    float x = 0.f;
    float y = 0.f;
};

struct Size {
    float w = 0.f;
    float h = 0.f;
};

struct Rect {
    float x = 0.f;
    float y = 0.f;
    float w = 0.f;
    float h = 0.f;

    float right() const noexcept { return x + w; }
    float bottom() const noexcept { return y + h; }
    bool empty() const noexcept { return w <= 0.f || h <= 0.f; }

    bool contains(Point p) const noexcept {
        return p.x >= x && p.x <= x + w && p.y >= y && p.y <= y + h;
    }

    bool operator==(const Rect&) const noexcept = default;

    Rect inset(float dx, float dy) const noexcept {
        return {x + dx, y + dy, std::max(0.f, w - 2.f * dx), std::max(0.f, h - 2.f * dy)};
    }

    Rect inset(float d) const noexcept { return inset(d, d); }

    Rect intersect(Rect o) const noexcept {
        float nx = std::max(x, o.x);
        float ny = std::max(y, o.y);
        float nr = std::min(right(), o.right());
        float nb = std::min(bottom(), o.bottom());
        return {nx, ny, std::max(0.f, nr - nx), std::max(0.f, nb - ny)};
    }
};

// A small, platform-neutral semantic snapshot for custom-rendered UI. Frames
// use the same logical, top-left-origin coordinates as InputEvent. This is
// intentionally a landmark tree, not a second immediate-mode layout system.
enum class AccessibilityRole : uint8_t {
    Group,
    TextArea,
    List,
    Row,
    Button,
    StaticText,
};

struct AccessibilityNode {
    AccessibilityRole role = AccessibilityRole::Group;
    // Identifier is the stable AX identity key. target_key distinguishes a
    // reused identifier that now refers to another logical target (for
    // example, a composer belonging to a different session).
    std::string identifier;
    std::string target_key;
    std::string label;
    std::string value;
    // When true, publish value even if it is empty (an empty composer). When
    // false, publish no AX value attribute; value and role-derived fallbacks
    // are ignored. This keeps an intentionally empty value distinct from no
    // value property at all.
    bool value_valid = false;
    std::string placeholder;
    Rect frame;
    bool enabled = true;
    bool selected = false;
    bool focusable = false;
    bool focused = false;
    bool editable = false;
    // Opt-in only for geometry the publisher can prove is current. The
    // default keeps uncertain custom-rendered landmarks read-only.
    bool activatable = false;
    std::vector<AccessibilityNode> children;

    bool operator==(const AccessibilityNode&) const = default;
};

struct Radii {
    float tl = 0.f;
    float tr = 0.f;
    float br = 0.f;
    float bl = 0.f;

    static constexpr Radii all(float r) noexcept { return {r, r, r, r}; }
};

struct Color {
    float r = 0.f;
    float g = 0.f;
    float b = 0.f;
    float a = 0.f;

    static constexpr Color rgba(float r_, float g_, float b_, float a_ = 1.f) noexcept {
        return {r_, g_, b_, a_};
    }

    static constexpr Color hex(uint32_t rgb, float a_ = 1.f) noexcept {
        return {
            static_cast<float>((rgb >> 16) & 0xff) / 255.f,
            static_cast<float>((rgb >> 8) & 0xff) / 255.f,
            static_cast<float>(rgb & 0xff) / 255.f,
            a_,
        };
    }

    static constexpr Color rgba8(uint8_t r_, uint8_t g_, uint8_t b_, float a_ = 1.f) noexcept {
        return {r_ / 255.f, g_ / 255.f, b_ / 255.f, a_};
    }

    constexpr Color with_alpha(float a_) const noexcept { return {r, g, b, a_}; }

    constexpr Color mul_alpha(float factor) const noexcept { return {r, g, b, a * factor}; }

    static constexpr Color mix(Color c1, Color c2, float t) noexcept {
        return {
            c1.r + (c2.r - c1.r) * t,
            c1.g + (c2.g - c1.g) * t,
            c1.b + (c2.b - c1.b) * t,
            c1.a + (c2.a - c1.a) * t,
        };
    }
};

// GPU instanced command structs (flat, POD, zero heap allocs per element).
struct alignas(16) QuadCmd {
    float x, y, w, h;
    float clip_x, clip_y, clip_w, clip_h;
    Color fill;
    Color fill_bottom;      // bottom color for vertical gradient (QUAD_KIND_SURFACE)
    Color border;
    Color glow_color;       // custom shadow/focus-halo color (a==0 => macOS dark drop shadow)
    Radii radii;
    float border_width = 0.f;
    float shadow_blur = 0.f;
    float ring_progress = 0.f;  // 0..1 for Ring; top_highlight_alpha (0..1) for Surface
    uint32_t kind = 0;          // 0=rounded rect, 1=ring, 2=segment, 3=surface, 4=radial glow
};

struct alignas(16) GlyphCmd {
    float x, y, w, h;
    float u0, v0, u1, v1;
    float clip_x, clip_y, clip_w, clip_h;
    Color color;
};

struct alignas(16) SpriteCmd {
    float x, y, w, h;
    float u0, v0, u1, v1;
    float clip_x, clip_y, clip_w, clip_h;
    Color tint;
    float radius = 0.f;
    uint32_t texture_id = 0;
    uint32_t pad0 = 0;
    uint32_t pad1 = 0;
};

struct ImageMetrics {
    uint32_t width = 0;
    uint32_t height = 0;
};

class FrameArena {
public:
    std::vector<QuadCmd> quads;
    std::vector<GlyphCmd> glyphs;
    std::vector<SpriteCmd> sprites;
    std::vector<Rect> clip_stack;

    void reset_for_frame(Size viewport);
    void shrink_to_fit_idle();
    Rect current_clip() const noexcept;
    void push_clip(Rect r);
    void pop_clip();
};

// Exact Synara geometry & typography constants.
namespace metrics {
inline constexpr float TOP_BAR_HEIGHT = 44.f;
inline constexpr float TRAFFIC_LIGHT_GUTTER = 90.f;
inline constexpr float RAIL_WIDTH = 51.f;
inline constexpr float SIDEBAR_DEFAULT_WIDTH = 256.f;
inline constexpr float SIDEBAR_MIN_WIDTH = 208.f;
inline constexpr float SIDEBAR_MAX_WIDTH = 480.f;
inline constexpr float INSPECTOR_DEFAULT_WIDTH = 420.f;
inline constexpr float INSPECTOR_MIN_WIDTH = 260.f;
inline constexpr float INSPECTOR_MAX_WIDTH = 640.f;
inline constexpr float MAIN_CONTENT_MIN_WIDTH = 460.f;

inline constexpr float INSET_RADIUS = 13.f;
inline constexpr float INSET_GAP = 3.f;
inline constexpr float RADIUS_SM = 6.f;
inline constexpr float RADIUS_MD = 8.f;
inline constexpr float RADIUS_LG = 10.f;
inline constexpr float RADIUS_XL = 14.f;
inline constexpr float RADIUS_2XL = 18.f;
inline constexpr float RADIUS_COMPOSER = 19.2f;
inline constexpr float RADIUS_COMPOSER_TRAY = 24.2f;

inline constexpr float TEXT_UI = 13.f;
inline constexpr float TEXT_UI_LG = 14.f;
inline constexpr float TEXT_UI_XL = 18.2f;
inline constexpr float TEXT_UI_SM = 12.f;
inline constexpr float TEXT_UI_XS = 11.f;
inline constexpr float TEXT_UI_2XS = 10.f;
inline constexpr float TEXT_CHAT = 13.f;
inline constexpr float TEXT_CHAT_CODE = 12.f;
inline constexpr float TEXT_CHAT_SM = 12.f;
}  // namespace metrics

enum class ThemeVariant : uint8_t {
    Dark,
    Light,
};

enum class GlassStyle : uint8_t {
    Solid,
    Frosted,
    Liquid,
};

GlassStyle parse_glass_style(std::string_view s) noexcept;
const char* glass_style_id(GlassStyle s) noexcept;

struct ThemePresetInfo {
    const char* id;
    const char* name_en;
    const char* name_ja;
    ThemeVariant variant;
    uint32_t preview_bg;
    uint32_t preview_sidebar;
    uint32_t preview_accent;
    uint32_t preview_glow;
};

struct AccentSwatchInfo {
    const char* id;
    const char* name_en;
    const char* name_ja;
    uint32_t dark_rgb;
    uint32_t light_rgb;
    uint32_t dark_focus_rgb;
    uint32_t light_focus_rgb;
};

struct Theme {
    ThemeVariant variant = ThemeVariant::Dark;

    Color window_bg;
    Color shell_bg;
    Color sidebar_bg;
    Color content_bg;
    Color card_bg;
    Color composer_bg;
    Color editor_bg;
    Color code_block_bg;
    Color user_msg_bg;
    Color popover_bg;
    Color popover_border;

    Color foreground;
    Color muted_foreground;
    Color text_secondary;
    Color text_tertiary;

    Color border;
    Color border_light;
    Color border_heavy;
    Color border_focus;
    Color rail_seam;
    Color rail_inset_border;

    Color accent;            // Synara warm orange #f2612d / #c74614
    Color full_access;       // #fe8549
    Color success;           // #00a240
    Color destructive;       // #e02e2a
    Color purple;            // #b06dff
    Color warning;           // #f5b44a
    Color blue;              // #3b82f6
    Color claude_accent;     // #d97757

    Color list_hover;
    Color list_active;
    Color btn_primary_bg;
    Color btn_primary_fg;
    Color btn_secondary_bg;
    Color btn_secondary_hover;
    Color diff_added_bg;
    Color diff_deleted_bg;

    // Synara native-vibrancy & flush graphite chrome surface tokens
    Color rail_shell_bg;
    Color rail_panel_bg;
    Color chat_surface_bg;
    Color tab_active_bg;
    Color composer_tray_bg;
    Color composer_tray_border;
    Color composer_inner_bg;
    Color chrome_divider;
    Color surface_divider;
    Color open_btn_bg;
    Color open_btn_border;

    // Glass & ambient aurora tokens
    GlassStyle glass_style = GlassStyle::Frosted;
    float popover_glass = 0.74f;  // tint strength of floating panes; the rest is blurred backdrop
    Color ambient_primary = Color::hex(0xf2612d);
    Color ambient_secondary = Color::hex(0x8b5cf6);

    // Text on an accent fill. Only the one next action on screen is filled.
    Color on_accent() const {
        return variant == ThemeVariant::Dark ? Color::hex(0x0f1512) : Color::hex(0xffffff);
    }
    static Theme dark();
    static Theme light();
    static Theme for_variant(ThemeVariant v) { return v == ThemeVariant::Dark ? dark() : light(); }
    static const std::vector<ThemePresetInfo>& presets();
    static const std::vector<AccentSwatchInfo>& accent_swatches();
    static const ThemePresetInfo* find_preset(std::string_view id);
    // The preset `resolve` draws for a saved id: itself, its light or dark
    // counterpart, or the default when the id is unknown.
    static std::string_view active_preset(std::string_view id, ThemeVariant variant) noexcept;
    static std::string_view counterpart_preset(std::string_view id, ThemeVariant target_variant) noexcept;
    static Theme resolve(
        std::string_view preset_id,
        ThemeVariant fallback_variant,
        std::string_view accent_override = "theme",
        GlassStyle glass = GlassStyle::Frosted);
};

enum class FontStyle : uint8_t {
    Ui,
    UiMedium,
    UiSemiBold,
    UiBold,
    Mono,
    MonoBold,
    UiItalic,
};

enum class IconId : uint16_t {
    Home,
    Inbox,
    Palette,
    Projects,
    Tasks,
    Workflows,
    Clock,
    Grid,
    MoreDots,
    GitBranch,
    Plugins,
    Settings,
    Search,
    NewThread,
    SidebarToggle,
    ChevronLeft,
    ChevronRight,
    ChevronDown,
    ChevronRightSm,
    Close,
    Plus,
    SendUp,
    StopSquare,
    Mic,
    Attach,
    Image,
    Folder,
    FolderOpen,
    File,
    Terminal,
    Diff,
    Eye,
    Check,
    Spinner,
    Sun,
    Moon,
    Help,
    Account,
    Shield,
    Sparkles,
    Copy,
    ArrowDown,
    Commit,
    Refresh,
    ExternalOpen,
    Command,
    ArrowLeft,
    ArrowRight,
    ChevronUp,
    SplitPane,
    Layout,        // composer side-panel toggle (Synara)
    CircleDashed,  // pending plan step
    CircleCheck,   // finished plan step
    Stack,         // grouped tool calls
    Globe,
    CodeReview,
    HelpCircle,
    UserCircle,
    Ellipsis,
    Pin,
    Archive,
    Star,
    StarFilled,
    Bug,
    Zap,
    Fork,
    AlertCircle,
    RotateCcw,
    Window,
    Sliders,
    Columns,
    MessageSquare,
    Code,
    DiffBadge,
    Undo,
    Expand,
    TextWrap,      // soft wrap toggle on code blocks
    BookOpen,      // generic tool call (Synara)
};

enum class CursorStyle : uint8_t {
    Arrow,
    IBeam,
    PointingHand,
    ResizeLeftRight,
};

enum class KeyCode : uint16_t {
    Unknown = 0,
    Enter,
    Tab,
    Backspace,
    Delete,
    Escape,
    Left,
    Right,
    Up,
    Down,
    Home,
    End,
    PageUp,
    PageDown,
    Space,
    Char,
};

struct Modifiers {
    bool shift = false;
    bool ctrl = false;
    bool alt = false;
    bool cmd = false;  // Super / Command on macOS
};

struct InputEvent {
    enum class Type : uint8_t {
        MouseMove,
        MouseDown,
        MouseUp,
        Scroll,
        KeyDown,
        TextInput,
        ImeMarkedText,
        ImeUnmark,
        Resize,
        AppearanceChanged,
        OpenUrl,
        FileDrop,
    };

    Type type = Type::MouseMove;
    Point pos;
    Point delta;
    int button = 0;       // 0=left, 1=right, 2=middle
    int click_count = 1;
    KeyCode key = KeyCode::Unknown;
    uint32_t codepoint = 0;  // lowercase ASCII or Unicode scalar when key == Char
    Modifiers mods;
    std::string text;        // UTF-8 for TextInput / ImeMarkedText / OpenUrl
    std::vector<std::string> dropped_paths;  // for FileDrop
    Size size;               // for Resize
    bool dark_appearance = true;
};

struct ByteSpan {
    size_t start = 0;
    size_t end = 0;
};

class IRenderer {
public:
    virtual ~IRenderer() = default;

    virtual const Theme& theme() const noexcept = 0;
    virtual void set_theme(ThemeVariant variant) = 0;
    virtual void set_theme_resolved(const Theme& resolved) { set_theme(resolved.variant); }
    virtual Size viewport() const noexcept = 0;
    virtual float scale_factor() const noexcept = 0;
    virtual float animation_time() const noexcept = 0;

    virtual void push_clip(Rect r) = 0;
    virtual void pop_clip() = 0;
    virtual Rect current_clip() const noexcept = 0;

    virtual void push_quad(Rect bounds, Color fill, float radius = 0.f, float border_width = 0.f, Color border = {}, float shadow_blur = 0.f) = 0;
    virtual void push_quad_radii(Rect bounds, Color fill, Radii radii, float border_width = 0.f, Color border = {}, float shadow_blur = 0.f) = 0;
    virtual void push_ring(Rect bounds, float stroke_width, Color track_color, Color arc_color, float progress_01) = 0;
    virtual void push_line(Point a, Point b, float thickness, Color color) = 0;

    virtual void push_surface(
        Rect bounds,
        Color fill_top,
        Color fill_bottom,
        Radii radii,
        float border_width = 0.f,
        Color border = {},
        float top_highlight_alpha = 0.f,
        float shadow_blur = 0.f,
        Color glow_color = {}) {
        (void)fill_bottom;
        (void)top_highlight_alpha;
        (void)glow_color;
        push_quad_radii(bounds, fill_top, radii, border_width, border, shadow_blur);
    }
    // A pane that blurs whatever was already drawn beneath it. `tint` alpha sets
    // how much of the blurred content shows. Renderers without a backdrop pass
    // fall back to an opaque surface so text on top stays readable.
    virtual void push_glass(Rect bounds, Color tint, float radius, Color border, float shadow_blur = 0.f) {
        push_quad(bounds, tint.with_alpha(1.f), radius, 1.f, border, shadow_blur);
    }
    // Menus, cards and notices that float above the content.
    void push_popover(Rect bounds, float radius, float shadow_blur, std::optional<Color> border = {}) {
        const Theme& t = theme();
        push_glass(bounds, t.popover_bg.with_alpha(t.popover_glass), radius, border.value_or(t.popover_border), shadow_blur);
    }
    virtual void push_radial_glow(Rect bounds, Color center_color) {
        (void)bounds;
        (void)center_color;
    }
    virtual void push_dot_grid(
        Rect bounds,
        Color dot_color,
        float spacing = 22.f,
        float dot_radius = 1.0f) {
        (void)bounds;
        (void)dot_color;
        (void)spacing;
        (void)dot_radius;
    }
    virtual float animate_value(uint64_t key, float target, float speed = 16.f) {
        (void)key;
        (void)speed;
        return target;
    }
    // Like animate_value, but the first frame starts from `initial` instead of
    // snapping to `target`, so an overlay can play an entrance transition the
    // frame it opens. Keys should be fresh per open (epoch-keyed).
    virtual float animate_value_from(uint64_t key, float target, float initial, float speed = 16.f) {
        (void)key;
        (void)initial;
        (void)speed;
        return target;
    }

    // Lightweight layer transforms for entrance transitions: nested alpha
    // multiplies every emitted color, nested translate offsets every emitted
    // geometry/clip. Default no-ops keep headless/test renderers unchanged.
    virtual void push_alpha(float alpha) { (void)alpha; }
    virtual void pop_alpha() {}
    virtual void push_translate(Point offset) { (void)offset; }
    virtual void pop_translate() {}
    // Keeps the platform animation timer ticking for continuous effects that
    // are not value transitions (e.g. a smoothly breathing text caret). The
    // platform may run these at a lower cadence than transitions.
    virtual void request_animation_tick() {}
    virtual void request_caret_tick() { request_animation_tick(); }

    virtual void push_text(std::string_view utf8, Point pos, float size_px, Color color, FontStyle style = FontStyle::Ui) = 0;
    virtual void push_clipped_text(std::string_view utf8, Rect box, float size_px, Color color, FontStyle style = FontStyle::Ui, bool center_v = true) = 0;
    virtual void push_shimmer_text(
        std::string_view utf8,
        Point pos,
        float size_px,
        Color base_color,
        Color peak_color,
        float sweep_x,
        float sweep_width,
        FontStyle style = FontStyle::Ui) {
        (void)peak_color;
        (void)sweep_x;
        (void)sweep_width;
        push_text(utf8, pos, size_px, base_color, style);
    }

    virtual Size measure_text(std::string_view utf8, float size_px, FontStyle style = FontStyle::Ui) = 0;
    virtual float line_height(float size_px, FontStyle style = FontStyle::Ui) = 0;
    virtual size_t char_offset_at_x(std::string_view utf8, float size_px, FontStyle style, float x) = 0;
    virtual std::vector<ByteSpan> wrap_text(std::string_view utf8, float max_width, float size_px, FontStyle style = FontStyle::Ui) = 0;

    virtual void draw_icon(IconId id, Rect bounds, Color color, float phase = 0.f) = 0;
    virtual void draw_provider_badge(std::string_view provider_id, Rect bounds, Color fallback_accent) = 0;
    // Draws a base64-encoded image decoded on demand and cached on the GPU.
    // Returns false if the image cannot be decoded or the renderer lacks image support.
    virtual bool draw_image(
        uint64_t /*image_key*/,
        std::string_view /*data_base64*/,
        Rect /*bounds*/,
        float /*radius*/ = 0.f,
        bool /*cover*/ = true,
        uint32_t /*max_decode_px*/ = 256,
        ImageMetrics* /*out_metrics*/ = nullptr) {
        return false;
    }
};

struct WindowConfig {
    std::string title = "GreenCode";
    float width = 1280.f;
    float height = 800.f;
    float min_width = 860.f;
    float min_height = 560.f;
    bool dark = true;
};

class PlatformWindow {
public:
    virtual ~PlatformWindow() = default;

    static std::unique_ptr<PlatformWindow> create(const WindowConfig& cfg);

    virtual void run(
        std::function<void(IRenderer&, Size)> on_render,
        std::function<bool(const InputEvent&)> on_event,
        std::function<void()> on_tick) = 0;

    virtual void request_redraw() = 0;
    virtual void request_tick() { request_redraw(); }
    virtual void set_animating(bool active) = 0;
    // The system setting that asks apps to drop see-through surfaces.
    virtual bool reduce_transparency() const { return false; }
    virtual void set_cursor(CursorStyle style) = 0;
    virtual void set_ime_rect(Rect r) = 0;
    virtual void discard_ime_marked_text() {}
    virtual void begin_window_drag() = 0;
    virtual void set_window_title(std::string_view title) = 0;

    // Publish semantic landmarks after a render pass. The default is a no-op
    // for platforms without a custom accessibility adapter. Implementations
    // must not use this snapshot to replace their normal input/focus paths.
    virtual void set_accessibility_nodes(std::vector<AccessibilityNode> nodes) {
        (void)nodes;
    }

    // Invalidate cached activation immediately when input may change layout.
    // The next render may publish a fresh snapshot; until then AX press fails.
    virtual void invalidate_accessibility_activation() {}

    virtual bool system_is_dark() const = 0;

    virtual std::string clipboard_get() const = 0;
    virtual void clipboard_set(std::string_view utf8) = 0;

    // Image paste / attach helpers. Return nullopt when the clipboard or file
    // holds no decodable image. Payloads come back downscaled (max 2048px on
    // the long edge) and base64-encoded, ready for Block::Kind::Image.
    virtual std::optional<ImageAttachment> clipboard_image_get() = 0;
    virtual std::optional<ImageAttachment> load_image_file(const std::filesystem::path& path) = 0;

    virtual std::optional<std::string> open_folder_dialog() = 0;
    virtual std::optional<std::string> open_file_dialog() = 0;
    virtual void open_url_external(std::string_view url) = 0;

    // Overlay a native image/video view at `rect` (logical, top-left origin).
    // Empty path hides it. Re-called every frame; same path just moves it.
    virtual void show_media(std::string_view /*path*/, Rect /*rect*/, bool /*video*/) {}

    // Window capture ("Attach window" in the '+' menu).
    struct CapturableWindow {
        uint32_t window_id = 0;
        std::string owner;
        std::string title;
    };
    virtual std::vector<CapturableWindow> list_capturable_windows() { return {}; }
    virtual std::optional<ImageAttachment> capture_window_image(uint32_t /*window_id*/) {
        return std::nullopt;
    }

    // Voice input recording (macOS AVAudioRecorder; 16 kHz mono WAV).
    virtual bool voice_recording_active() const { return false; }
    virtual Result<void> start_voice_recording(const std::filesystem::path& /*wav_path*/) {
        return Result<void>::failure("Voice recording is unavailable on this platform");
    }
    virtual Result<std::filesystem::path> stop_voice_recording() {
        return Result<std::filesystem::path>::failure("Not recording");
    }

    // Embedded native browser pane (macOS WKWebView).
    struct BrowserState {
        std::string url;
        std::string title;
        bool loading = false;
        bool can_go_back = false;
        bool can_go_forward = false;
    };
    virtual void show_browser(bool /*visible*/, Rect /*rect*/) {}
    virtual void browser_navigate(std::string_view /*url*/) {}
    virtual void browser_back() {}
    virtual void browser_forward() {}
    virtual void browser_reload() {}
    virtual BrowserState browser_state() const { return {}; }
    virtual std::optional<ImageAttachment> browser_screenshot() { return std::nullopt; }
    virtual std::string browser_eval_js(std::string_view /*script*/) { return {}; }

    // Live Computer Use screen viewer overlay (macOS).
    struct ScreenOverlay {
        uint64_t frame_seq = 0;
        std::string jpeg_bytes;
        Rect rect{};
        bool has_marker = false;
        float marker_nx = 0.f;
        float marker_ny = 0.f;
        bool paused = false;
    };
    virtual void show_screen_frame(const ScreenOverlay& /*overlay*/) {}

    virtual void release_unused_memory() = 0;
    // Asked before every quit; returning false keeps the app running.
    virtual void set_quit_guard(std::function<bool()> /*may_quit*/) {}
    virtual void quit() = 0;
};

}  // namespace greencode::ui
