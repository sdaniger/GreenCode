#pragma once

// Platform-neutral logic for the `computer` tool: action enumeration, argument
// validation, xdotool-style key-combo parsing, and coordinate scaling.
// The macOS backend (computer_macos.mm) and the stub (computer_stub.cpp) both
// implement the platform entry points declared here; all pure logic lives in
// computer.cpp so it is unit-testable without any screen/input APIs.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/json.hpp"
#include "greencode/core/tools.hpp"

namespace greencode::computer {

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

enum class Action : uint8_t {
    CreateDisplay,
    UseDisplay,
    EndDisplay,
    ListDisplays,
    LaunchApp,
    ListWindows,
    Screenshot,
    Zoom,
    CursorPosition,
    LeftClick,
    RightClick,
    DoubleClick,
    TripleClick,
    MiddleClick,
    MouseMove,
    LeftClickDrag,
    LeftMouseDown,
    LeftMouseUp,
    Scroll,
    Type,
    Key,
    HoldKey,
    Wait,
    ListApps,
    GetState,
    VerifyState,
    ClickRef,
    SetValue,
    InvokeMenu,
    ActivateWindow,
    MoveWindow,
    Run,
    Unknown,
};

const char* action_to_string(Action a) noexcept;
Action action_from_string(std::string_view s) noexcept;
bool action_is_mutating(Action a) noexcept;
// Whether the action addresses an already selected display. create_display,
// list_displays and wait are display-independent; use_display requires the ID
// returned by list_displays.
bool action_requires_display(Action a) noexcept;

// ---------------------------------------------------------------------------
// Key combos (xdotool-style, e.g. "cmd+shift+t", "Return", "Escape")
// ---------------------------------------------------------------------------

// Modifier flags matching CGEventFlags bits so the macOS backend can use them
// directly. Defined here as plain integers to stay platform-neutral.
namespace mod {
constexpr uint64_t kAlphaShift = 1ULL << 16;  // Caps Lock
constexpr uint64_t kShift      = 1ULL << 17;
constexpr uint64_t kControl    = 1ULL << 18;
constexpr uint64_t kAlternate  = 1ULL << 19;  // Option
constexpr uint64_t kCommand    = 1ULL << 20;
}  // namespace mod

struct KeyCombo {
    uint16_t keycode = 0;       // macOS virtual keycode
    uint64_t modifiers = 0;     // CGEventFlags-style modifier mask
    std::string unicode_text;   // Non-empty when the key has a text representation
    // True only for a single printable character, not a named key such as
    // Return or Escape. The backend uses real key events for named keys.
    bool printable = false;
    bool modifier_only = false;  // hold_key may hold cmd/shift/etc. directly
    bool valid = false;
    std::string error;
};

// Parses an xdotool-style key combo like "cmd+s", "ctrl+shift+t", "Return",
// "space", "Escape", "Tab", "BackSpace", "Up"/"Down"/"Left"/"Right", "F1".."F12",
// or a single printable character. Returns a KeyCombo with valid=false and an
// error message when the combo cannot be understood.
KeyCombo parse_key_combo(std::string_view combo, bool allow_modifier_only = false);

// Parses held modifiers used by clicks, mouse moves and scrolls, for example
// "cmd+shift". An empty string is valid and means no modifiers.
std::optional<uint64_t> parse_modifiers(std::string_view text);

// Splits launch_app's argument string with shell-like whitespace, quote and
// backslash handling. Returns false for an unmatched quote or trailing escape.
bool parse_arguments(std::string_view text, std::vector<std::string>& out,
                     std::string* error = nullptr);

// ---------------------------------------------------------------------------
// Coordinate scaling
// ---------------------------------------------------------------------------

// Screenshots are downscaled so the long side is <= kMaxScreenshotDimension.
// The model sees the downscaled image and returns coordinates in that image's
// pixel space, from the image's top-left corner. The backend maps them back to
// display-local logical points using the metadata from the latest screenshot.
constexpr int kMaxScreenshotDimension = 1280;

// Computes the scale factor applied when downscaling an image of (width,height)
// so its long side is <= kMaxScreenshotDimension. Returns 1.0 when no downscale
// is needed. The returned value S means: model_coord = display_coord * S.
double screenshot_scale(int width, int height) noexcept;

// Scales a point from screenshot space back to display-local logical points.
struct Point {
    double x = 0;
    double y = 0;
};
Point scale_to_display(Point p, double scale) noexcept;
Point scale_to_screenshot(Point p, double scale) noexcept;

// ---------------------------------------------------------------------------
// Argument parsing helpers (shared by backends)
// ---------------------------------------------------------------------------

struct ParsedArgs {
    Action action = Action::Unknown;
    std::string error;

