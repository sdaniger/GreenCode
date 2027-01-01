#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <utility>

namespace greencode::ui::detail {
namespace {

class IconPen {
public:
    IconPen(IRenderer& renderer, Rect bounds, Color color)
        : renderer_(renderer),
          color_(color),
          side_(std::min(bounds.w, bounds.h)),
          origin_x_(bounds.x + (bounds.w - side_) * 0.5f),
          origin_y_(bounds.y + (bounds.h - side_) * 0.5f),
          stroke_(std::max(0.75f, 1.35f * (bounds.w / 16.f))) {}

    bool empty() const noexcept { return side_ <= 1.f; }
    float stroke() const noexcept { return stroke_; }

    Point p(float x, float y) const noexcept {
        return {origin_x_ + x * side_, origin_y_ + y * side_};
    }

    Rect rect(float x, float y, float w, float h) const noexcept {
        const Point top_left = p(x, y);
        return {top_left.x, top_left.y, w * side_, h * side_};
    }

    void line(float x1, float y1, float x2, float y2, float width = 1.f) {
        renderer_.push_line(p(x1, y1), p(x2, y2), stroke_ * width, color_);
    }

    void polyline(std::initializer_list<std::pair<float, float>> points, float width = 1.f) {
        if (points.size() < 2) return;
        auto it = points.begin();
        Point previous = p(it->first, it->second);
        ++it;
        for (; it != points.end(); ++it) {
            const Point next = p(it->first, it->second);
            renderer_.push_line(previous, next, stroke_ * width, color_);
            previous = next;
        }
    }

    void fill_rect(float x, float y, float w, float h, float radius = 0.f) {
        renderer_.push_quad(rect(x, y, w, h), color_, radius * side_);
    }

    void outline_rect(float x, float y, float w, float h, float radius = 0.f, float width = 1.f) {
        renderer_.push_quad(
            rect(x, y, w, h),
            Color{},
            radius * side_,
            stroke_ * width,
            color_);
    }

    void circle(float cx, float cy, float radius) {
        const Point center = p(cx, cy);
        const float r = radius * side_;
        renderer_.push_quad({center.x - r, center.y - r, 2.f * r, 2.f * r}, color_, r);
    }

    void circle_outline(float cx, float cy, float radius, float width = 1.f) {
        const Point center = p(cx, cy);
        const float r = radius * side_;
        renderer_.push_ring(
            {center.x - r, center.y - r, 2.f * r, 2.f * r},
            stroke_ * width,
            color_,
            Color{},
            0.f);
    }

