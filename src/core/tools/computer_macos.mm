#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/message.h>

#include <dispatch/dispatch.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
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
    std::string owner_session;
    uint64_t created_order = 0;
};

// The observation is the coordinate contract shared by screenshots and input.
// image (0,0) maps to (origin_x,origin_y) in display-local logical points and
// image (image_width,image_height) maps to origin + region_size. For a full
// screenshot origin is zero and region_size is the logical display size; for a
// zoom it is the cropped region, so coordinates read from either image work.
struct ScreenshotObservation {
    bool valid = false;
    int image_width = 0;
    int image_height = 0;
    int display_width = 0;
    int display_height = 0;
    double origin_x = 0;
    double origin_y = 0;
    double region_width = 0;
    double region_height = 0;
};

struct DisplayRuntimeState {
    pid_t keyboard_target = 0;
    Point cursor_display_point{};
    bool has_cursor = false;
    bool mouse_down = false;
    pid_t mouse_pid = 0;
    CGPoint mouse_global = CGPointZero;
    ScreenshotObservation observation;
};

std::recursive_mutex g_computer_operation_mu;
std::mutex g_displays_mu;
std::map<uint32_t, VirtualDisplayEntry> g_displays;
std::mutex g_runtime_mu;
using RuntimeKey = std::pair<std::string, uint32_t>;
std::map<RuntimeKey, DisplayRuntimeState> g_runtime;
// Physical displays enter this set only through use_display. Virtual displays
// are authorized by their create_display registry entry instead. Both are
// namespaced by session so one agent cannot reuse another agent's observation.
std::set<RuntimeKey> g_attached_displays;

thread_local std::string t_computer_session_id = "default";

uint32_t canonical_display_id(uint32_t display_id) {
    return display_id == 0 ? static_cast<uint32_t>(CGMainDisplayID()) : display_id;
}

RuntimeKey runtime_key(uint32_t display_id) {
    return RuntimeKey{t_computer_session_id, canonical_display_id(display_id)};
}

class ComputerSessionScope {
public:
    explicit ComputerSessionScope(const std::string& session_id)
        : previous_(t_computer_session_id) {
        t_computer_session_id = session_id.empty() ? "default" : session_id;
    }
    ~ComputerSessionScope() { t_computer_session_id = std::move(previous_); }

private:
    std::string previous_;
};

template <typename Fn>
void with_runtime_state(uint32_t display_id, Fn&& fn) {
    std::lock_guard<std::mutex> lock(g_runtime_mu);
    fn(g_runtime[runtime_key(display_id)]);
}

DisplayRuntimeState runtime_state(uint32_t display_id) {
    std::lock_guard<std::mutex> lock(g_runtime_mu);
    const auto it = g_runtime.find(runtime_key(display_id));
    return it == g_runtime.end() ? DisplayRuntimeState{} : it->second;
}

bool display_attached(uint32_t display_id) {
    std::lock_guard<std::mutex> lock(g_runtime_mu);
    return g_attached_displays.count(runtime_key(display_id)) != 0;
}

bool virtual_display_available() {
    static const bool available = (NSClassFromString(@"CGVirtualDisplay") != nil);
    return available;
}

// Resolve only an explicitly supplied ID. Zero is an explicit alias for the
// main display; parse_args requires display_id for every target action, so an
// omitted ID can never silently select the user's screen.
CGDirectDisplayID resolve_display(uint32_t display_id, std::string* error,
                                  bool require_attachment = true) {
    const uint32_t key = canonical_display_id(display_id);
    {
        std::lock_guard<std::mutex> lock(g_displays_mu);
        const auto it = g_displays.find(key);
        if (it != g_displays.end()) {
            if (it->second.owner_session != t_computer_session_id) {
                if (error) *error = "display " + std::to_string(display_id) +
                                    " belongs to another agent session";
                return kCGNullDirectDisplay;
            }
            return static_cast<CGDirectDisplayID>(it->second.display_id);
        }
    }

    uint32_t count = 0;
    CGGetActiveDisplayList(0, nullptr, &count);
    std::vector<CGDirectDisplayID> displays(count);
    if (count > 0) CGGetActiveDisplayList(count, displays.data(), &count);
    for (uint32_t i = 0; i < count; ++i) {
        if (static_cast<uint32_t>(displays[i]) != key) continue;
        if (require_attachment && !display_attached(key)) {
            if (error) {
                *error = "physical display " + std::to_string(display_id) +
                         " is not attached; call use_display first";
            }
            return kCGNullDirectDisplay;
        }
        return displays[i];
    }
    if (error) {
        *error = "unknown display_id " + std::to_string(display_id) +
                 " (use create_display or list_displays first)";
    }
    return kCGNullDirectDisplay;
}

// Returns display-local logical size (points, top-left origin).
void display_logical_size(CGDirectDisplayID display, int* w, int* h) {
    if (display == kCGNullDirectDisplay) {
        *w = 0;
        *h = 0;
        return;
    }
    const CGRect bounds = CGDisplayBounds(display);
    *w = static_cast<int>(bounds.size.width);
    *h = static_cast<int>(bounds.size.height);
}

Point observation_to_display(const ScreenshotObservation& observation, Point point) {
    if (observation.image_width <= 0 || observation.image_height <= 0) return point;
    return Point{
        observation.origin_x + point.x * observation.region_width / observation.image_width,
        observation.origin_y + point.y * observation.region_height / observation.image_height,
    };
}

Point display_to_observation(const ScreenshotObservation& observation, Point point) {
    if (observation.region_width <= 0 || observation.region_height <= 0) return point;
    return Point{
        (point.x - observation.origin_x) * observation.image_width / observation.region_width,
        (point.y - observation.origin_y) * observation.image_height / observation.region_height,
    };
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
    const size_t new_w = std::max<size_t>(1, static_cast<size_t>(std::lround(w * scale)));
    const size_t new_h = std::max<size_t>(1, static_cast<size_t>(std::lround(h * scale)));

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

// Crops a CGImage to the given pixel rect, then scales it for model input.
// Small regions are enlarged at most 2x; large regions are downscaled so the
// long side never exceeds kMaxScreenshotDimension. Returns nullptr on an
// invalid crop or allocation failure rather than silently returning full screen.
CGImageRef crop_and_upscale(CGImageRef src, int x0, int y0, int x1, int y1,
                            double* out_scale) {
    const size_t w = CGImageGetWidth(src);
    const size_t h = CGImageGetHeight(src);
    const int cx0 = std::max(0, x0);
    const int cy0 = std::max(0, y0);
    const int cx1 = std::min(static_cast<int>(w), x1);
    const int cy1 = std::min(static_cast<int>(h), y1);
    if (cx1 <= cx0 || cy1 <= cy0) {
        *out_scale = 1.0;
        return nullptr;
    }
    const CGRect rect = CGRectMake(cx0, cy0, cx1 - cx0, cy1 - cy0);
    CGImageRef cropped = CGImageCreateWithImageInRect(src, rect);
    if (!cropped) {
        *out_scale = 1.0;
        return nullptr;
    }

    const size_t cw = CGImageGetWidth(cropped);
    const size_t ch = CGImageGetHeight(cropped);
    const size_t long_side = std::max(cw, ch);
    double scale = 1.0;
    if (long_side > 0) {
        const double fit = static_cast<double>(kMaxScreenshotDimension) /
                           static_cast<double>(long_side);
        scale = long_side < static_cast<size_t>(kMaxScreenshotDimension)
            ? std::min(2.0, fit) : fit;
    }
    if (scale == 1.0) {
        *out_scale = 1.0;
        return cropped;
    }

    const size_t new_w = std::max<size_t>(1, static_cast<size_t>(std::lround(cw * scale)));
    const size_t new_h = std::max<size_t>(1, static_cast<size_t>(std::lround(ch * scale)));
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(
        nullptr, new_w, new_h, 8, 0, cs,
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) | static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Big));
    CGColorSpaceRelease(cs);
    if (!ctx) {
        *out_scale = 1.0;
        return cropped;
    }
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextDrawImage(ctx, CGRectMake(0, 0, new_w, new_h), cropped);
    CGImageRef out = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    if (!out) {
        *out_scale = 1.0;
        return cropped;
    }
    *out_scale = scale;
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