    // Common optional args
    uint32_t display_id = 0;          // 0 explicitly selects the main display
    bool has_display_id = false;      // required by action_requires_display actions
    Point coordinate;                 // Screenshot-image pixels for pointer actions
    Point start_coordinate;           // For drag, in the same image space
    bool has_coordinate = false;
    bool has_start_coordinate = false;
    int64_t region[4] = {0, 0, 0, 0}; // For zoom: [x0,y0,x1,y1] in image pixels
    bool has_region = false;
    std::string text;                 // For type/key/hold_key; held modifiers for pointer actions
    std::string app;                  // For launch_app
    std::string arguments;            // For launch_app (raw text)
    std::vector<std::string> argument_list;  // Parsed argv for launch_app
    std::string open_target;          // For launch_app (file/URL)
    std::string scroll_direction;     // For scroll
    int64_t scroll_amount = 3;
    double wait_duration = 0;         // For wait (seconds, clamped to 30)
    double hold_duration = 1.0;       // For hold_key (seconds, clamped to 10)
    bool screenshot = true;           // Return a fresh image after an action
    bool new_display = false;         // create_display: force another virtual display
    bool has_custom_size = false;     // width or height was explicitly supplied
    uint64_t modifiers = 0;           // Held modifiers for pointer actions
    int64_t width = 1280;             // For create_display
    int64_t height = 800;

    // Semantic AX / window / batch fields (Synara / Codex parity)
    std::string bundle_id;
    int64_t pid = 0;
    bool has_pid = false;
    uint32_t window_id = 0;
    bool has_window_id = false;
    std::string ref;
    std::string label;
    std::string role;
    std::string window_title;
    std::string expected_value;
    std::vector<std::string> menu_path;
    int64_t frame[4] = {0, 0, 0, 0};  // [x, y, w, h] for move_window
    bool has_frame = false;
    int64_t max_nodes = 80;
    int64_t max_depth = 6;
    bool hidden = false;              // launch_app: hide after launch
    std::vector<Json> steps;          // run: sequential batch steps
};

// Validates and parses the JSON input for a computer tool call.
// Returns a ParsedArgs with error set on failure.
ParsedArgs parse_args(const Json& input);

// ---------------------------------------------------------------------------
// Permissions
// ---------------------------------------------------------------------------

struct Permissions {
    bool accessibility = false;
    bool screen_recording = false;
};

// Returns the current permission status without prompting.
Permissions computer_permissions();

// Opens System Settings at the relevant Privacy & Security pane.
// kind: "accessibility" or "screen_recording".
void open_privacy_settings(std::string_view kind);

// ---------------------------------------------------------------------------
// Live Screen Hub & Pause / Takeover Guard (shared between tool and UI)
// ---------------------------------------------------------------------------

struct LiveActionRecord {
    uint64_t timestamp_ms = 0;
    std::string action;
    std::string summary;
    std::string verdict;
    bool is_error = false;
    uint32_t duration_ms = 0;
};

struct LiveDisplayInfo {
    uint32_t display_id = 0;
    int width = 0;
    int height = 0;
    bool is_virtual = false;
    bool is_main = false;
    std::string name;
};

struct LiveScreenSnapshot {
    uint64_t frame_seq = 0;
    uint64_t updated_ms = 0;
    uint32_t display_id = 0;
    bool is_virtual = false;
    int image_width = 0;
    int image_height = 0;
    std::string target_app;
    std::string last_action;
    std::string last_verdict;
    bool has_marker = false;
    float marker_nx = 0.f;
    float marker_ny = 0.f;
    bool input_paused = false;
    std::string jpeg_bytes;
    std::vector<LiveActionRecord> recent_actions;
};

LiveScreenSnapshot live_screen_snapshot();
void publish_live_frame(uint32_t display_id, bool is_virtual, int w, int h,
                        const std::string& jpeg_bytes, std::string target_app = "");
void publish_live_action(const LiveActionRecord& rec,
                         std::optional<Point> normalized_marker = std::nullopt,
                         std::string target_app = "");
void set_input_paused(bool paused);
bool is_input_paused();

std::vector<LiveDisplayInfo> ui_list_displays();
Result<uint32_t> ui_create_virtual_display(int width = 1280, int height = 800);
Result<void> ui_end_virtual_display(uint32_t display_id);
Result<void> ui_refresh_screen(uint32_t display_id);

// ---------------------------------------------------------------------------
// Tool factory
// ---------------------------------------------------------------------------

// Shared model-facing definition, used by both the macOS backend and the
// non-macOS stub so schema and documentation cannot drift apart.
ToolDef make_tool_definition();

// Creates the `computer` ITool instance. On non-macOS platforms this returns a
// tool whose execute() always fails with "computer use is only supported on macOS".
std::unique_ptr<ITool> make_computer_tool();

}  // namespace greencode::computer