    void arc(
        float cx,
        float cy,
        float radius,
        float progress,
        float width = 1.f,
        float track_alpha = 0.18f) {
        const Point center = p(cx, cy);
        const float r = radius * side_;
        renderer_.push_ring(
            {center.x - r, center.y - r, 2.f * r, 2.f * r},
            stroke_ * width,
            color_.with_alpha(color_.a * track_alpha),
            color_,
            progress);
    }

private:
    IRenderer& renderer_;
    Color color_;
    float side_;
    float origin_x_;
    float origin_y_;
    float stroke_;
};

void draw_chevron(IconPen& pen, float direction, float y = 0.5f, float size = 0.22f) {
    pen.polyline({
        {0.5f - direction * size, y - size},
        {0.5f + direction * size, y},
        {0.5f - direction * size, y + size},
    });
}

}  // namespace

void draw_icon(IRenderer& renderer, IconId id, Rect bounds, Color color, float phase) {
    IconPen pen(renderer, bounds, color);
    if (pen.empty() || color.a <= 0.f) return;

    switch (id) {
        case IconId::Home:
            pen.polyline({{0.14f, 0.46f}, {0.50f, 0.15f}, {0.86f, 0.46f}});
            pen.polyline({{0.23f, 0.40f}, {0.23f, 0.79f}, {0.30f, 0.86f}, {0.70f, 0.86f}, {0.77f, 0.79f}, {0.77f, 0.40f}});
            pen.polyline({{0.43f, 0.86f}, {0.43f, 0.63f}, {0.57f, 0.63f}, {0.57f, 0.86f}}, 0.80f);
            break;
        case IconId::Inbox:
            pen.outline_rect(0.16f, 0.16f, 0.68f, 0.68f, 0.16f, 0.90f);
            pen.polyline({{0.17f, 0.57f}, {0.35f, 0.57f}, {0.40f, 0.65f}, {0.60f, 0.65f}, {0.65f, 0.57f}, {0.83f, 0.57f}}, 0.90f);
            break;
        case IconId::Palette:
            pen.circle_outline(0.50f, 0.50f, 0.35f, 0.90f);
            pen.circle(0.33f, 0.35f, 0.035f);
            pen.circle(0.52f, 0.28f, 0.035f);
            pen.circle(0.69f, 0.40f, 0.035f);
            pen.circle_outline(0.39f, 0.66f, 0.070f, 0.75f);
            break;
        case IconId::Projects:
        case IconId::Folder:
            pen.polyline({{0.14f, 0.76f}, {0.14f, 0.25f}, {0.40f, 0.25f}, {0.48f, 0.35f}, {0.84f, 0.35f}, {0.86f, 0.76f}, {0.78f, 0.82f}, {0.22f, 0.82f}, {0.14f, 0.76f}}, 0.90f);
            pen.polyline({{0.15f, 0.46f}, {0.85f, 0.46f}}, 0.75f);
            break;
        case IconId::FolderOpen:
            pen.polyline({{0.14f, 0.30f}, {0.40f, 0.30f}, {0.47f, 0.40f}, {0.82f, 0.40f}, {0.82f, 0.52f}, {0.14f, 0.52f}, {0.14f, 0.30f}});
            pen.polyline({{0.14f, 0.52f}, {0.86f, 0.52f}, {0.74f, 0.82f}, {0.08f, 0.82f}, {0.14f, 0.52f}});
            break;
        case IconId::Tasks:
            pen.polyline({{0.15f, 0.25f}, {0.22f, 0.32f}, {0.34f, 0.18f}}, 0.80f);
            pen.polyline({{0.15f, 0.50f}, {0.22f, 0.57f}, {0.34f, 0.43f}}, 0.80f);
            pen.polyline({{0.15f, 0.75f}, {0.22f, 0.82f}, {0.34f, 0.68f}}, 0.80f);
            pen.line(0.46f, 0.25f, 0.85f, 0.25f, 0.90f);
            pen.line(0.46f, 0.50f, 0.85f, 0.50f, 0.90f);
            pen.line(0.46f, 0.75f, 0.85f, 0.75f, 0.90f);
            break;
        case IconId::Workflows:
            pen.polyline({{0.33f, 0.24f}, {0.67f, 0.24f}}, 0.85f);
            pen.polyline({{0.24f, 0.33f}, {0.24f, 0.50f}, {0.50f, 0.50f}, {0.50f, 0.69f}}, 0.85f);
            pen.polyline({{0.76f, 0.33f}, {0.76f, 0.50f}, {0.50f, 0.50f}}, 0.85f);
            pen.circle_outline(0.24f, 0.24f, 0.09f, 0.90f);
            pen.circle_outline(0.76f, 0.24f, 0.09f, 0.90f);
            pen.circle_outline(0.50f, 0.78f, 0.09f, 0.90f);
            break;
        case IconId::Clock:
            pen.circle_outline(0.50f, 0.50f, 0.36f, 0.90f);
            pen.polyline({{0.50f, 0.26f}, {0.50f, 0.50f}, {0.40f, 0.64f}}, 0.90f);
            break;
        case IconId::Grid:
            pen.outline_rect(0.15f, 0.15f, 0.29f, 0.29f, 0.07f, 0.85f);
            pen.outline_rect(0.56f, 0.15f, 0.29f, 0.29f, 0.07f, 0.85f);
            pen.outline_rect(0.15f, 0.56f, 0.29f, 0.29f, 0.07f, 0.85f);
            pen.outline_rect(0.56f, 0.56f, 0.29f, 0.29f, 0.07f, 0.85f);
            break;
        case IconId::MoreDots:
            pen.circle(0.24f, 0.50f, 0.050f);
            pen.circle(0.50f, 0.50f, 0.050f);
            pen.circle(0.76f, 0.50f, 0.050f);
            break;
        case IconId::GitBranch:
            pen.circle_outline(0.30f, 0.22f, 0.09f);
            pen.circle_outline(0.30f, 0.78f, 0.09f);
            pen.circle_outline(0.72f, 0.34f, 0.09f);
            pen.line(0.30f, 0.31f, 0.30f, 0.69f);
            pen.polyline({{0.30f, 0.52f}, {0.72f, 0.52f}, {0.72f, 0.43f}});
            break;
        case IconId::Plugins:
            pen.outline_rect(0.32f, 0.38f, 0.36f, 0.38f, 0.07f);
            pen.line(0.40f, 0.16f, 0.40f, 0.38f);
            pen.line(0.60f, 0.16f, 0.60f, 0.38f);
            pen.line(0.50f, 0.76f, 0.50f, 0.88f);
            break;
        case IconId::Settings:
            pen.circle_outline(0.50f, 0.50f, 0.25f);
            pen.circle_outline(0.50f, 0.50f, 0.08f, 0.75f);
            for (int i = 0; i < 8; ++i) {
                const float angle = static_cast<float>(i) * 0.78539816f;
                const float c = std::cos(angle);
                const float s = std::sin(angle);
                pen.line(0.50f + c * 0.31f, 0.50f + s * 0.31f,
                         0.50f + c * 0.43f, 0.50f + s * 0.43f, 1.25f);
            }
            break;
        case IconId::Search:
            pen.circle_outline(0.43f, 0.43f, 0.25f);
            pen.line(0.62f, 0.62f, 0.84f, 0.84f, 1.20f);
            break;
        case IconId::NewThread:
            pen.outline_rect(0.16f, 0.18f, 0.55f, 0.64f, 0.05f);
            pen.polyline({{0.42f, 0.72f}, {0.76f, 0.38f}, {0.86f, 0.48f}, {0.52f, 0.82f}, {0.40f, 0.84f}, {0.42f, 0.72f}}, 0.85f);
            pen.line(0.70f, 0.44f, 0.80f, 0.54f, 0.75f);
            break;
        case IconId::SidebarToggle:
            pen.outline_rect(0.14f, 0.18f, 0.72f, 0.64f, 0.08f, 0.90f);
            pen.line(0.39f, 0.19f, 0.39f, 0.81f, 0.85f);
            pen.fill_rect(0.20f, 0.26f, 0.13f, 0.48f, 0.025f);
            break;
        case IconId::SplitPane:
            pen.outline_rect(0.14f, 0.18f, 0.72f, 0.64f, 0.08f, 0.90f);
            pen.line(0.67f, 0.19f, 0.67f, 0.81f, 0.85f);
            pen.fill_rect(0.73f, 0.26f, 0.08f, 0.48f, 0.020f);
            break;
        case IconId::Layout:
            pen.outline_rect(0.16f, 0.16f, 0.68f, 0.68f, 0.12f, 0.85f);
            pen.line(0.42f, 0.17f, 0.42f, 0.83f, 0.85f);
            pen.line(0.43f, 0.5f, 0.83f, 0.5f, 0.85f);
            break;
        case IconId::CircleDashed:
            for (int i = 0; i < 8; ++i) {
                const float a0 = static_cast<float>(i) * 0.78539816f;
                const float a1 = a0 + 0.42f;
                pen.line(0.5f + std::cos(a0) * 0.34f, 0.5f + std::sin(a0) * 0.34f,
                         0.5f + std::cos(a1) * 0.34f, 0.5f + std::sin(a1) * 0.34f, 0.85f);
            }
            break;
        case IconId::TextWrap:
            pen.polyline({{0.80f, 0.22f}, {0.80f, 0.60f}, {0.22f, 0.60f}}, 0.85f);
            pen.polyline({{0.40f, 0.42f}, {0.22f, 0.60f}, {0.40f, 0.78f}}, 0.85f);
            break;
        case IconId::CircleCheck:
            pen.arc(0.50f, 0.50f, 0.38f, 1.f, 0.85f);
            pen.polyline({{0.33f, 0.51f}, {0.45f, 0.63f}, {0.67f, 0.38f}}, 0.85f);
            break;
        case IconId::Stack:
            pen.polyline({{0.50f, 0.18f}, {0.84f, 0.36f}, {0.50f, 0.54f}, {0.16f, 0.36f}, {0.50f, 0.18f}}, 0.85f);
            pen.polyline({{0.16f, 0.52f}, {0.50f, 0.70f}, {0.84f, 0.52f}}, 0.85f);
            pen.polyline({{0.16f, 0.68f}, {0.50f, 0.86f}, {0.84f, 0.68f}}, 0.85f);
            break;
        case IconId::ChevronLeft:
            draw_chevron(pen, -1.f);
            break;
        case IconId::ChevronRight:
            draw_chevron(pen, 1.f);
            break;
        case IconId::ChevronRightSm:
            draw_chevron(pen, 1.f, 0.5f, 0.15f);
            break;
        case IconId::ChevronDown:
            pen.polyline({{0.28f, 0.38f}, {0.50f, 0.62f}, {0.72f, 0.38f}});
            break;
        case IconId::Close:
            pen.line(0.25f, 0.25f, 0.75f, 0.75f);
            pen.line(0.75f, 0.25f, 0.25f, 0.75f);
            break;
        case IconId::Plus:
            pen.line(0.50f, 0.20f, 0.50f, 0.80f);
            pen.line(0.20f, 0.50f, 0.80f, 0.50f);
            break;
        case IconId::SendUp:
            pen.line(0.50f, 0.80f, 0.50f, 0.20f);
            pen.polyline({{0.28f, 0.42f}, {0.50f, 0.18f}, {0.72f, 0.42f}});
            break;
        case IconId::StopSquare:
            pen.fill_rect(0.24f, 0.24f, 0.52f, 0.52f, 0.08f);
            break;
        case IconId::Mic:
            pen.outline_rect(0.38f, 0.14f, 0.24f, 0.48f, 0.12f);
            pen.arc(0.50f, 0.48f, 0.32f, 0.50f, 0.85f);
            pen.line(0.50f, 0.80f, 0.50f, 0.90f);
            pen.line(0.36f, 0.90f, 0.64f, 0.90f);
            break;
        case IconId::Attach:
            pen.polyline({{0.62f, 0.20f}, {0.30f, 0.52f}, {0.24f, 0.46f}, {0.56f, 0.14f}, {0.76f, 0.34f}, {0.42f, 0.68f}, {0.36f, 0.62f}, {0.64f, 0.34f}}, 0.85f);
            pen.polyline({{0.30f, 0.52f}, {0.42f, 0.76f}, {0.62f, 0.86f}, {0.82f, 0.66f}}, 0.85f);
            break;
        case IconId::Image:
            pen.outline_rect(0.14f, 0.18f, 0.72f, 0.64f, 0.10f, 0.90f);
            pen.circle(0.35f, 0.39f, 0.055f);
            pen.polyline({{0.17f, 0.74f}, {0.39f, 0.53f}, {0.53f, 0.65f}, {0.65f, 0.55f}, {0.83f, 0.74f}}, 0.85f);
            break;
        case IconId::File:
            pen.polyline({{0.24f, 0.12f}, {0.62f, 0.12f}, {0.80f, 0.30f}, {0.80f, 0.88f}, {0.24f, 0.88f}, {0.24f, 0.12f}});
            pen.polyline({{0.62f, 0.12f}, {0.62f, 0.30f}, {0.80f, 0.30f}}, 0.75f);
            break;
        case IconId::Terminal:
            pen.polyline({{0.18f, 0.28f}, {0.40f, 0.50f}, {0.18f, 0.72f}});
            pen.line(0.48f, 0.72f, 0.82f, 0.72f);
            break;
        case IconId::Diff:
            pen.line(0.14f, 0.32f, 0.46f, 0.32f);
            pen.line(0.30f, 0.16f, 0.30f, 0.48f);
            pen.line(0.56f, 0.68f, 0.88f, 0.68f);
            break;
        case IconId::Eye:
            pen.polyline({{0.10f, 0.50f}, {0.28f, 0.32f}, {0.50f, 0.27f}, {0.72f, 0.32f}, {0.90f, 0.50f}, {0.72f, 0.68f}, {0.50f, 0.73f}, {0.28f, 0.68f}, {0.10f, 0.50f}}, 0.8f);
            pen.circle_outline(0.50f, 0.50f, 0.13f, 0.85f);
            pen.circle(0.50f, 0.50f, 0.045f);
            break;
        case IconId::Check:
            pen.polyline({{0.18f, 0.52f}, {0.40f, 0.74f}, {0.82f, 0.26f}}, 1.15f);
            break;
        case IconId::Spinner: {
            renderer.request_animation_tick();
            pen.arc(0.50f, 0.50f, 0.34f, 0.f, 0.95f, 0.18f);
            const float a0 = (phase - std::floor(phase)) * 6.28318530718f;
            constexpr float kArcSpan = 2.0f;  // ~115° smooth rotating arc
            constexpr int kSegments = 10;
            constexpr float kRadius = 0.34f;
            for (int i = 0; i < kSegments; ++i) {
                const float t0 = a0 + kArcSpan * (static_cast<float>(i) / static_cast<float>(kSegments));
                const float t1 = a0 + kArcSpan * (static_cast<float>(i + 1) / static_cast<float>(kSegments));
                pen.line(0.50f + std::sin(t0) * kRadius, 0.50f - std::cos(t0) * kRadius,
                         0.50f + std::sin(t1) * kRadius, 0.50f - std::cos(t1) * kRadius, 1.08f);
            }
            break;
        }
        case IconId::Sun:
            pen.circle_outline(0.50f, 0.50f, 0.20f);
            for (int i = 0; i < 8; ++i) {
                const float angle = static_cast<float>(i) * 0.78539816f;
                const float c = std::cos(angle);
                const float s = std::sin(angle);
                pen.line(0.50f + c * 0.30f, 0.50f + s * 0.30f,
                         0.50f + c * 0.43f, 0.50f + s * 0.43f, 0.9f);
            }
            break;
        case IconId::Moon:
            pen.arc(0.46f, 0.50f, 0.34f, 0.76f, 1.10f);
            pen.polyline({{0.60f, 0.20f}, {0.72f, 0.34f}, {0.62f, 0.52f}, {0.46f, 0.68f}, {0.30f, 0.78f}}, 0.85f);
            break;
        case IconId::Help:
            pen.arc(0.50f, 0.35f, 0.22f, 0.58f, 0.95f);
            pen.polyline({{0.70f, 0.40f}, {0.62f, 0.52f}, {0.50f, 0.58f}, {0.50f, 0.68f}}, 0.95f);
            pen.circle(0.50f, 0.83f, 0.045f);
            break;
        case IconId::Account:
            pen.circle_outline(0.50f, 0.34f, 0.16f);
            pen.arc(0.50f, 0.72f, 0.30f, 0.50f, 1.0f);
            pen.line(0.20f, 0.72f, 0.20f, 0.84f);
            pen.line(0.80f, 0.72f, 0.80f, 0.84f);
            break;
        case IconId::Shield:
            pen.polyline({{0.50f, 0.12f}, {0.82f, 0.24f}, {0.76f, 0.62f}, {0.50f, 0.88f}, {0.24f, 0.62f}, {0.18f, 0.24f}, {0.50f, 0.12f}});
            pen.polyline({{0.32f, 0.50f}, {0.45f, 0.63f}, {0.69f, 0.36f}}, 0.85f);
            break;
        case IconId::Sparkles:
            pen.polyline({{0.46f, 0.12f}, {0.54f, 0.38f}, {0.80f, 0.46f}, {0.54f, 0.54f}, {0.46f, 0.80f}, {0.38f, 0.54f}, {0.12f, 0.46f}, {0.38f, 0.38f}, {0.46f, 0.12f}}, 0.8f);
            pen.polyline({{0.76f, 0.68f}, {0.80f, 0.80f}, {0.92f, 0.84f}, {0.80f, 0.88f}, {0.76f, 1.00f}, {0.72f, 0.88f}, {0.60f, 0.84f}, {0.72f, 0.80f}, {0.76f, 0.68f}}, 0.65f);
            break;
        case IconId::Copy:
            pen.outline_rect(0.28f, 0.14f, 0.54f, 0.60f, 0.06f, 0.85f);
            pen.outline_rect(0.16f, 0.28f, 0.54f, 0.60f, 0.06f, 0.85f);
            break;
        case IconId::ArrowDown:
            pen.line(0.50f, 0.16f, 0.50f, 0.80f);
            pen.polyline({{0.28f, 0.58f}, {0.50f, 0.82f}, {0.72f, 0.58f}});
            break;
        case IconId::Commit:
            pen.line(0.12f, 0.50f, 0.36f, 0.50f);
            pen.line(0.64f, 0.50f, 0.88f, 0.50f);
            pen.circle_outline(0.50f, 0.50f, 0.14f);
            pen.circle(0.50f, 0.50f, 0.045f);
            break;
        case IconId::Refresh:
            pen.arc(0.50f, 0.50f, 0.33f, 0.80f, 0.95f, 0.0f);
            pen.polyline({{0.17f, 0.23f}, {0.16f, 0.47f}, {0.39f, 0.43f}}, 0.90f);
            break;
        case IconId::ExternalOpen:
            pen.polyline({{0.56f, 0.16f}, {0.84f, 0.16f}, {0.84f, 0.44f}}, 0.9f);
            pen.line(0.82f, 0.18f, 0.48f, 0.52f, 0.9f);
            pen.polyline({{0.70f, 0.58f}, {0.70f, 0.84f}, {0.16f, 0.84f}, {0.16f, 0.30f}, {0.42f, 0.30f}}, 0.9f);
            break;
        case IconId::Command:
            pen.circle_outline(0.28f, 0.28f, 0.13f, 0.8f);
            pen.circle_outline(0.72f, 0.28f, 0.13f, 0.8f);
            pen.circle_outline(0.28f, 0.72f, 0.13f, 0.8f);
            pen.circle_outline(0.72f, 0.72f, 0.13f, 0.8f);
            pen.line(0.28f, 0.41f, 0.28f, 0.59f, 0.8f);
            pen.line(0.72f, 0.41f, 0.72f, 0.59f, 0.8f);
            pen.line(0.41f, 0.28f, 0.59f, 0.28f, 0.8f);
            pen.line(0.41f, 0.72f, 0.59f, 0.72f, 0.8f);
            pen.line(0.41f, 0.41f, 0.59f, 0.59f, 0.8f);
            pen.line(0.59f, 0.41f, 0.41f, 0.59f, 0.8f);
            break;
        case IconId::ArrowLeft:
            pen.line(0.20f, 0.50f, 0.80f, 0.50f, 0.95f);
            pen.polyline({{0.38f, 0.32f}, {0.20f, 0.50f}, {0.38f, 0.68f}}, 0.95f);
            break;
        case IconId::ArrowRight:
            pen.line(0.20f, 0.50f, 0.80f, 0.50f, 0.95f);
            pen.polyline({{0.62f, 0.32f}, {0.80f, 0.50f}, {0.62f, 0.68f}}, 0.95f);
            break;
        case IconId::ChevronUp:
            pen.polyline({{0.28f, 0.62f}, {0.50f, 0.38f}, {0.72f, 0.62f}}, 0.95f);
            break;
        case IconId::Globe:
            pen.circle_outline(0.50f, 0.50f, 0.36f, 0.90f);
            pen.line(0.14f, 0.50f, 0.86f, 0.50f, 0.80f);
            pen.polyline({{0.50f, 0.14f}, {0.40f, 0.23f}, {0.35f, 0.36f}, {0.35f, 0.64f}, {0.40f, 0.77f}, {0.50f, 0.86f}, {0.60f, 0.77f}, {0.65f, 0.64f}, {0.65f, 0.36f}, {0.60f, 0.23f}, {0.50f, 0.14f}}, 0.75f);
            break;
        case IconId::CodeReview:
            pen.circle_outline(0.26f, 0.26f, 0.09f, 0.90f);
            pen.circle_outline(0.74f, 0.74f, 0.09f, 0.90f);
            pen.polyline({{0.35f, 0.26f}, {0.54f, 0.26f}, {0.65f, 0.34f}, {0.74f, 0.45f}, {0.74f, 0.65f}}, 0.85f);
            pen.polyline({{0.26f, 0.35f}, {0.26f, 0.53f}, {0.34f, 0.63f}, {0.50f, 0.65f}, {0.74f, 0.65f}}, 0.85f);
            break;
        case IconId::HelpCircle:
            pen.circle_outline(0.50f, 0.50f, 0.36f, 0.90f);
            pen.polyline({{0.35f, 0.38f}, {0.37f, 0.31f}, {0.44f, 0.26f}, {0.55f, 0.25f}, {0.64f, 0.30f}, {0.67f, 0.38f}, {0.63f, 0.46f}, {0.54f, 0.53f}, {0.50f, 0.60f}, {0.50f, 0.65f}}, 0.80f);
            pen.circle(0.50f, 0.77f, 0.035f);
            break;
        case IconId::UserCircle:
            pen.circle_outline(0.50f, 0.50f, 0.36f, 0.90f);
            pen.circle_outline(0.50f, 0.39f, 0.11f, 0.80f);
            pen.polyline({{0.29f, 0.75f}, {0.31f, 0.68f}, {0.38f, 0.63f}, {0.46f, 0.61f}, {0.54f, 0.61f}, {0.62f, 0.63f}, {0.69f, 0.68f}, {0.71f, 0.75f}}, 0.80f);
            break;
        case IconId::Ellipsis:
            pen.circle(0.24f, 0.50f, 0.050f);
            pen.circle(0.50f, 0.50f, 0.050f);
            pen.circle(0.76f, 0.50f, 0.050f);
            break;
        case IconId::Pin:
            pen.outline_rect(0.36f, 0.12f, 0.28f, 0.34f, 0.04f);
            pen.line(0.24f, 0.50f, 0.76f, 0.50f);
            pen.line(0.50f, 0.50f, 0.50f, 0.88f);
            break;
        case IconId::Archive:
            pen.outline_rect(0.14f, 0.18f, 0.72f, 0.18f, 0.04f);
            pen.outline_rect(0.20f, 0.36f, 0.60f, 0.46f, 0.04f);
            pen.line(0.40f, 0.52f, 0.60f, 0.52f);
            break;
        case IconId::Star:
            pen.polyline({{0.50f, 0.12f}, {0.61f, 0.36f}, {0.88f, 0.39f}, {0.68f, 0.57f},
                          {0.73f, 0.84f}, {0.50f, 0.70f}, {0.27f, 0.84f}, {0.32f, 0.57f},
                          {0.12f, 0.39f}, {0.39f, 0.36f}, {0.50f, 0.12f}}, 0.90f);
            break;
        case IconId::StarFilled:
            pen.polyline({{0.50f, 0.12f}, {0.61f, 0.36f}, {0.88f, 0.39f}, {0.68f, 0.57f},
                          {0.73f, 0.84f}, {0.50f, 0.70f}, {0.27f, 0.84f}, {0.32f, 0.57f},
                          {0.12f, 0.39f}, {0.39f, 0.36f}, {0.50f, 0.12f}}, 1.50f);
            pen.circle(0.50f, 0.52f, 0.18f);
            break;
        case IconId::Bug:
            pen.circle_outline(0.50f, 0.56f, 0.22f, 0.90f);
            pen.circle_outline(0.50f, 0.28f, 0.10f, 0.85f);
            pen.line(0.50f, 0.36f, 0.50f, 0.78f, 0.80f);
            pen.line(0.16f, 0.44f, 0.28f, 0.48f, 0.80f);
            pen.line(0.84f, 0.44f, 0.72f, 0.48f, 0.80f);
            pen.line(0.14f, 0.64f, 0.28f, 0.60f, 0.80f);
            pen.line(0.86f, 0.64f, 0.72f, 0.60f, 0.80f);
            break;
        case IconId::Zap:
            pen.polyline({{0.56f, 0.10f}, {0.24f, 0.54f}, {0.50f, 0.54f},
                          {0.44f, 0.90f}, {0.76f, 0.46f}, {0.50f, 0.46f}, {0.56f, 0.10f}}, 0.90f);
            break;
        case IconId::Fork:
            pen.circle_outline(0.30f, 0.24f, 0.09f, 0.90f);
            pen.circle_outline(0.70f, 0.24f, 0.09f, 0.90f);
            pen.circle_outline(0.50f, 0.76f, 0.09f, 0.90f);
            pen.polyline({{0.30f, 0.33f}, {0.30f, 0.46f}, {0.50f, 0.56f}, {0.50f, 0.67f}}, 0.90f);
            pen.polyline({{0.70f, 0.33f}, {0.70f, 0.46f}, {0.50f, 0.56f}}, 0.90f);
            break;
        case IconId::AlertCircle:
            pen.circle_outline(0.50f, 0.50f, 0.37f, 0.95f);
            pen.line(0.50f, 0.30f, 0.50f, 0.56f, 1.05f);
            pen.circle(0.50f, 0.70f, 0.045f);
            break;
        case IconId::RotateCcw:
            pen.arc(0.50f, 0.50f, 0.33f, 0.78f, 0.95f, 0.0f);
            pen.polyline({{0.20f, 0.20f}, {0.20f, 0.40f}, {0.40f, 0.40f}}, 0.95f);
            break;
        case IconId::Window:
            pen.outline_rect(0.12f, 0.18f, 0.76f, 0.64f, 0.08f, 0.90f);
            pen.line(0.12f, 0.36f, 0.88f, 0.36f, 0.80f);
            pen.circle(0.24f, 0.27f, 0.032f);
            pen.circle(0.36f, 0.27f, 0.032f);
            break;
        case IconId::Sliders:
            pen.line(0.16f, 0.30f, 0.84f, 0.30f, 0.85f);
            pen.line(0.16f, 0.70f, 0.84f, 0.70f, 0.85f);
            pen.circle(0.36f, 0.30f, 0.09f);
            pen.circle(0.64f, 0.70f, 0.09f);
            break;
        case IconId::Columns:
            pen.outline_rect(0.12f, 0.16f, 0.76f, 0.68f, 0.08f, 0.90f);
            pen.line(0.50f, 0.16f, 0.50f, 0.84f, 0.85f);
            break;
        case IconId::MessageSquare:
            pen.polyline({{0.16f, 0.20f}, {0.84f, 0.20f}, {0.84f, 0.66f},
                          {0.42f, 0.66f}, {0.24f, 0.82f}, {0.24f, 0.66f},
                          {0.16f, 0.66f}, {0.16f, 0.20f}}, 0.90f);
            break;
        case IconId::Code:
            pen.polyline({{0.34f, 0.28f}, {0.14f, 0.50f}, {0.34f, 0.72f}}, 0.90f);
            pen.line(0.58f, 0.22f, 0.42f, 0.78f, 0.85f);
            pen.polyline({{0.66f, 0.28f}, {0.86f, 0.50f}, {0.66f, 0.72f}}, 0.90f);
            break;
        case IconId::DiffBadge:
            pen.outline_rect(0.14f, 0.14f, 0.72f, 0.72f, 0.16f, 0.85f);
            pen.line(0.35f, 0.40f, 0.65f, 0.40f, 0.85f);
            pen.line(0.50f, 0.26f, 0.50f, 0.54f, 0.85f);
            pen.line(0.35f, 0.70f, 0.65f, 0.70f, 0.85f);
            break;
        case IconId::Undo:
            pen.polyline({{0.38f, 0.20f}, {0.20f, 0.36f}, {0.38f, 0.52f}}, 0.90f);
            pen.polyline({{0.22f, 0.36f}, {0.62f, 0.36f}, {0.75f, 0.42f},
                          {0.80f, 0.55f}, {0.75f, 0.68f}, {0.62f, 0.74f},
                          {0.34f, 0.74f}}, 0.90f);
            break;
        case IconId::Expand:
            pen.polyline({{0.20f, 0.44f}, {0.20f, 0.20f}, {0.44f, 0.20f}}, 0.90f);
            pen.polyline({{0.80f, 0.56f}, {0.80f, 0.80f}, {0.56f, 0.80f}}, 0.90f);
            pen.line(0.20f, 0.20f, 0.80f, 0.80f, 0.90f);
            break;
        case IconId::BookOpen:
            pen.polyline({{0.50f, 0.26f}, {0.36f, 0.19f}, {0.14f, 0.19f},
                          {0.14f, 0.77f}, {0.36f, 0.77f}, {0.50f, 0.84f}}, 0.90f);
            pen.polyline({{0.50f, 0.26f}, {0.64f, 0.19f}, {0.86f, 0.19f},
                          {0.86f, 0.77f}, {0.64f, 0.77f}, {0.50f, 0.84f}}, 0.90f);
            pen.line(0.50f, 0.26f, 0.50f, 0.84f, 0.90f);
            break;
    }
}

}  // namespace greencode::ui::detail
