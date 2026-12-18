#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/message.h>

#include <dispatch/dispatch.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "computer.hpp"
#include "internal.hpp"

// ---------------------------------------------------------------------------
// Private CGVirtualDisplay API (declarations modelled on Chromium's
// ui/display/mac/test/virtual_display_mac_util.mm). These are private
// interfaces; we declare them ourselves rather than including private headers.
// ---------------------------------------------------------------------------

@interface CGVirtualDisplayMode : NSObject
- (instancetype)initWithWidth:(size_t)width height:(size_t)height refreshRate:(double)refreshRate;
@property(nonatomic, readonly) size_t width;
@property(nonatomic, readonly) size_t height;
@property(nonatomic, readonly) double refreshRate;
@end

@interface CGVirtualDisplaySettings : NSObject
- (instancetype)init;
@property(nonatomic) BOOL hiDPI;
@property(nonatomic, retain) NSArray<CGVirtualDisplayMode*>* modes;
@end

@interface CGVirtualDisplayDescriptor : NSObject
- (instancetype)init;
@property(nonatomic, retain) NSString* name;
@property(nonatomic) size_t maxPixelsWide;
@property(nonatomic) size_t maxPixelsHigh;
@property(nonatomic) CGSize sizeInMillimeters;
@property(nonatomic) uint32_t productID;
@property(nonatomic) uint32_t vendorID;
@property(nonatomic) uint32_t serialNum;
@property(nonatomic, retain) dispatch_queue_t queue;
@property(nonatomic, copy) void (^terminationHandler)(void);
@end

@interface CGVirtualDisplay : NSObject
- (instancetype)initWithDescriptor:(CGVirtualDisplayDescriptor*)descriptor;
- (BOOL)applySettings:(CGVirtualDisplaySettings*)settings error:(NSError**)error;
@property(nonatomic, readonly) uint32_t displayID;
@end

namespace greencode::computer {
namespace {

// ---------------------------------------------------------------------------
// Virtual display registry
// ---------------------------------------------------------------------------

struct VirtualDisplayEntry {
    CGVirtualDisplay* display = nil;  // retained
    uint32_t display_id = 0;
    int width = 0;
    int height = 0;
    std::string name;
    pid_t last_target_pid = 0;  // pid of last clicked/launched window on this display
};

std::mutex g_displays_mu;
std::map<uint32_t, VirtualDisplayEntry> g_displays;

bool virtual_display_available() {
    static const bool available = (NSClassFromString(@"CGVirtualDisplay") != nil);
    return available;
}

// Returns the CGDirectDisplayID for a registered virtual display, or
// kCGNullDirectDisplay if not found.
// Resolves a display_id argument to a CGDirectDisplayID. When display_id is 0
// or not a known virtual display, falls back to the main display.
CGDirectDisplayID resolve_display(uint32_t display_id, std::string* error) {
    if (display_id == 0) return CGMainDisplayID();
    std::lock_guard<std::mutex> lock(g_displays_mu);
    const auto it = g_displays.find(display_id);
    if (it != g_displays.end()) return static_cast<CGDirectDisplayID>(it->second.display_id);
    // Maybe it's a real CGDirectDisplayID (main display etc.)
    CGDirectDisplayID main_id = CGMainDisplayID();
    if (display_id == static_cast<uint32_t>(main_id)) return main_id;
    if (error) *error = "unknown display_id " + std::to_string(display_id) +
                        " (create one with create_display first)";
    return kCGNullDirectDisplay;
}

// Returns display-local logical size (points, top-left origin).
void display_logical_size(CGDirectDisplayID display, int* w, int* h) {
    const CGRect bounds = CGDisplayBounds(display);
    *w = static_cast<int>(bounds.size.width);
    *h = static_cast<int>(bounds.size.height);
}

// ---------------------------------------------------------------------------
// Permissions
// ---------------------------------------------------------------------------

bool ensure_accessibility(bool prompt) {
    if (AXIsProcessTrusted()) return true;
    if (!prompt) return false;
    NSDictionary* opts = @{(__bridge id)kAXTrustedCheckOptionPrompt: @YES};
    return AXIsProcessTrustedWithOptions((CFDictionaryRef)opts);
}

bool ensure_screen_recording(bool prompt) {
    if (CGPreflightScreenCaptureAccess()) return true;
    if (!prompt) return false;
    return CGRequestScreenCaptureAccess();
}

std::string permission_error(const Permissions& perms) {
    std::string msg;
    if (!perms.accessibility) {
        msg += "Accessibility permission is missing. Grant it in System Settings > "
               "Privacy & Security > Accessibility, then restart GreenCode. ";
    }
    if (!perms.screen_recording) {
        msg += "Screen Recording permission is missing. Grant it in System Settings > "
               "Privacy & Security > Screen Recording, then restart GreenCode. ";
    }
    return msg;
}

// ---------------------------------------------------------------------------
// Base64 encoding (for JPEG payloads)
// ---------------------------------------------------------------------------

std::string base64_encode(const uint8_t* data, size_t len) {
    static const char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t b0 = data[i];
        const uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
        const uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
        const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kTable[(triple >> 18) & 0x3F]);
        out.push_back(kTable[(triple >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTable[(triple >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kTable[triple & 0x3F] : '=');
    }
    return out;
}

// ---------------------------------------------------------------------------
// Screenshot capture
// ---------------------------------------------------------------------------

// Captures a CGImage of the given display using /usr/sbin/screencapture.
// Returns nullptr on failure. The caller owns the returned CGImageRef.
CGImageRef capture_display_image(CGDirectDisplayID display, std::string* error) {
    // Find the 1-based index of this display in the active display list.
    uint32_t count = 0;
    CGGetActiveDisplayList(0, nullptr, &count);
    if (count == 0) {
        if (error) *error = "no active displays";
        return nullptr;
    }
    std::vector<CGDirectDisplayID> displays(count);
    CGGetActiveDisplayList(count, displays.data(), &count);

    uint32_t index = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (displays[i] == display) { index = i + 1; break; }  // 1-based
    }
    if (index == 0) {
        if (error) *error = "display not in active display list";
        return nullptr;
    }

    char tmpl[] = "/tmp/greencode_cu_XXXXXX.png";
    const int fd = mkstemps(tmpl, 4);
    if (fd < 0) {
        if (error) *error = "mkstemps failed";
        return nullptr;
    }
    close(fd);
    const std::string path(tmpl);

    // screencapture -x (no sound) -D <display index> <file>
    char cmd[512];
    std::snprintf(cmd, sizeof(cmd), "/usr/sbin/screencapture -x -D %u %s",
                  index, path.c_str());
    const int rc = std::system(cmd);
    if (rc != 0) {
        std::remove(path.c_str());
        if (error) *error = "screencapture failed (rc=" + std::to_string(rc) + ")";
        return nullptr;
    }

    CGImageRef image = nullptr;
    @autoreleasepool {
        // Read into memory first: CGImageSource decodes lazily, and the file is
        // deleted below (an unscaled image would otherwise encode truncated).
        NSData* bytes = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:path.c_str()]];
        CGImageSourceRef src = bytes ? CGImageSourceCreateWithData((__bridge CFDataRef)bytes, nullptr)
                                     : nullptr;
        if (src) {
            NSDictionary* opts = @{(id)kCGImageSourceShouldCacheImmediately: @YES};
            image = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
            CFRelease(src);
        }
    }
    std::remove(path.c_str());

