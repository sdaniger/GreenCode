#include "computer.hpp"

#include "internal.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>

namespace greencode::computer {

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

const char* action_to_string(Action a) noexcept {
    switch (a) {
        case Action::CreateDisplay: return "create_display";
        case Action::UseDisplay:    return "use_display";
        case Action::EndDisplay:    return "end_display";
        case Action::ListDisplays:  return "list_displays";
        case Action::LaunchApp:     return "launch_app";
        case Action::ListWindows:   return "list_windows";
        case Action::Screenshot:    return "screenshot";
        case Action::Zoom:          return "zoom";
        case Action::CursorPosition: return "cursor_position";
        case Action::LeftClick:     return "left_click";
        case Action::RightClick:    return "right_click";
        case Action::DoubleClick:   return "double_click";
        case Action::TripleClick:   return "triple_click";
        case Action::MiddleClick:   return "middle_click";
        case Action::MouseMove:     return "mouse_move";
        case Action::LeftClickDrag: return "left_click_drag";
        case Action::LeftMouseDown: return "left_mouse_down";
        case Action::LeftMouseUp:   return "left_mouse_up";
        case Action::Scroll:        return "scroll";
        case Action::Type:          return "type";
        case Action::Key:           return "key";
        case Action::HoldKey:       return "hold_key";
        case Action::Wait:          return "wait";
        case Action::Unknown:       return "unknown";
    }
    return "unknown";
}

Action action_from_string(std::string_view s) noexcept {
    static const std::map<std::string_view, Action> kMap = {
        {"create_display", Action::CreateDisplay},
        {"use_display", Action::UseDisplay},
        {"end_display", Action::EndDisplay},
        {"list_displays", Action::ListDisplays},
        {"launch_app", Action::LaunchApp},
        {"list_windows", Action::ListWindows},
        {"screenshot", Action::Screenshot},
        {"zoom", Action::Zoom},
        {"cursor_position", Action::CursorPosition},
        {"left_click", Action::LeftClick},
        {"right_click", Action::RightClick},
        {"double_click", Action::DoubleClick},
        {"triple_click", Action::TripleClick},
        {"middle_click", Action::MiddleClick},
        {"mouse_move", Action::MouseMove},
        {"left_click_drag", Action::LeftClickDrag},
        {"left_mouse_down", Action::LeftMouseDown},
        {"left_mouse_up", Action::LeftMouseUp},
        {"mouse_down", Action::LeftMouseDown},
        {"mouse_up", Action::LeftMouseUp},
        {"scroll", Action::Scroll},
        {"type", Action::Type},
        {"key", Action::Key},
        {"hold_key", Action::HoldKey},
        {"wait", Action::Wait},
    };
    const auto it = kMap.find(s);
    return it != kMap.end() ? it->second : Action::Unknown;
}

bool action_is_mutating(Action a) noexcept {
    switch (a) {
        case Action::Screenshot:
        case Action::Zoom:
        case Action::ListDisplays:
        case Action::ListWindows:
        case Action::CursorPosition:
        case Action::Wait:
            return false;
        case Action::Unknown:
            // Fail closed for malformed calls: unknown actions must not bypass
            // the permission prompt.
            return true;
        default:
            return true;
    }
}

bool action_requires_display(Action a) noexcept {
    switch (a) {
        case Action::CreateDisplay:
        case Action::ListDisplays:
        case Action::Wait:
        case Action::Unknown:
            return false;
        default:
            return true;
    }
}

// ---------------------------------------------------------------------------
// Key combo parsing
// ---------------------------------------------------------------------------

namespace {

struct KeyDef {
    const char* name;
    uint16_t keycode;
    const char* unicode;  // non-null when the key produces a printable char
};

// macOS virtual keycodes (from <HIToolbox/Events.h>).
// We hardcode the values here to keep this file platform-neutral.
constexpr uint16_t kVK_Return     = 0x24;
constexpr uint16_t kVK_Tab        = 0x30;
constexpr uint16_t kVK_Space      = 0x31;
constexpr uint16_t kVK_Delete     = 0x33;  // BackSpace
constexpr uint16_t kVK_Escape     = 0x35;
constexpr uint16_t kVK_Function   = 0x3F;
constexpr uint16_t kVK_F17        = 0x40;
constexpr uint16_t kVK_VolumeUp   = 0x48;
constexpr uint16_t kVK_VolumeDown = 0x49;
constexpr uint16_t kVK_Mute       = 0x4A;
constexpr uint16_t kVK_F18        = 0x4F;
constexpr uint16_t kVK_F19        = 0x50;
constexpr uint16_t kVK_F20        = 0x5A;
constexpr uint16_t kVK_F5         = 0x60;
constexpr uint16_t kVK_F6         = 0x61;
constexpr uint16_t kVK_F7         = 0x62;
constexpr uint16_t kVK_F3         = 0x63;
constexpr uint16_t kVK_F8         = 0x64;
constexpr uint16_t kVK_F9         = 0x65;
constexpr uint16_t kVK_F11        = 0x67;
constexpr uint16_t kVK_F13        = 0x69;
constexpr uint16_t kVK_F16        = 0x6A;
constexpr uint16_t kVK_F14        = 0x6B;
constexpr uint16_t kVK_F10        = 0x6D;
constexpr uint16_t kVK_F12        = 0x6F;
constexpr uint16_t kVK_F15        = 0x71;
constexpr uint16_t kVK_Help       = 0x72;
constexpr uint16_t kVK_Home       = 0x73;
constexpr uint16_t kVK_PageUp     = 0x74;
constexpr uint16_t kVK_ForwardDelete = 0x75;
constexpr uint16_t kVK_F4         = 0x76;
constexpr uint16_t kVK_End        = 0x77;
constexpr uint16_t kVK_F2         = 0x78;
constexpr uint16_t kVK_PageDown   = 0x79;
constexpr uint16_t kVK_F1         = 0x7A;
constexpr uint16_t kVK_LeftArrow  = 0x7B;
constexpr uint16_t kVK_RightArrow = 0x7C;
constexpr uint16_t kVK_DownArrow  = 0x7D;
constexpr uint16_t kVK_UpArrow    = 0x7E;

// Letter/digit keycodes (ANSI layout).
constexpr uint16_t kVK_A = 0x00;
constexpr uint16_t kVK_S = 0x01;
constexpr uint16_t kVK_D = 0x02;
constexpr uint16_t kVK_F = 0x03;
constexpr uint16_t kVK_H = 0x04;
constexpr uint16_t kVK_G = 0x05;
constexpr uint16_t kVK_Z = 0x06;
constexpr uint16_t kVK_X = 0x07;
constexpr uint16_t kVK_C = 0x08;
constexpr uint16_t kVK_V = 0x09;
constexpr uint16_t kVK_B = 0x0B;
constexpr uint16_t kVK_Q = 0x0C;
constexpr uint16_t kVK_W = 0x0D;
constexpr uint16_t kVK_E = 0x0E;
constexpr uint16_t kVK_R = 0x0F;
constexpr uint16_t kVK_Y = 0x10;
constexpr uint16_t kVK_T = 0x11;
constexpr uint16_t kVK_1 = 0x12;
constexpr uint16_t kVK_2 = 0x13;
constexpr uint16_t kVK_3 = 0x14;
constexpr uint16_t kVK_4 = 0x15;
constexpr uint16_t kVK_6 = 0x16;
constexpr uint16_t kVK_5 = 0x17;
constexpr uint16_t kVK_Equal = 0x18;
constexpr uint16_t kVK_9 = 0x19;
constexpr uint16_t kVK_7 = 0x1A;
constexpr uint16_t kVK_Minus = 0x1B;
constexpr uint16_t kVK_8 = 0x1C;
constexpr uint16_t kVK_0 = 0x1D;
constexpr uint16_t kVK_RightBracket = 0x1E;
constexpr uint16_t kVK_O = 0x1F;
constexpr uint16_t kVK_U = 0x20;
constexpr uint16_t kVK_LeftBracket = 0x21;
constexpr uint16_t kVK_I = 0x22;
constexpr uint16_t kVK_P = 0x23;
constexpr uint16_t kVK_L = 0x25;
constexpr uint16_t kVK_J = 0x26;
constexpr uint16_t kVK_Quote = 0x27;
constexpr uint16_t kVK_K = 0x28;
constexpr uint16_t kVK_Semicolon = 0x29;
constexpr uint16_t kVK_Backslash = 0x2A;
constexpr uint16_t kVK_Comma = 0x2B;
constexpr uint16_t kVK_Slash = 0x2C;
constexpr uint16_t kVK_N = 0x2D;
constexpr uint16_t kVK_M = 0x2E;
constexpr uint16_t kVK_Period = 0x2F;
constexpr uint16_t kVK_Grave = 0x32;

const std::map<std::string, uint16_t>& letter_keycodes() {
    static const std::map<std::string, uint16_t> map = {
        {"a", kVK_A}, {"b", kVK_B}, {"c", kVK_C}, {"d", kVK_D}, {"e", kVK_E},
        {"f", kVK_F}, {"g", kVK_G}, {"h", kVK_H}, {"i", kVK_I}, {"j", kVK_J},
        {"k", kVK_K}, {"l", kVK_L}, {"m", kVK_M}, {"n", kVK_N}, {"o", kVK_O},
        {"p", kVK_P}, {"q", kVK_Q}, {"r", kVK_R}, {"s", kVK_S}, {"t", kVK_T},
        {"u", kVK_U}, {"v", kVK_V}, {"w", kVK_W}, {"x", kVK_X}, {"y", kVK_Y},
        {"z", kVK_Z},
        {"0", kVK_0}, {"1", kVK_1}, {"2", kVK_2}, {"3", kVK_3}, {"4", kVK_4},
        {"5", kVK_5}, {"6", kVK_6}, {"7", kVK_7}, {"8", kVK_8}, {"9", kVK_9},
    };
    return map;
}

const std::map<std::string, KeyDef>& named_keys() {
    static const std::map<std::string, KeyDef> map = {
        {"return",     { "Return",     kVK_Return,       "\r" }},
        {"enter",      { "Return",     kVK_Return,       "\r" }},
        {"tab",        { "Tab",        kVK_Tab,          "\t" }},
        {"space",      { "space",      kVK_Space,        " " }},
        {"backspace",  { "BackSpace",  kVK_Delete,       "\x7f" }},
        {"delete",     { "Delete",     kVK_ForwardDelete, "" }},
        {"escape",     { "Escape",     kVK_Escape,       "\x1b" }},
        {"esc",        { "Escape",     kVK_Escape,       "\x1b" }},
        {"up",         { "Up",         kVK_UpArrow,      "" }},
        {"down",       { "Down",       kVK_DownArrow,    "" }},
        {"left",       { "Left",       kVK_LeftArrow,    "" }},
        {"right",      { "Right",      kVK_RightArrow,   "" }},
        {"home",       { "Home",       kVK_Home,         "" }},
        {"end",        { "End",        kVK_End,          "" }},
        {"pageup",     { "Page_Up",    kVK_PageUp,       "" }},
        {"pagedown",   { "Page_Down",  kVK_PageDown,     "" }},
        {"page_up",    { "Page_Up",    kVK_PageUp,       "" }},
        {"page_down",  { "Page_Down",  kVK_PageDown,     "" }},
        {"f1",         { "F1",         kVK_F1,           "" }},
        {"f2",         { "F2",         kVK_F2,           "" }},
        {"f3",         { "F3",         kVK_F3,           "" }},
        {"f4",         { "F4",         kVK_F4,           "" }},
        {"f5",         { "F5",         kVK_F5,           "" }},
        {"f6",         { "F6",         kVK_F6,           "" }},
        {"f7",         { "F7",         kVK_F7,           "" }},
        {"f8",         { "F8",         kVK_F8,           "" }},
        {"f9",         { "F9",         kVK_F9,           "" }},
        {"f10",        { "F10",        kVK_F10,          "" }},
        {"f11",        { "F11",        kVK_F11,          "" }},
        {"f12",        { "F12",        kVK_F12,          "" }},
        {"f13",        { "F13",        kVK_F13,          "" }},
        {"f14",        { "F14",        kVK_F14,          "" }},
        {"f15",        { "F15",        kVK_F15,          "" }},
        {"f16",        { "F16",        kVK_F16,          "" }},
        {"f17",        { "F17",        kVK_F17,          "" }},
        {"f18",        { "F18",        kVK_F18,          "" }},
        {"f19",        { "F19",        kVK_F19,          "" }},
        {"f20",        { "F20",        kVK_F20,          "" }},
        {"fn",         { "Function",   kVK_Function,     "" }},
        {"volumeup",   { "VolumeUp",   kVK_VolumeUp,     "" }},
        {"volumedown", { "VolumeDown", kVK_VolumeDown,   "" }},
        {"mute",       { "Mute",       kVK_Mute,         "" }},
        {"help",       { "Help",       kVK_Help,         "" }},
        {"minus",      { "minus",      kVK_Minus,        "-" }},
        {"equal",      { "equal",      kVK_Equal,        "=" }},
        {"comma",      { "comma",      kVK_Comma,        "," }},
        {"period",     { "period",     kVK_Period,       "." }},
        {"slash",      { "slash",      kVK_Slash,        "/" }},
        {"backslash",  { "backslash",  kVK_Backslash,    "\\" }},
        {"semicolon",  { "semicolon",  kVK_Semicolon,    ";" }},
        {"quote",      { "quote",      kVK_Quote,        "'" }},
        {"grave",      { "grave",      kVK_Grave,        "`" }},
        {"leftbracket",{ "bracketleft",kVK_LeftBracket,  "[" }},
        {"rightbracket",{"bracketright",kVK_RightBracket,"]" }},
    };
    return map;
}

std::string to_lower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

// Maps a modifier name to its CGEventFlags bit.
std::optional<uint64_t> modifier_flag(std::string_view name) {
    const std::string lower = to_lower(name);
    if (lower == "cmd" || lower == "command" || lower == "super" || lower == "meta" || lower == "win") {
        return mod::kCommand;
    }
    if (lower == "ctrl" || lower == "control") return mod::kControl;
    if (lower == "shift") return mod::kShift;
    if (lower == "alt" || lower == "option" || lower == "opt") return mod::kAlternate;
    if (lower == "capslock" || lower == "caps_lock" || lower == "lock") return mod::kAlphaShift;
    return std::nullopt;
}

uint16_t modifier_keycode(uint64_t flag) {
    if (flag == mod::kCommand) return 0x37;
    if (flag == mod::kShift) return 0x38;
    if (flag == mod::kControl) return 0x3B;
    if (flag == mod::kAlternate) return 0x3A;
    if (flag == mod::kAlphaShift) return 0x39;
    return 0;
}

}  // namespace

std::optional<uint64_t> parse_modifiers(std::string_view text) {
    if (text.empty()) return uint64_t{0};
    uint64_t modifiers = 0;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t plus = text.find('+', start);
        const size_t end = plus == std::string_view::npos ? text.size() : plus;
        if (end == start) return std::nullopt;
        const auto flag = modifier_flag(text.substr(start, end - start));
        if (!flag.has_value()) return std::nullopt;
        modifiers |= *flag;
        if (plus == std::string_view::npos) break;
        start = plus + 1;
    }
    return modifiers;
}

