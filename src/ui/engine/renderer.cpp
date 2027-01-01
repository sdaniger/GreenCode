#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <utility>

namespace greencode::ui {
static_assert(sizeof(QuadCmd) == 128, "QuadCmd must match Metal shader layout (128 bytes)");
static_assert(sizeof(SpriteCmd) == 80, "SpriteCmd must match Metal shader layout (80 bytes)");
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
    alpha_stack_.clear();
    alpha_stack_.push_back(1.f);
    translate_stack_.clear();
    translate_stack_.push_back(Point{0.f, 0.f});
    ++frame_counter_;
    has_active_transitions_ = false;
    continuous_animation_ = false;
    caret_animation_ = false;
    if (animation_time_ <= 0.f || prev_anim_time_ <= 0.f) {
        dt_ = 0.f;
    } else {
        dt_ = std::clamp(animation_time_ - prev_anim_time_, 0.001f, 0.05f);
    }
    prev_anim_time_ = animation_time_;
    if (frame_counter_ % 120 == 0 && !anim_values_.empty()) {
        for (auto it = anim_values_.begin(); it != anim_values_.end();) {
            if (frame_counter_ - it->second.last_frame > 180) {
                it = anim_values_.erase(it);
            } else {
                ++it;
            }
        }
    }
}

void ImageCache::evict_entry(uint64_t key, Entry& entry) {
    if (entry.failed) {
        if (failed_entries_ > 0) --failed_entries_;
    } else if (entry.texture_id != 0) {
        if (live_textures_ > 0) --live_textures_;
        if (gpu_bytes_ >= entry.bytes) gpu_bytes_ -= entry.bytes;
        else gpu_bytes_ = 0;
        const uint32_t tid = entry.texture_id;
        const auto removed = std::erase_if(
            pending_uploads_, [tid](const PendingUpload& u) { return u.texture_id == tid; });
        if (removed == 0 && gpu_upload_enabled_) {
            pending_evictions_.push_back(tid);
        }
    }
    entries_.erase(key);
}

void ImageCache::evict_lru_for(size_t incoming_bytes, uint64_t current_frame) {
    while (live_textures_ >= kMaxTextures || gpu_bytes_ + incoming_bytes > kMaxGpuBytes) {
        uint64_t victim_key = 0;
        uint64_t oldest_frame = UINT64_MAX;
        bool found = false;
        for (const auto& [k, e] : entries_) {
            if (e.failed || e.texture_id == 0) continue;
            if (e.last_frame >= current_frame) continue;  // never evict textures drawn this frame
            if (e.last_frame < oldest_frame) {
                oldest_frame = e.last_frame;
                victim_key = k;
                found = true;
            }
        }
        if (!found) break;
        auto it = entries_.find(victim_key);
        if (it == entries_.end()) break;
        evict_entry(it->first, it->second);
    }
}

bool ImageCache::resolve(uint64_t cache_key,
                         std::string_view data_base64,
                         uint32_t max_dim,
                         uint64_t frame,
                         uint32_t& out_tex_id,
                         uint32_t& out_w,
                         uint32_t& out_h,
                         uint32_t& out_orig_w,
                         uint32_t& out_orig_h) {
    if (auto it = entries_.find(cache_key); it != entries_.end()) {
        it->second.last_frame = frame;
        if (it->second.failed || it->second.texture_id == 0) return false;
        out_tex_id = it->second.texture_id;
        out_w = it->second.width;
        out_h = it->second.height;
        out_orig_w = it->second.orig_width;
        out_orig_h = it->second.orig_height;
        return true;
    }

    DecodedImage decoded;
    if (!decode_base64_image(data_base64, max_dim, decoded) ||
        decoded.width == 0 || decoded.height == 0 || decoded.rgba.empty()) {
        if (failed_entries_ >= kMaxFailedEntries) {
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                if (it->second.failed && it->second.last_frame < frame) {
                    evict_entry(it->first, it->second);
                    break;
                }
            }
        }
        Entry fail{};
        fail.last_frame = frame;
        fail.failed = true;
        entries_.emplace(cache_key, fail);
        ++failed_entries_;
        return false;
    }

    const size_t bytes = static_cast<size_t>(decoded.width) * decoded.height * 4;
    evict_lru_for(bytes, frame);

    const uint32_t tex_id = next_texture_id_++;
    if (next_texture_id_ == 0) next_texture_id_ = 1;
    Entry entry{};
    entry.texture_id = tex_id;
    entry.width = decoded.width;
    entry.height = decoded.height;
    entry.orig_width = decoded.orig_width > 0 ? decoded.orig_width : decoded.width;
    entry.orig_height = decoded.orig_height > 0 ? decoded.orig_height : decoded.height;
    entry.bytes = bytes;
    entry.last_frame = frame;
    entry.failed = false;
    entries_.emplace(cache_key, entry);
    ++live_textures_;
    gpu_bytes_ += bytes;

    if (gpu_upload_enabled_) {
        pending_uploads_.push_back(PendingUpload{tex_id, decoded.width, decoded.height, std::move(decoded.rgba)});
    }
    out_tex_id = tex_id;
    out_w = entry.width;
    out_h = entry.height;
    out_orig_w = entry.orig_width;
    out_orig_h = entry.orig_height;
    return true;
}