    if (!image && error) *error = "failed to load captured PNG";
    return image;
}

// Downscales a CGImage so its long side is <= max_dim, preserving aspect ratio.
// Returns a new CGImageRef (caller owns) or the original retained if no scale needed.
CGImageRef downscale_image(CGImageRef src, int max_dim, double* out_scale) {
    const size_t w = CGImageGetWidth(src);
    const size_t h = CGImageGetHeight(src);
    const size_t long_side = std::max(w, h);
    if (long_side <= static_cast<size_t>(max_dim)) {
        *out_scale = 1.0;
        CFRetain(src);
        return src;
    }
    const double scale = static_cast<double>(max_dim) / static_cast<double>(long_side);
    *out_scale = scale;
    const size_t new_w = static_cast<size_t>(std::lround(w * scale));
    const size_t new_h = static_cast<size_t>(std::lround(h * scale));

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(
        nullptr, new_w, new_h, 8, 0, cs,
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) | static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Big));
    CGColorSpaceRelease(cs);
    if (!ctx) {
        CFRetain(src);
        *out_scale = 1.0;
        return src;
    }
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextDrawImage(ctx, CGRectMake(0, 0, new_w, new_h), src);
    CGImageRef out = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    return out;
}

// Crops a CGImage to the given pixel rect, then upscales so the long side is
// ~kMaxScreenshotDimension. Returns a new CGImageRef (caller owns).
CGImageRef crop_and_upscale(CGImageRef src, int x0, int y0, int x1, int y1,
                            double* out_scale) {
    const size_t w = CGImageGetWidth(src);
    const size_t h = CGImageGetHeight(src);
    // Clamp to image bounds. Note: CGImage coordinate space has origin at
    // bottom-left for drawing, but CGImageCreateWithImageInRect uses top-left.
    int cx0 = std::max(0, x0);
    int cy0 = std::max(0, y0);
    int cx1 = std::min(static_cast<int>(w), x1);
    int cy1 = std::min(static_cast<int>(h), y1);
    if (cx1 <= cx0 || cy1 <= cy0) {
        *out_scale = 1.0;
        CFRetain(src);
        return src;
    }
    const CGRect rect = CGRectMake(cx0, cy0, cx1 - cx0, cy1 - cy0);
    CGImageRef cropped = CGImageCreateWithImageInRect(src, rect);
    if (!cropped) {
        *out_scale = 1.0;
        CFRetain(src);
        return src;
    }
    // Upscale so the long side is kMaxScreenshotDimension.
    const size_t cw = CGImageGetWidth(cropped);
    const size_t ch = CGImageGetHeight(cropped);
    const size_t long_side = std::max(cw, ch);
    double scale = 1.0;
    if (long_side > 0 && long_side < static_cast<size_t>(kMaxScreenshotDimension)) {
        scale = static_cast<double>(kMaxScreenshotDimension) / static_cast<double>(long_side);
    }
    *out_scale = scale;
    if (scale == 1.0) return cropped;

    const size_t new_w = static_cast<size_t>(std::lround(cw * scale));
    const size_t new_h = static_cast<size_t>(std::lround(ch * scale));
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(
        nullptr, new_w, new_h, 8, 0, cs,
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) | static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Big));
    CGColorSpaceRelease(cs);
    if (!ctx) return cropped;
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextDrawImage(ctx, CGRectMake(0, 0, new_w, new_h), cropped);
    CGImageRef out = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    CGImageRelease(cropped);
    return out;
}

// Encodes a CGImage as JPEG with the given quality; returns base64 payload.
std::string encode_jpeg_base64(CGImageRef image, double quality) {
    NSMutableData* data = [NSMutableData data];
    CGImageDestinationRef dest = CGImageDestinationCreateWithData(
        (CFMutableDataRef)data, (__bridge CFStringRef)UTTypeJPEG.identifier, 1, nullptr);
    if (!dest) return {};
    NSDictionary* props = @{
        (id)kCGImageDestinationLossyCompressionQuality: @(quality),
    };
    CGImageDestinationAddImage(dest, image, (CFDictionaryRef)props);
    const bool ok = CGImageDestinationFinalize(dest);
    CFRelease(dest);
    if (!ok) return {};
    const uint8_t* bytes = static_cast<const uint8_t*>(data.bytes);
    return base64_encode(bytes, data.length);
}

// ---------------------------------------------------------------------------
// Window listing
// ---------------------------------------------------------------------------

struct WindowInfo {
    uint32_t window_id = 0;
    pid_t pid = 0;
    std::string owner_name;
    std::string title;
    CGRect frame = CGRectZero;  // global display coords
    int layer = 0;
};

std::vector<WindowInfo> list_windows_on_display(CGDirectDisplayID display) {
    std::vector<WindowInfo> result;
    const CGRect bounds = CGDisplayBounds(display);

    CFArrayRef window_list = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (!window_list) return result;

    const CFIndex count = CFArrayGetCount(window_list);
    for (CFIndex i = 0; i < count; ++i) {
        NSDictionary* win = (NSDictionary*)CFArrayGetValueAtIndex(window_list, i);
        const int layer = [win[(__bridge id)kCGWindowLayer] intValue];
        if (layer != 0) continue;

        CGRect frame = CGRectZero;
        CFDictionaryRef frame_dict = (__bridge CFDictionaryRef)win[(__bridge id)kCGWindowBounds];
        if (frame_dict) CGRectMakeWithDictionaryRepresentation(frame_dict, &frame);

        // Check overlap with the target display bounds.
        if (!CGRectIntersectsRect(frame, bounds)) continue;

        WindowInfo info;
        info.window_id = [win[(__bridge id)kCGWindowNumber] unsignedIntValue];
        info.pid = [win[(__bridge id)kCGWindowOwnerPID] intValue];
        info.owner_name = [win[(__bridge id)kCGWindowOwnerName] UTF8String] ?: "";
        info.title = [win[(__bridge id)kCGWindowName] UTF8String] ?: "";
        info.frame = frame;
        info.layer = layer;
        result.push_back(std::move(info));
    }
    CFRelease(window_list);
    return result;
}