struct LaunchState {
    std::mutex mu;
    pid_t pid = 0;
    std::string error;
};

bool is_virtual_display(uint32_t display_id) {
    std::lock_guard<std::mutex> lock(g_displays_mu);
    const auto it = g_displays.find(canonical_display_id(display_id));
    return it != g_displays.end() && it->second.owner_session == t_computer_session_id;
}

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

AXUIElementRef find_ax_window(CFArrayRef windows, const WindowInfo* target) {
    if (!windows || CFArrayGetCount(windows) == 0) return nullptr;
    if (!target) return (AXUIElementRef)CFArrayGetValueAtIndex(windows, 0);
    AXUIElementRef only = nullptr;
    const CFIndex count = CFArrayGetCount(windows);
    for (CFIndex i = 0; i < count; ++i) {
        AXUIElementRef candidate = (AXUIElementRef)CFArrayGetValueAtIndex(windows, i);
        if (count == 1) only = candidate;
        CFTypeRef position_value = nullptr;
        const AXError position_error = AXUIElementCopyAttributeValue(
            candidate, kAXPositionAttribute, &position_value);
        if (position_error != kAXErrorSuccess || !position_value) {
            if (position_value) CFRelease(position_value);
            continue;
        }
        CGPoint position = CGPointZero;
        const bool position_ok = AXValueGetValue((AXValueRef)position_value,
                                                 kAXValueTypeCGPoint, &position);
        CFRelease(position_value);
        if (!position_ok) continue;
        if (std::abs(position.x - target->frame.origin.x) > 3.0 ||
            std::abs(position.y - target->frame.origin.y) > 3.0) {
            continue;
        }
        CFTypeRef size_value = nullptr;
        const AXError size_error = AXUIElementCopyAttributeValue(
            candidate, kAXSizeAttribute, &size_value);
        if (size_error == kAXErrorSuccess && size_value) {
            CGSize size = CGSizeZero;
            const bool size_ok = AXValueGetValue((AXValueRef)size_value,
                                                 kAXValueTypeCGSize, &size);
            if (size_ok && (std::abs(size.width - target->frame.size.width) > 3.0 ||
                            std::abs(size.height - target->frame.size.height) > 3.0)) {
                CFRelease(size_value);
                continue;
            }
        }
        if (size_value) CFRelease(size_value);
        return candidate;
    }
    // A single AX window is unambiguous even if its frame changed between the
    // CGWindowList snapshot and this call. With multiple windows, fail closed.
    return only;
}

// Raises the matching window of the given pid via AX without activating the app.
void ax_raise_window(pid_t pid, const WindowInfo* target = nullptr) {
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (!app) return;
    CFArrayRef windows = nullptr;
    const AXError err = AXUIElementCopyAttributeValue(app, kAXWindowsAttribute,
                                                      (CFTypeRef*)&windows);
    if (err == kAXErrorSuccess && windows) {
        if (AXUIElementRef win = find_ax_window(windows, target)) {
            AXUIElementPerformAction(win, kAXRaiseAction);
        }
    }
    if (windows) CFRelease(windows);
    CFRelease(app);
}

// Moves/resizes the matching AX window to the given global frame.
bool ax_move_window(pid_t pid, CGRect global_frame, const WindowInfo* target = nullptr) {
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (!app) return false;
    bool ok = false;
    CFArrayRef windows = nullptr;
    const AXError err = AXUIElementCopyAttributeValue(app, kAXWindowsAttribute,
                                                      (CFTypeRef*)&windows);
    if (err == kAXErrorSuccess && windows) {
        AXUIElementRef win = find_ax_window(windows, target);
        if (win) {
            CGPoint pos = global_frame.origin;
            CGSize size = global_frame.size;
            AXValueRef pos_val = AXValueCreate(kAXValueTypeCGPoint, &pos);
            AXValueRef size_val = AXValueCreate(kAXValueTypeCGSize, &size);
            const AXError pos_err = pos_val
                ? AXUIElementSetAttributeValue(win, kAXPositionAttribute, pos_val)
                : kAXErrorFailure;
            const AXError size_err = size_val
                ? AXUIElementSetAttributeValue(win, kAXSizeAttribute, size_val)
                : kAXErrorFailure;
            if (pos_val) CFRelease(pos_val);
            if (size_val) CFRelease(size_val);
            ok = pos_err == kAXErrorSuccess && size_err == kAXErrorSuccess;
        }
    }
    if (windows) CFRelease(windows);
    CFRelease(app);
    return ok;
}

// ---------------------------------------------------------------------------
// Input event synthesis
// ---------------------------------------------------------------------------

void post_mouse_event(pid_t target_pid, CGEventType type, CGPoint global_point,
                      CGMouseButton button, int click_count = 1, uint64_t modifiers = 0) {
    // Never fall back to the global HID tap: a missing target must be an
    // error, not permission to move the user's real cursor or keyboard.
    if (target_pid <= 0) return;
    CGEventRef ev = CGEventCreateMouseEvent(
        nullptr, type, global_point, button);
    if (!ev) return;
    if (click_count > 1) {
        CGEventSetIntegerValueField(ev, kCGMouseEventClickState,
                                    static_cast<int64_t>(click_count));
    }
    if (modifiers != 0) CGEventSetFlags(ev, static_cast<CGEventFlags>(modifiers));
    CGEventPostToPid(target_pid, ev);
    CFRelease(ev);
}

void post_key_event(pid_t target_pid, uint16_t keycode, uint64_t modifiers,
                    bool key_down) {
    if (target_pid <= 0) return;
    CGEventRef ev = CGEventCreateKeyboardEvent(nullptr, (CGKeyCode)keycode, key_down);
    if (!ev) return;
    if (modifiers != 0) CGEventSetFlags(ev, static_cast<CGEventFlags>(modifiers));
    CGEventPostToPid(target_pid, ev);
    CFRelease(ev);
}

