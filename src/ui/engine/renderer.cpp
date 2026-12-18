#include "internal.hpp"

#include <algorithm>
#include <cmath>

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
    if (bounds.empty()) return;
    const float side = std::min(bounds.w, bounds.h);
    if (side <= 0.f) return;
    const Rect badge = {
        bounds.x + (bounds.w - side) * 0.5f,
        bounds.y + (bounds.h - side) * 0.5f,
        side,
        side,
    };

    Color badge_color = fallback_accent;
    std::string_view letter = "?";
    if (is_any(provider_id, {"anthropic", "claude"})) {
        badge_color = Color::hex(0xd97757);
        letter = "A";
    } else if (is_any(provider_id, {"openai", "gpt"})) {
        badge_color = Color::hex(0x10a37f);
        letter = "O";
    } else if (equals_ignore_case(provider_id, "codex")) {
        badge_color = Color::hex(0x10a37f);
        letter = "C";
    } else if (equals_ignore_case(provider_id, "mistral")) {
        badge_color = Color::hex(0xf2612d);
        letter = "M";
    } else if (is_any(provider_id, {"google", "gemini"})) {
        badge_color = Color::hex(0x4285f4);
        letter = "G";
    } else if (equals_ignore_case(provider_id, "native")) {
        badge_color = Color::hex(0x00a240);
        letter = "N";
    } else if (equals_ignore_case(provider_id, "cursor")) {
        badge_color = Color::hex(0x60a5fa);
        letter = "C";
    } else if (is_any(provider_id, {"grok", "xai"})) {
        badge_color = Color::hex(0xfcfcfc);
        letter = "X";
    } else if (equals_ignore_case(provider_id, "deepseek")) {
        badge_color = Color::hex(0x4d6bfe);
        letter = "D";
    } else if (equals_ignore_case(provider_id, "qwen")) {
        badge_color = Color::hex(0x7c3aed);
        letter = "Q";
    } else if (equals_ignore_case(provider_id, "openrouter")) {
        badge_color = Color::hex(0x8b5cf6);
        letter = "R";
    } else if (equals_ignore_case(provider_id, "ollama")) {
        badge_color = Color::hex(0xf4f4f4);
        letter = "O";
    } else if (equals_ignore_case(provider_id, "copilot")) {
        badge_color = Color::hex(0x6e40c9);
        letter = "C";
    } else if (is_any(provider_id, {"amazon", "bedrock"})) {
        badge_color = Color::hex(0xff9900);
        letter = "A";
    } else if (is_any(provider_id, {"azure", "vertex"})) {
        badge_color = Color::hex(0x3b82f6);
        letter = "A";
    } else if (!provider_id.empty()) {
        letter = provider_id.substr(0, 1);
    }

    push_quad(
        badge,
        badge_color,
        side * 0.5f,
        std::max(1.f, side * 0.025f),
        Color::rgba(1.f, 1.f, 1.f, 0.16f));

    const float luminance = badge_color.r * 0.2126f + badge_color.g * 0.7152f +
                            badge_color.b * 0.0722f;
    const Color foreground = luminance > 0.58f ? Color::hex(0x111111) : Color::hex(0xffffff);
    const float text_size = side * 0.52f;
    const Size measured = measure_text(letter, text_size, FontStyle::UiBold);
    push_text(
        letter,
        {
            badge.x + (side - measured.w) * 0.5f,
            badge.y + (side - measured.h) * 0.5f,
        },
        text_size,
        foreground,
        FontStyle::UiBold);
}

}  // namespace greencode::ui
