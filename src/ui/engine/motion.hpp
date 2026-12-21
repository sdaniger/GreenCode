#pragma once

// Small shared presentation helpers: smooth caret breathing, replayable
// overlay entrance transitions, and a scoped fade+slide layer. All of these
// degrade to no-ops on headless/test renderers (IRenderer defaults).

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "greencode/ui/engine.hpp"

namespace greencode::ui {

// Smooth caret blink: alpha breathes between a dim floor and full strength on
// a ~1.06s cycle instead of hard-cutting on/off. Also asks the platform to
// keep ticking frames while a caret is on screen so the pulse stays smooth.
inline float caret_blink_alpha(float time_seconds, float period = 1.06f) {
    if (period <= 0.f) return 1.f;
    float phase = std::fmod(time_seconds, period);
    if (phase < 0.f) phase += period;
    const float c = std::cos((phase / period) * 6.28318530718f);
    const float wave = 0.5f + 0.5f * std::tanh(3.2f * c);
    return 0.12f + 0.88f * wave;
}

inline float caret_blink(IRenderer& r, float time_seconds, float period = 1.06f) {
    r.request_animation_tick();
    return caret_blink_alpha(time_seconds, period);
}

// Replayable entrance transition: sync(open) every frame; each false->true
// edge bumps the epoch so animate_value_from() restarts from its initial
// value (fresh key) and the entrance plays again on every open.
struct AppearTransition {
    bool was_open = false;
    uint64_t epoch = 0;

    void sync(bool open) {
        if (open && !was_open) ++epoch;
        was_open = open;
    }
    bool open() const noexcept { return was_open; }
    uint64_t key(uint64_t space) const noexcept {
        return space ^ (epoch * 0x9e3779b97f4a7c15ull);
    }
};

// 0..1 entrance progress for `space`; first frame after opening returns 0.
inline float appear_progress(IRenderer& r, const AppearTransition& a, uint64_t space,
                             float speed = 24.f) {
    return r.animate_value_from(a.key(space), 1.f, 0.f, speed);
}

// Scoped layer that fades its contents in by `progress` (0..1) and settles
// from a small (dx, dy) offset to rest. Works across early returns.
struct FadeSlide {
    IRenderer& r;

    FadeSlide(IRenderer& renderer, float progress, float dx = 0.f, float dy = 0.f)
        : r(renderer) {
        const float t = std::clamp(progress, 0.f, 1.f);
        r.push_alpha(t);
        r.push_translate({dx * (1.f - t), dy * (1.f - t)});
    }
    ~FadeSlide() {
        r.pop_translate();
        r.pop_alpha();
    }
    FadeSlide(const FadeSlide&) = delete;
    FadeSlide& operator=(const FadeSlide&) = delete;
};

}  // namespace greencode::ui