void ImageCache::drain_uploads(std::vector<PendingUpload>& out) {
    out.clear();
    out.swap(pending_uploads_);
}

void ImageCache::drain_evictions(std::vector<uint32_t>& out) {
    out.clear();
    out.swap(pending_evictions_);
}

void ImageCache::release_unused_memory(uint64_t current_frame) {
    std::vector<uint64_t> stale;
    for (const auto& [k, e] : entries_) {
        if (e.last_frame + 120 < current_frame) {
            stale.push_back(k);
        }
    }
    for (uint64_t k : stale) {
        auto it = entries_.find(k);
        if (it != entries_.end()) evict_entry(it->first, it->second);
    }
}

void ArenaRenderer::record_batch(DrawBatch::Kind kind, uint32_t start, uint32_t count, uint32_t texture_id) noexcept {
    if (count == 0) return;
    if (!batches_.empty()) {
        DrawBatch& last = batches_.back();
        if (last.kind == kind && kind != DrawBatch::Kind::Glass &&
            last.texture_id == texture_id && last.start + last.count == start) {
            last.count += count;
            return;
        }
    }
    batches_.push_back({kind, start, count, texture_id});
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

void ArenaRenderer::set_theme_resolved(const Theme& resolved) {
    theme_ = resolved;
}

void ArenaRenderer::release_unused_memory() {
    arena_.shrink_to_fit_idle();
    if (batches_.capacity() > 128) {
        batches_.clear();
        batches_.shrink_to_fit();
    }
    std::erase_if(anim_values_, [&](const auto& kv) {
        return kv.second.last_frame + 120 < frame_counter_;
    });
    atlas_.release_unused_memory();
    images_.release_unused_memory(frame_counter_);
}

Color ArenaRenderer::layer_color(Color c) const noexcept {
    const float a = layer_alpha();
    if (a >= 1.f) return c;
    if (a <= 0.f) return c.with_alpha(0.f);
    return c.mul_alpha(a);
}

Rect ArenaRenderer::layer_rect(Rect r) const noexcept {
    const Point o = layer_offset();
    if (o.x == 0.f && o.y == 0.f) return r;
    return {r.x + o.x, r.y + o.y, r.w, r.h};
}

Point ArenaRenderer::layer_point(Point p) const noexcept {
    const Point o = layer_offset();
    return {p.x + o.x, p.y + o.y};
}

void ArenaRenderer::push_clip(Rect r) {
    arena_.push_clip(layer_rect(r));
}

void ArenaRenderer::pop_clip() {
    arena_.pop_clip();
}

Rect ArenaRenderer::current_clip() const noexcept {
    return arena_.current_clip();
}

void ArenaRenderer::push_alpha(float alpha) {
    const float next = alpha_stack_.back() * std::clamp(alpha, 0.f, 1.f);
    alpha_stack_.push_back(next);
}

void ArenaRenderer::pop_alpha() {
    if (alpha_stack_.size() > 1) alpha_stack_.pop_back();
}

void ArenaRenderer::push_translate(Point offset) {
    translate_stack_.push_back(layer_point(offset));
}

void ArenaRenderer::pop_translate() {
    if (translate_stack_.size() > 1) translate_stack_.pop_back();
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

void ArenaRenderer::emit_quad_radii(
    Rect bounds,
    Color fill,
    Radii radii,
    float border_width,
    Color border,
    float shadow_blur) noexcept {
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
    command.fill_bottom = fill;
    command.border = border;
    command.glow_color = {};
    command.radii = radii;
    command.border_width = std::max(0.f, border_width);
    command.shadow_blur = std::max(0.f, shadow_blur);
    command.ring_progress = 0.f;
    command.kind = QUAD_KIND_ROUNDED_RECT;
    const uint32_t start = static_cast<uint32_t>(arena_.quads.size());
    arena_.quads.push_back(command);
    record_batch(DrawBatch::Kind::Quads, start, 1);
}

void ArenaRenderer::push_quad_radii(
    Rect bounds,
    Color fill,
    Radii radii,
    float border_width,
    Color border,
    float shadow_blur) {
    emit_quad_radii(
        layer_rect(bounds),
        layer_color(fill),
        radii,
        border_width,
        layer_color(border),
        shadow_blur);
}

void ArenaRenderer::push_ring(
    Rect bounds,
    float stroke_width,
    Color track_color,
    Color arc_color,
    float progress_01) {
    if (bounds.empty() || stroke_width <= 0.f) return;
    bounds = layer_rect(bounds);
    track_color = layer_color(track_color);
    arc_color = layer_color(arc_color);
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
    record_batch(DrawBatch::Kind::Quads, start, 1);
}

void ArenaRenderer::push_line(Point a, Point b, float thickness, Color color) {
    if (thickness <= 0.f) return;
    a = layer_point(a);
    b = layer_point(b);
    color = layer_color(color);
    const float dx = b.x - a.x;
    const float dy = b.y - a.y;
    if (std::abs(dx) + std::abs(dy) <= 0.0001f) {
        emit_quad_radii(
            {a.x - thickness * 0.5f, a.y - thickness * 0.5f, thickness, thickness},
            color,
            Radii::all(thickness * 0.5f),
            0.f,
            Color{},
            0.f);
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
        emit_quad_radii(bounds, color, {}, 0.f, Color{}, 0.f);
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
    record_batch(DrawBatch::Kind::Quads, start, 1);
}

void ArenaRenderer::push_surface(
    Rect bounds,
    Color fill_top,
    Color fill_bottom,
    Radii radii,
    float border_width,
    Color border,
    float top_highlight_alpha,
    float shadow_blur,
    Color glow_color) {
    if (bounds.empty()) return;
    bounds = layer_rect(bounds);
    fill_top = layer_color(fill_top);
    fill_bottom = layer_color(fill_bottom);
    border = layer_color(border);
    glow_color = layer_color(glow_color);
    QuadCmd command{};
    command.x = bounds.x;
    command.y = bounds.y;
    command.w = bounds.w;
    command.h = bounds.h;
    command.clip_x = current_clip().x;
    command.clip_y = current_clip().y;
    command.clip_w = current_clip().w;
    command.clip_h = current_clip().h;
    command.fill = fill_top;
    command.fill_bottom = fill_bottom;
    command.border = border;
    command.glow_color = glow_color;
    command.radii = radii;
    command.border_width = std::max(0.f, border_width);
    command.shadow_blur = std::max(0.f, shadow_blur);
    command.ring_progress = std::clamp(top_highlight_alpha, 0.f, 1.f);
    command.kind = QUAD_KIND_SURFACE;
    const uint32_t start = static_cast<uint32_t>(arena_.quads.size());
    arena_.quads.push_back(command);
    record_batch(DrawBatch::Kind::Quads, start, 1);
}

void ArenaRenderer::push_glass(
    Rect bounds, Color tint, float radius, Color border, float shadow_blur) {
    if (bounds.empty()) return;
    if (theme_.glass_style == GlassStyle::Solid) {
        push_quad(bounds, tint.with_alpha(1.f), radius, 1.f, border, shadow_blur);
        return;
    }
    bounds = layer_rect(bounds);
    QuadCmd command{};
    command.x = bounds.x;
    command.y = bounds.y;
    command.w = bounds.w;
    command.h = bounds.h;
    const Rect clip = current_clip();
    command.clip_x = clip.x;
    command.clip_y = clip.y;
    command.clip_w = clip.w;
    command.clip_h = clip.h;
    command.fill = tint;
    command.border = border;
    command.radii = Radii::all(std::max(0.f, radius));
    command.border_width = 1.f;
    command.shadow_blur = std::max(0.f, shadow_blur);
    command.ring_progress = layer_alpha();  // whole-pane opacity for entrance fades
    command.kind = QUAD_KIND_SURFACE;
    const uint32_t start = static_cast<uint32_t>(arena_.quads.size());
    arena_.quads.push_back(command);
    batches_.push_back({DrawBatch::Kind::Glass, start, 1, 0});
}

void ArenaRenderer::push_radial_glow(Rect bounds, Color center_color) {
    if (bounds.empty() || center_color.a <= 0.f) return;
    bounds = layer_rect(bounds);
    center_color = layer_color(center_color);
    if (center_color.a <= 0.f) return;
    QuadCmd command{};
    command.x = bounds.x;
    command.y = bounds.y;
    command.w = bounds.w;
    command.h = bounds.h;
    command.clip_x = current_clip().x;
    command.clip_y = current_clip().y;
    command.clip_w = current_clip().w;
    command.clip_h = current_clip().h;
    command.fill = center_color;
    command.fill_bottom = center_color;
    command.border = {};
    command.glow_color = {};
    command.radii = {};
    command.border_width = 0.f;
    command.shadow_blur = 0.f;
    command.ring_progress = 0.f;
    command.kind = QUAD_KIND_RADIAL_GLOW;
    const uint32_t start = static_cast<uint32_t>(arena_.quads.size());
    arena_.quads.push_back(command);
    record_batch(DrawBatch::Kind::Quads, start, 1);
}

void ArenaRenderer::push_dot_grid(
    Rect bounds,
    Color dot_color,
    float spacing,
    float dot_radius) {
    if (bounds.empty() || dot_color.a <= 0.f) return;
    bounds = layer_rect(bounds);
    dot_color = layer_color(dot_color);
    if (dot_color.a <= 0.f) return;
    QuadCmd command{};
    command.x = bounds.x;
    command.y = bounds.y;
    command.w = bounds.w;
    command.h = bounds.h;
    command.clip_x = current_clip().x;
    command.clip_y = current_clip().y;
    command.clip_w = current_clip().w;
    command.clip_h = current_clip().h;
    command.fill = dot_color;
    command.fill_bottom = dot_color;
    command.border = {};
    command.glow_color = {};
    command.radii = {};
    command.border_width = std::max(4.f, spacing);
    command.shadow_blur = 0.f;
    command.ring_progress = std::max(0.4f, dot_radius);
    command.kind = QUAD_KIND_DOT_GRID;
    const uint32_t start = static_cast<uint32_t>(arena_.quads.size());
    arena_.quads.push_back(command);
    record_batch(DrawBatch::Kind::Quads, start, 1);
}

float ArenaRenderer::animate_value(uint64_t key, float target, float speed) {
    auto it = anim_values_.find(key);
    if (it == anim_values_.end() || dt_ <= 0.f) {
        anim_values_[key] = {target, frame_counter_};
        return target;
    }
    AnimEntry& entry = it->second;
    entry.last_frame = frame_counter_;
    if (std::fabs(entry.value - target) <= 0.003f) {
        entry.value = target;
        return target;
    }
    const float k = 1.f - std::exp(-std::max(0.1f, speed) * dt_);
    entry.value += (target - entry.value) * k;
    has_active_transitions_ = true;
    return entry.value;
}

float ArenaRenderer::animate_value_from(
    uint64_t key,
    float target,
    float initial,
    float speed) {
    auto it = anim_values_.find(key);
    if (it == anim_values_.end()) {
        if (std::fabs(initial - target) <= 0.003f) {
            anim_values_[key] = {target, frame_counter_};
            return target;
        }
        anim_values_[key] = {initial, frame_counter_};
        has_active_transitions_ = true;
        return initial;
    }
    return animate_value(key, target, speed);
}

void ArenaRenderer::push_text(
    std::string_view utf8,
    Point pos,
    float size_px,
    Color color,
    FontStyle style) {
    pos = layer_point(pos);
    color = layer_color(color);
    const uint32_t start = static_cast<uint32_t>(arena_.glyphs.size());
    atlas_.shape_and_emit(utf8, pos, size_px, color, style, current_clip(), arena_.glyphs);
    const uint32_t count = static_cast<uint32_t>(arena_.glyphs.size()) - start;
    record_batch(DrawBatch::Kind::Glyphs, start, count);
}

void ArenaRenderer::push_shimmer_text(
    std::string_view utf8,
    Point pos,
    float size_px,
    Color base_color,
    Color peak_color,
    float sweep_x,
    float sweep_width,
    FontStyle style) {
    pos = layer_point(pos);
    sweep_x = layer_point({sweep_x, 0.f}).x;
    const float inv_w = 1.f / std::max(sweep_width, 8.f);
    const uint32_t start = static_cast<uint32_t>(arena_.glyphs.size());
    atlas_.shape_and_emit(utf8, pos, size_px, base_color, style, current_clip(), arena_.glyphs);
    const size_t end = arena_.glyphs.size();
    for (size_t i = start; i < end; ++i) {
        GlyphCmd& g = arena_.glyphs[i];
        const float d = ((g.x + g.w * 0.5f) - sweep_x) * inv_w;
        const float t = std::exp(-d * d * 2.2f);
        g.color = layer_color(Color::mix(base_color, peak_color, t));
    }
    const uint32_t count = static_cast<uint32_t>(end) - start;
    record_batch(DrawBatch::Kind::Glyphs, start, count);
    if (count > 0) request_animation_tick();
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

namespace {

// System symbols for general UI icons; the "sf:" prefix tells the rasterizer
// not to look for a bundled SVG. Icons that animate or have no good match stay
// hand-drawn, which is also the fallback where a symbol is unavailable.
const char* sf_symbol_name(IconId id) noexcept {
    switch (id) {
        case IconId::Home: return "sf:house";
        case IconId::Inbox: return "sf:tray";
        case IconId::Palette: return "sf:paintpalette";
        case IconId::Projects:
        case IconId::Folder:
        case IconId::FolderOpen: return "sf:folder";
        case IconId::Tasks: return "sf:checklist";
        case IconId::Workflows: return "sf:point.3.connected.trianglepath.dotted";
        case IconId::Clock: return "sf:clock";
        case IconId::Grid: return "sf:square.grid.2x2";
        case IconId::MoreDots:
        case IconId::Ellipsis: return "sf:ellipsis";
        case IconId::GitBranch: return "sf:arrow.triangle.branch";
        case IconId::Plugins: return "sf:puzzlepiece.extension";
        case IconId::Settings: return "sf:gearshape";
        case IconId::Search: return "sf:magnifyingglass";
        case IconId::NewThread: return "sf:square.and.pencil";
        case IconId::SidebarToggle: return "sf:sidebar.left";
        case IconId::SplitPane: return "sf:sidebar.right";
        case IconId::ChevronLeft: return "sf:chevron.left";
        case IconId::ChevronRight:
        case IconId::ChevronRightSm: return "sf:chevron.right";
        case IconId::ChevronDown: return "sf:chevron.down";
        case IconId::ChevronUp: return "sf:chevron.up";
        case IconId::Close: return "sf:xmark";
        case IconId::Plus: return "sf:plus";
        case IconId::SendUp: return "sf:arrow.up";
        case IconId::Mic: return "sf:mic";
        case IconId::Attach: return "sf:paperclip";
        case IconId::Image: return "sf:photo";
        case IconId::File: return "sf:doc";
        case IconId::Terminal: return "sf:terminal";
        case IconId::Diff:
        case IconId::DiffBadge: return "sf:plus.forwardslash.minus";
        case IconId::Eye: return "sf:eye";
        case IconId::Check: return "sf:checkmark";
        case IconId::Sun: return "sf:sun.max";
        case IconId::Moon: return "sf:moon";
        case IconId::Help:
        case IconId::HelpCircle: return "sf:questionmark.circle";
        case IconId::Account:
        case IconId::UserCircle: return "sf:person.crop.circle";
        case IconId::Shield: return "sf:checkmark.shield";
        case IconId::Copy: return "sf:doc.on.doc";
        case IconId::ArrowDown: return "sf:arrow.down";
        case IconId::ArrowLeft: return "sf:arrow.left";
        case IconId::ArrowRight: return "sf:arrow.right";
        case IconId::Commit: return "sf:smallcircle.filled.circle";
        case IconId::Refresh: return "sf:arrow.clockwise";
        case IconId::RotateCcw: return "sf:arrow.counterclockwise";
        case IconId::Undo: return "sf:arrow.uturn.backward";
        case IconId::Expand: return "sf:arrow.up.left.and.arrow.down.right";
        case IconId::ExternalOpen: return "sf:arrow.up.forward.square";
        case IconId::Command: return "sf:command";
        case IconId::Layout:
        case IconId::Columns: return "sf:rectangle.split.2x1";
        case IconId::CircleDashed: return "sf:circle.dashed";
        case IconId::CircleCheck: return "sf:checkmark.circle";
        case IconId::Stack: return "sf:square.stack";
        case IconId::TextWrap: return "sf:arrow.turn.down.left";
        case IconId::Globe: return "sf:globe";
        case IconId::CodeReview: return "sf:text.magnifyingglass";
        case IconId::Pin: return "sf:pin";
        case IconId::Archive: return "sf:archivebox";
        case IconId::Star: return "sf:star";
        case IconId::StarFilled: return "sf:star.fill";
        case IconId::Bug: return "sf:ladybug";
        case IconId::Zap: return "sf:bolt";
        case IconId::Fork: return "sf:arrow.branch";
        case IconId::AlertCircle: return "sf:exclamationmark.circle";
        case IconId::Window: return "sf:macwindow";
        case IconId::Sliders: return "sf:slider.horizontal.3";
        case IconId::MessageSquare: return "sf:bubble.left";
        case IconId::Code: return "sf:chevron.left.forwardslash.chevron.right";
        case IconId::BookOpen: return "sf:book";
        default: return nullptr;
    }
}

}  // namespace

void ArenaRenderer::draw_icon(IconId id, Rect bounds, Color color, float phase) {
    if (const char* symbol = sf_symbol_name(id)) {
        const uint32_t start = static_cast<uint32_t>(arena_.glyphs.size());
        if (atlas_.emit_icon(symbol, layer_rect(bounds), layer_color(color), current_clip(),
                             arena_.glyphs)) {
            record_batch(DrawBatch::Kind::Glyphs, start, 1);
            return;
        }
    }
    detail::draw_icon(*this, id, bounds, color, phase);
}

void ArenaRenderer::draw_provider_badge(
    std::string_view provider_id,
    Rect bounds,
    Color fallback_accent) {
    (void)fallback_accent;
    // Brand marks are the SVGs in assets/harness; colored marks without one are drawn below.
    std::string_view asset = provider_id;
    Color tint = theme_.foreground;
    if (is_any(provider_id, {"anthropic", "claude"})) {
        asset = "claude";
        tint = Color::hex(0xd97757);
    } else if (is_any(provider_id, {"openai", "codex", "gpt"})) {
        asset = "codex";
    } else if (is_any(provider_id, {"xai", "grok"})) {
        asset = "grok";
    } else if (is_any(provider_id, {"omp"})) {
        tint = theme_.purple;
    } else if (is_any(provider_id, {"kiro"})) {
        asset = "kiro";
    }
    const uint32_t start = static_cast<uint32_t>(arena_.glyphs.size());
    if (atlas_.emit_icon(
            asset,
            layer_rect(bounds),
            layer_color(tint),
            current_clip(),
            arena_.glyphs)) {
        record_batch(DrawBatch::Kind::Glyphs, start, 1);
        return;
    }

    BadgePen pen(*this, bounds);
    if (pen.empty()) return;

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

    if (is_any(provider_id, {"google", "gemini", "gemini-cli"})) {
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

    if (is_any(provider_id, {"deepseek", "dsh"})) {
        const Color blue = Color::hex(0x4d6bfe);
        pen.circle(0.46f, 0.54f, 0.28f, blue);
        pen.polyline({{0.68f, 0.50f}, {0.88f, 0.34f}, {0.86f, 0.62f}, {0.68f, 0.56f}}, 0.09f, blue);
        pen.circle(0.36f, 0.46f, 0.055f, Color::hex(0xffffff));
        return;
    }
    if (is_any(provider_id, {"openrouter"})) {
        const Color indigo = Color::hex(0x6366f1);
        pen.line(0.18f, 0.50f, 0.54f, 0.50f, 0.10f, indigo);
        pen.line(0.54f, 0.50f, 0.80f, 0.26f, 0.10f, indigo);
        pen.line(0.54f, 0.50f, 0.80f, 0.74f, 0.10f, indigo);
        pen.circle(0.20f, 0.50f, 0.09f, indigo);
        pen.circle(0.80f, 0.26f, 0.09f, indigo);
        pen.circle(0.80f, 0.74f, 0.09f, indigo);
        return;
    }
    if (is_any(provider_id, {"groq"})) {
        const Color orange = Color::hex(0xf55036);
        pen.circle_outline(0.50f, 0.50f, 0.34f, 0.11f, orange);
        pen.line(0.50f, 0.50f, 0.78f, 0.50f, 0.11f, orange);
        return;
    }
    if (is_any(provider_id, {"together"})) {
        const Color blue = Color::hex(0x3b82f6);
        pen.circle_outline(0.38f, 0.50f, 0.22f, 0.09f, blue);
        pen.circle_outline(0.62f, 0.50f, 0.22f, 0.09f, Color::hex(0x60a5fa));
        return;
    }
    if (is_any(provider_id, {"fireworks"})) {
        const Color violet = Color::hex(0x8b5cf6);
        pen.line(0.50f, 0.14f, 0.50f, 0.86f, 0.09f, violet);
        pen.line(0.14f, 0.50f, 0.86f, 0.50f, 0.09f, violet);
        pen.line(0.24f, 0.24f, 0.76f, 0.76f, 0.08f, violet);
        pen.line(0.76f, 0.24f, 0.24f, 0.76f, 0.08f, violet);
        return;
    }
    if (is_any(provider_id, {"cerebras"})) {
        const Color amber = Color::hex(0xf97316);
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                pen.quad(0.18f + c * 0.23f, 0.18f + r * 0.23f, 0.16f, 0.16f, amber, 0.03f);
        return;
    }
    if (is_any(provider_id, {"moonshot", "kimi"})) {
        const Color fg = Color::hex(0xe4e4e7);
        pen.circle(0.50f, 0.50f, 0.34f, fg);
        pen.circle(0.62f, 0.42f, 0.27f, theme_.card_bg);
        return;
    }
    if (is_any(provider_id, {"zai", "zhipu"})) {
        const Color sky = Color::hex(0x38bdf8);
        pen.polyline({{0.20f, 0.24f}, {0.80f, 0.24f}, {0.20f, 0.76f}, {0.80f, 0.76f}}, 0.11f, sky);
        return;
    }
    if (is_any(provider_id, {"dashscope", "qwen", "qwen-code"})) {
        const Color violet = Color::hex(0x7c3aed);
        pen.circle_outline(0.48f, 0.48f, 0.30f, 0.10f, violet);
        pen.line(0.56f, 0.56f, 0.82f, 0.82f, 0.11f, Color::hex(0xa78bfa));
        return;
    }
    if (is_any(provider_id, {"minimax"})) {
        const Color pink = Color::hex(0xec4899);
        pen.polyline({{0.16f, 0.76f}, {0.30f, 0.24f}, {0.50f, 0.62f}, {0.70f, 0.24f}, {0.84f, 0.76f}},
                     0.10f, pink);
        return;
    }
    if (is_any(provider_id, {"cohere"})) {
        pen.circle(0.36f, 0.38f, 0.20f, Color::hex(0x39d98a));
        pen.circle(0.64f, 0.62f, 0.20f, Color::hex(0xd18ee2));
        return;
    }
    if (is_any(provider_id, {"perplexity"})) {
        const Color teal = Color::hex(0x20b2aa);
        pen.polyline({{0.50f, 0.14f}, {0.84f, 0.50f}, {0.50f, 0.86f}, {0.16f, 0.50f}, {0.50f, 0.14f}},
                     0.09f, teal);
        pen.line(0.50f, 0.14f, 0.50f, 0.86f, 0.08f, teal);
        return;
    }
    if (is_any(provider_id, {"azure"})) {
        const Color az = Color::hex(0x0078d4);
        pen.polyline({{0.16f, 0.78f}, {0.48f, 0.18f}, {0.84f, 0.78f}, {0.42f, 0.78f}}, 0.12f, az);
        return;
    }
    if (is_any(provider_id, {"bedrock"})) {
        const Color am = Color::hex(0xff9900);
        pen.quad(0.18f, 0.20f, 0.64f, 0.14f, am, 0.04f);
        pen.quad(0.18f, 0.43f, 0.64f, 0.14f, Color::hex(0xfbbf24), 0.04f);
        pen.quad(0.18f, 0.66f, 0.64f, 0.14f, am, 0.04f);
        return;
    }
    if (is_any(provider_id, {"vertex"})) {
        const Color vblue = Color::hex(0x4285f4);
        pen.polyline({{0.50f, 0.18f}, {0.82f, 0.76f}, {0.18f, 0.76f}, {0.50f, 0.18f}}, 0.09f, vblue);
        pen.circle(0.50f, 0.18f, 0.08f, Color::hex(0x34a853));
        pen.circle(0.82f, 0.76f, 0.08f, vblue);
        pen.circle(0.18f, 0.76f, 0.08f, Color::hex(0x38bdf8));
        return;
    }
    if (is_any(provider_id, {"github-models", "copilot"})) {
        const Color col = is_any(provider_id, {"copilot"}) ? Color::hex(0x8b5cf6) : Color::hex(0xc4b5fd);
        pen.quad(0.16f, 0.28f, 0.68f, 0.44f, col, 0.20f);
        pen.circle(0.36f, 0.50f, 0.09f, Color::hex(0x18181b));
        pen.circle(0.64f, 0.50f, 0.09f, Color::hex(0x18181b));
        return;
    }
    if (is_any(provider_id, {"nvidia"})) {
        const Color grn = Color::hex(0x76b900);
        pen.circle_outline(0.50f, 0.50f, 0.32f, 0.10f, grn);
        pen.circle(0.50f, 0.50f, 0.12f, grn);
        return;
    }
    if (is_any(provider_id, {"huggingface", "hf"})) {
        const Color gold = Color::hex(0xffd21e);
        pen.circle(0.50f, 0.50f, 0.34f, gold);
        pen.circle(0.38f, 0.42f, 0.055f, Color::hex(0x18181b));
        pen.circle(0.62f, 0.42f, 0.055f, Color::hex(0x18181b));
        pen.line(0.36f, 0.62f, 0.64f, 0.62f, 0.06f, Color::hex(0x18181b));
        return;
    }
    if (is_any(provider_id, {"vercel"})) {
        const Color fg = Color::hex(0xe4e4e7);
        pen.polyline({{0.50f, 0.18f}, {0.84f, 0.80f}, {0.16f, 0.80f}, {0.50f, 0.18f}}, 0.11f, fg);
        return;
    }
    if (is_any(provider_id, {"cloudflare"})) {
        const Color cf = Color::hex(0xf38020);
        pen.quad(0.16f, 0.46f, 0.68f, 0.28f, cf, 0.14f);
        pen.circle(0.42f, 0.42f, 0.19f, cf);
        pen.circle(0.62f, 0.48f, 0.14f, cf);
        return;
    }
    if (is_any(provider_id, {"lmstudio", "llamacpp", "vllm", "localai", "litellm"})) {
        const Color col = is_any(provider_id, {"lmstudio"})   ? Color::hex(0x38bdf8)
                          : is_any(provider_id, {"llamacpp"}) ? Color::hex(0x22c55e)
                          : is_any(provider_id, {"vllm"})     ? Color::hex(0xeab308)
                          : is_any(provider_id, {"litellm"})  ? Color::hex(0x14b8a6)
                                                              : Color::hex(0xa855f7);
        pen.quad(0.16f, 0.18f, 0.68f, 0.64f, col.with_alpha(0.22f), 0.16f);
        pen.polyline({{0.32f, 0.36f}, {0.48f, 0.50f}, {0.32f, 0.64f}}, 0.09f, col);
        pen.line(0.54f, 0.64f, 0.72f, 0.64f, 0.09f, col);
        return;
    }

    if (provider_id.empty() || is_any(provider_id, {"native", "greencode"})) {
        const Color emerald = Color::hex(0x00a240);
        pen.polyline(
            {{0.50f, 0.12f}, {0.86f, 0.50f}, {0.50f, 0.88f}, {0.14f, 0.50f}, {0.50f, 0.12f}},
            0.055f,
            emerald);
        pen.line(0.50f, 0.27f, 0.50f, 0.73f, 0.035f, emerald.with_alpha(0.85f));
        pen.line(0.27f, 0.50f, 0.73f, 0.50f, 0.035f, emerald.with_alpha(0.85f));
        pen.circle(0.50f, 0.50f, 0.035f, emerald);
        return;
    }

    // Deterministic clean monogram badge for remaining built-in & custom providers.
    static constexpr uint32_t kPalette[] = {
        0x3b82f6, 0x8b5cf6, 0x10b981, 0xf59e0b, 0xec4899, 0x06b6d4, 0xf97316, 0x6366f1,
    };
    uint32_t hash = 2166136261u;
    for (char ch : provider_id) {
        hash ^= static_cast<unsigned char>(ch);
        hash *= 16777619u;
    }
    const Color accent = Color::hex(kPalette[hash % 8]);
    pen.quad(0.10f, 0.10f, 0.80f, 0.80f, accent.with_alpha(0.22f), 0.22f);
    char ch = provider_id.front();
    if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    const std::string letter(1, ch);
    const float side = std::min(bounds.w, bounds.h);
    const float font_sz = std::max(8.f, side * 0.56f);
    const Size ts = measure_text(letter, font_sz, FontStyle::UiSemiBold);
    const float lx = bounds.x + (bounds.w - ts.w) * 0.5f;
    const float ly = bounds.y + (bounds.h - line_height(font_sz, FontStyle::UiSemiBold)) * 0.5f;
    push_text(letter, {lx, ly}, font_sz, accent, FontStyle::UiSemiBold);
}

bool ArenaRenderer::draw_image(
    uint64_t image_key,
    std::string_view data_base64,
    Rect bounds,
    float radius,
    bool cover,
    uint32_t max_decode_px,
    ImageMetrics* out_metrics) {
    if (bounds.empty() || data_base64.empty()) return false;
    const uint64_t cache_key =
        image_key ^ (static_cast<uint64_t>(max_decode_px) * 0x9E3779B97F4A7C15ull);
    uint32_t tex_id = 0, w = 0, h = 0, orig_w = 0, orig_h = 0;
    if (!images_.resolve(cache_key, data_base64, max_decode_px, frame_counter_,
                         tex_id, w, h, orig_w, orig_h)) {
        return false;
    }
    if (out_metrics) {
        out_metrics->width = orig_w;
        out_metrics->height = orig_h;
    }
    if (w == 0 || h == 0) return false;

    const float img_aspect = static_cast<float>(w) / static_cast<float>(h);
    const float box_aspect = bounds.w / bounds.h;
    Rect draw_rect = bounds;
    float u0 = 0.f, v0 = 0.f, u1 = 1.f, v1 = 1.f;
    if (cover) {
        if (img_aspect > box_aspect) {
            const float frac = box_aspect / img_aspect;
            u0 = (1.f - frac) * 0.5f;
            u1 = 1.f - u0;
        } else if (box_aspect > img_aspect) {
            const float frac = img_aspect / box_aspect;
            v0 = (1.f - frac) * 0.5f;
            v1 = 1.f - v0;
        }
    } else {
        float dw = bounds.w;
        float dh = bounds.h;
        if (img_aspect > box_aspect) {
            dh = bounds.w / img_aspect;
        } else {
            dw = bounds.h * img_aspect;
        }
        draw_rect = {bounds.x + (bounds.w - dw) * 0.5f, bounds.y + (bounds.h - dh) * 0.5f, dw, dh};
    }

    draw_rect = layer_rect(draw_rect);
    const Rect clip = current_clip();
    SpriteCmd cmd{};
    cmd.x = draw_rect.x;
    cmd.y = draw_rect.y;
    cmd.w = draw_rect.w;
    cmd.h = draw_rect.h;
    cmd.u0 = u0;
    cmd.v0 = v0;
    cmd.u1 = u1;
    cmd.v1 = v1;
    cmd.clip_x = clip.x;
    cmd.clip_y = clip.y;
    cmd.clip_w = clip.w;
    cmd.clip_h = clip.h;
    cmd.tint = layer_color(Color::rgba(1.f, 1.f, 1.f, 1.f));
    cmd.radius = std::clamp(radius, 0.f, std::min(draw_rect.w, draw_rect.h) * 0.5f);
    cmd.texture_id = tex_id;

    const uint32_t start = static_cast<uint32_t>(arena_.sprites.size());
    arena_.sprites.push_back(cmd);
    record_batch(DrawBatch::Kind::Sprite, start, 1, tex_id);
    return true;
}

}  // namespace greencode::ui