bool parse_arguments(std::string_view text, std::vector<std::string>& out,
                     std::string* error) {
    out.clear();
    std::string current;
    char quote = 0;
    bool escaped = false;
    bool started = false;
    for (const char c : text) {
        if (escaped) {
            current.push_back(c);
            escaped = false;
            started = true;
            continue;
        }
        if (c == '\\' && quote != '\'') {
            escaped = true;
            started = true;
            continue;
        }
        if (quote != 0) {
            if (c == quote) quote = 0;
            else current.push_back(c);
            started = true;
            continue;
        }
        if (c == '\'' || c == '"') {
            quote = c;
            started = true;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (started) {
                out.push_back(std::move(current));
                current.clear();
                started = false;
            }
            continue;
        }
        current.push_back(c);
        started = true;
    }
    if (escaped || quote != 0) {
        if (error) *error = escaped ? "trailing escape in arguments" : "unmatched quote in arguments";
        out.clear();
        return false;
    }
    if (started) out.push_back(std::move(current));
    return true;
}

KeyCombo parse_key_combo(std::string_view combo, bool allow_modifier_only) {
    KeyCombo result;
    if (combo.empty()) {
        result.error = "empty key combo";
        return result;
    }

    // Split on '+'
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        const size_t plus = combo.find('+', start);
        if (plus == std::string_view::npos) {
            parts.emplace_back(combo.substr(start));
            break;
        }
        parts.emplace_back(combo.substr(start, plus - start));
        start = plus + 1;
    }

    if (allow_modifier_only) {
        uint64_t held = 0;
        uint16_t last_keycode = 0;
        bool all_modifiers = true;
        for (const auto& part : parts) {
            const auto flag = modifier_flag(part);
            if (!flag.has_value()) {
                all_modifiers = false;
                break;
            }
            held |= *flag;
            last_keycode = modifier_keycode(*flag);
        }
        if (all_modifiers && last_keycode != 0) {
            result.keycode = last_keycode;
            result.modifiers = held;
            result.modifier_only = true;
            result.valid = true;
            return result;
        }
    }

    uint64_t modifiers = 0;
    std::string key_part;

    for (size_t i = 0; i < parts.size(); ++i) {
        const std::string& part = parts[i];
        if (part.empty()) {
            result.error = "empty component in key combo: '" + std::string(combo) + "'";
            return result;
        }
        const bool is_last = (i + 1 == parts.size());
        if (!is_last) {
            // All but the last part must be modifiers
            auto flag = modifier_flag(part);
            if (!flag.has_value()) {
                result.error = "unknown modifier '" + part + "' in key combo: '" +
                               std::string(combo) + "'";
                return result;
            }
            modifiers |= *flag;
        } else {
            // Last part: could be a modifier alone (e.g. "cmd") or the key
            auto flag = modifier_flag(part);
            if (flag.has_value() && parts.size() == 1) {
                // Single modifier press, e.g. just "cmd"
                result.error = "modifier-only key combo not supported: '" +
                               std::string(combo) + "'";
                return result;
            }
            key_part = part;
        }
    }

    if (key_part.empty()) {
        result.error = "no key specified in combo: '" + std::string(combo) + "'";
        return result;
    }

    const std::string lower_key = to_lower(key_part);

    // Check named keys first
    const auto& named = named_keys();
    const auto named_it = named.find(lower_key);
    if (named_it != named.end()) {
        result.keycode = named_it->second.keycode;
        result.modifiers = modifiers;
        result.unicode_text = named_it->second.unicode;
        result.valid = true;
        return result;
    }

    // Check single letters/digits
    const auto& letters = letter_keycodes();
    const auto letter_it = letters.find(lower_key);
    if (letter_it != letters.end() && lower_key.size() == 1) {
        result.keycode = letter_it->second;
        result.modifiers = modifiers;
        result.unicode_text = key_part;
        result.printable = true;
        if (key_part.size() == 1 &&
            std::isupper(static_cast<unsigned char>(key_part[0]))) {
            result.modifiers |= mod::kShift;
        }
        result.valid = true;
        return result;
    }

    // Single printable ASCII character fallback
    if (key_part.size() == 1 && static_cast<unsigned char>(key_part[0]) >= 0x20 &&
        static_cast<unsigned char>(key_part[0]) < 0x7f) {
        // Map common punctuation to keycodes
        const char c = key_part[0];
        uint16_t code = 0;
        switch (c) {
            case '-': code = kVK_Minus; break;
            case '=': code = kVK_Equal; break;
            case ',': code = kVK_Comma; break;
            case '.': code = kVK_Period; break;
            case '/': code = kVK_Slash; break;
            case '\\': code = kVK_Backslash; break;
            case ';': code = kVK_Semicolon; break;
            case '\'': code = kVK_Quote; break;
            case '`': code = kVK_Grave; break;
            case '[': code = kVK_LeftBracket; break;
            case ']': code = kVK_RightBracket; break;
            case ' ': code = kVK_Space; break;
            default: break;
        }
        if (code != 0) {
            result.keycode = code;
            result.modifiers = modifiers;
            result.unicode_text = key_part;
            result.printable = true;
            result.valid = true;
            return result;
        }
    }

    result.error = "unknown key '" + key_part + "' in combo: '" + std::string(combo) + "'";
    return result;
}

