#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "greencode/ui/engine.hpp"

namespace greencode::ui {

// Internal command kinds. Kinds 0 and 1 are part of the public command layout;
// kind 2 is used by push_line for crisp, arbitrarily angled segment SDFs.
inline constexpr uint32_t QUAD_KIND_ROUNDED_RECT = 0;
inline constexpr uint32_t QUAD_KIND_RING = 1;
inline constexpr uint32_t QUAD_KIND_SEGMENT = 2;
inline constexpr uint32_t QUAD_KIND_SURFACE = 3;
inline constexpr uint32_t QUAD_KIND_RADIAL_GLOW = 4;
inline constexpr uint32_t QUAD_KIND_DOT_GRID = 5;

// Alpha coverage of assets/harness/<name>.svg drawn at w x h device pixels, rows top-down.
// False when the asset is missing or the platform cannot render SVG.
bool rasterize_harness_icon(std::string_view name, uint32_t w, uint32_t h, std::vector<uint8_t>& alpha);
// Path of a font shipped in assets/fonts.
std::string bundled_font_path(std::string_view file);

class FontAtlas {
public:
    FontAtlas();
    ~FontAtlas();

    FontAtlas(const FontAtlas&) = delete;
    FontAtlas& operator=(const FontAtlas&) = delete;
    FontAtlas(FontAtlas&&) = delete;
    FontAtlas& operator=(FontAtlas&&) = delete;

    void set_raster_scale(float scale) noexcept;
    float raster_scale() const noexcept;

    // pos is the logical top-left of the line's typographic bounds. Glyph
    // commands use the same top-left logical coordinate system as quads.
    void shape_and_emit(
        std::string_view utf8,
        Point pos,
        float size_px,
        Color color,
        FontStyle style,
        Rect clip,
        std::vector<GlyphCmd>& out);

    Size measure_text(std::string_view utf8, float size_px, FontStyle style);
    float line_height(float size_px, FontStyle style);
    size_t char_offset_at_x(std::string_view utf8, float size_px, FontStyle style, float x);
    std::vector<ByteSpan> wrap_text(
        std::string_view utf8,
        float max_width,
        float size_px,
        FontStyle style);

    // Emits assets/harness/<name>.svg as a color-tinted mask centered in rect.
    bool emit_icon(std::string_view name, Rect rect, Color color, Rect clip, std::vector<GlyphCmd>& out);

    // Staged pixel patches drained by the Metal renderer into MTLStorageModeShared
    // textures (no duplicate full-atlas CPU shadow copy).
    struct AtlasPatch {
        uint32_t x = 0;
        uint32_t y = 0;
        uint32_t w = 0;
        uint32_t h = 0;
        uint32_t byte_offset = 0;
    };

    // Disabled by default so headless tests accumulate zero pixel staging bytes.
    void set_gpu_upload_enabled(bool enabled) noexcept;

    uint64_t version() const noexcept;
    uint64_t alpha_epoch() const noexcept;
    uint32_t width() const noexcept;
    uint32_t height() const noexcept;
    void drain_alpha_uploads(std::vector<AtlasPatch>& patches, std::vector<uint8_t>& bytes);

    // Emoji: a dynamically grown RGBA atlas, 0x0 until the first one is drawn.
    static constexpr uint32_t MAX_COLOR_SIZE = 1024;
    uint32_t color_width() const noexcept;
    uint32_t color_height() const noexcept;
    uint64_t color_version() const noexcept;
    uint64_t color_epoch() const noexcept;
    void drain_color_uploads(std::vector<AtlasPatch>& patches, std::vector<uint8_t>& bytes);

    void release_unused_memory();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct DecodedImage {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t orig_width = 0;
    uint32_t orig_height = 0;
    std::vector<uint8_t> rgba;  // premultiplied RGBA8, top-down
};

bool decode_base64_image(std::string_view data_base64, uint32_t max_dim, DecodedImage& out);

class ImageCache {
public:
    struct PendingUpload {
        uint32_t texture_id = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        std::vector<uint8_t> rgba;
    };

