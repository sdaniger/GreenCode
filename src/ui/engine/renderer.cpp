#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <utility>

namespace greencode::ui {
namespace {

char ascii_lower(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

bool equals_ignore_case(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
    }
    return true;
}

bool is_any(std::string_view value, std::initializer_list<std::string_view> choices) {
    for (std::string_view choice : choices) {
        if (equals_ignore_case(value, choice)) return true;
    }
    return false;
}

class BadgePen {
public:
    BadgePen(IRenderer& renderer, Rect bounds)
        : renderer_(renderer),
          side_(std::min(bounds.w, bounds.h)),
          origin_x_(bounds.x + (bounds.w - side_) * 0.5f),
          origin_y_(bounds.y + (bounds.h - side_) * 0.5f) {}

    bool empty() const noexcept { return side_ <= 0.f; }

    Point p(float x, float y) const noexcept {
        return {origin_x_ + x * side_, origin_y_ + y * side_};
    }

    void line(
        float x1,
        float y1,
        float x2,
        float y2,
        float width,
        Color color) {
        renderer_.push_line(p(x1, y1), p(x2, y2), width * side_, color);
    }

    void polyline(
        std::initializer_list<std::pair<float, float>> points,
        float width,
        Color color) {
        if (points.size() < 2) return;
        auto it = points.begin();
        Point previous = p(it->first, it->second);
        ++it;
        for (; it != points.end(); ++it) {
            const Point next = p(it->first, it->second);
            renderer_.push_line(previous, next, width * side_, color);
            previous = next;
        }
    }

    void quad(
        float x,
        float y,
        float w,
        float h,
        Color color,
        float radius = 0.f) {
        const Point top_left = p(x, y);
        renderer_.push_quad(
            {top_left.x, top_left.y, w * side_, h * side_},
            color,
            radius * side_);
    }

    void circle(float cx, float cy, float radius, Color color) {
        quad(cx - radius, cy - radius, 2.f * radius, 2.f * radius, color, radius);
    }

