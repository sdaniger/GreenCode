#include "internal.hpp"

#include <algorithm>

namespace greencode::ui {

void FrameArena::reset_for_frame(Size viewport) {
    // clear() retains all three command allocations for the next frame.
    quads.clear();
    glyphs.clear();
    sprites.clear();
    clip_stack.clear();

    if (quads.capacity() == 0) quads.reserve(1024);
    if (glyphs.capacity() == 0) glyphs.reserve(4096);
    if (sprites.capacity() == 0) sprites.reserve(64);
    if (clip_stack.capacity() == 0) clip_stack.reserve(16);

    clip_stack.push_back({
        0.f,
        0.f,
        std::max(0.f, viewport.w),
        std::max(0.f, viewport.h),
    });
}

void FrameArena::shrink_to_fit_idle() {
    // Idle-only pressure relief. Per-frame resets never shrink capacity.
    if (quads.capacity() > 8192) quads.shrink_to_fit();
    if (glyphs.capacity() > 32768) glyphs.shrink_to_fit();
    if (sprites.capacity() > 4096) sprites.shrink_to_fit();
    if (clip_stack.capacity() > 64) clip_stack.shrink_to_fit();
}

Rect FrameArena::current_clip() const noexcept {
    return clip_stack.empty() ? Rect{} : clip_stack.back();
}

void FrameArena::push_clip(Rect r) {
    if (clip_stack.empty()) {
        clip_stack.push_back(r);
        return;
    }
    clip_stack.push_back(current_clip().intersect(r));
}

void FrameArena::pop_clip() {
    // The viewport clip installed by reset_for_frame is permanent for a frame.
    if (clip_stack.size() > 1) clip_stack.pop_back();
}

}  // namespace greencode::ui