void post_flags_changed(pid_t target_pid, uint64_t modifiers) {
    if (target_pid <= 0) return;
    CGEventRef ev = CGEventCreateKeyboardEvent(nullptr, 0, true);
    if (!ev) return;
    CGEventSetType(ev, kCGEventFlagsChanged);
    CGEventSetFlags(ev, static_cast<CGEventFlags>(modifiers));
    CGEventPostToPid(target_pid, ev);
    CFRelease(ev);
}

void post_unicode_string(pid_t target_pid, std::string_view utf8) {
    if (target_pid <= 0) return;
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
    CGEventPostToPid(target_pid, ev);
    CFRelease(ev);

    CGEventRef ev_up = CGEventCreateKeyboardEvent(nullptr, 0, false);
    if (!ev_up) return;
    CGEventKeyboardSetUnicodeString(ev_up, len, buffer.data());
    CGEventPostToPid(target_pid, ev_up);
    CFRelease(ev_up);
}

void post_scroll_event(pid_t target_pid, CGPoint global_point, int32_t delta_x,
                       int32_t delta_y, uint64_t modifiers = 0) {
    if (target_pid <= 0) return;
    CGEventRef ev = CGEventCreateScrollWheelEvent(
        nullptr, kCGScrollEventUnitLine, 2, delta_y, delta_x);
    if (!ev) return;
    CGEventSetLocation(ev, global_point);
    if (modifiers != 0) CGEventSetFlags(ev, static_cast<CGEventFlags>(modifiers));
    CGEventPostToPid(target_pid, ev);
    CFRelease(ev);
}

// Records the pid that should receive keyboard events for a display. This is
// independent of the virtual-display registry so explicit physical displays
// have the same targeted-input behavior without using the global HID tap.
void set_keyboard_target(uint32_t display_key, pid_t pid) {
    with_runtime_state(display_key, [pid](DisplayRuntimeState& state) {
        state.keyboard_target = pid;
    });
}

pid_t get_keyboard_target(uint32_t display_key) {
    return runtime_state(display_key).keyboard_target;
}

// ---------------------------------------------------------------------------
// Tool implementation
// ---------------------------------------------------------------------------

class ComputerTool final : public ITool {
public:
    ToolDef definition() const override {
        return make_tool_definition();
    }

    bool is_mutating() const noexcept override { return true; }

    bool is_mutating_call(const Json& input) const override {
        const Action action = action_from_string(input.get_str("action"));
        // Unknown/malformed actions fail closed and still require approval.
        return action == Action::Unknown || action_is_mutating(action);
    }

    std::string permission_key(const Json& input) const override {
        const Action action = action_from_string(input.get_str("action"));
        return std::string("computer:") + action_to_string(action);
    }

    std::string validation_error(const Json& input) const override {
        return parse_args(input).error;
    }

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
        } else if (action == "use_display") {
            summary += " display " + std::to_string(input["display_id"].as_uint());
        } else if (action == "type" || action == "hold_key") {
            // Typed text can contain passwords or other secrets; do not echo
            // it into permission cards or logs.
            summary += " [text omitted]";
        } else if (action == "key") {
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
        std::lock_guard<std::recursive_mutex> operation_lock(g_computer_operation_mu);
        ComputerSessionScope session_scope(ctx.session_id);
        const ParsedArgs args = parse_args(input);
        if (!args.error.empty()) {
            return tools_internal::tool_error(args.error);
        }
        if (tools_internal::cancelled(ctx)) return cancelled_output();

        // Reject unknown or unattached displays before any TCC prompt. In
        // particular, a refused physical-display call must not cause an OS
        // permission dialog or a screen capture as a side effect.
        if (action_requires_display(args.action) && args.action != Action::UseDisplay &&
            args.action != Action::EndDisplay) {
            std::string display_error;
            if (resolve_display(args.display_id, &display_error) == kCGNullDirectDisplay) {
                return tools_internal::tool_error(display_error);
            }
        }

        const bool capture_after = should_capture_after(args);
        // Check permissions for actions that need them, including the
        // observe-after-act screenshot requested by the caller.
        const Permissions perms = computer_permissions();
        const bool needs_screen = requires_screen(args.action) || capture_after;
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

        ToolOutput output;
        @autoreleasepool {
            switch (args.action) {
                case Action::CreateDisplay:  output = do_create_display(args); break;
                case Action::UseDisplay:     output = do_use_display(args); break;
                case Action::EndDisplay:     output = do_end_display(args); break;
                case Action::ListDisplays:   output = do_list_displays(); break;
                case Action::LaunchApp:      output = do_launch_app(args, ctx); break;
                case Action::ListWindows:    output = do_list_windows(args); break;
                case Action::Screenshot:     output = do_screenshot(args, false); break;
                case Action::Zoom:           output = do_screenshot(args, true); break;
                case Action::CursorPosition: output = do_cursor_position(args); break;
                case Action::LeftClick:      output = do_click(args, kCGMouseButtonLeft, 1, false); break;
                case Action::RightClick:     output = do_click(args, kCGMouseButtonRight, 1, false); break;
                case Action::DoubleClick:    output = do_click(args, kCGMouseButtonLeft, 2, false); break;
                case Action::TripleClick:    output = do_click(args, kCGMouseButtonLeft, 3, false); break;
                case Action::MiddleClick:    output = do_click(args, kCGMouseButtonCenter, 1, false); break;
                case Action::MouseMove:      output = do_mouse_move(args); break;
                case Action::LeftClickDrag:  output = do_drag(args); break;
                case Action::LeftMouseDown:  output = do_mouse_button(args, true); break;
                case Action::LeftMouseUp:    output = do_mouse_button(args, false); break;
                case Action::Scroll:         output = do_scroll(args); break;
                case Action::Type:           output = do_type(args, ctx); break;
                case Action::Key:            output = do_key(args, ctx); break;
                case Action::HoldKey:        output = do_hold_key(args, ctx); break;
                case Action::Wait:           output = do_wait(args, ctx); break;
                default:                     output = tools_internal::tool_error("computer: unhandled action"); break;
            }

            if (!output.is_error && capture_after && !tools_internal::cancelled(ctx)) {
                ToolOutput shot = do_screenshot(args, false);
                if (shot.is_error) {
                    output.content += "\nscreenshot after action failed: " + shot.content;
                    output.is_error = true;
                } else {
                    output.content += "\n" + shot.content;
                    for (auto& image : shot.images) output.images.push_back(std::move(image));
                }
            }
        }
        if (tools_internal::cancelled(ctx) && !output.is_error) return cancelled_output();
        return output;
    }