// ---------------------------------------------------------------------------
// Coordinate scaling
// ---------------------------------------------------------------------------

double screenshot_scale(int width, int height) noexcept {
    const int long_side = std::max(width, height);
    if (long_side <= kMaxScreenshotDimension || long_side <= 0) return 1.0;
    return static_cast<double>(kMaxScreenshotDimension) / static_cast<double>(long_side);
}

Point scale_to_display(Point p, double scale) noexcept {
    if (scale <= 0.0) return p;
    return Point{p.x / scale, p.y / scale};
}

Point scale_to_screenshot(Point p, double scale) noexcept {
    return Point{p.x * scale, p.y * scale};
}

// ---------------------------------------------------------------------------
// Argument parsing
// ---------------------------------------------------------------------------

namespace {

bool parse_point(const Json& j, Point& out) {
    if (!j.is_array() || j.size() < 2) return false;
    const Json& x = j.at(0);
    const Json& y = j.at(1);
    if (!x.is_number() || !y.is_number()) return false;
    out.x = x.as_double();
    out.y = y.as_double();
    return std::isfinite(out.x) && std::isfinite(out.y);
}

}  // namespace

ParsedArgs parse_args(const Json& input) {
    ParsedArgs result;

    const std::string action_str = input.get_str("action");
    if (action_str.empty()) {
        result.error = "computer: missing required 'action' field";
        return result;
    }
    result.action = action_from_string(action_str);
    if (result.action == Action::Unknown) {
        result.error = "computer: unknown action '" + action_str + "'";
        return result;
    }

    // A target display must be explicit. In particular, omitting display_id
    // must never silently capture or control the user's main display.
    if (input.contains("display_id")) {
        const Json& d = input["display_id"];
        const double value = d.as_double(-1.0);
        if (!d.is_number() || value < 0.0 || value > 4294967295.0 ||
            std::floor(value) != value) {
            result.error = "computer: 'display_id' must be a non-negative integer";
            return result;
        }
        result.display_id = static_cast<uint32_t>(value);
        result.has_display_id = true;
    }
    if (action_requires_display(result.action) && !result.has_display_id) {
        result.error = std::string("computer: '") + action_to_string(result.action) +
                       "' requires 'display_id'";
        if (result.action == Action::UseDisplay) {
            result.error += " returned by list_displays";
        } else {
            result.error += " (create_display, or list_displays + use_display first)";
        }
        return result;
    }

    if (result.action == Action::CreateDisplay) {
        result.has_custom_size = input.contains("width") || input.contains("height");
        if ((input.contains("width") && !input["width"].is_number()) ||
            (input.contains("height") && !input["height"].is_number())) {
            result.error = "computer: width/height must be numbers";
        } else {
            result.width = input.get_int("width", 1280);
            result.height = input.get_int("height", 800);
            if (result.width <= 0 || result.height <= 0 || result.width > 7680 || result.height > 4320) {
                result.error = "computer: width/height out of range (1..7680 x 1..4320)";
            }
        }
    }

    // Agent Screen returns a fresh screenshot after actions by default. Wait,
    // cursor_position and the explicit screenshot/zoom actions handle their
    // own output and therefore do not use this flag in the backend.
    if (input.contains("screenshot") && !input["screenshot"].is_bool()) {
        result.error = "computer: 'screenshot' must be a boolean";
        return result;
    }
    result.screenshot = input.get_bool("screenshot", true);
    if (input.contains("new") && !input["new"].is_bool()) {
        result.error = "computer: 'new' must be a boolean";
        return result;
    }
    result.new_display = input.get_bool("new", false);

    // launch_app specific
    if (result.action == Action::LaunchApp) {
        if (!result.has_display_id) {
            result.error = "computer: launch_app requires 'display_id'";
        } else {
            result.app = input.get_str("app");
            if (result.app.empty()) {
                result.error = "computer: launch_app requires 'app' (name, bundle id, or .app path)";
            }
            result.arguments = input.get_str("arguments");
            result.open_target = input.get_str("open");
            std::string argument_error;
            if (result.error.empty() &&
                !parse_arguments(result.arguments, result.argument_list, &argument_error)) {
                result.error = "computer: " + argument_error;
            }
        }
    }

    // Click actions need an explicit target. Mouse move/scroll and the
    // separate mouse-down/up actions may omit it to use the last cursor
    // position, which is needed for manual drags.
    const bool click_requires_coordinate =
        result.action == Action::LeftClick || result.action == Action::RightClick ||
        result.action == Action::DoubleClick || result.action == Action::TripleClick ||
        result.action == Action::MiddleClick;
    const bool pointer_accepts_coordinate = click_requires_coordinate ||
        result.action == Action::MouseMove || result.action == Action::Scroll ||
        result.action == Action::LeftMouseDown || result.action == Action::LeftMouseUp;
    if (pointer_accepts_coordinate && input.contains("coordinate")) {
        if (!parse_point(input["coordinate"], result.coordinate)) {
            result.error = std::string("computer: '") + action_to_string(result.action) +
                           "' has invalid 'coordinate'; expected [x, y]";
        } else {
            result.has_coordinate = true;
        }
    } else if (click_requires_coordinate) {
        result.error = std::string("computer: '") + action_to_string(result.action) +
                       "' requires 'coordinate': [x, y]";
    }

    if (result.action == Action::LeftClickDrag) {
        if (!parse_point(input["start_coordinate"], result.start_coordinate)) {
            result.error = "computer: left_click_drag requires 'start_coordinate': [x, y]";
        } else if (!parse_point(input["coordinate"], result.coordinate)) {
            result.error = "computer: left_click_drag requires 'coordinate': [x, y]";
        } else {
            result.has_start_coordinate = true;
            result.has_coordinate = true;
        }
    }

    // For pointer actions, text carries held modifiers (Agent Screen's
    // xdotool-style "cmd+shift" convention), not text to type.
    if (pointer_accepts_coordinate || result.action == Action::LeftClickDrag) {
        const std::string modifier_text = input.get_str("text");
        const auto modifiers = parse_modifiers(modifier_text);
        if (!modifiers.has_value()) {
            result.error = "computer: invalid held modifiers '" + modifier_text +
                           "' (use e.g. cmd+shift)";
        } else {
            result.modifiers = *modifiers;
        }
    }

    if (result.action == Action::Zoom) {
        const Json& region = input["region"];
        if (!region.is_array() || region.size() != 4) {
            result.error = "computer: zoom requires 'region': [x0, y0, x1, y1]";
        } else {
            bool ok = true;
            for (int i = 0; i < 4; ++i) {
                const Json& value = region.at(static_cast<size_t>(i));
                const double number = value.as_double(0.0);
                if (!value.is_number() || std::floor(number) != number) { ok = false; break; }
                result.region[i] = static_cast<int64_t>(number);
            }
            if (!ok) {
                result.error = "computer: zoom 'region' values must be integers";
            } else if (result.region[2] <= result.region[0] || result.region[3] <= result.region[1]) {
                result.error = "computer: zoom region must have x1>x0 and y1>y0";
            } else {
                result.has_region = true;
            }
        }
    }

    if (result.action == Action::Scroll && result.error.empty()) {
        result.scroll_direction = input.get_str("scroll_direction");
        if (result.scroll_direction.empty()) result.scroll_direction = "down";
        if (result.scroll_direction != "up" && result.scroll_direction != "down" &&
            result.scroll_direction != "left" && result.scroll_direction != "right") {
            result.error = "computer: scroll_direction must be up|down|left|right";
        }
        result.scroll_amount = input.get_int("scroll_amount", 3);
        if (result.scroll_amount <= 0 || result.scroll_amount > 100) {
            result.error = "computer: scroll_amount must be in 1..100";
        }
    }

    if (result.action == Action::Type) {
        result.text = input.get_str("text");
        if (result.text.empty()) {
            result.error = "computer: type requires non-empty 'text'";
        } else if (tools_internal::binary_bytes(result.text)) {
            result.error = "computer: type 'text' must be valid UTF-8 without control bytes";
        }
    }

    if (result.action == Action::Key || result.action == Action::HoldKey) {
        result.text = input.get_str("text");
        if (result.text.empty()) {
            result.error = std::string("computer: ") + action_to_string(result.action) +
                           " requires non-empty 'text' (e.g. \"cmd+s\")";
        } else {
            const KeyCombo combo = parse_key_combo(
                result.text, result.action == Action::HoldKey);
            if (!combo.valid) {
                result.error = "computer: " + combo.error;
            }
        }
    }

    if (result.action == Action::HoldKey && result.error.empty()) {
        if (input.contains("duration") && !input["duration"].is_number()) {
            result.error = "computer: hold_key 'duration' must be a number";
        } else {
            result.hold_duration = input["duration"].as_double(1.0);
            if (!std::isfinite(result.hold_duration) || result.hold_duration <= 0.0) {
                result.error = "computer: hold_key requires positive 'duration' (seconds)";
            } else if (result.hold_duration > 10.0) {
                result.hold_duration = 10.0;
            }
        }
    }

    if (result.action == Action::Wait && result.error.empty()) {
        if (input.contains("duration") && !input["duration"].is_number()) {
            result.error = "computer: wait 'duration' must be a number";
        } else {
            result.wait_duration = input["duration"].as_double(0.0);
            if (!std::isfinite(result.wait_duration) || result.wait_duration <= 0.0) {
                result.error = "computer: wait requires positive 'duration' (seconds)";
            } else if (result.wait_duration > 30.0) {
                result.wait_duration = 30.0;
            }
        }
    }

    return result;
}