    void set_gpu_upload_enabled(bool enabled) noexcept { gpu_upload_enabled_ = enabled; }
    bool resolve(uint64_t cache_key,
                 std::string_view data_base64,
                 uint32_t max_dim,
                 uint64_t frame,
                 uint32_t& out_tex_id,
                 uint32_t& out_w,
                 uint32_t& out_h,
                 uint32_t& out_orig_w,
                 uint32_t& out_orig_h);
    void drain_uploads(std::vector<PendingUpload>& out);
    void drain_evictions(std::vector<uint32_t>& out);
    void release_unused_memory(uint64_t current_frame);

private:
    static constexpr size_t kMaxTextures = 32;
    static constexpr size_t kMaxGpuBytes = 32 * 1024 * 1024;
    static constexpr size_t kMaxFailedEntries = 128;

    struct Entry {
        uint32_t texture_id = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t orig_width = 0;
        uint32_t orig_height = 0;
        size_t bytes = 0;
        uint64_t last_frame = 0;
        bool failed = false;
    };

    void evict_entry(uint64_t key, Entry& entry);
    void evict_lru_for(size_t incoming_bytes, uint64_t current_frame);

    bool gpu_upload_enabled_ = false;
    uint32_t next_texture_id_ = 1;
    size_t live_textures_ = 0;
    size_t gpu_bytes_ = 0;
    size_t failed_entries_ = 0;
    std::unordered_map<uint64_t, Entry> entries_;
    std::vector<PendingUpload> pending_uploads_;
    std::vector<uint32_t> pending_evictions_;
};

struct DrawBatch {
    enum class Kind : uint8_t { Quads, Glyphs, Glass, Sprite };
    Kind kind = Kind::Quads;
    uint32_t start = 0;
    uint32_t count = 0;
    uint32_t texture_id = 0;
};

class MetalRenderer {
public:
    virtual ~MetalRenderer() = default;

    virtual bool valid() const noexcept = 0;
    virtual bool render(
        const FrameArena& arena,
        const std::vector<DrawBatch>& batches,
        FontAtlas& atlas,
        ImageCache& images,
        Size viewport,
        float scale_factor) = 0;
    virtual void release_unused_memory() = 0;
};

class ArenaRenderer final : public IRenderer {
public:
    explicit ArenaRenderer(
        Size viewport = {},
        float scale_factor = 1.f,
        ThemeVariant variant = ThemeVariant::Dark);
    ~ArenaRenderer() override = default;

    void begin_frame(Size viewport);
    void set_scale_factor(float scale) noexcept;
    void set_animation_time(float seconds) noexcept;
    void release_unused_memory();

    FrameArena& arena() noexcept { return arena_; }
    const FrameArena& arena() const noexcept { return arena_; }
    const std::vector<DrawBatch>& batches() const noexcept { return batches_; }
    FontAtlas& atlas() noexcept { return atlas_; }
    const FontAtlas& atlas() const noexcept { return atlas_; }
    ImageCache& images() noexcept { return images_; }
    const ImageCache& images() const noexcept { return images_; }

    const Theme& theme() const noexcept override { return theme_; }
    void set_theme(ThemeVariant variant) override;
    void set_theme_resolved(const Theme& resolved) override;
    Size viewport() const noexcept override { return viewport_; }
    float scale_factor() const noexcept override { return scale_factor_; }
    float animation_time() const noexcept override { return animation_time_; }

    void push_clip(Rect r) override;
    void pop_clip() override;
    Rect current_clip() const noexcept override;
    void push_alpha(float alpha) override;
    void pop_alpha() override;
    void push_translate(Point offset) override;
    void pop_translate() override;