private:
    static bool should_capture_after(const ParsedArgs& args) {
        if (!args.screenshot || !args.has_display_id) return false;
        switch (args.action) {
            case Action::LaunchApp:
            case Action::LeftClick:
            case Action::RightClick:
            case Action::DoubleClick:
            case Action::TripleClick:
            case Action::MiddleClick:
            case Action::MouseMove:
            case Action::LeftClickDrag:
            case Action::LeftMouseDown:
            case Action::LeftMouseUp:
            case Action::Scroll:
            case Action::Type:
            case Action::Key:
            case Action::HoldKey:
                return true;
            default:
                return false;
        }
    }

    static bool requires_screen(Action a) {
        return a == Action::Screenshot || a == Action::Zoom ||
               a == Action::ListWindows || a == Action::LaunchApp;
    }
    static bool requires_input(Action a) {
        switch (a) {
            case Action::LeftClick: case Action::RightClick:
            case Action::DoubleClick: case Action::TripleClick:
            case Action::MiddleClick: case Action::MouseMove:
            case Action::LeftClickDrag: case Action::LeftMouseDown:
            case Action::LeftMouseUp: case Action::Scroll:
            case Action::Type: case Action::Key: case Action::HoldKey:
            case Action::LaunchApp:
                return true;
            default:
                return false;
        }
    }

    // -- Action implementations --------------------------------------------

    ToolOutput do_create_display(const ParsedArgs& args) {
        {
            std::lock_guard<std::mutex> lock(g_displays_mu);
            const VirtualDisplayEntry* latest = nullptr;
            uint32_t latest_id = 0;
            size_t session_count = 0;
            for (const auto& [id, entry] : g_displays) {
                if (entry.owner_session != t_computer_session_id) continue;
                ++session_count;
                if (!latest || entry.created_order > latest->created_order) {
                    latest = &entry;
                    latest_id = id;
                }
            }
            if (!args.new_display && latest) {
                if (args.has_custom_size &&
                    (latest->width != args.width || latest->height != args.height)) {
                    return tools_internal::tool_error(
                        "existing virtual display is " + std::to_string(latest->width) + "x" +
                        std::to_string(latest->height) + "; pass new:true to create " +
                        std::to_string(args.width) + "x" + std::to_string(args.height));
                }
                Json result = Json::object();
                result["display_id"] = static_cast<int64_t>(latest_id);
                result["width"] = latest->width;
                result["height"] = latest->height;
                result["virtual"] = true;
                result["attached"] = true;
                result["reused"] = true;
                return tools_internal::tool_ok("using existing virtual display " +
                                               std::to_string(latest_id) + "\n" + result.dump());
            }
            if (args.new_display && session_count >= 4) {
                return tools_internal::tool_error(
                    "at most 4 virtual displays may be created per agent session");
            }
        }
        if (!virtual_display_available()) {
            return tools_internal::tool_error(
                "CGVirtualDisplay is not available on this system. Virtual displays "
                "require macOS with the private CoreGraphics virtual display API; "
                "no physical display was selected or changed.");
        }

        @autoreleasepool {
            @try {
                static std::atomic<uint32_t> next_serial{1};
                CGVirtualDisplayDescriptor* desc = [[CGVirtualDisplayDescriptor alloc] init];
                desc.name = [NSString stringWithFormat:@"GreenCode-%dx%d",
                             (int)args.width, (int)args.height];
                desc.maxPixelsWide = static_cast<size_t>(args.width);
                desc.maxPixelsHigh = static_cast<size_t>(args.height);
                desc.sizeInMillimeters = CGSizeMake(344, 215);
                desc.productID = 0x47434f44;  // 'GCOD'
                desc.vendorID = 0x47434f44;
                desc.serialNum = next_serial.fetch_add(1, std::memory_order_relaxed);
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
                if (g_displays.find(display_id) != g_displays.end()) {
                    return tools_internal::tool_error(
                        "virtual display id collision: " + std::to_string(display_id));
                }
                VirtualDisplayEntry entry;
                entry.display = display;  // retained by the registry
                entry.display_id = display_id;
                entry.width = static_cast<int>(args.width);
                entry.height = static_cast<int>(args.height);
                entry.name = desc.name ? desc.name.UTF8String : "GreenCode virtual display";
                entry.owner_session = t_computer_session_id;
                static std::atomic<uint64_t> next_order{1};
                entry.created_order = next_order.fetch_add(1, std::memory_order_relaxed);
                g_displays[display_id] = std::move(entry);

                Json result = Json::object();
                result["display_id"] = static_cast<int64_t>(display_id);
                result["width"] = args.width;
                result["height"] = args.height;
                result["virtual"] = true;
                result["attached"] = true;
                result["reused"] = false;
                return tools_internal::tool_ok(
                    "created virtual display " + std::to_string(display_id) + " " +
                    std::to_string(args.width) + "x" + std::to_string(args.height) +
                    "\n" + result.dump());
            } @catch (NSException* exception) {
                return tools_internal::tool_error(
                    "CGVirtualDisplay failed: " +
                    std::string(exception.reason ? exception.reason.UTF8String : "unknown exception") +
                    ". The private virtual display API may be unavailable or changed "
                    "on this macOS version. No physical display was selected or changed.");
            }
        }
    }

    ToolOutput do_use_display(const ParsedArgs& args) {
        if (!args.has_display_id) {
            return tools_internal::tool_error(
                "computer: use_display requires the display_id returned by list_displays");
        }
        std::string resolve_err;
        const CGDirectDisplayID display = resolve_display(args.display_id, &resolve_err, false);
        if (display == kCGNullDirectDisplay) return tools_internal::tool_error(resolve_err);
        const uint32_t key = canonical_display_id(args.display_id);
        const bool virtual_display = is_virtual_display(key);
        if (!virtual_display) {
            std::lock_guard<std::mutex> lock(g_runtime_mu);
            g_attached_displays.insert(runtime_key(key));
        }
        int w = 0, h = 0;
        display_logical_size(display, &w, &h);
        Json result = Json::object();
        result["display_id"] = static_cast<int64_t>(key);
        result["width"] = w;
        result["height"] = h;
        result["virtual"] = virtual_display;
        result["main"] = key == static_cast<uint32_t>(CGMainDisplayID());
        result["attached"] = true;
        return tools_internal::tool_ok(result.dump());
    }

    ToolOutput do_end_display(const ParsedArgs& args) {
        const uint32_t key = canonical_display_id(args.display_id);
        const RuntimeKey session_key = runtime_key(key);
        bool ended_virtual = false;
        {
            std::lock_guard<std::mutex> lock(g_displays_mu);
            const auto it = g_displays.find(key);
            if (it != g_displays.end()) {
                if (it->second.owner_session != t_computer_session_id) {
                    return tools_internal::tool_error(
                        "display " + std::to_string(args.display_id) +
                        " belongs to another agent session");
                }
                ended_virtual = true;
            }
        }
        if (!ended_virtual && !display_attached(key)) {
            return tools_internal::tool_error(
                "display " + std::to_string(args.display_id) +
                " is not attached; no display was changed");
        }

        // Do not leave an application in a dragged state when its owner ends
        // or detaches a display. This is best-effort cleanup, not real-HID input.
        const DisplayRuntimeState state = runtime_state(key);
        if (state.mouse_down && state.mouse_pid > 0) {
            post_mouse_event(state.mouse_pid, kCGEventLeftMouseUp,
                             state.mouse_global, kCGMouseButtonLeft);
        }
        if (ended_virtual) {
            std::lock_guard<std::mutex> lock(g_displays_mu);
            const auto it = g_displays.find(key);
            if (it != g_displays.end()) {
                // Releasing the CGVirtualDisplay removes the display. Under ARC
                // we nil the strong reference before erasing the registry entry.
                it->second.display = nil;
                g_displays.erase(it);
            }
        }
        {
            std::lock_guard<std::mutex> lock(g_runtime_mu);
            g_attached_displays.erase(session_key);
            g_runtime.erase(session_key);
        }
        return tools_internal::tool_ok(std::string(ended_virtual ? "ended display " : "detached display ") +
                                       std::to_string(args.display_id));
    }

    ToolOutput do_list_displays() {
        struct Summary {
            int width = 0;
            int height = 0;
            std::string name;
            std::string owner_session;
        };
        std::map<uint32_t, Summary> virtual_displays;
        {
            std::lock_guard<std::mutex> lock(g_displays_mu);
            for (const auto& [id, entry] : g_displays) {
                virtual_displays[id] = Summary{
                    entry.width, entry.height, entry.name, entry.owner_session};
            }
        }
        std::set<uint32_t> attached_displays;
        {
            std::lock_guard<std::mutex> lock(g_runtime_mu);
            for (const auto& key : g_attached_displays) {
                if (key.first == t_computer_session_id) attached_displays.insert(key.second);
            }
        }

        Json arr = Json::array();
        std::set<uint32_t> seen;
        uint32_t count = 0;
        CGGetActiveDisplayList(0, nullptr, &count);
        std::vector<CGDirectDisplayID> displays(count);
        if (count > 0) CGGetActiveDisplayList(count, displays.data(), &count);
        const uint32_t main_id = static_cast<uint32_t>(CGMainDisplayID());
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t id = static_cast<uint32_t>(displays[i]);
            seen.insert(id);
            int w = 0, h = 0;
            display_logical_size(displays[i], &w, &h);
            const auto virtual_it = virtual_displays.find(id);
            const bool is_virtual = virtual_it != virtual_displays.end();
            const bool owned = !is_virtual || virtual_it->second.owner_session == t_computer_session_id;
            Json d = Json::object();
            d["display_id"] = static_cast<int64_t>(id);
            d["width"] = is_virtual ? virtual_it->second.width : w;
            d["height"] = is_virtual ? virtual_it->second.height : h;
            d["virtual"] = is_virtual;
            d["attached"] = (is_virtual && owned) || attached_displays.count(id) != 0;
            d["main"] = id == main_id;
            d["name"] = is_virtual
                ? virtual_it->second.name
                : (id == main_id ? std::string("main") : "display " + std::to_string(id));
            arr.push_back(std::move(d));
        }
        // Include registered virtual displays even if CoreGraphics has not
        // published them in the active list yet. Other sessions' displays are
        // visible as unattached and are rejected by resolve_display.
        for (const auto& [id, summary] : virtual_displays) {
            if (seen.count(id) != 0) continue;
            const bool owned = summary.owner_session == t_computer_session_id;
            Json d = Json::object();
            d["display_id"] = static_cast<int64_t>(id);
            d["width"] = summary.width;
            d["height"] = summary.height;
            d["virtual"] = true;
            d["attached"] = owned;
            d["main"] = false;
            d["name"] = summary.name;
            arr.push_back(std::move(d));
        }
        return tools_internal::tool_ok(arr.dump());
    }

    ToolOutput do_launch_app(const ParsedArgs& args, ToolContext& ctx) {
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

            std::set<uint32_t> existing_window_ids;
            CFArrayRef existing_windows = CGWindowListCopyWindowInfo(
                kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
                kCGNullWindowID);
            if (existing_windows) {
                const CFIndex count = CFArrayGetCount(existing_windows);
                for (CFIndex i = 0; i < count; ++i) {
                    NSDictionary* window = (NSDictionary*)CFArrayGetValueAtIndex(existing_windows, i);
                    existing_window_ids.insert([window[(__bridge id)kCGWindowNumber] unsignedIntValue]);
                }
                CFRelease(existing_windows);
            }

            NSWorkspaceOpenConfiguration* config =
                [[NSWorkspaceOpenConfiguration alloc] init];
            config.activates = false;
            if (!args.argument_list.empty()) {
                NSMutableArray<NSString*>* arguments = [NSMutableArray array];
                for (const auto& argument : args.argument_list) {
                    NSString* value = [NSString stringWithUTF8String:argument.c_str()];
                    if (value) [arguments addObject:value];
                }
                config.arguments = arguments;
            }
            auto launch_state = std::make_shared<LaunchState>();
            auto completion = ^(NSRunningApplication* app, NSError* error) {
                std::lock_guard<std::mutex> lock(launch_state->mu);
                if (app) launch_state->pid = app.processIdentifier;
                if (error) {
                    launch_state->error = error.localizedDescription.UTF8String
                        ? error.localizedDescription.UTF8String : "unknown launch error";
                }
            };
            if (!args.open_target.empty()) {
                NSString* target = [NSString stringWithUTF8String:args.open_target.c_str()];
                NSURL* target_url = nil;
                if ([target hasPrefix:@"http://"] || [target hasPrefix:@"https://"] ||
                    [target hasPrefix:@"file://"]) {
                    target_url = [NSURL URLWithString:target];
                } else {
                    target_url = [NSURL fileURLWithPath:target];
                }
                if (!target_url) {
                    return tools_internal::tool_error("invalid open target: " + args.open_target);
                }
                [[NSWorkspace sharedWorkspace] openURLs:@[target_url]
                                      withApplicationAtURL:app_url
                                             configuration:config
                                         completionHandler:completion];
            } else {
                [[NSWorkspace sharedWorkspace] openApplicationAtURL:app_url
                                                      configuration:config
                                                  completionHandler:completion];
            }

            // Wait for a new window belonging to the launched application.
            // Existing window IDs are excluded so an already-running app's
            // arbitrary window is never moved onto another display.
            pid_t pid = 0;
            WindowInfo win;
            bool found = false;
            NSString* app_name = [[app_url lastPathComponent] stringByDeletingPathExtension];
            for (int attempt = 0; attempt < 100 && !found; ++attempt) {
                if (tools_internal::cancelled(ctx)) return cancelled_output();
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                if (tools_internal::cancelled(ctx)) return cancelled_output();
                std::string launch_error;
                {
                    std::lock_guard<std::mutex> lock(launch_state->mu);
                    if (launch_state->pid > 0) pid = launch_state->pid;
                    launch_error = launch_state->error;
                }
                if (!launch_error.empty()) {
                    return tools_internal::tool_error("launch failed: " + launch_error);
                }

                CFArrayRef window_list = CGWindowListCopyWindowInfo(
                    kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
                    kCGNullWindowID);
                if (!window_list) continue;
                const CFIndex count = CFArrayGetCount(window_list);
                for (CFIndex i = 0; i < count && !found; ++i) {
                    NSDictionary* value = (NSDictionary*)CFArrayGetValueAtIndex(window_list, i);
                    if ([value[(__bridge id)kCGWindowLayer] intValue] != 0) continue;
                    const uint32_t window_id = [value[(__bridge id)kCGWindowNumber] unsignedIntValue];
                    if (existing_window_ids.count(window_id) != 0) continue;
                    const pid_t owner_pid = [value[(__bridge id)kCGWindowOwnerPID] intValue];
                    const char* owner = [value[(__bridge id)kCGWindowOwnerName] UTF8String];
                    const bool pid_match = pid > 0 && owner_pid == pid;
                    const bool name_match = pid == 0 && owner && app_name &&
                                            strcmp(owner, app_name.UTF8String) == 0;
                    if (!pid_match && !name_match) continue;
                    pid = owner_pid;
                    win.window_id = window_id;
                    win.pid = owner_pid;
                    win.owner_name = owner ? owner : "";
                    win.title = [value[(__bridge id)kCGWindowName] UTF8String] ?: "";
                    win.layer = 0;
                    CFDictionaryRef frame = (__bridge CFDictionaryRef)value[(__bridge id)kCGWindowBounds];
                    if (frame) CGRectMakeWithDictionaryRepresentation(frame, &win.frame);
                    found = true;
                }
                CFRelease(window_list);
            }

            if (!found || pid == 0) {
                return tools_internal::tool_ok(
                    "launched " + args.app + " but no new window appeared within 10 s; " +
                    "existing windows were left unchanged");
            }

            CGRect target_frame = win.frame;
            if (is_virtual_display(args.display_id)) {
                // Only virtual displays may have a window moved onto them.
                target_frame.origin.x = bounds.origin.x + 40;
                target_frame.origin.y = bounds.origin.y + 40;
                if (target_frame.size.width > bounds.size.width) {
                    target_frame.size.width = std::max(1.0, bounds.size.width - 80);
                }
                if (target_frame.size.height > bounds.size.height) {
                    target_frame.size.height = std::max(1.0, bounds.size.height - 80);
                }
                if (!ax_move_window(pid, target_frame, &win)) {
                    return tools_internal::tool_error(
                        "launched " + args.app + " but could not move its new window to the virtual display");
                }
                ax_raise_window(pid, &win);
            }
            set_keyboard_target(args.display_id, pid);
            // Report the frame CoreGraphics actually observes after the AX
            // move, not merely the requested frame.
            for (const auto& candidate : list_windows_on_display(display)) {
                if (candidate.window_id == win.window_id) {
                    win.frame = candidate.frame;
                    target_frame = candidate.frame;
                    break;
                }
            }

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

    static Json observation_json(const ScreenshotObservation& observation,
                                 uint32_t display_id, bool is_zoom) {
        Json result = Json::object();
        result["display_id"] = static_cast<int64_t>(canonical_display_id(display_id));
        result["coordinate_space"] = "screenshot_pixels";
        result["image_width"] = observation.image_width;
        result["image_height"] = observation.image_height;
        result["display_width"] = observation.display_width;
        result["display_height"] = observation.display_height;
        result["origin_x"] = observation.origin_x;
        result["origin_y"] = observation.origin_y;
        result["region_width"] = observation.region_width;
        result["region_height"] = observation.region_height;
        result["scale_x"] = observation.region_width > 0
            ? observation.image_width / observation.region_width : 0.0;
        result["scale_y"] = observation.region_height > 0
            ? observation.image_height / observation.region_height : 0.0;
        result["zoom"] = is_zoom;
        return result;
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
        const ScreenshotObservation previous = runtime_state(args.display_id).observation;
        ScreenshotObservation next;
        next.display_width = disp_w;
        next.display_height = disp_h;

        CGImageRef processed = nullptr;
        double scale = 1.0;
        if (is_zoom) {
            if (!previous.valid) {
                CGImageRelease(raw);
                return tools_internal::tool_error(
                    "zoom requires a screenshot first; use the region from that image");
            }
            if (previous.display_width != disp_w || previous.display_height != disp_h) {
                CGImageRelease(raw);
                return tools_internal::tool_error(
                    "display geometry changed; take a fresh screenshot before zooming");
            }
            const Point image0{static_cast<double>(args.region[0]), static_cast<double>(args.region[1])};
            const Point image1{static_cast<double>(args.region[2]), static_cast<double>(args.region[3])};
            if (image0.x < 0 || image0.y < 0 || image1.x > previous.image_width ||
                image1.y > previous.image_height || image1.x <= image0.x || image1.y <= image0.y) {
                CGImageRelease(raw);
                return tools_internal::tool_error("zoom region is outside the latest screenshot");
            }

            // Convert from the current image (which may itself be a zoom) to
            // display-local points, then to the new raw capture's pixels.
            const Point display0 = observation_to_display(previous, image0);
            const Point display1 = observation_to_display(previous, image1);
            const size_t raw_w = CGImageGetWidth(raw);
            const size_t raw_h = CGImageGetHeight(raw);
            const double px_per_pt_x = static_cast<double>(raw_w) / std::max(1, disp_w);
            const double px_per_pt_y = static_cast<double>(raw_h) / std::max(1, disp_h);
            const int px0 = static_cast<int>(std::floor(display0.x * px_per_pt_x));
            const int py0 = static_cast<int>(std::floor(display0.y * px_per_pt_y));
            const int px1 = static_cast<int>(std::ceil(display1.x * px_per_pt_x));
            const int py1 = static_cast<int>(std::ceil(display1.y * px_per_pt_y));
            processed = crop_and_upscale(raw, px0, py0, px1, py1, &scale);
            next.origin_x = display0.x;
            next.origin_y = display0.y;
            next.region_width = display1.x - display0.x;
            next.region_height = display1.y - display0.y;
        } else {
            processed = downscale_image(raw, kMaxScreenshotDimension, &scale);
            next.region_width = disp_w;
            next.region_height = disp_h;
        }
        CGImageRelease(raw);
        if (!processed || next.region_width <= 0 || next.region_height <= 0) {
            if (processed) CGImageRelease(processed);
            return tools_internal::tool_error("image processing failed");
        }

        next.image_width = static_cast<int>(CGImageGetWidth(processed));
        next.image_height = static_cast<int>(CGImageGetHeight(processed));
        next.valid = true;
        const std::string b64 = encode_jpeg_base64(processed, 0.7);
        CGImageRelease(processed);
        if (b64.empty()) {
            return tools_internal::tool_error("JPEG encoding failed");
        }

        with_runtime_state(args.display_id, [&next](DisplayRuntimeState& state) {
            state.observation = next;
        });
        ToolOutput output;
        output.content = observation_json(next, args.display_id, is_zoom).dump();
        output.images.push_back(ToolImage{"image/jpeg", b64});
        return output;
    }

    // Maps a point in the latest image to a global display point without
    // changing keyboard or cursor state. This is also used for drag endpoints.
    bool map_input_point(const ParsedArgs& args, Point image_point,
                         CGDirectDisplayID* out_display, Point* out_display_point,
                         CGPoint* out_global, std::string* error) {
        std::string resolve_err;
        const CGDirectDisplayID display = resolve_display(args.display_id, &resolve_err);
        if (display == kCGNullDirectDisplay) {
            if (error) *error = resolve_err;
            return false;
        }
        const ScreenshotObservation observation = runtime_state(args.display_id).observation;
        if (!observation.valid) {
            if (error) *error = "no current screenshot for this display; call screenshot first";
            return false;
        }
        if (image_point.x < 0 || image_point.y < 0 ||
            image_point.x >= observation.image_width || image_point.y >= observation.image_height) {
            if (error) *error = "coordinate is outside the latest screenshot";
            return false;
        }

        int disp_w = 0, disp_h = 0;
        display_logical_size(display, &disp_w, &disp_h);
        if (observation.display_width != disp_w || observation.display_height != disp_h) {
            if (error) *error = "display geometry changed; take a fresh screenshot first";
            return false;
        }
        const Point display_point = observation_to_display(observation, image_point);
        if (display_point.x < 0 || display_point.y < 0 ||
            display_point.x >= disp_w || display_point.y >= disp_h) {
            if (error) *error = "coordinate is outside the display bounds";
            return false;
        }
        const CGRect bounds = CGDisplayBounds(display);
        *out_display = display;
        *out_display_point = display_point;
        *out_global = CGPointMake(bounds.origin.x + display_point.x,
                                  bounds.origin.y + display_point.y);
        return true;
    }

    bool action_image_point(const ParsedArgs& args, Point* out_point, std::string* error) {
        if (args.has_coordinate) {
            *out_point = args.coordinate;
            return true;
        }
        const DisplayRuntimeState state = runtime_state(args.display_id);
        if (!state.has_cursor || !state.observation.valid) {
            if (error) *error = "coordinate is required until a cursor position is established";
            return false;
        }
        *out_point = display_to_observation(state.observation, state.cursor_display_point);
        return true;
    }

    // Resolves the target pid and global point for an input action.
    bool resolve_input_target(const ParsedArgs& args, Point local_pt,
                              pid_t* out_pid, CGPoint* out_global,
                              std::string* error = nullptr) {
        CGDirectDisplayID display = kCGNullDirectDisplay;
        Point display_point{};
        if (!map_input_point(args, local_pt, &display, &display_point, out_global, error)) {
            return false;
        }

        // Find the window under the point to determine the target pid. If the
        // point is between windows, only an already established target may be
        // used; there is deliberately no global-HID fallback.
        WindowInfo win;
        if (find_window_at_point(display, *out_global, &win)) {
            *out_pid = win.pid;
            ax_raise_window(win.pid, &win);
            set_keyboard_target(args.display_id, win.pid);
        } else {
            *out_pid = get_keyboard_target(args.display_id);
        }
        if (*out_pid <= 0) {
            if (error) *error = "no target application at that point; click a window first";
            return false;
        }
        with_runtime_state(args.display_id, [&](DisplayRuntimeState& state) {
            state.cursor_display_point = display_point;
            state.has_cursor = true;
        });
        return true;
    }

    ToolOutput do_click(const ParsedArgs& args, CGMouseButton button,
                        int click_count, bool is_drag) {
        (void)is_drag;
        Point point{};
        std::string error;
        if (!action_image_point(args, &point, &error)) {
            return tools_internal::tool_error(error);
        }
        pid_t pid = 0;
        CGPoint global = CGPointZero;
        if (!resolve_input_target(args, point, &pid, &global, &error)) {
            return tools_internal::tool_error(error);
        }

        post_mouse_event(pid, kCGEventMouseMoved, global, button, 1, args.modifiers);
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
            post_mouse_event(pid, down_type, global, button, i + 1, args.modifiers);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            post_mouse_event(pid, up_type, global, button, i + 1, args.modifiers);
            if (i + 1 < click_count) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
        with_runtime_state(args.display_id, [&](DisplayRuntimeState& state) {
            state.mouse_down = false;
            state.mouse_pid = pid;
            state.mouse_global = global;
        });

        return tools_internal::tool_ok(
            std::string(action_to_string(args.action)) + " at (" +
            std::to_string(static_cast<int>(point.x)) + "," +
            std::to_string(static_cast<int>(point.y)) + ")");
    }

    ToolOutput do_mouse_move(const ParsedArgs& args) {
        Point point{};
        std::string error;
        if (!action_image_point(args, &point, &error)) {
            return tools_internal::tool_error(error);
        }
        pid_t pid = 0;
        CGPoint global = CGPointZero;
        if (!resolve_input_target(args, point, &pid, &global, &error)) {
            return tools_internal::tool_error(error);
        }
        const DisplayRuntimeState before = runtime_state(args.display_id);
        if (before.mouse_down && before.mouse_pid > 0) pid = before.mouse_pid;
        const CGEventType type = before.mouse_down ? kCGEventLeftMouseDragged : kCGEventMouseMoved;
        post_mouse_event(pid, type, global, kCGMouseButtonLeft, 1, args.modifiers);
        with_runtime_state(args.display_id, [&](DisplayRuntimeState& state) {
            state.mouse_global = global;
            if (before.mouse_down) state.mouse_pid = pid;
        });
        return tools_internal::tool_ok(
            "mouse_move to (" + std::to_string(static_cast<int>(point.x)) +
            "," + std::to_string(static_cast<int>(point.y)) + ")");
    }

    ToolOutput do_drag(const ParsedArgs& args) {
        pid_t pid = 0;
        CGPoint global_start = CGPointZero;
        std::string error;
        if (!resolve_input_target(args, args.start_coordinate, &pid, &global_start, &error)) {
            return tools_internal::tool_error(error);
        }
        CGDirectDisplayID end_display = kCGNullDirectDisplay;
        Point end_display_point{};
        CGPoint global_end = CGPointZero;
        if (!map_input_point(args, args.coordinate, &end_display, &end_display_point,
                             &global_end, &error)) {
            return tools_internal::tool_error(error);
        }

        post_mouse_event(pid, kCGEventMouseMoved, global_start, kCGMouseButtonLeft, 1, args.modifiers);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        post_mouse_event(pid, kCGEventLeftMouseDown, global_start, kCGMouseButtonLeft, 1, args.modifiers);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        constexpr int kSteps = 8;
        for (int i = 1; i <= kSteps; ++i) {
            const double t = static_cast<double>(i) / kSteps;
            const CGPoint pt = CGPointMake(
                global_start.x + (global_end.x - global_start.x) * t,
                global_start.y + (global_end.y - global_start.y) * t);
            post_mouse_event(pid, kCGEventLeftMouseDragged, pt, kCGMouseButtonLeft, 1, args.modifiers);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        post_mouse_event(pid, kCGEventLeftMouseUp, global_end, kCGMouseButtonLeft, 1, args.modifiers);
        with_runtime_state(args.display_id, [&](DisplayRuntimeState& state) {
            state.cursor_display_point = end_display_point;
            state.has_cursor = true;
            state.mouse_down = false;
            state.mouse_pid = pid;
            state.mouse_global = global_end;
        });
        return tools_internal::tool_ok("left_click_drag done");
    }

    ToolOutput do_scroll(const ParsedArgs& args) {
        Point point{};
        std::string error;
        if (!action_image_point(args, &point, &error)) {
            return tools_internal::tool_error(error);
        }
        pid_t pid = 0;
        CGPoint global = CGPointZero;
        if (!resolve_input_target(args, point, &pid, &global, &error)) {
            return tools_internal::tool_error(error);
        }

        int32_t dx = 0, dy = 0;
        const int32_t amount = static_cast<int32_t>(args.scroll_amount);
        if (args.scroll_direction == "up") dy = amount;
        else if (args.scroll_direction == "down") dy = -amount;
        else if (args.scroll_direction == "left") dx = amount;
        else if (args.scroll_direction == "right") dx = -amount;

        post_scroll_event(pid, global, dx, dy, args.modifiers);
        return tools_internal::tool_ok(
            "scroll " + args.scroll_direction + " x" + std::to_string(args.scroll_amount));
    }

    ToolOutput do_mouse_button(const ParsedArgs& args, bool down) {
        const DisplayRuntimeState before = runtime_state(args.display_id);
        Point point{};
        std::string error;
        if (!action_image_point(args, &point, &error)) {
            return tools_internal::tool_error(error);
        }
        pid_t pid = 0;
        CGPoint global = CGPointZero;
        if (!resolve_input_target(args, point, &pid, &global, &error)) {
            return tools_internal::tool_error(error);
        }
        if (!down && before.mouse_down && before.mouse_pid > 0) {
            pid = before.mouse_pid;
            if (!args.has_coordinate) global = before.mouse_global;
        }

        post_mouse_event(pid, kCGEventMouseMoved, global, kCGMouseButtonLeft, 1, args.modifiers);
        post_mouse_event(pid, down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp,
                         global, kCGMouseButtonLeft, 1, args.modifiers);
        const Point display_point = observation_to_display(
            runtime_state(args.display_id).observation, point);
        with_runtime_state(args.display_id, [&](DisplayRuntimeState& state) {
            state.cursor_display_point = display_point;
            state.has_cursor = true;
            state.mouse_down = down;
            state.mouse_pid = pid;
            state.mouse_global = global;
        });
        return tools_internal::tool_ok(std::string(down ? "left_mouse_down" : "left_mouse_up") +
                                       " at (" + std::to_string(static_cast<int>(point.x)) +
                                       "," + std::to_string(static_cast<int>(point.y)) + ")");
    }

    ToolOutput do_cursor_position(const ParsedArgs& args) {
        std::string resolve_err;
        const CGDirectDisplayID display = resolve_display(args.display_id, &resolve_err);
        if (display == kCGNullDirectDisplay) return tools_internal::tool_error(resolve_err);
        DisplayRuntimeState state = runtime_state(args.display_id);
        Point display_point = state.cursor_display_point;
        // Report only the cursor established by this computer tool. Never read
        // the user's real HID pointer, including on an attached main display.
        if (!state.has_cursor || !state.observation.valid) {
            return tools_internal::tool_error(
                "cursor position is unavailable until a screenshot and pointer action establish it");
        }
        const Point image_point = display_to_observation(state.observation, display_point);
        Json result = Json::object();
        result["display_id"] = static_cast<int64_t>(canonical_display_id(args.display_id));
        result["coordinate"] = Json::array();
        result["coordinate"].push_back(image_point.x);
        result["coordinate"].push_back(image_point.y);
        result["display_coordinate"] = Json::array();
        result["display_coordinate"].push_back(display_point.x);
        result["display_coordinate"].push_back(display_point.y);
        return tools_internal::tool_ok(result.dump());
    }

    static bool sleep_cancellable(ToolContext& ctx, double seconds) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(static_cast<int>(seconds * 1000.0));
        while (std::chrono::steady_clock::now() < deadline) {
            if (tools_internal::cancelled(ctx)) return true;
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            std::this_thread::sleep_for(std::min(remaining, std::chrono::milliseconds(25)));
        }
        return tools_internal::cancelled(ctx);
    }

    static ToolOutput cancelled_output() {
        return tools_internal::tool_error("computer: cancelled");
    }

    ToolOutput do_type(const ParsedArgs& args, ToolContext& ctx) {
        const pid_t pid = get_keyboard_target(args.display_id);
        if (pid <= 0) {
            return tools_internal::tool_error(
                "no target app on this display yet: launch_app or click a window first");
        }
        // Type in UTF-8-safe chunks to avoid splitting multibyte characters or overwhelming the queue.
        constexpr size_t kChunkSize = 32;
        for (size_t offset = 0; offset < args.text.size();) {
            if (tools_internal::cancelled(ctx)) return cancelled_output();
            size_t len = std::min(kChunkSize, args.text.size() - offset);
            while (len > 1 && offset + len < args.text.size() &&
                   (static_cast<unsigned char>(args.text[offset + len]) & 0xC0) == 0x80) {
                --len;
            }
            if (len == 0) len = 1;
            post_unicode_string(pid, std::string_view(args.text).substr(offset, len));
            offset += len;
            if (sleep_cancellable(ctx, 0.01)) return cancelled_output();
        }
        return tools_internal::tool_ok(
            "typed " + std::to_string(args.text.size()) + " bytes");
    }

    ToolOutput do_key(const ParsedArgs& args, ToolContext& ctx) {
        const KeyCombo combo = parse_key_combo(args.text);
        if (!combo.valid) {
            return tools_internal::tool_error("computer: " + combo.error);
        }
        const pid_t pid = get_keyboard_target(args.display_id);
        if (pid <= 0) {
            return tools_internal::tool_error(
                "no target app on this display yet: launch_app or click a window first");
        }
        if (tools_internal::cancelled(ctx)) return cancelled_output();

        if (combo.printable && combo.modifiers == 0) {
            // Only a single printable character uses the Unicode path. Named
            // keys such as Return and Escape must retain their key semantics.
            post_unicode_string(pid, combo.unicode_text);
        } else {
            if (combo.modifiers != 0) post_flags_changed(pid, combo.modifiers);
            post_key_event(pid, combo.keycode, combo.modifiers, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            // Always release the key, including when cancellation arrived
            // while the short key press was in progress.
            post_key_event(pid, combo.keycode, combo.modifiers, false);
            if (combo.modifiers != 0) post_flags_changed(pid, 0);
        }
        if (tools_internal::cancelled(ctx)) return cancelled_output();
        return tools_internal::tool_ok("key " + args.text);
    }

    ToolOutput do_hold_key(const ParsedArgs& args, ToolContext& ctx) {
        const KeyCombo combo = parse_key_combo(args.text, true);
        if (!combo.valid) return tools_internal::tool_error("computer: " + combo.error);
        const pid_t pid = get_keyboard_target(args.display_id);
        if (pid <= 0) {
            return tools_internal::tool_error(
                "no target app on this display yet: launch_app or click a window first");
        }
        if (tools_internal::cancelled(ctx)) return cancelled_output();
        if (combo.modifiers != 0) post_flags_changed(pid, combo.modifiers);
        if (!combo.modifier_only) {
            post_key_event(pid, combo.keycode, combo.modifiers, true);
        }
        const bool cancelled = sleep_cancellable(ctx, args.hold_duration);
        // Release on every exit path, especially cancellation.
        if (!combo.modifier_only) {
            post_key_event(pid, combo.keycode, combo.modifiers, false);
        }
        if (combo.modifiers != 0) post_flags_changed(pid, 0);
        if (cancelled) return cancelled_output();
        return tools_internal::tool_ok("held " + args.text + " for " +
                                       std::to_string(args.hold_duration) + " s");
    }

    ToolOutput do_wait(const ParsedArgs& args, ToolContext& ctx) {
        if (sleep_cancellable(ctx, args.wait_duration)) return cancelled_output();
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