// Finds the frontmost layer-0 window under a global point on the display.
bool find_window_at_point(CGDirectDisplayID display, CGPoint global_point,
                          WindowInfo* out) {
    const auto windows = list_windows_on_display(display);
    for (const auto& w : windows) {
        if (CGRectContainsPoint(w.frame, global_point)) {
            *out = w;
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Accessibility helpers
// ---------------------------------------------------------------------------

// Raises the frontmost window of the given pid via AX without activating the app.
void ax_raise_window(pid_t pid) {
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (!app) return;
    CFArrayRef windows = nullptr;
    const AXError err = AXUIElementCopyAttributeValue(app, kAXWindowsAttribute,
                                                      (CFTypeRef*)&windows);
    if (err == kAXErrorSuccess && windows && CFArrayGetCount(windows) > 0) {
        AXUIElementRef win = (AXUIElementRef)CFArrayGetValueAtIndex(windows, 0);
        AXUIElementPerformAction(win, kAXRaiseAction);
    }
    if (windows) CFRelease(windows);
    CFRelease(app);
}

// Moves/resizes the first AX window of the app to the given global frame.
bool ax_move_window(pid_t pid, CGRect global_frame) {
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (!app) return false;
    bool ok = false;
    CFArrayRef windows = nullptr;
    const AXError err = AXUIElementCopyAttributeValue(app, kAXWindowsAttribute,
                                                      (CFTypeRef*)&windows);
    if (err == kAXErrorSuccess && windows && CFArrayGetCount(windows) > 0) {
        AXUIElementRef win = (AXUIElementRef)CFArrayGetValueAtIndex(windows, 0);
        CGPoint pos = global_frame.origin;
        CGSize size = global_frame.size;
        AXValueRef pos_val = AXValueCreate(kAXValueTypeCGPoint, &pos);
        AXValueRef size_val = AXValueCreate(kAXValueTypeCGSize, &size);
        if (pos_val) {
            AXUIElementSetAttributeValue(win, kAXPositionAttribute, pos_val);
            CFRelease(pos_val);
        }
        if (size_val) {
            AXUIElementSetAttributeValue(win, kAXSizeAttribute, size_val);
            CFRelease(size_val);
        }
        ok = true;
    }
    if (windows) CFRelease(windows);
    CFRelease(app);
    return ok;
}

// ---------------------------------------------------------------------------
// Input event synthesis
// ---------------------------------------------------------------------------

void post_mouse_event(pid_t target_pid, CGEventType type, CGPoint global_point,
                      CGMouseButton button, int click_count = 1) {
    CGEventRef ev = CGEventCreateMouseEvent(
        nullptr, type, global_point, button);
    if (!ev) return;
    if (click_count > 1) {
        CGEventSetIntegerValueField(ev, kCGMouseEventClickState,
                                    static_cast<int64_t>(click_count));
    }
    if (target_pid > 0) {
        CGEventPostToPid(target_pid, ev);
    } else {
        CGEventPost(kCGHIDEventTap, ev);
    }
    CFRelease(ev);
}

void post_key_event(pid_t target_pid, uint16_t keycode, uint64_t modifiers,
                    bool key_down) {
    CGEventRef ev = CGEventCreateKeyboardEvent(nullptr, (CGKeyCode)keycode, key_down);
    if (!ev) return;
    if (modifiers != 0) CGEventSetFlags(ev, (CGEventFlags)modifiers);
    if (target_pid > 0) {
        CGEventPostToPid(target_pid, ev);
    } else {
        CGEventPost(kCGHIDEventTap, ev);
    }
    CFRelease(ev);
}

void post_unicode_string(pid_t target_pid, std::string_view utf8) {
    // Convert UTF-8 to UTF-16 for CGEventKeyboardSetUnicodeString.
    NSString* ns = [NSString stringWithUTF8String:std::string(utf8).c_str()];
    if (!ns) return;
    const NSUInteger len = ns.length;
    if (len == 0) return;
    std::vector<UniChar> buffer(len);
    [ns getCharacters:buffer.data() range:NSMakeRange(0, len)];

    CGEventRef ev = CGEventCreateKeyboardEvent(nullptr, 0, true);
    if (!ev) return;
    CGEventKeyboardSetUnicodeString(ev, len, buffer.data());
    if (target_pid > 0) {
        CGEventPostToPid(target_pid, ev);
    } else {
        CGEventPost(kCGHIDEventTap, ev);
    }
    CFRelease(ev);

    CGEventRef ev_up = CGEventCreateKeyboardEvent(nullptr, 0, false);
    if (!ev_up) return;
    CGEventKeyboardSetUnicodeString(ev_up, len, buffer.data());
    if (target_pid > 0) {
        CGEventPostToPid(target_pid, ev_up);
    } else {
        CGEventPost(kCGHIDEventTap, ev_up);
    }
    CFRelease(ev_up);
}

void post_scroll_event(pid_t target_pid, CGPoint global_point, int32_t delta_x,
                       int32_t delta_y) {
    CGEventRef ev = CGEventCreateScrollWheelEvent(
        nullptr, kCGScrollEventUnitLine, 2, delta_y, delta_x);
    if (!ev) return;
    CGEventSetLocation(ev, global_point);
    if (target_pid > 0) {
        CGEventPostToPid(target_pid, ev);
    } else {
        CGEventPost(kCGHIDEventTap, ev);
    }
    CFRelease(ev);
}

// Records the pid that should receive keyboard events for a display.
void set_keyboard_target(uint32_t display_key, pid_t pid) {
    std::lock_guard<std::mutex> lock(g_displays_mu);
    auto it = g_displays.find(display_key);
    if (it != g_displays.end()) it->second.last_target_pid = pid;
}

pid_t get_keyboard_target(uint32_t display_key) {
    std::lock_guard<std::mutex> lock(g_displays_mu);
    auto it = g_displays.find(display_key);
    if (it != g_displays.end()) return it->second.last_target_pid;
    return 0;
}

// ---------------------------------------------------------------------------
// Tool implementation
// ---------------------------------------------------------------------------

class ComputerTool final : public ITool {
public:
    ToolDef definition() const override {
        ToolDef def;
        def.name = "computer";
        def.description =
            "See and drive macOS apps on a virtual display. Actions: "
            "create_display {width?,height?} -> display_id; end_display {display_id}; "
            "list_displays; launch_app {display_id, app, arguments?, open?}; "
            "list_windows {display_id?}; screenshot {display_id?} -> IMAGE; "
            "zoom {display_id, region:[x0,y0,x1,y1]} -> IMAGE; "
            "left_click/right_click/double_click/middle_click {display_id, coordinate:[x,y]}; "
            "mouse_move {display_id, coordinate}; "
            "left_click_drag {display_id, start_coordinate, coordinate}; "
            "scroll {display_id, coordinate, scroll_direction: up|down|left|right, scroll_amount?}; "
            "type {display_id, text}; key {display_id, text: \"cmd+s\" style}; "
            "wait {duration}. "
            "Coordinates are display-local logical points (top-left origin) in the "
            "same space as the screenshot before downscaling.";
        def.schema = build_schema();
        return def;
    }

    bool is_mutating() const noexcept override { return true; }

    std::string summarize_call(const Json& input) const override {
        const std::string action = input.get_str("action");
        if (action.empty()) return "computer";
        std::string summary = action;
        if (input.contains("coordinate")) {
            const Json& c = input["coordinate"];
            if (c.is_array() && c.size() >= 2) {
                summary += " (" + std::to_string(c.at(0).as_int()) + "," +
                           std::to_string(c.at(1).as_int()) + ")";
            }
        } else if (action == "type" || action == "key") {
            const std::string text = input.get_str("text");
            if (!text.empty()) {
                summary += " " + (text.size() > 40 ? text.substr(0, 40) + "..." : text);
            }
        } else if (action == "launch_app") {
            const std::string app = input.get_str("app");
            if (!app.empty()) summary += " " + app;
        }
        return summary;
    }

    ToolOutput execute(const Json& input, ToolContext& ctx) override {
        (void)ctx;
        const ParsedArgs args = parse_args(input);
        if (!args.error.empty()) {
            return tools_internal::tool_error(args.error);
        }

        // Check permissions for actions that need them.
        const Permissions perms = computer_permissions();
        const bool needs_screen = requires_screen(args.action);
        const bool needs_input = requires_input(args.action);
        if ((needs_screen && !perms.screen_recording) ||
            (needs_input && !perms.accessibility)) {
            // Try prompting once.
            if (needs_screen && !perms.screen_recording) ensure_screen_recording(true);
            if (needs_input && !perms.accessibility) ensure_accessibility(true);
            const Permissions now = computer_permissions();
            if ((needs_screen && !now.screen_recording) ||
                (needs_input && !now.accessibility)) {
                return tools_internal::tool_error(permission_error(now));
            }
        }

        @autoreleasepool {
            switch (args.action) {
                case Action::CreateDisplay:  return do_create_display(args);
                case Action::EndDisplay:     return do_end_display(args);
                case Action::ListDisplays:   return do_list_displays();
                case Action::LaunchApp:      return do_launch_app(args);
                case Action::ListWindows:    return do_list_windows(args);
                case Action::Screenshot:     return do_screenshot(args, false);
                case Action::Zoom:           return do_screenshot(args, true);
                case Action::LeftClick:      return do_click(args, kCGMouseButtonLeft, 1, false);
                case Action::RightClick:     return do_click(args, kCGMouseButtonRight, 1, false);
                case Action::DoubleClick:    return do_click(args, kCGMouseButtonLeft, 2, false);
                case Action::MiddleClick:    return do_click(args, kCGMouseButtonCenter, 1, false);
                case Action::MouseMove:      return do_mouse_move(args);
                case Action::LeftClickDrag:  return do_drag(args);
                case Action::Scroll:         return do_scroll(args);
                case Action::Type:           return do_type(args);
                case Action::Key:            return do_key(args);
                case Action::Wait:           return do_wait(args);
                default:
                    return tools_internal::tool_error("computer: unhandled action");
            }
        }
    }

private:
    static bool requires_screen(Action a) {
        return a == Action::Screenshot || a == Action::Zoom ||
               a == Action::ListWindows || a == Action::LaunchApp;
    }
    static bool requires_input(Action a) {
        switch (a) {
            case Action::LeftClick: case Action::RightClick:
            case Action::DoubleClick: case Action::MiddleClick:
            case Action::MouseMove: case Action::LeftClickDrag:
            case Action::Scroll: case Action::Type: case Action::Key:
            case Action::LaunchApp:
                return true;
            default:
                return false;
        }
    }

    static Json build_schema() {
        using tools_internal::make_object;
        using tools_internal::string_schema;
        using tools_internal::integer_schema;
        using tools_internal::boolean_schema;

        Json coord = make_object({
            {"type", Json("array")},
            {"items", make_object({{"type", Json("number")}})},
            {"description", Json("[x, y] in display-local logical points")},
        });
        Json region = make_object({
            {"type", Json("array")},
            {"items", make_object({{"type", Json("integer")}})},
            {"description", Json("[x0, y0, x1, y1] region to zoom into")},
        });
        Json action_enum = make_object({
            {"type", Json("string")},
            {"enum", tools_internal::string_array({
                "create_display", "end_display", "list_displays", "launch_app",
                "list_windows", "screenshot", "zoom", "left_click", "right_click",
                "double_click", "middle_click", "mouse_move", "left_click_drag",
                "scroll", "type", "key", "wait"})},
        });

        Json::Object props;
        props["action"] = std::move(action_enum);
        props["display_id"] = integer_schema();
        props["width"] = integer_schema();
        props["height"] = integer_schema();
        props["app"] = string_schema();
        props["arguments"] = string_schema();
        props["open"] = string_schema();
        props["coordinate"] = coord;
        props["start_coordinate"] = coord;
        props["region"] = std::move(region);
        props["text"] = string_schema();
        props["scroll_direction"] = make_object({
            {"type", Json("string")},
            {"enum", tools_internal::string_array({"up", "down", "left", "right"})},
        });
        props["scroll_amount"] = integer_schema();
        props["duration"] = make_object({{"type", Json("number")}});

        Json schema = Json::object();
        schema["type"] = "object";
        schema["properties"] = Json(std::move(props));
        schema["required"] = tools_internal::string_array({"action"});
        return schema;
    }

    // -- Action implementations --------------------------------------------

    ToolOutput do_create_display(const ParsedArgs& args) {
        if (!virtual_display_available()) {
            return tools_internal::tool_error(
                "CGVirtualDisplay is not available on this system; "
                "falling back to the main display. Virtual displays require macOS "
                "with the private CoreGraphics virtual display API.");
        }

        @autoreleasepool {
            @try {
                CGVirtualDisplayDescriptor* desc = [[CGVirtualDisplayDescriptor alloc] init];
                desc.name = [NSString stringWithFormat:@"GreenCode-%d", (int)args.width];
                desc.maxPixelsWide = static_cast<size_t>(args.width);
                desc.maxPixelsHigh = static_cast<size_t>(args.height);
                desc.sizeInMillimeters = CGSizeMake(344, 215);
                desc.productID = 0x47434f44;  // 'GCOD'
                desc.vendorID = 0x47434f44;
                desc.serialNum = 1;
                desc.queue = dispatch_get_main_queue();

                CGVirtualDisplay* display = [[CGVirtualDisplay alloc] initWithDescriptor:desc];
                if (!display) {
                    return tools_internal::tool_error("failed to create CGVirtualDisplay");
                }

                CGVirtualDisplayMode* mode =
                    [[CGVirtualDisplayMode alloc] initWithWidth:static_cast<size_t>(args.width)
                                                         height:static_cast<size_t>(args.height)
                                                    refreshRate:60.0];
                CGVirtualDisplaySettings* settings = [[CGVirtualDisplaySettings alloc] init];
                settings.hiDPI = NO;
                settings.modes = @[mode];

                // The private API varies across macOS versions; try the known
                // selector variants defensively.
                BOOL applied = NO;
                NSError* error = nil;
                if ([display respondsToSelector:@selector(applySettings:error:)]) {
                    applied = [display applySettings:settings error:&error];
                } else if ([display respondsToSelector:@selector(applySettings:)]) {
                    applied = ((BOOL (*)(id, SEL, id))objc_msgSend)(
                        display, @selector(applySettings:), settings);
                } else {
                    return tools_internal::tool_error(
                        "CGVirtualDisplay exists but no known applySettings selector; "
                        "private API may have changed on this macOS version");
                }
                if (!applied) {
                    const std::string msg = error ? error.localizedDescription.UTF8String
                                                  : "unknown error";
                    return tools_internal::tool_error("applySettings failed: " + msg);
                }

                const uint32_t display_id = display.displayID;
                if (display_id == 0) {
                    return tools_internal::tool_error("virtual display returned id 0");
                }

                std::lock_guard<std::mutex> lock(g_displays_mu);
                VirtualDisplayEntry entry;
                entry.display = display;  // retained by the registry
                entry.display_id = display_id;
                entry.width = static_cast<int>(args.width);
                entry.height = static_cast<int>(args.height);
                entry.name = "GreenCode virtual display";
                g_displays[display_id] = std::move(entry);

                Json result = Json::object();
                result["display_id"] = static_cast<int64_t>(display_id);
                result["width"] = args.width;
                result["height"] = args.height;
                return tools_internal::tool_ok(
                    "created virtual display " + std::to_string(display_id) + " " +
                    std::to_string(args.width) + "x" + std::to_string(args.height) +
                    "\n" + result.dump());
            } @catch (NSException* exception) {
                return tools_internal::tool_error(
                    "CGVirtualDisplay failed: " +
                    std::string(exception.reason ? exception.reason.UTF8String : "unknown exception") +
                    ". The private virtual display API may be unavailable or changed "
                    "on this macOS version. Falling back to the main display.");
            }
        }
    }

    ToolOutput do_end_display(const ParsedArgs& args) {
        std::lock_guard<std::mutex> lock(g_displays_mu);
        const auto it = g_displays.find(args.display_id);
        if (it == g_displays.end()) {
            return tools_internal::tool_error(
                "no virtual display with id " + std::to_string(args.display_id));
        }
        // Releasing the CGVirtualDisplay removes the display.
        // Under ARC we nil the strong reference; the registry entry is erased.
        it->second.display = nil;
        g_displays.erase(it);
        return tools_internal::tool_ok(
            "ended display " + std::to_string(args.display_id));
    }

    ToolOutput do_list_displays() {
        Json arr = Json::array();
        {
            std::lock_guard<std::mutex> lock(g_displays_mu);
            for (const auto& [id, entry] : g_displays) {
                Json d = Json::object();
                d["display_id"] = static_cast<int64_t>(id);
                d["width"] = entry.width;
                d["height"] = entry.height;
                d["virtual"] = true;
                d["name"] = entry.name;
                arr.push_back(std::move(d));
            }
        }
        // Also include the main display.
        const CGDirectDisplayID main_id = CGMainDisplayID();
        int w = 0, h = 0;
        display_logical_size(main_id, &w, &h);
        Json main_d = Json::object();
        main_d["display_id"] = static_cast<int64_t>(main_id);
        main_d["width"] = w;
        main_d["height"] = h;
        main_d["virtual"] = false;
        main_d["name"] = "main";
        arr.push_back(std::move(main_d));

        return tools_internal::tool_ok(arr.dump());
    }

    ToolOutput do_launch_app(const ParsedArgs& args) {
        std::string resolve_err;
        const CGDirectDisplayID display = resolve_display(args.display_id, &resolve_err);
        if (display == kCGNullDirectDisplay) {
            return tools_internal::tool_error(resolve_err);
        }
        const CGRect bounds = CGDisplayBounds(display);

        @autoreleasepool {
            NSString* app_str = [NSString stringWithUTF8String:args.app.c_str()];
            NSURL* app_url = nil;

            // Resolve app: absolute .app path, bundle id, or name.
            if (args.app.size() > 4 && args.app.compare(args.app.size() - 4, 4, ".app") == 0 &&
                args.app[0] == '/') {
                app_url = [NSURL fileURLWithPath:app_str];
            } else {
                // Try bundle id first, then name via NSWorkspace.
                app_url = [[NSWorkspace sharedWorkspace] URLForApplicationWithBundleIdentifier:app_str];
                if (!app_url) {
                    app_url = [[NSWorkspace sharedWorkspace] URLForApplicationWithBundleIdentifier:
                               [NSString stringWithFormat:@"com.%@", app_str]];
                }
                if (!app_url) {
                    // Fall back to searching /Applications for a matching name.
                    NSString* apps_dir = @"/Applications";
                    NSString* expected = [app_str stringByAppendingString:@".app"];
                    NSDirectoryEnumerator* enumerator =
                        [[NSFileManager defaultManager] enumeratorAtPath:apps_dir];
                    NSString* found_name = nil;
                    for (NSString* name in enumerator) {
                        if ([name isEqualToString:expected] ||
                            [name isEqualToString:app_str]) {
                            found_name = name;
                            break;
                        }
                    }
                    if (found_name) {
                        app_url = [NSURL fileURLWithPath:
                            [apps_dir stringByAppendingPathComponent:found_name]];
                    }
                }
            }

            if (!app_url) {
                return tools_internal::tool_error("cannot find application: " + args.app);
            }

            NSWorkspaceOpenConfiguration* config =
                [[NSWorkspaceOpenConfiguration alloc] init];
            config.activates = false;
            if (!args.arguments.empty()) {
                config.arguments = @[[NSString stringWithUTF8String:args.arguments.c_str()]];
            }
            if (!args.open_target.empty()) {
                NSString* target = [NSString stringWithUTF8String:args.open_target.c_str()];
                NSURL* target_url = nil;
                if ([target hasPrefix:@"http://"] || [target hasPrefix:@"https://"] ||
                    [target hasPrefix:@"file://"]) {
                    target_url = [NSURL URLWithString:target];
                } else {
                    target_url = [NSURL fileURLWithPath:target];
                }
                if (target_url) {
                    [[NSWorkspace sharedWorkspace] openURLs:@[target_url]
                                          withApplicationAtURL:app_url
                                                 configuration:config
                                             completionHandler:^(NSRunningApplication* app, NSError* error) {
                        (void)app; (void)error;
                    }];
                }
            } else {
                [[NSWorkspace sharedWorkspace] openApplicationAtURL:app_url
                                                      configuration:config
                                                  completionHandler:^(NSRunningApplication* app, NSError* error) {
                    (void)app; (void)error;
                }];
            }

            // Wait for the app's first window to appear (up to ~10 s).
            pid_t pid = 0;
            WindowInfo win;
            bool found = false;
            for (int attempt = 0; attempt < 100 && !found; ++attempt) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                const auto windows = list_windows_on_display(CGMainDisplayID());
                for (const auto& w : windows) {
                    // Match by owner name against the app bundle's name.
                    NSString* app_name = [[app_url lastPathComponent] stringByDeletingPathExtension];
                    if (w.owner_name == app_name.UTF8String) {
                        pid = w.pid;
                        win = w;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    // Also check all windows regardless of display.
                    CFArrayRef window_list = CGWindowListCopyWindowInfo(
                        kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
                    if (window_list) {
                        const CFIndex count = CFArrayGetCount(window_list);
                        NSString* app_name = [[app_url lastPathComponent] stringByDeletingPathExtension];
                        for (CFIndex i = 0; i < count && !found; ++i) {
                            NSDictionary* w = (NSDictionary*)CFArrayGetValueAtIndex(window_list, i);
                            const char* owner = [w[(__bridge id)kCGWindowOwnerName] UTF8String];
                            if (owner && app_name && strcmp(owner, app_name.UTF8String) == 0) {
                                pid = [w[(__bridge id)kCGWindowOwnerPID] intValue];
                                win.window_id = [w[(__bridge id)kCGWindowNumber] unsignedIntValue];
                                win.pid = pid;
                                win.owner_name = owner;
                                win.title = [w[(__bridge id)kCGWindowName] UTF8String] ?: "";
                                CFDictionaryRef fd = (__bridge CFDictionaryRef)w[(__bridge id)kCGWindowBounds];
                                if (fd) CGRectMakeWithDictionaryRepresentation(fd, &win.frame);
                                found = true;
                            }
                        }
                        CFRelease(window_list);
                    }
                }
            }

            if (!found || pid == 0) {
                return tools_internal::tool_ok(
                    "launched " + args.app + " but no window appeared within 10 s");
            }

            // Move the window onto the virtual display via AX.
            CGRect target_frame = win.frame;
            target_frame.origin.x = bounds.origin.x + 40;
            target_frame.origin.y = bounds.origin.y + 40;
            if (target_frame.size.width > bounds.size.width) {
                target_frame.size.width = bounds.size.width - 80;
            }
            if (target_frame.size.height > bounds.size.height) {
                target_frame.size.height = bounds.size.height - 80;
            }
            ax_move_window(pid, target_frame);
            ax_raise_window(pid);
            set_keyboard_target(args.display_id, pid);

            // Return window info in display-local coordinates.
            Json result = Json::object();
            result["window_id"] = static_cast<int64_t>(win.window_id);
            result["pid"] = static_cast<int64_t>(pid);
            result["owner"] = win.owner_name;
            result["title"] = win.title;
            result["frame"] = Json::object();
            result["frame"]["x"] = static_cast<int64_t>(target_frame.origin.x - bounds.origin.x);
            result["frame"]["y"] = static_cast<int64_t>(target_frame.origin.y - bounds.origin.y);
            result["frame"]["width"] = static_cast<int64_t>(target_frame.size.width);
            result["frame"]["height"] = static_cast<int64_t>(target_frame.size.height);

            return tools_internal::tool_ok(
                "launched " + args.app + " (pid " + std::to_string(pid) +
                ") on display " + std::to_string(args.display_id) + "\n" + result.dump());
        }
    }

    ToolOutput do_list_windows(const ParsedArgs& args) {
        std::string resolve_err;
        const CGDirectDisplayID display = resolve_display(args.display_id, &resolve_err);
        if (display == kCGNullDirectDisplay) {
            return tools_internal::tool_error(resolve_err);
        }
        const CGRect bounds = CGDisplayBounds(display);
        const auto windows = list_windows_on_display(display);

        Json arr = Json::array();
        for (const auto& w : windows) {
            Json jw = Json::object();
            jw["id"] = static_cast<int64_t>(w.window_id);
            jw["owner"] = w.owner_name;
            jw["pid"] = static_cast<int64_t>(w.pid);
            jw["title"] = w.title;
            // Display-local coordinates (top-left origin).
            jw["x"] = static_cast<int64_t>(w.frame.origin.x - bounds.origin.x);
            jw["y"] = static_cast<int64_t>(w.frame.origin.y - bounds.origin.y);
            jw["width"] = static_cast<int64_t>(w.frame.size.width);
            jw["height"] = static_cast<int64_t>(w.frame.size.height);
            arr.push_back(std::move(jw));
        }
        return tools_internal::tool_ok(arr.dump());
    }

    ToolOutput do_screenshot(const ParsedArgs& args, bool is_zoom) {
        std::string resolve_err;
        const CGDirectDisplayID display = resolve_display(args.display_id, &resolve_err);
        if (display == kCGNullDirectDisplay) {
            return tools_internal::tool_error(resolve_err);
        }

        std::string capture_err;
        CGImageRef raw = capture_display_image(display, &capture_err);
        if (!raw) {
            return tools_internal::tool_error("screenshot failed: " + capture_err);
        }

        int disp_w = 0, disp_h = 0;
        display_logical_size(display, &disp_w, &disp_h);

        CGImageRef processed = nullptr;
        double scale = 1.0;
        if (is_zoom) {
            // The region is in display-local logical points. The captured image
            // may be at a different pixel density; scale region accordingly.
            const size_t img_w = CGImageGetWidth(raw);
            const size_t img_h = CGImageGetHeight(raw);
            const double px_per_pt_x = static_cast<double>(img_w) / std::max(1, disp_w);
            const double px_per_pt_y = static_cast<double>(img_h) / std::max(1, disp_h);
            const int px0 = static_cast<int>(args.region[0] * px_per_pt_x);
            const int py0 = static_cast<int>(args.region[1] * px_per_pt_y);
            const int px1 = static_cast<int>(args.region[2] * px_per_pt_x);
            const int py1 = static_cast<int>(args.region[3] * px_per_pt_y);
            processed = crop_and_upscale(raw, px0, py0, px1, py1, &scale);
        } else {
            processed = downscale_image(raw, kMaxScreenshotDimension, &scale);
        }
        CGImageRelease(raw);
        if (!processed) {
            return tools_internal::tool_error("image processing failed");
        }

        const std::string b64 = encode_jpeg_base64(processed, 0.7);
        CGImageRelease(processed);

        if (b64.empty()) {
            return tools_internal::tool_error("JPEG encoding failed");
        }

        ToolOutput output;
        output.content = "display " + std::to_string(args.display_id) + " " +
                         std::to_string(disp_w) + "x" + std::to_string(disp_h) +
                         ", scale " + std::to_string(scale);
        output.images.push_back(ToolImage{"image/jpeg", b64});
        return output;
    }

    // Resolves the target pid and global point for an input action.
    bool resolve_input_target(const ParsedArgs& args, Point local_pt,
                              pid_t* out_pid, CGPoint* out_global) {
        std::string resolve_err;
        const CGDirectDisplayID display = resolve_display(args.display_id, &resolve_err);
        if (display == kCGNullDirectDisplay) return false;
        const CGRect bounds = CGDisplayBounds(display);

        // Scale from screenshot space to display-local logical points.
        int disp_w = 0, disp_h = 0;
        display_logical_size(display, &disp_w, &disp_h);
        const double scale = screenshot_scale(disp_w, disp_h);
        const Point display_pt = scale_to_display(local_pt, scale);

        const CGPoint global = CGPointMake(
            bounds.origin.x + display_pt.x,
            bounds.origin.y + display_pt.y);
        *out_global = global;

        // Find the window under the point to determine the target pid.
        WindowInfo win;
        if (find_window_at_point(display, global, &win)) {
            *out_pid = win.pid;
            // Raise the window for this app (without activating).
            ax_raise_window(win.pid);
            set_keyboard_target(args.display_id, win.pid);
        } else {
            // Fall back to the last known keyboard target for this display.
            *out_pid = get_keyboard_target(args.display_id);
        }
        // Never fall back to the global HID tap on a virtual display: that would
        // move the user's real cursor. Only display 0 (main screen) may do that.
        return *out_pid > 0 || args.display_id == 0;
    }

    ToolOutput do_click(const ParsedArgs& args, CGMouseButton button,
                        int click_count, bool is_drag) {
        (void)is_drag;
        pid_t pid = 0;
        CGPoint global = CGPointZero;
        if (!resolve_input_target(args, args.coordinate, &pid, &global)) {
            return tools_internal::tool_error("unknown display or no window at that point for click");
        }

        // Move first, then click.
        post_mouse_event(pid, kCGEventMouseMoved, global, button);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

        CGEventType down_type = kCGEventLeftMouseDown;
        CGEventType up_type = kCGEventLeftMouseUp;
        if (button == kCGMouseButtonRight) {
            down_type = kCGEventRightMouseDown;
            up_type = kCGEventRightMouseUp;
        } else if (button == kCGMouseButtonCenter) {
            down_type = kCGEventOtherMouseDown;
            up_type = kCGEventOtherMouseUp;
        }

        for (int i = 0; i < click_count; ++i) {
            post_mouse_event(pid, down_type, global, button, i + 1);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            post_mouse_event(pid, up_type, global, button, i + 1);
            if (i + 1 < click_count) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }

        return tools_internal::tool_ok(
            std::string(action_to_string(args.action)) + " at (" +
            std::to_string(static_cast<int>(args.coordinate.x)) + "," +
            std::to_string(static_cast<int>(args.coordinate.y)) + ")");
    }

    ToolOutput do_mouse_move(const ParsedArgs& args) {
        pid_t pid = 0;
        CGPoint global = CGPointZero;
        if (!resolve_input_target(args, args.coordinate, &pid, &global)) {
            return tools_internal::tool_error("unknown display or no window at that point for mouse_move");
        }
        post_mouse_event(pid, kCGEventMouseMoved, global, kCGMouseButtonLeft);
        return tools_internal::tool_ok(
            "mouse_move to (" + std::to_string(static_cast<int>(args.coordinate.x)) +
            "," + std::to_string(static_cast<int>(args.coordinate.y)) + ")");
    }

    ToolOutput do_drag(const ParsedArgs& args) {
        pid_t pid = 0;
        CGPoint global_start = CGPointZero;
        if (!resolve_input_target(args, args.start_coordinate, &pid, &global_start)) {
            return tools_internal::tool_error("unknown display or no window at that point for drag");
        }
        CGPoint global_end = CGPointZero;
        {
            std::string resolve_err;
            const CGDirectDisplayID display = resolve_display(args.display_id, &resolve_err);
            const CGRect bounds = CGDisplayBounds(display);
            int disp_w = 0, disp_h = 0;
            display_logical_size(display, &disp_w, &disp_h);
            const double scale = screenshot_scale(disp_w, disp_h);
            const Point display_pt = scale_to_display(args.coordinate, scale);
            global_end = CGPointMake(bounds.origin.x + display_pt.x,
                                     bounds.origin.y + display_pt.y);
        }

        post_mouse_event(pid, kCGEventMouseMoved, global_start, kCGMouseButtonLeft);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        post_mouse_event(pid, kCGEventLeftMouseDown, global_start, kCGMouseButtonLeft);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        // Interpolate a few move steps for a smooth drag.
        constexpr int kSteps = 8;
        for (int i = 1; i <= kSteps; ++i) {
            const double t = static_cast<double>(i) / kSteps;
            const CGPoint pt = CGPointMake(
                global_start.x + (global_end.x - global_start.x) * t,
                global_start.y + (global_end.y - global_start.y) * t);
            post_mouse_event(pid, kCGEventLeftMouseDragged, pt, kCGMouseButtonLeft);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        post_mouse_event(pid, kCGEventLeftMouseUp, global_end, kCGMouseButtonLeft);

        return tools_internal::tool_ok("left_click_drag done");
    }

    ToolOutput do_scroll(const ParsedArgs& args) {
        pid_t pid = 0;
        CGPoint global = CGPointZero;
        if (!resolve_input_target(args, args.coordinate, &pid, &global)) {
            return tools_internal::tool_error("unknown display or no window at that point for scroll");
        }

        int32_t dx = 0, dy = 0;
        const int32_t amount = static_cast<int32_t>(args.scroll_amount);
        if (args.scroll_direction == "up") dy = amount;
        else if (args.scroll_direction == "down") dy = -amount;
        else if (args.scroll_direction == "left") dx = amount;
        else if (args.scroll_direction == "right") dx = -amount;

        post_scroll_event(pid, global, dx, dy);
        return tools_internal::tool_ok(
            "scroll " + args.scroll_direction + " x" + std::to_string(args.scroll_amount));
    }

    ToolOutput do_type(const ParsedArgs& args) {
        pid_t pid = get_keyboard_target(args.display_id);
        if (pid <= 0 && args.display_id != 0) {
            return tools_internal::tool_error(
                "no target app on this display yet: launch_app or click a window first");
        }
        // Type in UTF-8-safe chunks to avoid splitting multibyte characters or overwhelming the queue.
        constexpr size_t kChunkSize = 32;
        for (size_t offset = 0; offset < args.text.size();) {
            size_t len = std::min(kChunkSize, args.text.size() - offset);
            while (len > 1 && offset + len < args.text.size() &&
                   (static_cast<unsigned char>(args.text[offset + len]) & 0xC0) == 0x80) {
                --len;
            }
            if (len == 0) len = 1;
            post_unicode_string(pid, std::string_view(args.text).substr(offset, len));
            offset += len;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return tools_internal::tool_ok(
            "typed " + std::to_string(args.text.size()) + " chars");
    }

    ToolOutput do_key(const ParsedArgs& args) {
        const KeyCombo combo = parse_key_combo(args.text);
        if (!combo.valid) {
            return tools_internal::tool_error("computer: " + combo.error);
        }
        pid_t pid = get_keyboard_target(args.display_id);
        if (pid <= 0 && args.display_id != 0) {
            return tools_internal::tool_error(
                "no target app on this display yet: launch_app or click a window first");
        }

        if (!combo.unicode_text.empty() && combo.modifiers == 0) {
            // Simple printable character: use unicode string directly.
            post_unicode_string(pid, combo.unicode_text);
        } else {
            // Key with modifiers: post flagsChanged for modifiers, then key down/up.
            if (combo.modifiers != 0) {
                CGEventRef flags_ev = CGEventCreateKeyboardEvent(nullptr, 0, true);
                if (flags_ev) {
                    CGEventSetFlags(flags_ev, (CGEventFlags)combo.modifiers);
                    CGEventSetType(flags_ev, kCGEventFlagsChanged);
                    if (pid > 0) CGEventPostToPid(pid, flags_ev);
                    else CGEventPost(kCGHIDEventTap, flags_ev);
                    CFRelease(flags_ev);
                }
            }
            post_key_event(pid, combo.keycode, combo.modifiers, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            post_key_event(pid, combo.keycode, combo.modifiers, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (combo.modifiers != 0) {
                CGEventRef flags_ev = CGEventCreateKeyboardEvent(nullptr, 0, false);
                if (flags_ev) {
                    CGEventSetFlags(flags_ev, 0);
                    CGEventSetType(flags_ev, kCGEventFlagsChanged);
                    if (pid > 0) CGEventPostToPid(pid, flags_ev);
                    else CGEventPost(kCGHIDEventTap, flags_ev);
                    CFRelease(flags_ev);
                }
            }
        }
        return tools_internal::tool_ok("key " + args.text);
    }

    ToolOutput do_wait(const ParsedArgs& args) {
        const auto ms = static_cast<int>(args.wait_duration * 1000.0);
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        return tools_internal::tool_ok(
            "waited " + std::to_string(args.wait_duration) + " s");
    }
};

}  // namespace

// ---------------------------------------------------------------------------
// Public platform entry points
// ---------------------------------------------------------------------------

Permissions computer_permissions() {
    Permissions p;
    p.accessibility = AXIsProcessTrusted();
    p.screen_recording = CGPreflightScreenCaptureAccess();
    return p;
}

void open_privacy_settings(std::string_view kind) {
    @autoreleasepool {
        NSString* url_str = nil;
        if (kind == "accessibility") {
            url_str = @"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility";
        } else {
            url_str = @"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture";
        }
        NSURL* url = [NSURL URLWithString:url_str];
        if (url) {
            [[NSWorkspace sharedWorkspace] openURL:url];
        }
    }
}

std::unique_ptr<ITool> make_computer_tool() {
    return std::make_unique<ComputerTool>();
}

}  // namespace greencode::computer