    void push_quad(
        Rect bounds,
        Color fill,
        float radius = 0.f,
        float border_width = 0.f,
        Color border = {},
        float shadow_blur = 0.f) override;
    void push_quad_radii(
        Rect bounds,
        Color fill,
        Radii radii,
        float border_width = 0.f,
        Color border = {},
        float shadow_blur = 0.f) override;
    void push_ring(
        Rect bounds,
        float stroke_width,
        Color track_color,
        Color arc_color,
        float progress_01) override;
    void push_line(Point a, Point b, float thickness, Color color) override;
    void push_surface(
        Rect bounds,
        Color fill_top,
        Color fill_bottom,
        Radii radii,
        float border_width = 0.f,
        Color border = {},
        float top_highlight_alpha = 0.f,
        float shadow_blur = 0.f,
        Color glow_color = {}) override;
    void push_glass(Rect bounds, Color tint, float radius, Color border, float shadow_blur = 0.f) override;
    void push_radial_glow(Rect bounds, Color center_color) override;
    void push_dot_grid(
        Rect bounds,
        Color dot_color,
        float spacing = 22.f,
        float dot_radius = 1.0f) override;
    float animate_value(uint64_t key, float target, float speed = 16.f) override;
    float animate_value_from(
        uint64_t key,
        float target,
        float initial,
        float speed = 16.f) override;
    void request_animation_tick() override { continuous_animation_ = true; }
    void request_caret_tick() override { caret_animation_ = true; }
    bool has_active_transitions() const noexcept { return has_active_transitions_; }
    bool has_continuous_animation() const noexcept {
        return continuous_animation_ || caret_animation_;
    }
    bool has_active_continuous_animation() const noexcept { return continuous_animation_; }
    bool has_caret_animation() const noexcept { return caret_animation_; }

    void push_text(
        std::string_view utf8,
        Point pos,
        float size_px,
        Color color,
        FontStyle style = FontStyle::Ui) override;
    void push_shimmer_text(
        std::string_view utf8,
        Point pos,
        float size_px,
        Color base_color,
        Color peak_color,
        float sweep_x,
        float sweep_width,
        FontStyle style = FontStyle::Ui) override;
    void push_clipped_text(
        std::string_view utf8,
        Rect box,
        float size_px,
        Color color,
        FontStyle style = FontStyle::Ui,
        bool center_v = true) override;

    Size measure_text(
        std::string_view utf8,
        float size_px,
        FontStyle style = FontStyle::Ui) override;
    float line_height(float size_px, FontStyle style = FontStyle::Ui) override;
    size_t char_offset_at_x(
        std::string_view utf8,
        float size_px,
        FontStyle style,
        float x) override;
    std::vector<ByteSpan> wrap_text(
        std::string_view utf8,
        float max_width,
        float size_px,
        FontStyle style = FontStyle::Ui) override;

    void draw_icon(IconId id, Rect bounds, Color color, float phase = 0.f) override;
    void draw_provider_badge(
        std::string_view provider_id,
        Rect bounds,
        Color fallback_accent) override;
    bool draw_image(
        uint64_t image_key,
        std::string_view data_base64,
        Rect bounds,
        float radius = 0.f,
        bool cover = true,
        uint32_t max_decode_px = 256,
        ImageMetrics* out_metrics = nullptr) override;

private:
    FrameArena arena_;
    std::vector<DrawBatch> batches_;
    FontAtlas atlas_;
    ImageCache images_;
    Theme theme_;
    Size viewport_;
    float scale_factor_ = 1.f;
    float animation_time_ = 0.f;
    float prev_anim_time_ = 0.f;
    float dt_ = 0.f;
    uint64_t frame_counter_ = 0;
    bool has_active_transitions_ = false;
    bool continuous_animation_ = false;
    bool caret_animation_ = false;
    struct AnimEntry {
        float value = 0.f;
        uint64_t last_frame = 0;
    };
    std::unordered_map<uint64_t, AnimEntry> anim_values_;
    std::vector<float> alpha_stack_{1.f};
    std::vector<Point> translate_stack_{Point{0.f, 0.f}};

    float layer_alpha() const noexcept { return alpha_stack_.back(); }
    Point layer_offset() const noexcept { return translate_stack_.back(); }
    Color layer_color(Color c) const noexcept;
    Rect layer_rect(Rect r) const noexcept;
    Point layer_point(Point p) const noexcept;
    void emit_quad_radii(
        Rect bounds,
        Color fill,
        Radii radii,
        float border_width,
        Color border,
        float shadow_blur) noexcept;
    void record_batch(DrawBatch::Kind kind, uint32_t start, uint32_t count, uint32_t texture_id = 0) noexcept;
};

namespace detail {
void draw_icon(IRenderer& renderer, IconId id, Rect bounds, Color color, float phase);
}  // namespace detail

}  // namespace greencode::ui