    void circle_outline(
        float cx,
        float cy,
        float radius,
        float width,
        Color color) {
        const Point center = p(cx, cy);
        const float r = radius * side_;
        renderer_.push_ring(
            {center.x - r, center.y - r, 2.f * r, 2.f * r},
            width * side_,
            color,
            Color{},
            0.f);
    }

private:
    IRenderer& renderer_;
    float side_;
    float origin_x_;
    float origin_y_;
};

}  // namespace

ArenaRenderer::ArenaRenderer(Size viewport, float scale_factor, ThemeVariant variant)
    : theme_(Theme::for_variant(variant)), viewport_(viewport) {
    set_scale_factor(scale_factor);
    arena_.reset_for_frame(viewport_);
}

void ArenaRenderer::begin_frame(Size viewport) {
    viewport_ = viewport;
    atlas_.set_raster_scale(scale_factor_);
    arena_.reset_for_frame(viewport_);
    batches_.clear();
}

void ArenaRenderer::record_batch(bool is_glyph, uint32_t start, uint32_t count) noexcept {
    if (count == 0) return;
    if (!batches_.empty()) {
        DrawBatch& last = batches_.back();
        if (last.is_glyph == is_glyph && last.start + last.count == start) {
            last.count += count;
            return;
        }
    }
    batches_.push_back({is_glyph, start, count});
}

void ArenaRenderer::set_scale_factor(float scale) noexcept {
    if (!std::isfinite(scale) || scale <= 0.f) scale = 1.f;
    scale_factor_ = std::clamp(scale, 0.25f, 4.f);
    atlas_.set_raster_scale(scale_factor_);
}

void ArenaRenderer::set_animation_time(float seconds) noexcept {
    animation_time_ = seconds;
}

void ArenaRenderer::set_theme(ThemeVariant variant) {
    theme_ = Theme::for_variant(variant);
}

void ArenaRenderer::release_unused_memory() {
    arena_.shrink_to_fit_idle();
    atlas_.release_unused_memory();
}

void ArenaRenderer::push_clip(Rect r) {
    arena_.push_clip(r);
}

void ArenaRenderer::pop_clip() {
    arena_.pop_clip();
}

Rect ArenaRenderer::current_clip() const noexcept {
    return arena_.current_clip();
}

void ArenaRenderer::push_quad(
    Rect bounds,
    Color fill,
    float radius,
    float border_width,
    Color border,
    float shadow_blur) {
    push_quad_radii(bounds, fill, Radii::all(radius), border_width, border, shadow_blur);
}

void ArenaRenderer::push_quad_radii(
    Rect bounds,
    Color fill,
    Radii radii,
    float border_width,
    Color border,
    float shadow_blur) {
    if (bounds.empty()) return;
    QuadCmd command{};
    command.x = bounds.x;
    command.y = bounds.y;
    command.w = bounds.w;
    command.h = bounds.h;
    command.clip_x = current_clip().x;
    command.clip_y = current_clip().y;
    command.clip_w = current_clip().w;
    command.clip_h = current_clip().h;
    command.fill = fill;
    command.border = border;
    command.radii = radii;
    command.border_width = std::max(0.f, border_width);
    command.shadow_blur = std::max(0.f, shadow_blur);
    command.ring_progress = 0.f;
    command.kind = QUAD_KIND_ROUNDED_RECT;
    const uint32_t start = static_cast<uint32_t>(arena_.quads.size());
    arena_.quads.push_back(command);
    record_batch(false, start, 1);
}

void ArenaRenderer::push_ring(
    Rect bounds,
    float stroke_width,
    Color track_color,
    Color arc_color,
    float progress_01) {
    if (bounds.empty() || stroke_width <= 0.f) return;
    QuadCmd command{};
    command.x = bounds.x;
    command.y = bounds.y;
    command.w = bounds.w;
    command.h = bounds.h;
    command.clip_x = current_clip().x;
    command.clip_y = current_clip().y;
    command.clip_w = current_clip().w;
    command.clip_h = current_clip().h;
    command.fill = track_color;
    command.border = arc_color;
    command.border_width = stroke_width;
    command.ring_progress = std::clamp(progress_01, 0.f, 1.f);
    command.kind = QUAD_KIND_RING;
    const uint32_t start = static_cast<uint32_t>(arena_.quads.size());
    arena_.quads.push_back(command);
    record_batch(false, start, 1);
}

void ArenaRenderer::push_line(Point a, Point b, float thickness, Color color) {
    if (thickness <= 0.f) return;
    const float dx = b.x - a.x;
    const float dy = b.y - a.y;
    if (std::abs(dx) + std::abs(dy) <= 0.0001f) {
        push_quad(
            {a.x - thickness * 0.5f, a.y - thickness * 0.5f, thickness, thickness},
            color,
            thickness * 0.5f);
        return;
    }

    if (std::abs(dx) <= 0.0001f || std::abs(dy) <= 0.0001f) {
        Rect bounds;
        if (std::abs(dx) <= 0.0001f) {
            bounds = {
                a.x - thickness * 0.5f,
                std::min(a.y, b.y),
                thickness,
                std::abs(dy),
            };
        } else {
            bounds = {
                std::min(a.x, b.x),
                a.y - thickness * 0.5f,
                std::abs(dx),
                thickness,
            };
        }
        push_quad(bounds, color);
        return;
    }

    QuadCmd command{};
    command.x = a.x;
    command.y = a.y;
    command.w = b.x;
    command.h = b.y;
    command.clip_x = current_clip().x;
    command.clip_y = current_clip().y;
    command.clip_w = current_clip().w;
    command.clip_h = current_clip().h;
    command.fill = color;
    command.border_width = thickness;
    command.kind = QUAD_KIND_SEGMENT;
    const uint32_t start = static_cast<uint32_t>(arena_.quads.size());
    arena_.quads.push_back(command);
    record_batch(false, start, 1);
}

void ArenaRenderer::push_text(
    std::string_view utf8,
    Point pos,
    float size_px,
    Color color,
    FontStyle style) {
    const uint32_t start = static_cast<uint32_t>(arena_.glyphs.size());
    atlas_.shape_and_emit(utf8, pos, size_px, color, style, current_clip(), arena_.glyphs);
    const uint32_t count = static_cast<uint32_t>(arena_.glyphs.size()) - start;
    record_batch(true, start, count);
}

void ArenaRenderer::push_clipped_text(
    std::string_view utf8,
    Rect box,
    float size_px,
    Color color,
    FontStyle style,
    bool center_v) {
    if (box.empty() || utf8.empty()) return;
    push_clip(box);
    const float height = line_height(size_px, style);
    const float y = center_v ? box.y + (box.h - height) * 0.5f : box.y;
    push_text(utf8, {box.x, y}, size_px, color, style);
    pop_clip();
}

Size ArenaRenderer::measure_text(std::string_view utf8, float size_px, FontStyle style) {
    return atlas_.measure_text(utf8, size_px, style);
}

float ArenaRenderer::line_height(float size_px, FontStyle style) {
    return atlas_.line_height(size_px, style);
}

size_t ArenaRenderer::char_offset_at_x(
    std::string_view utf8,
    float size_px,
    FontStyle style,
    float x) {
    return atlas_.char_offset_at_x(utf8, size_px, style, x);
}

std::vector<ByteSpan> ArenaRenderer::wrap_text(
    std::string_view utf8,
    float max_width,
    float size_px,
    FontStyle style) {
    return atlas_.wrap_text(utf8, max_width, size_px, style);
}

void ArenaRenderer::draw_icon(IconId id, Rect bounds, Color color, float phase) {
    detail::draw_icon(*this, id, bounds, color, phase);
}

void ArenaRenderer::draw_provider_badge(
    std::string_view provider_id,
    Rect bounds,
    Color fallback_accent) {
    (void)fallback_accent;
    BadgePen pen(*this, bounds);
    if (pen.empty()) return;

    constexpr float kPi = 3.14159265358979323846f;
    if (is_any(provider_id, {"anthropic", "claude"})) {
        const Color claude = Color::hex(0xd97757);
        for (int i = 0; i < 12; ++i) {
            const float angle = -kPi * 0.5f + static_cast<float>(i) * kPi / 6.f;
            const float c = std::cos(angle);
            const float s = std::sin(angle);
            const bool long_ray = i % 2 == 0;
            const float middle = long_ray ? 0.27f : 0.24f;
            const float outer = long_ray ? 0.43f : 0.35f;
            const Color ray_color = long_ray ? claude : claude.with_alpha(0.88f);
            pen.line(
                0.50f + c * 0.10f,
                0.50f + s * 0.10f,
                0.50f + c * middle,
                0.50f + s * middle,
                long_ray ? 0.085f : 0.070f,
                ray_color);
            pen.line(
                0.50f + c * middle,
                0.50f + s * middle,
                0.50f + c * outer,
                0.50f + s * outer,
                long_ray ? 0.045f : 0.035f,
                ray_color);
        }
        pen.circle(0.50f, 0.50f, 0.045f, claude);
        return;
    }

    if (is_any(provider_id, {"mistral", "vibe"})) {
        const Color yellow = Color::hex(0xf5b44a);
        const Color orange = Color::hex(0xf2612d);
        const Color red = Color::hex(0xe02e2a);
        constexpr float cell = 0.112f;
        constexpr float gap = 0.018f;
        constexpr float start = 0.148f;
        const int top_rows[5] = {0, 1, 2, 1, 0};
        for (int column = 0; column < 5; ++column) {
            const float x = start + static_cast<float>(column) * (cell + gap);
            for (int row = top_rows[column]; row < 5; ++row) {
                const float y = start + static_cast<float>(row) * (cell + gap);
                const Color color = row <= 1 ? yellow : (row == 2 ? orange : red);
                pen.quad(x, y, cell, cell, color, 0.008f);
            }
        }
        return;
    }

    if (is_any(provider_id, {"antigravity"})) {
        // Antigravity smooth arch logo (blue -> warm apex -> blue)
        const Color blue = Color::hex(0x4285f4);
        const Color cyan = Color::hex(0x38bdf8);
        const Color warm = Color::hex(0xf59e0b);
        pen.line(0.18f, 0.84f, 0.45f, 0.22f, 0.13f, blue);
        pen.line(0.45f, 0.22f, 0.55f, 0.22f, 0.13f, warm);
        pen.line(0.55f, 0.22f, 0.82f, 0.84f, 0.13f, cyan);
        return;
    }

    if (is_any(provider_id, {"google", "gemini"})) {
        // Gemini 4-point star sparkle
        const Color blue = Color::hex(0x4285f4);
        const Color violet = Color::hex(0x8b5cf6);
        pen.line(0.50f, 0.10f, 0.50f, 0.90f, 0.10f, blue);
        pen.line(0.10f, 0.50f, 0.90f, 0.50f, 0.10f, violet);
        pen.circle(0.50f, 0.50f, 0.16f, blue);
        return;
    }

    if (is_any(provider_id, {"cursor"})) {
        const Color fg = Color::hex(0xd4d4d8);
        pen.quad(0.18f, 0.14f, 0.64f, 0.72f, fg, 0.06f);
        pen.quad(0.36f, 0.30f, 0.28f, 0.40f, Color::hex(0x18181b), 0.03f);
        return;
    }

    if (is_any(provider_id, {"opencode"})) {
        const Color fg = Color::hex(0xe4e4e7);
        pen.quad(0.18f, 0.18f, 0.22f, 0.64f, fg, 0.02f);
        pen.quad(0.40f, 0.18f, 0.24f, 0.22f, fg, 0.02f);
        pen.quad(0.40f, 0.42f, 0.20f, 0.18f, fg, 0.02f);
        pen.quad(0.62f, 0.56f, 0.20f, 0.26f, fg, 0.02f);
        return;
    }

    if (is_any(provider_id, {"pi"})) {
        const Color purple = Color::hex(0xa855f7);
        pen.line(0.20f, 0.24f, 0.80f, 0.24f, 0.11f, purple);
        pen.line(0.36f, 0.24f, 0.36f, 0.82f, 0.11f, purple);
        pen.line(0.64f, 0.24f, 0.64f, 0.82f, 0.11f, purple);
        return;
    }

    if (is_any(provider_id, {"omp", "hermes"})) {
        const Color teal = is_any(provider_id, {"omp"}) ? Color::hex(0x2dd4bf) : Color::hex(0xf97316);
        pen.circle_outline(0.50f, 0.50f, 0.34f, 0.09f, teal);
        pen.circle(0.50f, 0.50f, 0.11f, teal);
        return;
    }

    if (is_any(provider_id, {"openai", "codex", "gpt"})) {
        const Color emerald = Color::hex(0x10a37f);
        float xs[6];
        float ys[6];
        for (int i = 0; i < 6; ++i) {
            const float angle = -kPi * 0.5f + static_cast<float>(i) * kPi / 3.f;
            xs[i] = 0.50f + std::cos(angle) * 0.35f;
            ys[i] = 0.50f + std::sin(angle) * 0.35f;
        }
        for (int i = 0; i < 6; ++i) {
            const int next = (i + 1) % 6;
            pen.line(xs[i], ys[i], xs[next], ys[next], 0.065f, emerald);
        }
        for (int i = 0; i < 3; ++i) {
            pen.line(
                xs[i], ys[i], xs[i + 3], ys[i + 3],
                0.032f, emerald.with_alpha(0.82f));
        }
        pen.circle_outline(0.50f, 0.50f, 0.065f, 0.030f, emerald);
        return;
    }

    const Color emerald = Color::hex(0x00a240);
    pen.polyline(
        {{0.50f, 0.12f}, {0.86f, 0.50f}, {0.50f, 0.88f}, {0.14f, 0.50f}, {0.50f, 0.12f}},
        0.055f,
        emerald);
    pen.line(0.50f, 0.27f, 0.50f, 0.73f, 0.035f, emerald.with_alpha(0.85f));
    pen.line(0.27f, 0.50f, 0.73f, 0.50f, 0.035f, emerald.with_alpha(0.85f));
    pen.circle(0.50f, 0.50f, 0.035f, emerald);
}

}  // namespace greencode::ui
