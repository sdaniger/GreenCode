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
    EndDisplay,
    ListDisplays,
    LaunchApp,
    ListWindows,
    Screenshot,
    Zoom,
    LeftClick,
    RightClick,
    DoubleClick,
    MiddleClick,
    MouseMove,
    LeftClickDrag,
    Scroll,
    Type,
    Key,
    Wait,
    Unknown,
};

const char* action_to_string(Action a) noexcept;
Action action_from_string(std::string_view s) noexcept;
bool action_is_mutating(Action a) noexcept;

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
    std::string unicode_text;   // Non-empty when the key is a printable char
    bool valid = false;
    std::string error;
};

// Parses an xdotool-style key combo like "cmd+s", "ctrl+shift+t", "Return",
// "space", "Escape", "Tab", "BackSpace", "Up"/"Down"/"Left"/"Right", "F1".."F12",
// or a single printable character. Returns a KeyCombo with valid=false and an
// error message when the combo cannot be understood.
KeyCombo parse_key_combo(std::string_view combo);

// ---------------------------------------------------------------------------
// Coordinate scaling
// ---------------------------------------------------------------------------

// Screenshots are downscaled so the long side is <= kMaxScreenshotDimension.
// The model sees the downscaled image and returns coordinates in that space;
// we scale them back up to display-local logical points.
constexpr int kMaxScreenshotDimension = 1280;

// Computes the scale factor applied when downscalling an image of (width,height)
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
    uint32_t display_id = 0;          // 0 = main display / omitted
    bool has_display_id = false;
    Point coordinate;                 // For click/move/scroll actions
    Point start_coordinate;           // For drag
    bool has_coordinate = false;
    bool has_start_coordinate = false;
    int64_t region[4] = {0, 0, 0, 0}; // For zoom: [x0,y0,x1,y1]
    bool has_region = false;
    std::string text;                 // For type/key
    std::string app;                  // For launch_app
    std::string arguments;            // For launch_app
    std::string open_target;          // For launch_app (file/URL)
    std::string scroll_direction;     // For scroll
    int64_t scroll_amount = 3;
    double wait_duration = 0;         // For wait
    int64_t width = 1280;             // For create_display
    int64_t height = 800;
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
// Tool factory
// ---------------------------------------------------------------------------

// Creates the `computer` ITool instance. On non-macOS platforms this returns a
// tool whose execute() always fails with "computer use is only supported on macOS".
std::unique_ptr<ITool> make_computer_tool();

}  // namespace greencode::computer