ToolDef make_tool_definition() {
    using tools_internal::boolean_schema;
    using tools_internal::integer_schema;
    using tools_internal::make_object;
    using tools_internal::string_array;
    using tools_internal::string_schema;

    ToolDef def;
    def.name = "computer";
    def.description =
        "See and drive macOS apps on an explicitly selected display. Use create_display "
        "for a private virtual display, or list_displays followed by use_display to attach "
        "a physical display, then pass its display_id to every target action. Coordinates are pixels in the "
        "most recent returned screenshot, from its top-left corner. zoom returns a new "
        "image coordinate space. Actions: create_display {width?,height?,new?}; use_display "
        "{display_id}; end_display; list_displays; launch_app {app,arguments?,open?}; "
        "list_windows; screenshot; "
        "zoom {region:[x0,y0,x1,y1]}; cursor_position; left_click/right_click/double_click/"
        "triple_click/middle_click {coordinate:[x,y]}; mouse_move; left_click_drag "
        "{start_coordinate,coordinate}; left_mouse_down/left_mouse_up (coordinate optional "
        "to use the current cursor); scroll {coordinate?,scroll_direction,scroll_amount?}; "
        "type {text}; key {text:\"cmd+s\" style}; hold_key {text,duration?}; wait {duration}. "
        "Pointer actions accept held modifiers in text, such as \"cmd+shift\". Pointer, "
        "keyboard, and launch actions return a fresh screenshot unless screenshot:false; "
        "display selection, wait and cursor_position "
        "return text only. Named keys use real key events and type sends Unicode text. "
        "Physical displays are used only when explicitly selected; there is no implicit "
        "main-display or real-HID fallback.";

    Json coordinate = make_object({
        {"type", Json("array")},
        {"items", make_object({{"type", Json("number")}})},
        {"description", Json("[x, y] in the latest screenshot image's pixels")},
    });
    Json region = make_object({
        {"type", Json("array")},
        {"items", integer_schema()},
        {"description", Json("[x0, y0, x1, y1] in the latest screenshot image's pixels")},
    });
    Json action = make_object({
        {"type", Json("string")},
        {"enum", string_array({
            "create_display", "use_display", "end_display", "list_displays", "launch_app",
            "list_windows", "screenshot", "zoom", "cursor_position", "left_click",
            "right_click", "double_click", "triple_click", "middle_click", "mouse_move",
            "left_click_drag", "left_mouse_down", "left_mouse_up", "scroll", "type",
            "key", "hold_key", "wait"})},
    });

    Json::Object props;
    props["action"] = std::move(action);
    props["display_id"] = integer_schema();
    props["width"] = integer_schema();
    props["height"] = integer_schema();
    props["app"] = string_schema();
    props["arguments"] = string_schema();
    props["open"] = string_schema();
    props["coordinate"] = coordinate;
    props["start_coordinate"] = coordinate;
    props["region"] = std::move(region);
    props["text"] = string_schema();
    props["scroll_direction"] = make_object({
        {"type", Json("string")},
        {"enum", string_array({"up", "down", "left", "right"})},
    });
    props["scroll_amount"] = integer_schema();
    props["duration"] = make_object({{"type", Json("number")}});
    props["screenshot"] = boolean_schema();
    props["new"] = boolean_schema();

    def.schema = make_object({
        {"type", Json("object")},
        {"properties", Json(std::move(props))},
        {"required", string_array({"action"})},
    });
    return def;
}

}  // namespace greencode::computer
