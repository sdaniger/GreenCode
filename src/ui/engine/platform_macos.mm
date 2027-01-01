#include "internal.hpp"

#include "greencode/core/crypto.hpp"

#import <AVFoundation/AVFoundation.h>
#import <AVKit/AVKit.h>
#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <WebKit/WebKit.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>

#include <poll.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <malloc/malloc.h>
#include <sstream>
#include <string>
#include <utility>

@class GCAppDelegate;
@class GCAccessibilityElement;
@class GCBrowserNavDelegate;
@class GCMetalView;
@class GCWindow;
@class GCWindowDelegate;

namespace greencode::ui {
namespace {

const char* kMetalSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct QuadCmd {
    float4 bounds;
    float4 clip;
    float4 fill;
    float4 fill_bottom;
    float4 border;
    float4 glow_color;
    float4 radii;
    float border_width;
    float shadow_blur;
    float ring_progress;
    uint kind;
};

struct GlyphCmd {
    float4 bounds;
    float4 uv;
    float4 clip;
    float4 color;
};

struct SpriteCmd {
    float4 bounds;
    float4 uv;
    float4 clip;
    float4 tint;
    float radius;
    uint texture_id;
    uint pad0;
    uint pad1;
};

struct Uniforms {
    float4 viewport_scale;
};

struct QuadOut {
    float4 position [[position]];
    float2 point;
    float2 center;
    float2 half_size;
    float4 fill;
    float4 fill_bottom;
    float4 border;
    float4 glow_color;
    float4 radii;
    float4 clip;
    float border_width;
    float shadow_blur;
    float ring_progress;
    float kind;
    float2 segment_a;
    float2 segment_b;
    float4 rect_bounds;
};

struct GlyphOut {
    float4 position [[position]];
    float2 point;
    float2 uv;
    float4 clip;
    float4 color;
};

struct SpriteOut {
    float4 position [[position]];
    float2 point;
    float2 center;
    float2 half_size;
    float2 uv;
    float4 clip;
    float4 tint;
    float radius;
};

float2 unit_corner(uint vertex_index) {
    switch (vertex_index) {
        case 0: return float2(0.0, 0.0);
        case 1: return float2(1.0, 0.0);
        case 2: return float2(0.0, 1.0);
        case 3: return float2(0.0, 1.0);
        case 4: return float2(1.0, 0.0);
        default: return float2(1.0, 1.0);
    }
}

float4 logical_to_clip(float2 point, constant Uniforms& uniforms) {
    float2 pixel = point * uniforms.viewport_scale.z;
    float2 ndc = pixel / max(uniforms.viewport_scale.xy, float2(1.0)) * 2.0 - 1.0;
    ndc.y = -ndc.y;
    return float4(ndc, 0.0, 1.0);
}

vertex QuadOut quad_vertex(
    uint vertex_id [[vertex_id]],
    uint instance_id [[instance_id]],
    const device QuadCmd* commands [[buffer(0)]],
    constant Uniforms& uniforms [[buffer(1)]]) {
    const device QuadCmd& command = commands[instance_id];
    const float2 corner = unit_corner(vertex_id);
    QuadOut out;
    out.fill = command.fill;
    out.fill_bottom = command.fill_bottom;
    out.border = command.border;
    out.glow_color = command.glow_color;
    out.radii = command.radii;
    out.clip = command.clip;
    out.border_width = command.border_width;
    out.shadow_blur = command.shadow_blur;
    out.ring_progress = command.ring_progress;
    out.kind = float(command.kind);
    out.segment_a = float2(0.0);
    out.segment_b = float2(0.0);
    out.rect_bounds = float4(command.bounds.x, command.bounds.y,
                             max(command.bounds.z, 1.0), max(command.bounds.w, 1.0));

    if (command.kind == 2) {
        const float2 a = command.bounds.xy;
        const float2 b = command.bounds.zw;
        const float expand = command.border_width * 0.5 + 2.0;
        const float2 low = min(a, b) - expand;
        const float2 high = max(a, b) + expand;
        out.point = mix(low, high, corner);
        out.center = (low + high) * 0.5;
        out.half_size = (high - low) * 0.5;
        out.segment_a = a;
        out.segment_b = b;
    } else if (command.kind == 4 || command.kind == 5) {
        const float2 low = command.bounds.xy;
        const float2 high = command.bounds.xy + command.bounds.zw;
        out.point = mix(low, high, corner);
        out.center = command.bounds.xy + command.bounds.zw * 0.5;
        out.half_size = command.bounds.zw * 0.5;
    } else {
        const float expand = command.kind == 1
            ? command.border_width * 0.5 + 2.0
            : command.shadow_blur * 2.2 + max(2.0, command.border_width + 2.0);
        const float2 low = command.bounds.xy - expand;
        const float2 high = command.bounds.xy + command.bounds.zw + expand;
        out.point = mix(low, high, corner);
        out.center = command.bounds.xy + command.bounds.zw * 0.5;
        out.half_size = command.bounds.zw * 0.5;
    }
    out.position = logical_to_clip(out.point, uniforms);
    return out;
}

float rounded_box_distance(float2 point, float2 half_size, float4 radii) {
    const float2 b = max(half_size, float2(0.0));
    float radius = point.x < 0.0
        ? (point.y < 0.0 ? radii.x : radii.w)
        : (point.y < 0.0 ? radii.y : radii.z);
    radius = clamp(radius, 0.0, min(b.x, b.y));
    const float2 q = abs(point) - b + radius;
    return length(max(q, float2(0.0))) + min(max(q.x, q.y), 0.0) - radius;
}

float segment_distance(float2 point, float2 a, float2 b) {
    const float2 pa = point - a;
    const float2 ba = b - a;
    const float h = clamp(dot(pa, ba) / max(dot(ba, ba), 0.00001), 0.0, 1.0);
    return length(pa - ba * h);
}

float4 premultiplied(float4 color, float mask) {
    const float alpha = color.a * mask;
    return float4(color.rgb * alpha, alpha);
}

float4 over(float4 top, float4 bottom) {
    return top + bottom * (1.0 - top.a);
}

bool outside_clip(float2 point, float4 clip) {
    return clip.z <= 0.0 || clip.w <= 0.0 ||
           point.x < clip.x || point.y < clip.y ||
           point.x > clip.x + clip.z || point.y > clip.y + clip.w;
}

fragment float4 quad_fragment(QuadOut in [[stage_in]]) {
    if (outside_clip(in.point, in.clip)) discard_fragment();
    const float aa = max(0.0001, max(fwidth(in.point.x), fwidth(in.point.y)));
    const float2 p = in.point - in.center;

    if (in.kind > 4.5) {
        const float spacing = max(in.border_width, 4.0);
        const float dot_r = max(in.ring_progress, 0.4);
        const float2 local = in.point - in.rect_bounds.xy;
        const float2 cell = fract(local / spacing) * spacing - spacing * 0.5;
        const float dot_d = length(cell) - dot_r;
        const float dot_mask = 1.0 - smoothstep(-aa, aa, dot_d);
        const float2 np = p / max(in.half_size, float2(1.0));
        const float vignette = smoothstep(1.02, 0.18, length(np));
        return premultiplied(in.fill, dot_mask * vignette);
    }

    if (in.kind > 3.5) {
        const float2 np = p / max(in.half_size, float2(1.0));
        const float d = length(np);
        const float m = pow(clamp(1.0 - d, 0.0, 1.0), 2.2);
        return premultiplied(in.fill, m);
    }

    if (in.kind > 1.5 && in.kind < 2.5) {
        const float distance = segment_distance(in.point, in.segment_a, in.segment_b);
        const float half_stroke = in.border_width * 0.5;
        const float mask = 1.0 - smoothstep(half_stroke - aa, half_stroke + aa, distance);
        return premultiplied(in.fill, mask);
    }

    if (in.kind > 0.5 && in.kind < 1.5) {
        const float radius = max(0.0, min(in.half_size.x, in.half_size.y) -
                                      in.border_width * 0.5 - 1.0);
        const float distance = abs(length(p) - radius) - in.border_width * 0.5;
        const float ring_mask = 1.0 - smoothstep(-aa, aa, distance);
        float angle = atan2(p.x, -p.y);
        if (angle < 0.0) angle += 2.0 * M_PI_F;
        const float progress = clamp(in.ring_progress, 0.0, 1.0);
        const float arc_angle = progress * 2.0 * M_PI_F;
        const float angular_aa = aa / max(radius, 1.0);
        float arc_mask = smoothstep(-angular_aa, angular_aa, arc_angle - angle);
        if (progress <= 0.0) arc_mask = 0.0;
        if (progress >= 1.0) arc_mask = 1.0;
        float4 result = premultiplied(in.fill, ring_mask);
        result = over(premultiplied(in.border, ring_mask * arc_mask), result);
        return result;
    }

    const float distance = rounded_box_distance(p, in.half_size, in.radii);
    const float outer_mask = 1.0 - smoothstep(-aa, aa, distance);
    // Layer alpha reaches here through fill/border alpha; use it to fade the
    // black drop shadow and top sheen together with the surface itself.
    const float content_alpha = clamp(max(max(in.fill.a, in.fill_bottom.a), in.border.a), 0.0, 1.0);
    float4 result = float4(0.0);
    if (in.shadow_blur > 0.0) {
        if (in.glow_color.a > 0.0) {
            const float gd = max(distance, 0.0);
            const float gm = exp(-pow(gd / max(in.shadow_blur * 0.45, 0.5), 1.55));
            result = premultiplied(in.glow_color, gm * (1.0 - outer_mask * 0.85));
        } else {
            const float ad = max(rounded_box_distance(
                p - float2(0.0, in.shadow_blur * 0.28), in.half_size, in.radii), 0.0);
            const float am = exp(-pow(ad / max(in.shadow_blur * 0.55, 1.0), 1.6)) * 0.11;
            const float cd = max(rounded_box_distance(
                p - float2(0.0, min(2.0, in.shadow_blur * 0.12)), in.half_size, in.radii), 0.0);
            const float cm = exp(-pow(cd / max(in.shadow_blur * 0.16, 0.8), 1.8)) * 0.04;
            result = premultiplied(float4(0.0, 0.0, 0.0, 1.0),
                                   clamp(am + cm, 0.0, 0.26) * content_alpha);
        }
    }
    const float v = clamp((in.point.y - in.rect_bounds.y) / max(in.rect_bounds.w, 1.0), 0.0, 1.0);
    const float4 surface_fill = in.kind > 2.5 ? mix(in.fill, in.fill_bottom, v) : in.fill;
    result = over(premultiplied(surface_fill, outer_mask), result);
    if (in.kind > 2.5 && in.ring_progress > 0.0) {
        const float bw = max(in.border_width, 0.5);
        const float rim_outer = 1.0 - smoothstep(-aa, aa, distance + bw);
        const float rim_inner = 1.0 - smoothstep(-aa, aa, distance + bw + 1.0);
        const float rim_band = max(0.0, rim_outer - rim_inner);
        const float top_edge = smoothstep(0.10, 0.0, v);
        const float spec_a = clamp(in.ring_progress * rim_band * top_edge * content_alpha, 0.0, 0.14);
        result = over(float4(spec_a, spec_a, spec_a, spec_a), result);
    }
    if (in.border_width > 0.0 && in.border.a > 0.0) {
        const float inner_mask = 1.0 - smoothstep(-aa, aa, distance + in.border_width);
        const float border_mask = outer_mask * (1.0 - inner_mask);
        result = over(premultiplied(in.border, border_mask), result);
    }
    return result;
}

vertex GlyphOut glyph_vertex(
    uint vertex_id [[vertex_id]],
    uint instance_id [[instance_id]],
    const device GlyphCmd* commands [[buffer(0)]],
    constant Uniforms& uniforms [[buffer(1)]]) {
    const device GlyphCmd& command = commands[instance_id];
    const float2 corner = unit_corner(vertex_id);
    GlyphOut out;
    out.point = command.bounds.xy + corner * command.bounds.zw;
    out.uv = mix(command.uv.xy, command.uv.zw, corner);
    out.clip = command.clip;
    out.color = command.color;
    out.position = logical_to_clip(out.point, uniforms);
    return out;
}

fragment float4 glyph_fragment(
    GlyphOut in [[stage_in]],
    texture2d<float> atlas [[texture(0)]],
    texture2d<float> color_atlas [[texture(1)]],
    sampler atlas_sampler [[sampler(0)]]) {
    if (outside_clip(in.point, in.clip)) discard_fragment();
    if (in.uv.x >= 2.0) return color_atlas.sample(atlas_sampler, in.uv - float2(2.0, 0.0)) * in.color.a;
    float coverage = atlas.sample(atlas_sampler, in.uv).r;
    // Chromium lifts the soft edges of light text: 13% more ink than the bare
    // coverage, measured on Synara's 13px labels.
    const float luma = dot(in.color.rgb, float3(0.2126, 0.7152, 0.0722));
    coverage = pow(coverage, mix(1.0, 0.6, smoothstep(0.35, 0.85, luma)));
    const float alpha = coverage * in.color.a;
    return float4(in.color.rgb * alpha, alpha);
}

vertex SpriteOut sprite_vertex(
    uint vertex_id [[vertex_id]],
    uint instance_id [[instance_id]],
    const device SpriteCmd* commands [[buffer(0)]],
    constant Uniforms& uniforms [[buffer(1)]]) {
    const device SpriteCmd& command = commands[instance_id];
    const float2 corner = unit_corner(vertex_id);
    SpriteOut out;
    out.point = command.bounds.xy + corner * command.bounds.zw;
    out.center = command.bounds.xy + command.bounds.zw * 0.5;
    out.half_size = command.bounds.zw * 0.5;
    out.uv = mix(command.uv.xy, command.uv.zw, corner);
    out.clip = command.clip;
    out.tint = command.tint;
    out.radius = command.radius;
    out.position = logical_to_clip(out.point, uniforms);
    return out;
}

fragment float4 sprite_fragment(
    SpriteOut in [[stage_in]],
    texture2d<float> img [[texture(0)]],
    sampler img_sampler [[sampler(0)]]) {
    if (outside_clip(in.point, in.clip)) discard_fragment();
    const float aa = max(0.0001, max(fwidth(in.point.x), fwidth(in.point.y)));
    const float distance = rounded_box_distance(in.point - in.center, in.half_size, float4(in.radius));
    const float mask = 1.0 - smoothstep(-aa, aa, distance);
    if (mask <= 0.0001) discard_fragment();
    const float4 tex = img.sample(img_sampler, in.uv);
    const float a = in.tint.a * mask;
    return float4(tex.rgb * in.tint.rgb * a, tex.a * a);
}

vertex float4 blur_vertex(uint vertex_id [[vertex_id]]) {
    return float4(unit_corner(vertex_id) * 2.0 - 1.0, 0.0, 1.0);
}

// step.xy: texel offset, step.zw: 1 / target size. A zero offset is a plain
// bilinear downsample; otherwise one axis of a sigma-5 gaussian.
fragment float4 blur_fragment(
    float4 position [[position]],
    constant float4& step [[buffer(0)]],
    texture2d<float> source [[texture(0)]],
    sampler linear_sampler [[sampler(0)]]) {
    const float2 uv = position.xy * step.zw;
    if (all(step.xy == float2(0.0))) {
        const float2 o = step.zw * 0.25;
        return 0.25 * (source.sample(linear_sampler, uv + float2(-o.x, -o.y)) +
                       source.sample(linear_sampler, uv + float2(o.x, -o.y)) +
                       source.sample(linear_sampler, uv + float2(-o.x, o.y)) +
                       source.sample(linear_sampler, uv + o));
    }
    float4 sum = float4(0.0);
    float weight = 0.0;
    for (int i = -12; i <= 12; ++i) {
        const float w = exp(-float(i * i) / 50.0);
        sum += source.sample(linear_sampler, uv + step.xy * float(i)) * w;
        weight += w;
    }
    return sum / weight;
}

// `cover` replaces what lies beneath instead of mixing with it, so sharp text
// never shows through where the window itself is translucent.
struct GlassOut {
    float4 color [[color(0), index(0)]];
    float4 cover [[color(0), index(1)]];
};

fragment GlassOut glass_fragment(
    QuadOut in [[stage_in]],
    constant Uniforms& uniforms [[buffer(1)]],
    texture2d<float> backdrop [[texture(0)]],
    texture2d<float> near_backdrop [[texture(1)]],
    sampler linear_sampler [[sampler(0)]]) {
    if (outside_clip(in.point, in.clip)) discard_fragment();
    const float aa = max(0.0001, max(fwidth(in.point.x), fwidth(in.point.y)));
    const float2 p = in.point - in.center;
    const float distance = rounded_box_distance(p, in.half_size, in.radii);
    const float mask = 1.0 - smoothstep(-aa, aa, distance);
    // The rim bends in light from just outside the pane, like the edge of a lens.
    const float2 slope = float2(dfdx(distance), dfdy(distance));
    const float2 normal = slope / max(length(slope), 0.0001);
    const float rim = pow(1.0 - smoothstep(0.0, 13.0, -distance), 2.0);
    const float2 bent = in.position.xy + normal * rim * 12.0 * uniforms.viewport_scale.z;
    const float2 uv = bent / uniforms.viewport_scale.xy;
    float4 base = mix(backdrop.sample(linear_sampler, uv), near_backdrop.sample(linear_sampler, uv), rim * 0.6);
    const float luma = dot(base.rgb, float3(0.2126, 0.7152, 0.0722));
    base.rgb = clamp(mix(float3(luma), base.rgb, 1.4), 0.0, base.a);
    float4 result = over(premultiplied(in.fill, 1.0 - rim * 0.35), base) * mask;
    // Lit from the upper left, with a fainter glint on the far side.
    const float facing = dot(normal, float2(-0.5, -0.866));
    const float lit = pow(max(facing, 0.0), 2.0) + 0.35 * pow(max(-facing, 0.0), 3.0);
    result = over(float4(rim * lit * 0.07 * mask), result);
    const float inner = 1.0 - smoothstep(-aa, aa, distance + in.border_width);
    result = over(premultiplied(in.border, mask * (1.0 - inner)), result);
    result = over(float4(mask * (1.0 - inner) * lit * 0.26), result);
    float cover = mask;
    if (in.shadow_blur > 0.0) {
        const float d = max(rounded_box_distance(
            p - float2(0.0, in.shadow_blur * 0.3), in.half_size, in.radii), 0.0);
        const float shade = exp(-pow(d / max(in.shadow_blur * 0.6, 1.0), 1.5)) *
            (in.fill.r > 0.5 ? 0.07 : 0.13);  // a light pane needs less to lift off
        result += float4(0.0, 0.0, 0.0, shade) * (1.0 - mask);
        cover += shade * (1.0 - mask);
    }
    return {result * in.ring_progress, float4(cover * in.ring_progress)};
}
)MSL";

struct alignas(16) MetalUniforms {
    float viewport_w;
    float viewport_h;
    float scale;
    float padding;
};

id<MTLRenderPipelineState> make_pipeline(
    id<MTLDevice> device,
    id<MTLLibrary> library,
    NSString* vertex_name,
    NSString* fragment_name,
    bool blend = true,
    bool cover = false) {
    id<MTLFunction> vertex = [library newFunctionWithName:vertex_name];
    id<MTLFunction> fragment = [library newFunctionWithName:fragment_name];
    if (!vertex || !fragment) return nil;

    MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = vertex;
    descriptor.fragmentFunction = fragment;
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    descriptor.colorAttachments[0].blendingEnabled = blend ? YES : NO;
    descriptor.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    descriptor.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    descriptor.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
    descriptor.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    descriptor.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    descriptor.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;

    if (cover) {
        descriptor.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSource1Alpha;
        descriptor.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSource1Alpha;
    }

    NSError* error = nil;
    id<MTLRenderPipelineState> pipeline =
        [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    if (!pipeline) NSLog(@"GreenCode Metal pipeline error: %@", error);
    return pipeline;
}

class MacMetalRenderer final : public MetalRenderer {
public:
    MacMetalRenderer(id<MTLDevice> device, CAMetalLayer* layer)
        : device_(device), layer_(layer) {
        command_queue_ = [device_ newCommandQueue];
        NSString* source = [NSString stringWithUTF8String:kMetalSource];
        NSError* error = nil;
        id<MTLLibrary> library =
            [device_ newLibraryWithSource:source options:nil error:&error];
        if (!library) {
            NSLog(@"GreenCode Metal shader error: %@", error);
            return;
        }
        quad_pipeline_ = make_pipeline(device_, library, @"quad_vertex", @"quad_fragment");
        glyph_pipeline_ = make_pipeline(device_, library, @"glyph_vertex", @"glyph_fragment");
        sprite_pipeline_ = make_pipeline(device_, library, @"sprite_vertex", @"sprite_fragment");
        glass_pipeline_ = make_pipeline(device_, library, @"quad_vertex", @"glass_fragment", true, true);
        blur_pipeline_ = make_pipeline(device_, library, @"blur_vertex", @"blur_fragment", false);

        MTLSamplerDescriptor* sampler_descriptor = [MTLSamplerDescriptor new];
        sampler_descriptor.minFilter = MTLSamplerMinMagFilterLinear;
        sampler_descriptor.magFilter = MTLSamplerMinMagFilterLinear;
        sampler_descriptor.mipFilter = MTLSamplerMipFilterNotMipmapped;
        sampler_descriptor.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sampler_descriptor.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sampler_ = [device_ newSamplerStateWithDescriptor:sampler_descriptor];

        frame_sem_ = dispatch_semaphore_create(2);
        for (int i = 0; i < 2; ++i) {
            uniform_buffers_[i] = [device_ newBufferWithLength:sizeof(MetalUniforms)
                                                       options:MTLResourceStorageModeShared];
            quad_capacities_[i] = kInitialQuadBytes;
            glyph_capacities_[i] = kInitialGlyphBytes;
            sprite_capacities_[i] = kInitialSpriteBytes;
            quad_buffers_[i] = [device_ newBufferWithLength:quad_capacities_[i]
                                                    options:MTLResourceStorageModeShared];
            glyph_buffers_[i] = [device_ newBufferWithLength:glyph_capacities_[i]
                                                     options:MTLResourceStorageModeShared];
            sprite_buffers_[i] = [device_ newBufferWithLength:sprite_capacities_[i]
                                                      options:MTLResourceStorageModeShared];
        }
    }

    ~MacMetalRenderer() override {
        quad_pipeline_ = nil;
        glyph_pipeline_ = nil;
        sprite_pipeline_ = nil;
        glass_pipeline_ = nil;
        blur_pipeline_ = nil;
        for (auto& texture : blur_textures_) texture = nil;
        image_textures_.clear();
        sampler_ = nil;
        atlas_texture_ = nil;
        color_texture_ = nil;
        for (int i = 0; i < 2; ++i) {
            uniform_buffers_[i] = nil;
            quad_buffers_[i] = nil;
            glyph_buffers_[i] = nil;
            sprite_buffers_[i] = nil;
        }
        command_queue_ = nil;
        layer_ = nil;
        device_ = nil;
    }

    bool valid() const noexcept override {
        return quad_pipeline_ != nil && glyph_pipeline_ != nil && sprite_pipeline_ != nil &&
               glass_pipeline_ != nil && blur_pipeline_ != nil && command_queue_ != nil;
    }

    bool render(
        const FrameArena& arena,
        const std::vector<DrawBatch>& batches,
        FontAtlas& atlas,
        ImageCache& images,
        Size viewport,
        float scale_factor) override {
        return render(arena, batches, atlas, images, viewport, scale_factor, is_dark_);
    }

    bool render(
        const FrameArena& arena,
        const std::vector<DrawBatch>& batches,
        FontAtlas& atlas,
        ImageCache& images,
        Size viewport,
        float scale_factor,
        bool is_dark) {
        is_dark_ = is_dark;
        if (!valid() || viewport.w <= 0.f || viewport.h <= 0.f) return false;
        @autoreleasepool {
            // Wait for an in-flight GPU buffer slot (bounded timeout to never deadlock on teardown)
            if (dispatch_semaphore_wait(frame_sem_, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) != 0) {
                return false;
            }
            // Capture mode draws into its own texture, so it needs no visible window.
            id<CAMetalDrawable> drawable = capture_ ? nil : [layer_ nextDrawable];
            id<MTLTexture> target = drawable ? drawable.texture : nil;
            if (capture_) {
                MTLTextureDescriptor* desc = [MTLTextureDescriptor
                    texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                 width:static_cast<NSUInteger>(viewport.w * scale_factor)
                                                height:static_cast<NSUInteger>(viewport.h * scale_factor)
                                             mipmapped:NO];
                desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                desc.storageMode = MTLStorageModeShared;
                if (!capture_texture_) capture_texture_ = [device_ newTextureWithDescriptor:desc];
                target = capture_texture_;
            }
            if (!target) {
                dispatch_semaphore_signal(frame_sem_);
                return false;
            }

            const uint32_t index = buffer_index_;
            buffer_index_ = 1 - buffer_index_;
            const size_t quad_bytes = arena.quads.size() * sizeof(QuadCmd);
            const size_t glyph_bytes = arena.glyphs.size() * sizeof(GlyphCmd);
            const size_t sprite_bytes = arena.sprites.size() * sizeof(SpriteCmd);
            if (quad_bytes > quad_capacities_[index]) {
                    size_t capacity = quad_capacities_[index];
                    while (capacity < quad_bytes) capacity *= 2;
                    quad_buffers_[index] = [device_ newBufferWithLength:capacity
                                                                options:MTLResourceStorageModeShared];
                    quad_capacities_[index] = capacity;
            }
            if (glyph_bytes > glyph_capacities_[index]) {
                    size_t capacity = glyph_capacities_[index];
                    while (capacity < glyph_bytes) capacity *= 2;
                    glyph_buffers_[index] = [device_ newBufferWithLength:capacity
                                                                 options:MTLResourceStorageModeShared];
                    glyph_capacities_[index] = capacity;
            }
            if (sprite_bytes > sprite_capacities_[index]) {
                    size_t capacity = sprite_capacities_[index];
                    while (capacity < sprite_bytes) capacity *= 2;
                    sprite_buffers_[index] = [device_ newBufferWithLength:capacity
                                                                  options:MTLResourceStorageModeShared];
                    sprite_capacities_[index] = capacity;
            }
            if (quad_bytes > 0) {
                std::memcpy(quad_buffers_[index].contents, arena.quads.data(), quad_bytes);
            }
            if (glyph_bytes > 0) {
                std::memcpy(glyph_buffers_[index].contents, arena.glyphs.data(), glyph_bytes);
            }
            if (sprite_bytes > 0) {
                std::memcpy(sprite_buffers_[index].contents, arena.sprites.data(), sprite_bytes);
            }

            const MetalUniforms uniforms = {
                viewport.w * scale_factor,
                viewport.h * scale_factor,
                scale_factor,
                0.f,
            };
            std::memcpy(uniform_buffers_[index].contents, &uniforms, sizeof(uniforms));
            update_atlas(atlas);
            update_images(images);

            bool has_glass = false;
            for (const DrawBatch& batch : batches) {
                if (batch.kind == DrawBatch::Kind::Glass && batch.count > 0) {
                    has_glass = true;
                    break;
                }
            }
            if (!has_glass && blur_textures_[0] != nil) {
                for (auto& tex : blur_textures_) tex = nil;
            }

            id<MTLCommandBuffer> command_buffer = [command_queue_ commandBuffer];
            if (capture_) draw_stand_in_desktop(command_buffer, target, is_dark);
            encode_scene(command_buffer, target, batches, index);
            dispatch_semaphore_t sem = frame_sem_;
            [command_buffer addCompletedHandler:^(id<MTLCommandBuffer>) {
                dispatch_semaphore_signal(sem);
            }];
            if (drawable) [command_buffer presentDrawable:drawable];
            [command_buffer commit];
            if (capture_) {
                [command_buffer waitUntilCompleted];
                last_gpu_seconds_ = command_buffer.GPUEndTime - command_buffer.GPUStartTime;
            }
            return true;
        }
    }

    void release_unused_memory() override {
        int acquired = 0;
        for (int i = 0; i < 2; ++i) {
            if (dispatch_semaphore_wait(frame_sem_, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) == 0) {
                ++acquired;
            }
        }
        for (auto& tex : blur_textures_) tex = nil;
        if (!capture_) capture_texture_ = nil;
        if (acquired == 2) {
            for (int i = 0; i < 2; ++i) {
                if (quad_capacities_[i] > kInitialQuadBytes) {
                    quad_buffers_[i] = [device_ newBufferWithLength:kInitialQuadBytes
                                                            options:MTLResourceStorageModeShared];
                    quad_capacities_[i] = kInitialQuadBytes;
                }
                if (glyph_capacities_[i] > kInitialGlyphBytes) {
                    glyph_buffers_[i] = [device_ newBufferWithLength:kInitialGlyphBytes
                                                             options:MTLResourceStorageModeShared];
                    glyph_capacities_[i] = kInitialGlyphBytes;
                }
                if (sprite_capacities_[i] > kInitialSpriteBytes) {
                    sprite_buffers_[i] = [device_ newBufferWithLength:kInitialSpriteBytes
                                                              options:MTLResourceStorageModeShared];
                    sprite_capacities_[i] = kInitialSpriteBytes;
                }
            }
        }
        for (int i = 0; i < acquired; ++i) {
            dispatch_semaphore_signal(frame_sem_);
        }
    }

    void sync_released_atlases(const FontAtlas& atlas) {
        if (atlas_epoch_ != atlas.alpha_epoch()) {
            atlas_texture_ = nil;
            atlas_width_ = 0;
            atlas_height_ = 0;
        }
        if (atlas.color_width() == 0 || atlas.color_height() == 0 ||
            color_epoch_ != atlas.color_epoch()) {
            color_texture_ = nil;
            color_width_ = 0;
            color_height_ = 0;
        }
    }

    void set_capture(bool on) noexcept { capture_ = on; }
    double last_gpu_seconds() const noexcept { return last_gpu_seconds_; }

    bool write_capture(const char* path) {
        @autoreleasepool {
            if (!capture_texture_) return false;
            const NSUInteger w = capture_texture_.width;
            const NSUInteger h = capture_texture_.height;
            NSBitmapImageRep* rep = [[NSBitmapImageRep alloc]
                initWithBitmapDataPlanes:nullptr
                              pixelsWide:static_cast<NSInteger>(w)
                              pixelsHigh:static_cast<NSInteger>(h)
                           bitsPerSample:8
                         samplesPerPixel:4
                                hasAlpha:YES
                                isPlanar:NO
                          colorSpaceName:NSDeviceRGBColorSpace
                             bytesPerRow:static_cast<NSInteger>(w * 4)
                            bitsPerPixel:32];
            if (!rep) return false;
            uint8_t* pixels = rep.bitmapData;
            [capture_texture_ getBytes:pixels
                           bytesPerRow:w * 4
                            fromRegion:MTLRegionMake2D(0, 0, w, h)
                           mipmapLevel:0];
            for (size_t i = 0; i < w * h * 4; i += 4) {  // BGRA -> opaque RGBA
                std::swap(pixels[i], pixels[i + 2]);
                pixels[i + 3] = 255;
            }
            NSData* png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
            return png && [png writeToFile:[NSString stringWithUTF8String:path] atomically:YES];
        }
    }

private:
    void encode_scene(id<MTLCommandBuffer> command_buffer,
                      id<MTLTexture> target,
                      const std::vector<DrawBatch>& batches,
                      uint32_t index) {
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = capture_ ? MTLLoadActionLoad : MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
        id<MTLRenderCommandEncoder> encoder =
            [command_buffer renderCommandEncoderWithDescriptor:pass];
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;  // resumes after a blur

        enum class Bound { None, Quads, Glyphs, Sprites };
        Bound bound = Bound::None;
        uint32_t bound_tex = 0;
        for (const DrawBatch& batch : batches) {
            if (batch.count == 0) continue;
            if (batch.kind == DrawBatch::Kind::Glass) {
                [encoder endEncoding];
                encode_blur(command_buffer, target);
                encoder = [command_buffer renderCommandEncoderWithDescriptor:pass];
                [encoder setRenderPipelineState:glass_pipeline_];
                [encoder setVertexBuffer:quad_buffers_[index] offset:0 atIndex:0];
                [encoder setVertexBuffer:uniform_buffers_[index] offset:0 atIndex:1];
                [encoder setFragmentBuffer:uniform_buffers_[index] offset:0 atIndex:1];
                [encoder setFragmentTexture:blur_textures_[1] atIndex:0];
                [encoder setFragmentTexture:blur_textures_[0] atIndex:1];
                [encoder setFragmentSamplerState:sampler_ atIndex:0];
                bound = Bound::None;
                bound_tex = 0;
            } else if (batch.kind == DrawBatch::Kind::Quads) {
                if (bound != Bound::Quads) {
                    [encoder setRenderPipelineState:quad_pipeline_];
                    [encoder setVertexBuffer:quad_buffers_[index] offset:0 atIndex:0];
                    [encoder setVertexBuffer:uniform_buffers_[index] offset:0 atIndex:1];
                    bound = Bound::Quads;
                    bound_tex = 0;
                }
            } else if (batch.kind == DrawBatch::Kind::Glyphs) {
                if (!atlas_texture_) continue;
                if (bound != Bound::Glyphs) {
                    [encoder setRenderPipelineState:glyph_pipeline_];
                    [encoder setVertexBuffer:glyph_buffers_[index] offset:0 atIndex:0];
                    [encoder setVertexBuffer:uniform_buffers_[index] offset:0 atIndex:1];
                    [encoder setFragmentTexture:atlas_texture_ atIndex:0];
                    [encoder setFragmentTexture:color_texture_ ? color_texture_ : atlas_texture_ atIndex:1];
                    [encoder setFragmentSamplerState:sampler_ atIndex:0];
                    bound = Bound::Glyphs;
                    bound_tex = 0;
                }
            } else if (batch.kind == DrawBatch::Kind::Sprite) {
                auto it = image_textures_.find(batch.texture_id);
                if (it == image_textures_.end() || !it->second) continue;
                if (bound != Bound::Sprites) {
                    [encoder setRenderPipelineState:sprite_pipeline_];
                    [encoder setVertexBuffer:sprite_buffers_[index] offset:0 atIndex:0];
                    [encoder setVertexBuffer:uniform_buffers_[index] offset:0 atIndex:1];
                    [encoder setFragmentSamplerState:sampler_ atIndex:0];
                    bound = Bound::Sprites;
                    bound_tex = 0;
                }
                if (bound_tex != batch.texture_id) {
                    [encoder setFragmentTexture:it->second atIndex:0];
                    bound_tex = batch.texture_id;
                }
            }
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                        vertexStart:0
                        vertexCount:6
                      instanceCount:batch.count
                       baseInstance:batch.start];
        }
        [encoder endEncoding];
    }

    // Captures have no desktop behind them; a few soft colours stand in for a
    // wallpaper seen through the window material.
    void draw_stand_in_desktop(id<MTLCommandBuffer> command_buffer, id<MTLTexture> target, bool dark) {
        static const uint8_t kDark[] = {118, 78, 48, 255, 96, 52, 74, 255, 60, 52, 112, 255,
                                        84, 88, 40, 255, 72, 60, 60, 255, 52, 74, 124, 255};
        static const uint8_t kLight[] = {250, 218, 186, 255, 244, 206, 222, 255, 206, 206, 250, 255,
                                         226, 236, 196, 255, 232, 226, 226, 255, 200, 222, 252, 255};
        MTLTextureDescriptor* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:3 height:2 mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> desktop = [device_ newTextureWithDescriptor:desc];
        [desktop replaceRegion:MTLRegionMake2D(0, 0, 3, 2) mipmapLevel:0 withBytes:dark ? kDark : kLight bytesPerRow:12];
        blur_pass(command_buffer, desktop, target, 0.f, 0.f);
    }

    // Leaves a wide blur of `source` in blur_textures_[1]. Working at 1/8 size
    // keeps the cost flat however large the blur radius looks on screen.
    void encode_blur(id<MTLCommandBuffer> command_buffer, id<MTLTexture> source) {
        const NSUInteger w = std::max<NSUInteger>(1, source.width / 8);
        const NSUInteger h = std::max<NSUInteger>(1, source.height / 8);
        if (!blur_textures_[1] || blur_textures_[1].width != w || blur_textures_[1].height != h) {
            for (int i = 0; i < 3; ++i) {
                const NSUInteger grow = i == 0 ? 2 : 1;  // [0] is the 1/4-size step
                MTLTextureDescriptor* desc = [MTLTextureDescriptor
                    texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                 width:w * grow
                                                height:h * grow
                                             mipmapped:NO];
                desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                desc.storageMode = MTLStorageModePrivate;
                blur_textures_[i] = [device_ newTextureWithDescriptor:desc];
            }
        }
        const float tx = 1.f / static_cast<float>(w);
        const float ty = 1.f / static_cast<float>(h);
        blur_pass(command_buffer, source, blur_textures_[0], 0.f, 0.f);
        blur_pass(command_buffer, blur_textures_[0], blur_textures_[1], 0.f, 0.f);
        blur_pass(command_buffer, blur_textures_[1], blur_textures_[2], tx, 0.f);
        blur_pass(command_buffer, blur_textures_[2], blur_textures_[1], 0.f, ty);
    }

    void blur_pass(id<MTLCommandBuffer> command_buffer, id<MTLTexture> from, id<MTLTexture> to,
                   float dx, float dy) {
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = to;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> encoder =
            [command_buffer renderCommandEncoderWithDescriptor:pass];
        const float step[4] = {dx, dy, 1.f / static_cast<float>(to.width),
                               1.f / static_cast<float>(to.height)};
        [encoder setRenderPipelineState:blur_pipeline_];
        [encoder setFragmentBytes:step length:sizeof(step) atIndex:0];
        [encoder setFragmentTexture:from atIndex:0];
        [encoder setFragmentSamplerState:sampler_ atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [encoder endEncoding];
    }

    static constexpr size_t kInitialQuadBytes = 64 * 1024;
    static constexpr size_t kInitialGlyphBytes = 128 * 1024;
    static constexpr size_t kInitialSpriteBytes = 4 * 1024;

    void zero_texture_region(id<MTLTexture> tex, NSUInteger x, NSUInteger y,
                             NSUInteger w, NSUInteger h, NSUInteger bpp) {
        if (!tex || w == 0 || h == 0) return;
        const NSUInteger row_bytes = w * bpp;
        constexpr size_t kChunkTarget = 64 * 1024;
        const NSUInteger rows_per_chunk = std::max<NSUInteger>(
            1, std::min<NSUInteger>(h, kChunkTarget / std::max<NSUInteger>(1, row_bytes)));
        std::vector<uint8_t> zeros(row_bytes * rows_per_chunk, 0);
        for (NSUInteger row = 0; row < h; row += rows_per_chunk) {
            const NSUInteger count = std::min(rows_per_chunk, h - row);
            [tex replaceRegion:MTLRegionMake2D(x, y + row, w, count)
                   mipmapLevel:0
                     withBytes:zeros.data()
                   bytesPerRow:row_bytes];
        }
    }

    void copy_texture_region(id<MTLTexture> src, id<MTLTexture> dst,
                             NSUInteger w, NSUInteger h, NSUInteger bpp) {
        if (!src || !dst || w == 0 || h == 0) return;
        const NSUInteger row_bytes = w * bpp;
        constexpr size_t kChunkTarget = 64 * 1024;
        const NSUInteger rows_per_chunk = std::max<NSUInteger>(
            1, std::min<NSUInteger>(h, kChunkTarget / std::max<NSUInteger>(1, row_bytes)));
        std::vector<uint8_t> buf(row_bytes * rows_per_chunk, 0);
        for (NSUInteger row = 0; row < h; row += rows_per_chunk) {
            const NSUInteger count = std::min(rows_per_chunk, h - row);
            [src getBytes:buf.data()
              bytesPerRow:row_bytes
               fromRegion:MTLRegionMake2D(0, row, w, count)
              mipmapLevel:0];
            [dst replaceRegion:MTLRegionMake2D(0, row, w, count)
                   mipmapLevel:0
                     withBytes:buf.data()
                   bytesPerRow:row_bytes];
        }
    }

    void sync_texture_and_patches(
        id<MTLTexture> __strong& tex,
        uint32_t& cur_w,
        uint32_t& cur_h,
        uint64_t& cur_epoch,
        uint32_t target_w,
        uint32_t target_h,
        uint64_t target_epoch,
        MTLPixelFormat format,
        NSUInteger bpp,
        const std::vector<FontAtlas::AtlasPatch>& patches,
        const std::vector<uint8_t>& bytes) {
        if (target_w == 0 || target_h == 0) {
            tex = nil;
            cur_w = 0;
            cur_h = 0;
            cur_epoch = target_epoch;
            return;
        }
        const bool need_recreate = (tex == nil || cur_epoch != target_epoch);
        const bool need_grow = (!need_recreate && (cur_w != target_w || cur_h != target_h));
        if (need_recreate) {
            MTLTextureDescriptor* desc =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                   width:target_w
                                                                  height:target_h
                                                               mipmapped:NO];
            desc.usage = MTLTextureUsageShaderRead;
            desc.storageMode = MTLStorageModeShared;
            tex = [device_ newTextureWithDescriptor:desc];
            zero_texture_region(tex, 0, 0, target_w, target_h, bpp);
            cur_w = target_w;
            cur_h = target_h;
            cur_epoch = target_epoch;
        } else if (need_grow) {
            MTLTextureDescriptor* desc =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                   width:target_w
                                                                  height:target_h
                                                               mipmapped:NO];
            desc.usage = MTLTextureUsageShaderRead;
            desc.storageMode = MTLStorageModeShared;
            id<MTLTexture> next = [device_ newTextureWithDescriptor:desc];
            const uint32_t copy_w = std::min(cur_w, target_w);
            const uint32_t copy_h = std::min(cur_h, target_h);
            copy_texture_region(tex, next, copy_w, copy_h, bpp);
            if (target_w > copy_w) {
                zero_texture_region(next, copy_w, 0, target_w - copy_w, target_h, bpp);
            }
            if (target_h > copy_h) {
                zero_texture_region(next, 0, copy_h, copy_w, target_h - copy_h, bpp);
            }
            tex = next;
            cur_w = target_w;
            cur_h = target_h;
        }
        if (tex) {
            for (const FontAtlas::AtlasPatch& p : patches) {
                if (p.w == 0 || p.h == 0) continue;
                [tex replaceRegion:MTLRegionMake2D(p.x, p.y, p.w, p.h)
                       mipmapLevel:0
                         withBytes:bytes.data() + p.byte_offset
                       bytesPerRow:p.w * bpp];
            }
        }
    }

    void update_atlas(FontAtlas& atlas) {
        atlas.drain_alpha_uploads(upload_patches_, upload_bytes_);
        sync_texture_and_patches(
            atlas_texture_, atlas_width_, atlas_height_, atlas_epoch_,
            atlas.width(), atlas.height(), atlas.alpha_epoch(),
            MTLPixelFormatR8Unorm, 1, upload_patches_, upload_bytes_);

        atlas.drain_color_uploads(upload_patches_, upload_bytes_);
        sync_texture_and_patches(
            color_texture_, color_width_, color_height_, color_epoch_,
            atlas.color_width(), atlas.color_height(), atlas.color_epoch(),
            MTLPixelFormatRGBA8Unorm, 4, upload_patches_, upload_bytes_);
    }

    void update_images(ImageCache& images) {
        images.drain_evictions(image_evictions_);
        for (uint32_t tid : image_evictions_) {
            image_textures_.erase(tid);
        }
        images.drain_uploads(image_uploads_);
        for (auto& u : image_uploads_) {
            if (u.texture_id == 0 || u.width == 0 || u.height == 0 || u.rgba.empty()) continue;
            MTLTextureDescriptor* desc =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                   width:u.width
                                                                  height:u.height
                                                               mipmapped:NO];
            desc.usage = MTLTextureUsageShaderRead;
            desc.storageMode = MTLStorageModeShared;
            id<MTLTexture> tex = [device_ newTextureWithDescriptor:desc];
            if (!tex) continue;
            [tex replaceRegion:MTLRegionMake2D(0, 0, u.width, u.height)
                   mipmapLevel:0
                     withBytes:u.rgba.data()
                   bytesPerRow:static_cast<NSUInteger>(u.width) * 4];
            image_textures_[u.texture_id] = tex;
        }
        image_uploads_.clear();
    }

    id<MTLDevice> device_ = nil;
    CAMetalLayer* layer_ = nil;
    id<MTLCommandQueue> command_queue_ = nil;
    id<MTLRenderPipelineState> quad_pipeline_ = nil;
    id<MTLRenderPipelineState> glyph_pipeline_ = nil;
    id<MTLRenderPipelineState> sprite_pipeline_ = nil;
    id<MTLSamplerState> sampler_ = nil;
    id<MTLBuffer> uniform_buffers_[2] = {nil, nil};
    dispatch_semaphore_t frame_sem_ = nil;
    id<MTLBuffer> quad_buffers_[2] = {nil, nil};
    id<MTLBuffer> glyph_buffers_[2] = {nil, nil};
    id<MTLBuffer> sprite_buffers_[2] = {nil, nil};
    size_t quad_capacities_[2] = {0, 0};
    size_t glyph_capacities_[2] = {0, 0};
    size_t sprite_capacities_[2] = {0, 0};
    uint32_t buffer_index_ = 0;
    std::unordered_map<uint32_t, id<MTLTexture>> image_textures_;
    std::vector<ImageCache::PendingUpload> image_uploads_;
    std::vector<uint32_t> image_evictions_;
    id<MTLTexture> atlas_texture_ = nil;
    uint64_t atlas_epoch_ = 0;
    id<MTLTexture> color_texture_ = nil;
    uint64_t color_epoch_ = 0;
    uint32_t color_width_ = 0;
    uint32_t color_height_ = 0;
    uint32_t atlas_width_ = 0;
    uint32_t atlas_height_ = 0;
    std::vector<FontAtlas::AtlasPatch> upload_patches_;
    std::vector<uint8_t> upload_bytes_;
    id<MTLRenderPipelineState> glass_pipeline_ = nil;
    id<MTLRenderPipelineState> blur_pipeline_ = nil;
    id<MTLTexture> blur_textures_[3] = {nil, nil, nil};
    id<MTLTexture> capture_texture_ = nil;
    bool capture_ = false;
    double last_gpu_seconds_ = 0.0;
    bool is_dark_ = true;
};

}  // namespace

class MacPlatformWindow final : public PlatformWindow {
public:
    explicit MacPlatformWindow(const WindowConfig& cfg);
    ~MacPlatformWindow() override;

    bool valid() const noexcept { return valid_; }

    void run(
        std::function<void(IRenderer&, Size)> on_render,
        std::function<bool(const InputEvent&)> on_event,
        std::function<void()> on_tick) override;
    void request_redraw() override;
    void set_animating(bool active) override;
    bool reduce_transparency() const override {
        return reduce_transparency_cached_;
    }
    void set_reduce_transparency_cached(bool value) noexcept {
        reduce_transparency_cached_ = value;
    }
    void set_cursor(CursorStyle style) override;
    void set_ime_rect(Rect r) override;
    void discard_ime_marked_text() override;
    void begin_window_drag() override;
    void set_window_title(std::string_view title) override;
    void set_accessibility_nodes(std::vector<AccessibilityNode> nodes) override;
    void invalidate_accessibility_activation() override;
    bool system_is_dark() const override;
    std::string clipboard_get() const override;
    void clipboard_set(std::string_view utf8) override;
    std::optional<ImageAttachment> clipboard_image_get() override;
    std::optional<ImageAttachment> load_image_file(const std::filesystem::path& path) override;
    std::optional<std::string> open_folder_dialog() override;
    std::optional<std::string> open_file_dialog() override;
    void open_url_external(std::string_view url) override;
    void show_media(std::string_view path, Rect rect, bool video) override;
    std::vector<CapturableWindow> list_capturable_windows() override;
    std::optional<ImageAttachment> capture_window_image(uint32_t window_id) override;
    bool voice_recording_active() const override;
    Result<void> start_voice_recording(const std::filesystem::path& output_wav) override;
    Result<std::filesystem::path> stop_voice_recording() override;
    void show_browser(bool visible, Rect rect) override;
    void browser_navigate(std::string_view url) override;
    void browser_back() override;
    void browser_forward() override;
    void browser_reload() override;
    BrowserState browser_state() const override;
    std::optional<ImageAttachment> browser_screenshot() override;
    std::string browser_eval_js(std::string_view script) override;
    void show_screen_frame(const ScreenOverlay& overlay) override;
    void release_unused_memory() override;
    void set_quit_guard(std::function<bool()> may_quit) override { may_quit_ = std::move(may_quit); }
    void quit() override;
    bool running() const noexcept { return running_.load(std::memory_order_acquire); }

    bool handle_event(const InputEvent& event);
    void update_appearance(bool dark, GlassStyle glass = GlassStyle::Frosted);
    void render_frame();
    void run_capture(const char* path);
    void handle_resize(Size size);
    void layout_traffic_lights();
    void wake_event_loop();
    void request_tick() override;
    void on_app_launched();
    void bring_to_front();
    void on_window_visibility_changed(bool visible);

private:
    GCWindow* window_ = nil;
    NSVisualEffectView* vibrancy_view_ = nil;
    GCMetalView* view_ = nil;
    NSView* media_view_ = nil;
    std::string media_path_;
    AVAudioRecorder* audio_recorder_ = nil;
    std::filesystem::path audio_path_;
    WKWebView* browser_view_ = nil;
    GCBrowserNavDelegate* browser_delegate_ = nil;
    std::string pending_browser_url_;
    NSView* screen_host_ = nil;
    NSImageView* screen_image_view_ = nil;
    CAShapeLayer* screen_marker_layer_ = nil;
    uint64_t last_screen_seq_ = 0;
    CGSize last_screen_image_size_ = CGSizeZero;
    GCWindowDelegate* window_delegate_ = nil;
    GCAppDelegate* app_delegate_ = nil;
    NSTimer* tick_timer_ = nil;
    CFRunLoopObserverRef redraw_observer_ = nullptr;
    id<MTLDevice> device_ = nil;
    std::unique_ptr<MacMetalRenderer> metal_renderer_;
    std::unique_ptr<ArenaRenderer> renderer_;
    std::vector<AccessibilityNode> accessibility_nodes_;
    std::function<void(IRenderer&, Size)> on_render_;
    std::function<bool(const InputEvent&)> on_event_;
    std::function<void()> on_tick_;
    std::atomic<bool> running_{false};
    std::function<bool()> may_quit_;
    std::atomic<bool> needs_redraw_{true};
    std::atomic<bool> needs_tick_{false};
    bool valid_ = false;
    bool launched_ = false;
    bool reduce_transparency_cached_ = false;
    id accessibility_observer_ = nil;
    double last_activity_time_ = 0.0;
    bool idle_released_ = false;
    double animation_start_ = 0.0;
    Point last_mouse_position_{};
};

}  // namespace greencode::ui

@interface GCVibrancyView : NSVisualEffectView
@end

@implementation GCVibrancyView
- (NSView*)hitTest:(NSPoint)point {
    return nil;
}
@end

@interface GCWindow : NSWindow
@property(nonatomic, weak) GCMetalView* metalView;
@end

@interface GCMetalView : NSView <NSTextInputClient> {
@private
    NSTimer* _animation_timer;
    NSMutableAttributedString* _marked_text;
    NSRange _marked_range;
    NSRange _selected_range;
    NSRect _ime_rect;
    NSTrackingArea* _tracking_area;
    BOOL _animating;
    BOOL _transition_animating;
    BOOL _continuous_animating;
    BOOL _caret_animating;
    BOOL _key_window;
    BOOL _window_hidden;
    NSTimeInterval _timer_interval;
    NSMutableArray<GCAccessibilityElement*>* _accessibility_elements;
    // Current snapshot membership is keyed by the publisher's stable identifier.
    // These dictionaries are retained across snapshots so unrelated value/focus
    // changes do not invalidate every AX client reference.
    NSMutableDictionary<NSString*, GCAccessibilityElement*>* _accessibility_elements_by_identifier;
    NSMutableDictionary<NSString*, NSValue*>* _accessibility_frames_by_identifier;
    BOOL _accessibility_activation_valid;
    BOOL _accessibility_identity_valid;
    NSSize _accessibility_viewport_size;
    BOOL _accessibility_has_viewport_size;
    // Last focus generation reported to AX clients. This is strong only until
    // the next focus synchronization; membership checks still reject it when
    // it leaves the current tree.
    GCAccessibilityElement* _accessibility_focused_element;
    BOOL _accessibility_posting_focus_notification;
}

@property(nonatomic, assign) void* ownerContext;
@property(nonatomic, strong) NSEvent* lastMouseDownEvent;
- (void)setAnimating:(BOOL)active;
- (void)setTransitionAnimating:(BOOL)active;
- (void)setContinuousAnimating:(BOOL)active;
- (void)setCaretAnimating:(BOOL)active;
- (void)setKeyWindow:(BOOL)key;
- (void)setWindowHidden:(BOOL)hidden;
- (BOOL)hasActiveAnimation;
- (BOOL)isAnimating;
- (void)setImeRect:(NSRect)rect;
- (void)discardMarkedTextState;
- (BOOL)systemIsDark;
- (void)layoutTrafficLights;
- (void)setAccessibilityNodes:(const std::vector<greencode::ui::AccessibilityNode>&)nodes;
- (BOOL)accessibilityElementIsCurrent:(GCAccessibilityElement*)element;
- (id)accessibilityFocusedUIElement;
- (void)updateAccessibilityFocusNotification;
- (void)invalidateAccessibilityActivation;
- (BOOL)accessibilityTree:(NSArray*)elements containsIdentity:(GCAccessibilityElement*)target;
- (GCAccessibilityElement*)currentFocusedAccessibilityElement:(BOOL*)ambiguous;
- (NSUInteger)countFocusedAccessibilityElementsInTree:(NSArray*)elements
                                               result:(GCAccessibilityElement* __strong*)result;
- (GCAccessibilityElement*)accessibilityElementForNode:(const greencode::ui::AccessibilityNode&)node
                                                parent:(id)parent
                                           parentFrame:(greencode::ui::Rect)parentFrame
                                                 index:(NSInteger)index
                                      previousElements:(NSDictionary<NSString*, GCAccessibilityElement*>*)previousElements
                                          nextElements:(NSMutableDictionary<NSString*, GCAccessibilityElement*>*)nextElements
                                            nextFrames:(NSMutableDictionary<NSString*, NSValue*>*)nextFrames
                                         identityValid:(BOOL*)identityValid
                                            allowReuse:(BOOL)allowReuse;
- (BOOL)performAccessibilityPress:(GCAccessibilityElement*)element;
@end

// Virtual elements for the immediate-mode Metal canvas. The view retains the
// top-level elements; each element retains its children and weakly references
// its parent, as required for custom NSAccessibilityElement trees. Elements are
// reused by identifier only while their target, hierarchy, frame, and safety
// capabilities remain compatible.
@interface GCAccessibilityElement : NSAccessibilityElement
@property(nonatomic, weak) GCMetalView* containerView;
// Absolute logical frame in the Metal view's top-left coordinate system.
@property(nonatomic, assign) NSRect logicalFrame;
// An optional publisher target generation (for example, the active session)
// prevents an identifier from being reused for a different logical target.
@property(nonatomic, copy) NSString* targetKey;
@property(nonatomic, assign, getter=isActivatable) BOOL activatable;
@property(nonatomic, assign, getter=isEditable) BOOL editable;
@property(nonatomic, assign, getter=isFocusable) BOOL focusable;
@property(nonatomic, assign) BOOL focused;
// Set only while the publisher is replacing the value from a fresh snapshot.
// External AX writes are not allowed to diverge from the actual composer.
@property(nonatomic, assign) BOOL applyingSnapshot;
@end

@interface GCBrowserNavDelegate : NSObject <WKNavigationDelegate>
@property(nonatomic, assign) void* ownerContext;
@end

@interface GCWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, assign) void* ownerContext;
@end

@interface GCAppDelegate : NSObject <NSApplicationDelegate>
@property(nonatomic, assign) void* ownerContext;
@end

namespace greencode::ui {
namespace {

NSString* string_from_view(std::string_view text) {
    if (text.empty()) return @"";
    NSString* result = [[NSString alloc] initWithBytes:text.data()
                                                length:text.size()
                                              encoding:NSUTF8StringEncoding];
    return result ? result : @"";
}

std::string string_from_ns(NSString* string) {
    const char* utf8 = string ? string.UTF8String : nullptr;
    return utf8 ? std::string(utf8) : std::string();
}

// Shared image normalization for clipboard paste and file attach: decode,
// downscale to at most 2048px on the long edge, emit PNG (or JPEG when the
// PNG would exceed ~3.5MB), and base64-encode for Block::Kind::Image.
constexpr size_t kMaxAttachmentBytes = 3500000;
constexpr double kMaxAttachmentDimension = 2048.0;

std::optional<ImageAttachment> encode_image_attachment(NSImage* image, std::string name) {
    if (!image) return std::nullopt;
    CGImageRef cg_image = [image CGImageForProposedRect:nil context:nil hints:nil];
    if (!cg_image) return std::nullopt;

    const size_t width = CGImageGetWidth(cg_image);
    const size_t height = CGImageGetHeight(cg_image);
    if (width == 0 || height == 0) return std::nullopt;

    NSBitmapImageRep* rep = nil;
    const size_t long_edge = std::max(width, height);
    if (static_cast<double>(long_edge) > kMaxAttachmentDimension) {
        const double scale = kMaxAttachmentDimension / static_cast<double>(long_edge);
        const size_t out_w = std::max<size_t>(1, static_cast<size_t>(std::llround(width * scale)));
        const size_t out_h = std::max<size_t>(1, static_cast<size_t>(std::llround(height * scale)));
        rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr
                                                      pixelsWide:out_w
                                                      pixelsHigh:out_h
                                                   bitsPerSample:8
                                                 samplesPerPixel:4
                                                        hasAlpha:YES
                                                        isPlanar:NO
                                                  colorSpaceName:NSCalibratedRGBColorSpace
                                                     bytesPerRow:0
                                                    bitsPerPixel:0];
        if (!rep) return std::nullopt;
        [NSGraphicsContext saveGraphicsState];
        [NSGraphicsContext setCurrentContext:[NSGraphicsContext graphicsContextWithBitmapImageRep:rep]];
        [[NSColor clearColor] setFill];
        NSRectFill(NSMakeRect(0, 0, static_cast<CGFloat>(out_w), static_cast<CGFloat>(out_h)));
        [image drawInRect:NSMakeRect(0, 0, static_cast<CGFloat>(out_w), static_cast<CGFloat>(out_h))
                 fromRect:NSZeroRect
                operation:NSCompositingOperationSourceOver
                 fraction:1.0];
        [NSGraphicsContext restoreGraphicsState];
    } else {
        rep = [[NSBitmapImageRep alloc] initWithCGImage:cg_image];
        if (!rep) return std::nullopt;
    }

    NSData* png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    if (!png || png.length == 0) return std::nullopt;

    NSData* payload = png;
    std::string mime = "image/png";
    if (png.length > kMaxAttachmentBytes) {
        NSData* jpeg = [rep representationUsingType:NSBitmapImageFileTypeJPEG
                                         properties:@{NSImageCompressionFactor: @0.82}];
        if (jpeg && jpeg.length > 0 && jpeg.length < png.length) {
            payload = jpeg;
            mime = "image/jpeg";
        }
    }

    ImageAttachment attachment;
    attachment.mime_type = std::move(mime);
    attachment.data_base64 = crypto::base64_encode(
        std::span<const uint8_t>(static_cast<const uint8_t*>(payload.bytes), payload.length));
    attachment.name = std::move(name);
    return attachment;
}

uint32_t first_codepoint(NSString* string) {
    if (!string || string.length == 0) return 0;
    const unichar first = [string characterAtIndex:0];
    uint32_t codepoint = first;
    if (first >= 0xd800 && first <= 0xdbff && string.length > 1) {
        const unichar second = [string characterAtIndex:1];
        if (second >= 0xdc00 && second <= 0xdfff) {
            codepoint = 0x10000 + ((first - 0xd800) << 10) + (second - 0xdc00);
        }
    }
    if (codepoint >= 'A' && codepoint <= 'Z') codepoint += 'a' - 'A';
    return codepoint;
}

Modifiers modifiers_from_flags(NSEventModifierFlags flags) {
    Modifiers modifiers;
    modifiers.shift = (flags & NSEventModifierFlagShift) != 0;
    modifiers.ctrl = (flags & NSEventModifierFlagControl) != 0;
    modifiers.alt = (flags & NSEventModifierFlagOption) != 0;
    modifiers.cmd = (flags & NSEventModifierFlagCommand) != 0;
    return modifiers;
}

KeyCode key_code_for_event(NSEvent* event) {
    switch (event.keyCode) {
        case 36:
        case 76: return KeyCode::Enter;
        case 48: return KeyCode::Tab;
        case 51: return KeyCode::Backspace;
        case 117: return KeyCode::Delete;
        case 53: return KeyCode::Escape;
        case 123: return KeyCode::Left;
        case 124: return KeyCode::Right;
        case 125: return KeyCode::Down;
        case 126: return KeyCode::Up;
        case 115: return KeyCode::Home;
        case 119: return KeyCode::End;
        case 116: return KeyCode::PageUp;
        case 121: return KeyCode::PageDown;
        case 49: return KeyCode::Space;
        default: return KeyCode::Char;
    }
}

}  // namespace
}  // namespace greencode::ui

@implementation GCAccessibilityElement

- (BOOL)isAccessibilityElement {
    GCMetalView* view = self.containerView;
    return view && [view accessibilityElementIsCurrent:self];
}

- (NSRect)accessibilityFrame {
    GCMetalView* view = self.containerView;
    if (!view || !view.window || ![view accessibilityElementIsCurrent:self]) {
        return NSZeroRect;
    }
    const NSRect logical = self.logicalFrame;
    if (logical.size.width <= 0.0 || logical.size.height <= 0.0) return NSZeroRect;
    // Metal/InputEvent coordinates are top-left; AppKit accessibility frames
    // are screen coordinates and NSView coordinates are bottom-left.
    const NSRect in_view = NSMakeRect(
        logical.origin.x,
        view.bounds.size.height - logical.origin.y - logical.size.height,
        logical.size.width,
        logical.size.height);
    return NSAccessibilityFrameInView(view, in_view);
}

- (NSPoint)accessibilityActivationPoint {
    const NSRect frame = self.accessibilityFrame;
    return NSMakePoint(NSMidX(frame), NSMidY(frame));
}

- (void)setAccessibilityValue:(id)value {
    if (self.applyingSnapshot) {
        [super setAccessibilityValue:value];
    }
    // AX text editing is intentionally not enabled in this slice. In
    // particular, do not let an external setValue change only this cached
    // string while the real composer draft remains unchanged.
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
- (void)accessibilitySetValue:(id)value forAttribute:(NSAccessibilityAttributeName)attribute {
    (void)value;
    (void)attribute;
    // Legacy AX writes are refused for the same reason as setAccessibilityValue:.
}
#pragma clang diagnostic pop

- (BOOL)isAccessibilityFocused {
    // The container is the authority for real AX focus: the element must be
    // current, enabled, uniquely focused, focusable, and in the key window's
    // first responder chain. A logical composer flag alone is not sufficient.
    GCMetalView* view = self.containerView;
    return view && [view accessibilityFocusedUIElement] == self;
}

- (BOOL)accessibilityPerformPress {
    if (![NSThread isMainThread]) {
        NSAssert([NSThread isMainThread], @"Accessibility press must be on the main thread");
        return NO;
    }
    if (![self isActivatable]) return NO;
    const NSAccessibilityRole role = self.accessibilityRole;
    const BOOL can_press = [role isEqual:NSAccessibilityButtonRole] ||
                           [role isEqual:NSAccessibilityTextAreaRole] ||
                           [role isEqual:NSAccessibilityRowRole];
    if (!can_press) return NO;
    GCMetalView* view = self.containerView;
    return view ? [view performAccessibilityPress:self] : NO;
}

@end

@implementation GCMetalView

- (CALayer*)makeBackingLayer {
    return [CAMetalLayer layer];
}

- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        self.wantsLayer = YES;
        self.layer.opaque = NO;
        self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawOnSetNeedsDisplay;
        _marked_range = NSMakeRange(NSNotFound, 0);
        _selected_range = NSMakeRange(0, 0);
        _ime_rect = NSZeroRect;
        _accessibility_elements = [NSMutableArray array];
        _accessibility_elements_by_identifier = [NSMutableDictionary dictionary];
        _accessibility_frames_by_identifier = [NSMutableDictionary dictionary];
        _accessibility_activation_valid = NO;
        _accessibility_identity_valid = YES;
        _accessibility_viewport_size = NSZeroSize;
        _accessibility_has_viewport_size = NO;
        _accessibility_focused_element = nil;
        _accessibility_posting_focus_notification = NO;
        [self registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
        [self updateTrackingAreas];
    }
    return self;
}

- (void)dealloc {
    [_animation_timer invalidate];
    _accessibility_focused_element = nil;
    [_accessibility_elements removeAllObjects];
    [_accessibility_elements_by_identifier removeAllObjects];
    [_accessibility_frames_by_identifier removeAllObjects];
}

- (BOOL)isAccessibilityElement {
    // The Metal view is a labeled group containing virtual children. This does
    // not change acceptsFirstResponder or any keyboard/IME handling below.
    return YES;
}

- (NSAccessibilityRole)accessibilityRole {
    return NSAccessibilityGroupRole;
}

- (NSString*)accessibilityLabel {
    NSString* title = self.window.title;
    return title.length > 0 ? title : @"GreenCode";
}

- (NSArray*)accessibilityChildren {
    return _accessibility_elements ?: @[];
}

- (NSArray*)accessibilityVisibleChildren {
    return self.accessibilityChildren;
}

- (NSArray*)accessibilityChildrenInNavigationOrder {
    return self.accessibilityChildren;
}

- (BOOL)accessibilityElementIsCurrent:(GCAccessibilityElement*)element {
    if (!element || element.containerView != self) return NO;
    if (_accessibility_has_viewport_size &&
        !NSEqualSizes(_accessibility_viewport_size, self.bounds.size)) {
        return NO;
    }
    NSString* identifier = element.accessibilityIdentifier;
    if (identifier.length > 0) {
        return _accessibility_elements_by_identifier[identifier] == element;
    }
    return [self accessibilityTree:_accessibility_elements containsIdentity:element];
}

- (NSUInteger)countFocusedAccessibilityElementsInTree:(NSArray*)elements
                                               result:(GCAccessibilityElement* __strong*)result {
    NSUInteger count = 0;
    for (GCAccessibilityElement* element in elements) {
        if (![self accessibilityElementIsCurrent:element]) continue;
        if (element.isFocusable && element.focused && element.accessibilityEnabled) {
            ++count;
            if (result) *result = element;
        }
        count += [self countFocusedAccessibilityElementsInTree:element.accessibilityChildren
                                                        result:result];
    }
    return count;
}

- (GCAccessibilityElement*)currentFocusedAccessibilityElement:(BOOL*)ambiguous {
    if (ambiguous) *ambiguous = NO;
    NSWindow* window = self.window;
    if (!_accessibility_identity_valid || !window || !window.isKeyWindow ||
        window.firstResponder != self) {
        return nil;
    }
    GCAccessibilityElement* focused = nil;
    const NSUInteger count = [self countFocusedAccessibilityElementsInTree:_accessibility_elements
                                                                    result:&focused];
    if (count > 1) {
        // Multiple logical focus flags are ambiguous. Fail closed rather than
        // choosing a target based on tree order.
        if (ambiguous) *ambiguous = YES;
        return nil;
    }
    return count == 1 ? focused : nil;
}

- (id)accessibilityFocusedUIElement {
    return [self currentFocusedAccessibilityElement:nil];
}

- (void)updateAccessibilityFocusNotification {
    if (![NSThread isMainThread]) {
        NSAssert([NSThread isMainThread], @"Accessibility focus notifications must be on the main thread");
        return;
    }
    if (_accessibility_posting_focus_notification) return;
    if (!self.window) {
        _accessibility_focused_element = nil;
        return;
    }

    BOOL ambiguous = NO;
    GCAccessibilityElement* current = [self currentFocusedAccessibilityElement:&ambiguous];
    GCAccessibilityElement* previous = _accessibility_focused_element;
    const BOOL valid = _accessibility_identity_valid && !ambiguous;
    if (valid && previous == current) return;

    // Publish the new state before notifying so synchronous client queries see
    // the same focus as the notification. The tree and identity maps are already
    // fully installed whenever this method is called for a snapshot.
    _accessibility_focused_element = current;
    if (!previous && !current) return;

    id notification_element = nil;
    if (current && valid && [self accessibilityElementIsCurrent:current]) {
        notification_element = current;
    } else if (previous && valid && [self accessibilityElementIsCurrent:previous]) {
        // On ordinary blur there is no new element to pass. The still-current
        // old element is the affected object and now reports isAccessibilityFocused == NO.
        notification_element = previous;
    } else {
        // Never post through a removed, forged, duplicate, or otherwise stale
        // element. The stable container announces that no unambiguous child
        // focus is available instead.
        notification_element = self;
    }

    _accessibility_posting_focus_notification = YES;
    @try {
        NSAccessibilityPostNotification(
            notification_element, NSAccessibilityFocusedUIElementChangedNotification);
    } @finally {
        _accessibility_posting_focus_notification = NO;
    }
}

- (GCAccessibilityElement*)accessibilityElementForNode:(const greencode::ui::AccessibilityNode&)node
                                                parent:(id)parent
                                           parentFrame:(greencode::ui::Rect)parentFrame
                                                 index:(NSInteger)index
                                      previousElements:(NSDictionary<NSString*, GCAccessibilityElement*>*)previousElements
                                          nextElements:(NSMutableDictionary<NSString*, GCAccessibilityElement*>*)nextElements
                                            nextFrames:(NSMutableDictionary<NSString*, NSValue*>*)nextFrames
                                         identityValid:(BOOL*)identityValid
                                            allowReuse:(BOOL)allowReuse {
    NSAssert([NSThread isMainThread], @"Accessibility snapshots must be built on the main thread");
    using greencode::ui::AccessibilityRole;
    NSAccessibilityRole role = NSAccessibilityGroupRole;
    switch (node.role) {
        case AccessibilityRole::Group: role = NSAccessibilityGroupRole; break;
        case AccessibilityRole::TextArea: role = NSAccessibilityTextAreaRole; break;
        case AccessibilityRole::List: role = NSAccessibilityListRole; break;
        case AccessibilityRole::Row: role = NSAccessibilityRowRole; break;
        case AccessibilityRole::Button: role = NSAccessibilityButtonRole; break;
        case AccessibilityRole::StaticText: role = NSAccessibilityStaticTextRole; break;
    }

    const NSRect logical = NSMakeRect(node.frame.x, node.frame.y, node.frame.w, node.frame.h);
    NSString* identifier = greencode::ui::string_from_view(node.identifier);
    NSString* label = greencode::ui::string_from_view(node.label);
    NSString* target_key = greencode::ui::string_from_view(node.target_key);
    const BOOL activatable = node.activatable && node.enabled;

    GCAccessibilityElement* element = nil;
    if (allowReuse && identifier.length > 0) {
        element = previousElements[identifier];
    }
    if (element) {
        const BOOL same_parent = element.accessibilityParent == parent;
        const BOOL same_role = [element.accessibilityRole isEqual:role];
        const BOOL same_frame = NSEqualRects(element.logicalFrame, logical);
        const BOOL same_target = [(element.targetKey ?: @"") isEqualToString:(target_key ?: @"")];
        const BOOL same_safety = element.isActivatable == activatable &&
                                 element.isEditable == node.editable &&
                                 element.isFocusable == node.focusable &&
                                 element.accessibilityEnabled == node.enabled;
        // A label change on an activatable control can change its action. Keep
        // value/focus/selection live, but replace that control's identity.
        const BOOL same_action_label = !activatable ||
            [(element.accessibilityLabel ?: @"") isEqualToString:(label ?: @"")];
        if (!same_parent || !same_role || !same_frame || !same_target ||
            !same_safety || !same_action_label) {
            element = nil;
        }
    }
    // A duplicate identifier makes the whole snapshot fail closed. Never put
    // the same reused object into the tree twice.
    if (identifier.length > 0 && nextElements[identifier] != nil) {
        *identityValid = NO;
        element = nil;
    }
    if (node.activatable && identifier.length == 0) *identityValid = NO;
    if (!element) element = [GCAccessibilityElement new];

    element.containerView = self;
    element.logicalFrame = logical;
    element.targetKey = target_key;
    element.activatable = activatable;
    element.editable = node.editable;
    element.focusable = node.focusable;
    element.focused = node.focused;
    element.accessibilityRole = role;
    element.accessibilityLabel = label;
    element.accessibilityIdentifier = identifier;
    element.accessibilityEnabled = node.enabled;
    element.accessibilitySelected = node.selected;
    element.accessibilityParent = parent;
    element.applyingSnapshot = YES;
    // value_valid is authoritative: false means the AX value attribute is
    // absent, not an empty string (and not a role-derived placeholder).
    element.accessibilityValue = node.value_valid
        ? greencode::ui::string_from_view(node.value)
        : nil;
    element.applyingSnapshot = NO;
    element.accessibilityPlaceholderValue = node.placeholder.empty()
        ? nil
        : greencode::ui::string_from_view(node.placeholder);
    if (node.role == AccessibilityRole::Row) element.accessibilityIndex = index;

    // Keep a parent-space frame as well as the absolute logical frame. The
    // former lets AppKit track hierarchy changes; the latter lets our getter
    // recompute screen coordinates when the window moves.
    const CGFloat relative_x = node.frame.x - parentFrame.x;
    const CGFloat relative_y = parentFrame.h - (node.frame.y - parentFrame.y) - node.frame.h;
    element.accessibilityFrameInParentSpace = NSMakeRect(
        relative_x, relative_y, node.frame.w, node.frame.h);

    if (identifier.length > 0 && nextElements[identifier] == nil) {
        nextElements[identifier] = element;
        nextFrames[identifier] = [NSValue valueWithRect:logical];
    }

    NSMutableArray* children = [NSMutableArray arrayWithCapacity:node.children.size()];
    for (size_t i = 0; i < node.children.size(); ++i) {
        GCAccessibilityElement* child = [self accessibilityElementForNode:node.children[i]
                                                                   parent:element
                                                              parentFrame:node.frame
                                                                    index:(NSInteger)i
                                                         previousElements:previousElements
                                                             nextElements:nextElements
                                                               nextFrames:nextFrames
                                                            identityValid:identityValid
                                                               allowReuse:allowReuse];
        if (child) [children addObject:child];
    }
    element.accessibilityChildren = children;
    return element;
}

- (void)setAccessibilityNodes:(const std::vector<greencode::ui::AccessibilityNode>&)nodes {
    if (![NSThread isMainThread]) {
        NSAssert([NSThread isMainThread], @"Accessibility snapshots must be set on the main thread");
        return;
    }
    NSDictionary<NSString*, GCAccessibilityElement*>* previous =
        _accessibility_elements_by_identifier ?: @{};
    NSMutableDictionary<NSString*, GCAccessibilityElement*>* next =
        [NSMutableDictionary dictionary];
    NSMutableDictionary<NSString*, NSValue*>* next_frames =
        [NSMutableDictionary dictionary];
    BOOL identity_valid = YES;
    const NSSize viewport_size = self.bounds.size;
    const BOOL viewport_changed = _accessibility_has_viewport_size &&
        !NSEqualSizes(_accessibility_viewport_size, viewport_size);
    // A resize is a geometry transition even for a control whose local rect
    // happens to be unchanged. Do not let a retained pre-resize reference become
    // valid again; ordinary value/focus snapshots still reuse aggressively.
    const BOOL allow_reuse = _accessibility_identity_valid && !viewport_changed;

    NSMutableArray* elements = [NSMutableArray arrayWithCapacity:nodes.size()];
    const greencode::ui::Rect view_frame{
        0.f, 0.f,
        static_cast<float>(self.bounds.size.width),
        static_cast<float>(self.bounds.size.height)};
    for (size_t i = 0; i < nodes.size(); ++i) {
        GCAccessibilityElement* element = [self accessibilityElementForNode:nodes[i]
                                                                     parent:self
                                                                parentFrame:view_frame
                                                                      index:(NSInteger)i
                                                           previousElements:previous
                                                               nextElements:next
                                                                 nextFrames:next_frames
                                                              identityValid:&identity_valid
                                                                 allowReuse:allow_reuse];
        if (element) [elements addObject:element];
    }
    _accessibility_elements = elements;
    _accessibility_elements_by_identifier = next;
    _accessibility_frames_by_identifier = next_frames;
    _accessibility_identity_valid = identity_valid;
    _accessibility_viewport_size = viewport_size;
    _accessibility_has_viewport_size = YES;
    // A fresh, unambiguous current-frame snapshot reopens activation. If an
    // input invalidated the old snapshot, MacPlatformWindow clears only its
    // C++ equality cache so this method still runs for an identical tree.
    _accessibility_activation_valid = identity_valid;
    [self updateAccessibilityFocusNotification];
}

- (void)invalidateAccessibilityActivation {
    if (![NSThread isMainThread]) {
        NSAssert([NSThread isMainThread], @"Accessibility invalidation must be on the main thread");
        return;
    }
    // Keep the current readable objects and their identifier membership. Only
    // presses are closed until the next render proves the current frames.
    _accessibility_activation_valid = NO;
}

- (BOOL)accessibilityTree:(NSArray*)elements containsIdentity:(GCAccessibilityElement*)target {
    for (GCAccessibilityElement* element in elements) {
        if (element == target) return YES;
        if ([self accessibilityTree:element.accessibilityChildren containsIdentity:target]) {
            return YES;
        }
    }
    return NO;
}

- (BOOL)performAccessibilityPress:(GCAccessibilityElement*)element {
    if (![NSThread isMainThread]) {
        NSAssert([NSThread isMainThread], @"Accessibility press must be on the main thread");
        return NO;
    }
    if (!_accessibility_activation_valid || !_accessibility_identity_valid ||
        !element || ![element isActivatable] ||
        ![element isAccessibilityEnabled] || element.containerView != self || !self.window) {
        return NO;
    }
    if (![self accessibilityElementIsCurrent:element]) return NO;

    NSString* identifier = element.accessibilityIdentifier;
    if (identifier.length == 0) return NO;
    GCAccessibilityElement* current = _accessibility_elements_by_identifier[identifier];
    NSValue* current_frame = _accessibility_frames_by_identifier[identifier];
    if (current != element || !current_frame ||
        ![(element.targetKey ?: @"") isEqualToString:(current.targetKey ?: @"")]) {
        return NO;
    }

    const NSRect logical = element.logicalFrame;
    if (logical.size.width <= 0.0 || logical.size.height <= 0.0 ||
        !NSEqualRects(logical, current_frame.rectValue)) {
        return NO;
    }
    if (![self accessibilityTree:_accessibility_elements containsIdentity:element]) return NO;
    // A resize without a fresh snapshot must never turn an old logical frame
    // into a click outside the current canvas.
    if (logical.origin.x < 0.0 || logical.origin.y < 0.0 ||
        NSMaxX(logical) > self.bounds.size.width ||
        NSMaxY(logical) > self.bounds.size.height) {
        return NO;
    }

    // Send a normal pair of mouse events through GCWindow/NSView. This keeps
    // the existing hit-testing, first-responder, mouse and activation paths;
    // no AX-specific application-state mutation is introduced here.
    const NSPoint center_in_logical = NSMakePoint(
        logical.origin.x + logical.size.width * 0.5,
        logical.origin.y + logical.size.height * 0.5);
    const NSPoint center_in_view = NSMakePoint(
        center_in_logical.x, self.bounds.size.height - center_in_logical.y);
    const NSPoint location = [self convertPoint:center_in_view toView:nil];
    const NSTimeInterval timestamp = [[NSProcessInfo processInfo] systemUptime];
    NSEvent* down = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown
                                       location:location
                                  modifierFlags:0
                                      timestamp:timestamp
                                   windowNumber:self.window.windowNumber
                                        context:nil
                                    eventNumber:0
                                     clickCount:1
                                       pressure:1.0];
    NSEvent* up = [NSEvent mouseEventWithType:NSEventTypeLeftMouseUp
                                     location:location
                                modifierFlags:0
                                    timestamp:timestamp
                                 windowNumber:self.window.windowNumber
                                      context:nil
                                  eventNumber:0
                                   clickCount:1
                                     pressure:1.0];
    if (!down || !up) return NO;
    [self.window sendEvent:down];
    [self.window sendEvent:up];
    return YES;
}

- (BOOL)acceptsFirstResponder {
    return YES;
}

- (BOOL)becomeFirstResponder {
    const BOOL result = [super becomeFirstResponder];
    [self updateAccessibilityFocusNotification];
    return result;
}

- (BOOL)resignFirstResponder {
    const BOOL result = [super resignFirstResponder];
    [self updateAccessibilityFocusNotification];
    return result;
}

- (BOOL)acceptsFirstMouse:(NSEvent*)event {
    return YES;
}

- (BOOL)mouseDownCanMoveWindow {
    return NO;
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    NSPasteboard* pb = [sender draggingPasteboard];
    if ([pb canReadObjectForClasses:@[[NSURL class]]
                            options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}]) {
        return NSDragOperationCopy;
    }
    return NSDragOperationNone;
}

- (BOOL)prepareForDragOperation:(id<NSDraggingInfo>)sender {
    (void)sender;
    return YES;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (!owner) return NO;
    NSPasteboard* pb = [sender draggingPasteboard];
    NSArray<NSURL*>* urls = [pb readObjectsForClasses:@[[NSURL class]]
                                              options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
    if (!urls || urls.count == 0) return NO;
    greencode::ui::InputEvent input{};
    input.type = greencode::ui::InputEvent::Type::FileDrop;
    const NSPoint pt = [self convertPoint:[sender draggingLocation] fromView:nil];
    input.pos = {static_cast<float>(pt.x), static_cast<float>(self.bounds.size.height - pt.y)};
    for (NSURL* url in urls) {
        if (url.fileURL && url.path.length > 0) {
            input.dropped_paths.push_back(greencode::ui::string_from_ns(url.path));
        }
    }
    if (input.dropped_paths.empty()) return NO;
    return owner->handle_event(input) ? YES : NO;
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_tracking_area) {
        [self removeTrackingArea:_tracking_area];
        _tracking_area = nil;
    }
    _tracking_area = [[NSTrackingArea alloc]
        initWithRect:self.bounds
             options:NSTrackingMouseMoved | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect
               owner:self
            userInfo:nil];
    [self addTrackingArea:_tracking_area];
}

- (void)layout {
    [super layout];
    [self layoutTrafficLights];
}

- (void)resizeSubviewsWithOldSize:(NSSize)oldSize {
    [super resizeSubviewsWithOldSize:oldSize];
    [self layoutTrafficLights];
}

- (void)layoutTrafficLights {
    NSWindow* window = self.window;
    if (!window) return;
    const NSWindowButton buttons[] = {
        NSWindowCloseButton,
        NSWindowMiniaturizeButton,
        NSWindowZoomButton,
    };
    for (NSUInteger i = 0; i < 3; ++i) {
        NSButton* button = [window standardWindowButton:buttons[i]];
        NSView* superview = button.superview;
        if (!button || !superview) continue;
        const CGFloat x = 20.0 + static_cast<CGFloat>(i) * 20.0;
        const NSPoint center_in_view = NSMakePoint(
            x, self.bounds.size.height - greencode::ui::metrics::TOP_BAR_HEIGHT * 0.5);
        const NSPoint center = [superview convertPoint:center_in_view fromView:self];
        NSRect frame = button.frame;
        frame.origin.x = center.x - frame.size.width * 0.5;
        frame.origin.y = center.y - frame.size.height * 0.5;
        button.frame = frame;
    }
}

- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    _key_window = self.window.isKeyWindow;
    [self syncAnimationTimer];
    [self layoutTrafficLights];
    [self requestOwnerRedraw];
    [self updateAccessibilityFocusNotification];
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    CAMetalLayer* layer = (CAMetalLayer*)self.layer;
    layer.contentsScale = self.window.backingScaleFactor;
    layer.drawableSize = CGSizeMake(
        self.bounds.size.width * layer.contentsScale,
        self.bounds.size.height * layer.contentsScale);
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) {
        owner->request_redraw();
        owner->render_frame();
    }
}

- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) {
        const bool dark = [self systemIsDark];
        owner->update_appearance(dark);
        greencode::ui::InputEvent event{};
        event.type = greencode::ui::InputEvent::Type::AppearanceChanged;
        event.dark_appearance = dark;
        owner->handle_event(event);
    }
}

- (BOOL)wantsUpdateLayer {
    return YES;
}

- (void)updateLayer {
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) owner->render_frame();
}

- (void)requestOwnerRedraw {
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) {
        owner->request_redraw();
        owner->wake_event_loop();
    }
}

- (greencode::ui::MacPlatformWindow*)owner {
    return static_cast<greencode::ui::MacPlatformWindow*>(self.ownerContext);
}

- (void)syncAnimationTimer {
    const BOOL fast = !_window_hidden && (_animating || _transition_animating || _continuous_animating);
    const BOOL slow_caret = !fast && !_window_hidden && _key_window && _caret_animating;
    const NSTimeInterval desired = fast ? (1.0 / 60.0) : (slow_caret ? 0.53 : 0.0);
    if (desired <= 0.0) {
        if (_animation_timer) {
            [_animation_timer invalidate];
            _animation_timer = nil;
        }
        _timer_interval = 0.0;
        return;
    }
    if (!_animation_timer || std::fabs(_timer_interval - desired) > 1e-4) {
        if (_animation_timer) [_animation_timer invalidate];
        __weak GCMetalView* weak_self = self;
        _animation_timer = [NSTimer timerWithTimeInterval:desired
                                                  repeats:YES
                                                    block:^(NSTimer* timer) {
            (void)timer;
            GCMetalView* strong_self = weak_self;
            if (strong_self) [strong_self requestOwnerRedraw];
        }];
        _animation_timer.tolerance = desired * 0.1;
        _timer_interval = desired;
        [[NSRunLoop mainRunLoop] addTimer:_animation_timer forMode:NSRunLoopCommonModes];
    }
}

- (void)setAnimating:(BOOL)active {
    if (_animating == active) return;
    _animating = active;
    [self syncAnimationTimer];
}

- (void)setTransitionAnimating:(BOOL)active {
    if (_transition_animating == active) return;
    _transition_animating = active;
    [self syncAnimationTimer];
}

- (void)setContinuousAnimating:(BOOL)active {
    if (_continuous_animating == active) return;
    _continuous_animating = active;
    [self syncAnimationTimer];
}

- (void)setCaretAnimating:(BOOL)active {
    if (_caret_animating == active) return;
    _caret_animating = active;
    [self syncAnimationTimer];
}

- (void)setKeyWindow:(BOOL)key {
    if (_key_window == key) return;
    _key_window = key;
    [self syncAnimationTimer];
}

- (void)setWindowHidden:(BOOL)hidden {
    if (_window_hidden == hidden) return;
    _window_hidden = hidden;
    [self syncAnimationTimer];
}

- (BOOL)hasActiveAnimation {
    return _animating || _transition_animating || _continuous_animating;
}

- (BOOL)isAnimating {
    return [self hasActiveAnimation] || (_caret_animating && _key_window);
}

- (void)setImeRect:(NSRect)rect {
    if (NSEqualRects(_ime_rect, rect)) return;
    _ime_rect = rect;
    [self.inputContext invalidateCharacterCoordinates];
}

- (void)discardMarkedTextState {
    if (_marked_text || _marked_range.location != NSNotFound) {
        [self.inputContext discardMarkedText];
        _marked_text = nil;
        _marked_range = NSMakeRange(NSNotFound, 0);
    }
}

- (BOOL)systemIsDark {
    NSAppearance* appearance = self.effectiveAppearance;
    NSAppearanceName name = [appearance bestMatchFromAppearancesWithNames:@[
        NSAppearanceNameAqua,
        NSAppearanceNameDarkAqua,
    ]];
    return [name isEqualToString:NSAppearanceNameDarkAqua];
}

- (greencode::ui::Point)eventPosition:(NSEvent*)event {
    const NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    return {static_cast<float>(point.x),
            static_cast<float>(self.bounds.size.height - point.y)};
}

- (void)sendMouseEvent:(greencode::ui::InputEvent::Type)type
                event:(NSEvent*)event
               button:(int)button {
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (!owner) return;
    greencode::ui::InputEvent input{};
    input.type = type;
    input.pos = [self eventPosition:event];
    input.button = button;
    input.click_count = static_cast<int>(event.clickCount);
    input.mods = greencode::ui::modifiers_from_flags(event.modifierFlags);
    owner->handle_event(input);
}

- (void)mouseDown:(NSEvent*)event {
    self.lastMouseDownEvent = event;
    if ([self hasMarkedText]) {
        [self.inputContext handleEvent:event];
    }
    [self.window makeFirstResponder:self];
    [self sendMouseEvent:greencode::ui::InputEvent::Type::MouseDown event:event button:0];
}

- (void)rightMouseDown:(NSEvent*)event {
    self.lastMouseDownEvent = event;
    [self sendMouseEvent:greencode::ui::InputEvent::Type::MouseDown event:event button:1];
}

- (void)otherMouseDown:(NSEvent*)event {
    [self sendMouseEvent:greencode::ui::InputEvent::Type::MouseDown event:event button:2];
}

- (void)mouseUp:(NSEvent*)event {
    [self sendMouseEvent:greencode::ui::InputEvent::Type::MouseUp event:event button:0];
}

- (void)rightMouseUp:(NSEvent*)event {
    [self sendMouseEvent:greencode::ui::InputEvent::Type::MouseUp event:event button:1];
}

- (void)otherMouseUp:(NSEvent*)event {
    [self sendMouseEvent:greencode::ui::InputEvent::Type::MouseUp event:event button:2];
}

- (void)sendMouseMoved:(NSEvent*)event {
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (!owner) return;
    greencode::ui::InputEvent input{};
    input.type = greencode::ui::InputEvent::Type::MouseMove;
    input.pos = [self eventPosition:event];
    input.delta = {static_cast<float>(event.deltaX), static_cast<float>(-event.deltaY)};
    input.mods = greencode::ui::modifiers_from_flags(event.modifierFlags);
    owner->handle_event(input);
}

- (void)mouseMoved:(NSEvent*)event {
    [self sendMouseMoved:event];
}

- (void)mouseDragged:(NSEvent*)event {
    [self sendMouseMoved:event];
}

- (void)rightMouseDragged:(NSEvent*)event {
    [self sendMouseMoved:event];
}

- (void)otherMouseDragged:(NSEvent*)event {
    [self sendMouseMoved:event];
}

- (void)scrollWheel:(NSEvent*)event {
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (!owner) return;
    const CGFloat scale = event.hasPreciseScrollingDeltas ? 1.0 : 12.0;
    greencode::ui::InputEvent input{};
    input.type = greencode::ui::InputEvent::Type::Scroll;
    input.pos = [self eventPosition:event];
    input.delta = {
        static_cast<float>(event.scrollingDeltaX * scale),
        static_cast<float>(event.scrollingDeltaY * scale),
    };
    input.mods = greencode::ui::modifiers_from_flags(event.modifierFlags);
    owner->handle_event(input);
}

- (void)doCommandBySelector:(SEL)selector {
    (void)selector;
}

- (BOOL)performKeyEquivalent:(NSEvent*)event {
    if (!self.window.isKeyWindow || self.window.firstResponder != self) return NO;
    if (event.type != NSEventTypeKeyDown) return NO;
    const NSEventModifierFlags flags = event.modifierFlags;
    if ((flags & NSEventModifierFlagCommand) == 0) return NO;
    const uint32_t codepoint = greencode::ui::first_codepoint(event.charactersIgnoringModifiers);
    if (codepoint == 'h' || codepoint == 'm' || codepoint == 'q') {
        return NO;
    }
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (!owner) return NO;
    greencode::ui::InputEvent input{};
    input.type = greencode::ui::InputEvent::Type::KeyDown;
    input.pos = [self eventPosition:event];
    input.key = greencode::ui::key_code_for_event(event);
    input.codepoint = codepoint;
    input.mods = greencode::ui::modifiers_from_flags(flags);
    input.text = greencode::ui::string_from_ns(event.characters);
    return owner->handle_event(input) ? YES : NO;
}

- (void)keyDown:(NSEvent*)event {
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (!owner) return;
    if ([self hasMarkedText]) {
        [self interpretKeyEvents:@[event]];
        return;
    }
    greencode::ui::InputEvent input{};
    input.type = greencode::ui::InputEvent::Type::KeyDown;
    input.pos = [self eventPosition:event];
    input.key = greencode::ui::key_code_for_event(event);
    input.codepoint = greencode::ui::first_codepoint(event.charactersIgnoringModifiers);
    input.mods = greencode::ui::modifiers_from_flags(event.modifierFlags);
    input.text = greencode::ui::string_from_ns(event.characters);
    const bool handled = owner->handle_event(input);
    const bool printable = input.key == greencode::ui::KeyCode::Char ||
                           input.key == greencode::ui::KeyCode::Space;
    if (!input.mods.cmd &&
        ((printable && !input.mods.ctrl) || (!handled && input.mods.ctrl))) {
        [self interpretKeyEvents:@[event]];
    }
}

- (void)insertText:(id)string replacementRange:(NSRange)replacementRange {
    NSString* text = [string isKindOfClass:[NSAttributedString class]]
                         ? [string string]
                         : string;
    if (!text) return;

    NSUInteger location = replacementRange.location;
    if (location == NSNotFound) location = _marked_range.location;
    if (location == NSNotFound) location = _selected_range.location;
    if (location == NSNotFound) location = 0;
    _marked_text = nil;
    _marked_range = NSMakeRange(NSNotFound, 0);
    _selected_range = NSMakeRange(0, 0);

    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) {
        greencode::ui::InputEvent input{};
        input.type = greencode::ui::InputEvent::Type::TextInput;
        input.text = greencode::ui::string_from_ns(text);
        input.codepoint = greencode::ui::first_codepoint(text);
        owner->handle_event(input);
    }
}

- (void)insertText:(id)string {
    [self insertText:string replacementRange:NSMakeRange(NSNotFound, 0)];
}

- (void)setMarkedText:(id)string
        selectedRange:(NSRange)selectedRange
     replacementRange:(NSRange)replacementRange {
    NSString* plain = [string isKindOfClass:[NSAttributedString class]]
                          ? [string string]
                          : (string ?: @"");
    if (plain.length == 0) {
        _marked_text = nil;
        _marked_range = NSMakeRange(NSNotFound, 0);
        const NSUInteger loc = replacementRange.location != NSNotFound
                                   ? replacementRange.location
                                   : (_selected_range.location != NSNotFound ? _selected_range.location : 0);
        _selected_range = NSMakeRange(loc, 0);
    } else {
        _marked_text = [string isKindOfClass:[NSAttributedString class]]
                           ? [string mutableCopy]
                           : [[NSMutableAttributedString alloc] initWithString:plain];
        const NSUInteger loc = replacementRange.location != NSNotFound
                                   ? replacementRange.location
                                   : (_marked_range.location != NSNotFound
                                          ? _marked_range.location
                                          : (_selected_range.location != NSNotFound ? _selected_range.location : 0));
        _marked_range = NSMakeRange(loc, _marked_text.length);
        _selected_range = NSMakeRange(loc + selectedRange.location, selectedRange.length);
    }

    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) {
        greencode::ui::InputEvent input{};
        input.type = greencode::ui::InputEvent::Type::ImeMarkedText;
        input.text = greencode::ui::string_from_ns(plain);
        owner->handle_event(input);
    }
}

- (void)unmarkText {
    _marked_text = nil;
    _marked_range = NSMakeRange(NSNotFound, 0);
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) {
        greencode::ui::InputEvent input{};
        input.type = greencode::ui::InputEvent::Type::ImeUnmark;
        owner->handle_event(input);
    }
}

- (NSRange)selectedRange {
    return _selected_range;
}

- (NSRange)markedRange {
    return (_marked_text && _marked_text.length > 0) ? _marked_range : NSMakeRange(NSNotFound, 0);
}

- (BOOL)hasMarkedText {
    return _marked_text.length > 0;
}

- (NSAttributedString*)attributedSubstringForProposedRange:(NSRange)range
                                               actualRange:(NSRangePointer)actualRange {
    if (actualRange) *actualRange = NSMakeRange(0, 0);
    if (!_marked_text || _marked_text.length == 0 || _marked_range.location == NSNotFound) {
        return nil;
    }
    const NSRange intersection = NSIntersectionRange(range, _marked_range);
    if (intersection.length == 0) return nil;
    const NSRange local = NSMakeRange(intersection.location - _marked_range.location, intersection.length);
    if (actualRange) *actualRange = intersection;
    return [_marked_text attributedSubstringFromRange:local];
}

- (NSArray<NSAttributedStringKey>*)validAttributesForMarkedText {
    return @[
        NSUnderlineStyleAttributeName,
        NSMarkedClauseSegmentAttributeName,
        NSFontAttributeName,
        NSForegroundColorAttributeName,
    ];
}

- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actualRange {
    if (actualRange) *actualRange = range;
    NSRect rect = _ime_rect;
    if (rect.size.width <= 0.0 || rect.size.height <= 0.0) rect = self.bounds;
    rect.origin.y = self.bounds.size.height - rect.origin.y - rect.size.height;
    const NSRect in_window = [self convertRect:rect toView:nil];
    return [self.window convertRectToScreen:in_window];
}

- (NSUInteger)characterIndexForPoint:(NSPoint)point {
    return _selected_range.location == NSNotFound ? 0 : _selected_range.location;
}

@end

@implementation GCWindow

- (BOOL)canBecomeKeyWindow {
    return YES;
}

- (BOOL)canBecomeMainWindow {
    return YES;
}

- (BOOL)pointHitsTrafficLights:(NSPoint)locationInWindow {
    const NSWindowButton buttons[] = {
        NSWindowCloseButton,
        NSWindowMiniaturizeButton,
        NSWindowZoomButton,
    };
    for (NSUInteger i = 0; i < 3; ++i) {
        NSButton* button = [self standardWindowButton:buttons[i]];
        if (!button || button.hidden) continue;
        const NSPoint local = [button convertPoint:locationInWindow fromView:nil];
        if (NSPointInRect(local, NSInsetRect(button.bounds, -3.0, -3.0))) {
            return YES;
        }
    }
    return NO;
}

- (BOOL)pointInResizeMargin:(NSPoint)p {
    const NSSize sz = self.frame.size;
    return p.x < 6.0 || p.x > sz.width - 6.0 || p.y < 6.0 || p.y > sz.height - 6.0;
}

- (void)sendEvent:(NSEvent*)event {
    const NSEventType type = event.type;
    const BOOL is_mouse =
        type == NSEventTypeLeftMouseDown || type == NSEventTypeLeftMouseUp ||
        type == NSEventTypeRightMouseDown || type == NSEventTypeRightMouseUp ||
        type == NSEventTypeOtherMouseDown || type == NSEventTypeOtherMouseUp ||
        type == NSEventTypeLeftMouseDragged || type == NSEventTypeMouseMoved;
    if (is_mouse && self.metalView) {
        const NSPoint p = event.locationInWindow;
        const CGFloat content_h = self.contentView ? self.contentView.bounds.size.height : self.frame.size.height;
        const CGFloat top_bar_bottom = content_h - greencode::ui::metrics::TOP_BAR_HEIGHT;
        if (p.y >= top_bar_bottom && ![self pointHitsTrafficLights:p] && ![self pointInResizeMargin:p]) {
            if (type == NSEventTypeLeftMouseDown || type == NSEventTypeRightMouseDown ||
                type == NSEventTypeOtherMouseDown) {
                if (!self.isKeyWindow) [self makeKeyAndOrderFront:nil];
                [self makeFirstResponder:self.metalView];
            }
            switch (type) {
                case NSEventTypeLeftMouseDown: [self.metalView mouseDown:event]; return;
                case NSEventTypeLeftMouseUp: [self.metalView mouseUp:event]; return;
                case NSEventTypeRightMouseDown: [self.metalView rightMouseDown:event]; return;
                case NSEventTypeRightMouseUp: [self.metalView rightMouseUp:event]; return;
                case NSEventTypeOtherMouseDown: [self.metalView otherMouseDown:event]; return;
                case NSEventTypeOtherMouseUp: [self.metalView otherMouseUp:event]; return;
                case NSEventTypeLeftMouseDragged: [self.metalView mouseDragged:event]; return;
                case NSEventTypeMouseMoved: [self.metalView mouseMoved:event]; return;
                default: break;
            }
        }
    }
    [super sendEvent:event];
}

@end

@implementation GCBrowserNavDelegate
- (void)notifyOwner {
    if (!self.ownerContext) return;
    auto* ctx = static_cast<greencode::ui::MacPlatformWindow*>(self.ownerContext);
    ctx->request_redraw();
    ctx->wake_event_loop();
}
- (void)webView:(WKWebView*)webView didStartProvisionalNavigation:(WKNavigation*)nav {
    (void)webView; (void)nav;
    [self notifyOwner];
}
- (void)webView:(WKWebView*)webView didFinishNavigation:(WKNavigation*)nav {
    (void)webView; (void)nav;
    [self notifyOwner];
}
- (void)webView:(WKWebView*)webView didFailNavigation:(WKNavigation*)nav withError:(NSError*)err {
    (void)webView; (void)nav; (void)err;
    [self notifyOwner];
}
- (void)webView:(WKWebView*)webView didFailProvisionalNavigation:(WKNavigation*)nav withError:(NSError*)err {
    (void)webView; (void)nav; (void)err;
    [self notifyOwner];
}
@end

@implementation GCWindowDelegate

- (greencode::ui::MacPlatformWindow*)owner {
    return static_cast<greencode::ui::MacPlatformWindow*>(self.ownerContext);
}

- (BOOL)windowShouldClose:(NSWindow*)sender {
    (void)sender;
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (!owner) return YES;
    owner->quit();
    return owner->running() ? NO : YES;
}

- (void)windowDidResize:(NSNotification*)notification {
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (!owner) return;
    NSWindow* window = static_cast<NSWindow*>(notification.object);
    const NSSize size = window.contentView.bounds.size;
    owner->handle_resize({static_cast<float>(size.width), static_cast<float>(size.height)});
    owner->layout_traffic_lights();
    owner->render_frame();
}

- (void)windowDidBecomeKeyWindow:(NSNotification*)notification {
    GCWindow* window = static_cast<GCWindow*>(notification.object);
    [window.metalView setKeyWindow:YES];
    [window.metalView updateAccessibilityFocusNotification];
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) owner->request_redraw();
}

- (void)windowDidResignKeyWindow:(NSNotification*)notification {
    GCWindow* window = static_cast<GCWindow*>(notification.object);
    [window.metalView setKeyWindow:NO];
    [window.metalView updateAccessibilityFocusNotification];
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) owner->request_redraw();
}

- (void)windowDidChangeBackingProperties:(NSNotification*)notification {
    (void)notification;
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) owner->request_redraw();
}

- (void)windowDidMiniaturize:(NSNotification*)notification {
    (void)notification;
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) owner->on_window_visibility_changed(false);
}

- (void)windowDidDeminiaturize:(NSNotification*)notification {
    (void)notification;
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) owner->on_window_visibility_changed(true);
}

- (void)windowDidChangeOcclusionState:(NSNotification*)notification {
    NSWindow* window = static_cast<NSWindow*>(notification.object);
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (!owner || !window) return;
    const BOOL visible = (window.occlusionState & NSWindowOcclusionStateVisible) != 0 &&
                         !window.miniaturized;
    owner->on_window_visibility_changed(visible ? true : false);
}

@end

@implementation GCAppDelegate

- (greencode::ui::MacPlatformWindow*)owner {
    return static_cast<greencode::ui::MacPlatformWindow*>(self.ownerContext);
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification {
    (void)notification;
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) owner->on_app_launched();
}

- (void)applicationDidHide:(NSNotification*)notification {
    (void)notification;
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) owner->on_window_visibility_changed(false);
}

- (void)applicationDidUnhide:(NSNotification*)notification {
    (void)notification;
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) owner->on_window_visibility_changed(true);
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender {
    (void)sender;
    return YES;
}

- (BOOL)applicationShouldHandleReopen:(NSApplication*)sender hasVisibleWindows:(BOOL)flag {
    (void)sender;
    (void)flag;
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) owner->bring_to_front();
    return YES;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
    (void)sender;
    greencode::ui::MacPlatformWindow* owner = [self owner];
    if (owner) {
        owner->quit();
        return NSTerminateCancel;
    }
    return NSTerminateNow;
}

@end

namespace greencode::ui {

MacPlatformWindow::MacPlatformWindow(const WindowConfig& cfg) {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    if (NSApp.mainMenu == nil) {
        NSMenu* main_menu = [NSMenu new];
        NSMenuItem* app_item = [NSMenuItem new];
        [main_menu addItem:app_item];
        NSMenu* app_menu = [NSMenu new];
        NSString* app_name = string_from_view(cfg.title);
        if (app_name.length == 0) app_name = @"GreenCode";
        [app_menu addItemWithTitle:[NSString stringWithFormat:@"Hide %@", app_name]
                            action:@selector(hide:)
                     keyEquivalent:@"h"];
        [app_menu addItem:[NSMenuItem separatorItem]];
        [app_menu addItemWithTitle:[NSString stringWithFormat:@"Quit %@", app_name]
                            action:@selector(terminate:)
                     keyEquivalent:@"q"];
        [app_item setSubmenu:app_menu];

        NSMenuItem* win_item = [NSMenuItem new];
        [main_menu addItem:win_item];
        NSMenu* win_menu = [[NSMenu alloc] initWithTitle:@"Window"];
        [win_menu addItemWithTitle:@"Minimize"
                            action:@selector(performMiniaturize:)
                     keyEquivalent:@"m"];
        [win_item setSubmenu:win_menu];
        [NSApp setWindowsMenu:win_menu];
        [NSApp setMainMenu:main_menu];
    }

    device_ = MTLCreateSystemDefaultDevice();
    if (!device_) return;

    const NSRect screen_frame = NSScreen.mainScreen.visibleFrame;
    const CGFloat win_w = screen_frame.size.width > 0.0
                              ? std::min<CGFloat>(cfg.width, screen_frame.size.width)
                              : cfg.width;
    const CGFloat win_h = screen_frame.size.height > 0.0
                              ? std::min<CGFloat>(cfg.height, screen_frame.size.height)
                              : cfg.height;
    NSRect frame = NSMakeRect(0, 0, win_w, win_h);
    frame.origin.x = screen_frame.origin.x + (screen_frame.size.width - frame.size.width) * 0.5;
    frame.origin.y = screen_frame.origin.y + (screen_frame.size.height - frame.size.height) * 0.5;
    const NSWindowStyleMask style = NSWindowStyleMaskTitled |
                                    NSWindowStyleMaskClosable |
                                    NSWindowStyleMaskMiniaturizable |
                                    NSWindowStyleMaskResizable |
                                    NSWindowStyleMaskFullSizeContentView;
    window_ = [[GCWindow alloc] initWithContentRect:frame
                                         styleMask:style
                                           backing:NSBackingStoreBuffered
                                             defer:NO];
    window_.title = string_from_view(cfg.title);
    NSString* accessibility_title = window_.title.length > 0 ? window_.title : @"GreenCode";
    window_.accessibilityTitle = accessibility_title;
    window_.accessibilityLabel = accessibility_title;
    window_.titlebarAppearsTransparent = YES;
    window_.titleVisibility = NSWindowTitleHidden;
    if (@available(macOS 11.0, *)) {
        window_.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
    }
    window_.movableByWindowBackground = NO;
    window_.ignoresMouseEvents = NO;
    window_.acceptsMouseMovedEvents = YES;
    window_.minSize = NSMakeSize(cfg.min_width, cfg.min_height);
    window_.releasedWhenClosed = NO;
    window_.opaque = NO;
    window_.backgroundColor = [NSColor colorWithSRGBRed:0.0 green:0.0 blue:0.0 alpha:0.001];
    NSAppearanceName appearance_name = cfg.dark
        ? NSAppearanceNameDarkAqua
        : NSAppearanceNameAqua;
    window_.appearance = [NSAppearance appearanceNamed:appearance_name];

    NSView* content_view = window_.contentView;
    content_view.wantsLayer = YES;
    content_view.layer.opaque = NO;

    vibrancy_view_ = [[GCVibrancyView alloc] initWithFrame:content_view.bounds];
    vibrancy_view_.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    vibrancy_view_.material = NSVisualEffectMaterialUnderWindowBackground;
    vibrancy_view_.state = NSVisualEffectStateActive;
    vibrancy_view_.appearance = window_.appearance;
    vibrancy_view_.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [content_view addSubview:vibrancy_view_];

    view_ = [[GCMetalView alloc] initWithFrame:content_view.bounds];
    view_.ownerContext = this;
    view_.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [content_view addSubview:view_];
    window_.metalView = view_;
    window_delegate_ = [GCWindowDelegate new];
    window_delegate_.ownerContext = this;
    window_.delegate = window_delegate_;
    [window_ makeFirstResponder:view_];

    const NSSize view_size = view_.bounds.size;
    const float init_w = view_size.width > 0.0
                             ? static_cast<float>(view_size.width)
                             : static_cast<float>(win_w);
    const float init_h = view_size.height > 0.0
                             ? static_cast<float>(view_size.height)
                             : static_cast<float>(win_h);

    CAMetalLayer* layer = (CAMetalLayer*)view_.layer;
    layer.device = device_;
    layer.opaque = NO;
    layer.maximumDrawableCount = 2;
    layer.framebufferOnly = NO;  // glass panes sample the frame drawn so far
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.presentsWithTransaction = NO;
    layer.contentsScale = window_.backingScaleFactor;
    layer.drawableSize = CGSizeMake(init_w * layer.contentsScale, init_h * layer.contentsScale);

    const float scale = static_cast<float>(layer.contentsScale);
    renderer_ = std::make_unique<ArenaRenderer>(
        Size{init_w, init_h},
        scale,
        cfg.dark ? ThemeVariant::Dark : ThemeVariant::Light);
    renderer_->atlas().set_gpu_upload_enabled(true);
    renderer_->images().set_gpu_upload_enabled(true);
    reduce_transparency_cached_ = NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceTransparency;
    MacPlatformWindow* weak_owner = this;
    accessibility_observer_ = [[NSWorkspace sharedWorkspace].notificationCenter
        addObserverForName:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification* note) {
                    (void)note;
                    weak_owner->set_reduce_transparency_cached(
                        NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceTransparency);
                    weak_owner->request_redraw();
                }];
    metal_renderer_ = std::make_unique<MacMetalRenderer>(device_, layer);
    valid_ = metal_renderer_->valid();
    [view_ layoutTrafficLights];
}

MacPlatformWindow::~MacPlatformWindow() {
    NSCAssert([NSThread isMainThread], @"MacPlatformWindow teardown must be on the main thread");
    running_ = false;
    if (accessibility_observer_) {
        [[NSWorkspace sharedWorkspace].notificationCenter removeObserver:accessibility_observer_];
        accessibility_observer_ = nil;
    }
    if (tick_timer_) {
        [tick_timer_ invalidate];
        tick_timer_ = nil;
    }
    if (redraw_observer_) {
        CFRunLoopRemoveObserver(CFRunLoopGetMain(), redraw_observer_, kCFRunLoopCommonModes);
        CFRelease(redraw_observer_);
        redraw_observer_ = nullptr;
    }
    if (audio_recorder_) {
        [audio_recorder_ stop];
        audio_recorder_ = nil;
    }
    if (browser_view_) {
        browser_view_.navigationDelegate = nil;
        [browser_view_ stopLoading];
        [browser_view_ removeFromSuperview];
        browser_view_ = nil;
    }
    if (browser_delegate_) {
        browser_delegate_.ownerContext = nullptr;
        browser_delegate_ = nil;
    }
    if (app_delegate_) {
        if (NSApp.delegate == app_delegate_) [NSApp setDelegate:nil];
        app_delegate_.ownerContext = nullptr;
        app_delegate_ = nil;
    }
    const std::vector<AccessibilityNode> empty_accessibility_nodes;
    [view_ setAccessibilityNodes:empty_accessibility_nodes];
    [view_ setAnimating:NO];
    view_.ownerContext = nullptr;
    window_delegate_.ownerContext = nullptr;
    window_.delegate = nil;
    [window_ close];
    metal_renderer_.reset();
    renderer_.reset();
    view_ = nil;
    vibrancy_view_ = nil;
    window_delegate_ = nil;
    window_ = nil;
    device_ = nil;
}

void MacPlatformWindow::on_app_launched() {
    if (launched_) return;
    launched_ = true;
    if (const char* capture_path = std::getenv("GREENCODE_DUMP_FRAME"); capture_path && *capture_path) {
        run_capture(capture_path);
        return;
    }
    if (@available(macOS 14.0, *)) {
        [NSApp activate];
    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        [NSApp activateIgnoringOtherApps:YES];
#pragma clang diagnostic pop
    }
    [window_ makeKeyAndOrderFront:nil];
    [view_ setKeyWindow:YES];
    last_activity_time_ = CACurrentMediaTime();
    [window_ makeFirstResponder:view_];
    [view_ layoutTrafficLights];

    InputEvent appearance{};
    appearance.type = InputEvent::Type::AppearanceChanged;
    appearance.dark_appearance = system_is_dark();
    handle_event(appearance);
    needs_redraw_.store(false, std::memory_order_release);
    render_frame();
}

void MacPlatformWindow::on_window_visibility_changed(bool visible) {
    if (!view_) return;
    if (!visible) {
        [view_ setWindowHidden:YES];
        release_unused_memory();
    } else {
        [view_ setWindowHidden:NO];
        last_activity_time_ = CACurrentMediaTime();
        idle_released_ = false;
        request_redraw();
    }
}

void MacPlatformWindow::bring_to_front() {
    if (@available(macOS 14.0, *)) {
        [NSApp activate];
    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        [NSApp activateIgnoringOtherApps:YES];
#pragma clang diagnostic pop
    }
    [window_ makeKeyAndOrderFront:nil];
    [view_ setKeyWindow:YES];
    last_activity_time_ = CACurrentMediaTime();
    [window_ makeFirstResponder:view_];
}

void MacPlatformWindow::run(
    std::function<void(IRenderer&, Size)> on_render,
    std::function<bool(const InputEvent&)> on_event,
    std::function<void()> on_tick) {
    on_render_ = std::move(on_render);
    on_event_ = std::move(on_event);
    on_tick_ = std::move(on_tick);
    running_ = true;
    launched_ = false;
    animation_start_ = CACurrentMediaTime();

    app_delegate_ = [GCAppDelegate new];
    app_delegate_.ownerContext = this;
    [NSApp setDelegate:app_delegate_];

    MacPlatformWindow* self = this;
    redraw_observer_ = CFRunLoopObserverCreateWithHandler(
        kCFAllocatorDefault,
        kCFRunLoopBeforeWaiting,
        true,
        0,
        ^(CFRunLoopObserverRef observer, CFRunLoopActivity activity) {
            (void)observer;
            (void)activity;
            if (self->running_.load(std::memory_order_acquire) &&
                self->needs_tick_.exchange(false, std::memory_order_acq_rel) && self->on_tick_) {
                self->on_tick_();
            }
            if (self->running_.load(std::memory_order_acquire) &&
                self->needs_redraw_.exchange(false, std::memory_order_acq_rel)) {
                self->render_frame();
            }
        });
    if (redraw_observer_) {
        CFRunLoopAddObserver(CFRunLoopGetMain(), redraw_observer_, kCFRunLoopCommonModes);
    }

    tick_timer_ = [NSTimer timerWithTimeInterval:0.05
                                         repeats:YES
                                           block:^(NSTimer* timer) {
        (void)timer;
        @autoreleasepool {
            if (self->running_.load(std::memory_order_acquire) && self->on_tick_) {
                self->on_tick_();
            }
            if (self->running_.load(std::memory_order_acquire) &&
                !self->idle_released_ &&
                self->last_activity_time_ > 0.0 &&
                !(self->view_ && [self->view_ hasActiveAnimation]) &&
                (CACurrentMediaTime() - self->last_activity_time_ >= 5.0)) {
                self->release_unused_memory();
                self->idle_released_ = true;
            }
        }
    }];
    [[NSRunLoop mainRunLoop] addTimer:tick_timer_ forMode:NSRunLoopCommonModes];

    @autoreleasepool {
        [NSApp run];
    }

    running_ = false;
    if (tick_timer_) {
        [tick_timer_ invalidate];
        tick_timer_ = nil;
    }
    if (redraw_observer_) {
        CFRunLoopRemoveObserver(CFRunLoopGetMain(), redraw_observer_, kCFRunLoopCommonModes);
        CFRelease(redraw_observer_);
        redraw_observer_ = nullptr;
    }
    if (NSApp.delegate == app_delegate_) [NSApp setDelegate:nil];
    if (audio_recorder_) {
        [audio_recorder_ stop];
        audio_recorder_ = nil;
    }
    if (browser_view_) {
        browser_view_.navigationDelegate = nil;
        [browser_view_ stopLoading];
        [browser_view_ removeFromSuperview];
        browser_view_ = nil;
    }
    if (browser_delegate_) {
        browser_delegate_.ownerContext = nullptr;
        browser_delegate_ = nil;
    }
    if (app_delegate_) {
        app_delegate_.ownerContext = nullptr;
        app_delegate_ = nil;
    }
}

bool MacPlatformWindow::handle_event(const InputEvent& event) {
    @autoreleasepool {
        last_activity_time_ = CACurrentMediaTime();
        idle_released_ = false;
        if (event.type == InputEvent::Type::AppearanceChanged) {
            update_appearance(event.dark_appearance,
                              renderer_ ? renderer_->theme().glass_style : GlassStyle::Frosted);
        }
        if (event.type == InputEvent::Type::MouseMove ||
            event.type == InputEvent::Type::MouseDown ||
            event.type == InputEvent::Type::MouseUp ||
            event.type == InputEvent::Type::Scroll) {
            last_mouse_position_ = event.pos;
        }
        const bool handled = on_event_ ? on_event_(event) : false;
        if (handled || event.type != InputEvent::Type::MouseMove) {
            request_redraw();
        }
        return handled;
    }
}

void MacPlatformWindow::update_appearance(bool dark, GlassStyle glass) {
    if (!window_) return;
    NSAppearanceName name = dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua;
    if (![window_.appearance.name isEqualToString:name]) {
        window_.appearance = [NSAppearance appearanceNamed:name];
    }
    if (vibrancy_view_) {
        if (vibrancy_view_.appearance != window_.appearance) {
            vibrancy_view_.appearance = window_.appearance;
        }
        NSVisualEffectMaterial want_material = NSVisualEffectMaterialSidebar;
        switch (glass) {
            case GlassStyle::Solid:
                want_material = NSVisualEffectMaterialUnderWindowBackground;
                break;
            case GlassStyle::Frosted:
                want_material = NSVisualEffectMaterialSidebar;
                break;
            case GlassStyle::Liquid:
                // HUDWindow is dark-biased on macOS; use Popover for airy light glass.
                want_material = dark ? NSVisualEffectMaterialHUDWindow
                                     : NSVisualEffectMaterialPopover;
                break;
        }
        if (vibrancy_view_.material != want_material) {
            vibrancy_view_.material = want_material;
        }
    }
}

// Developer capture: draws off screen without showing or activating the window,
// writes a PNG, then times scrolling frames. Used by scripts/ui_capture.sh.
void MacPlatformWindow::run_capture(const char* path) {
    metal_renderer_->set_capture(true);
    auto settle = [this] {  // let polling and entrance fades finish
        for (int i = 0; i < 30; ++i) {
            @autoreleasepool {
                if (on_tick_) on_tick_();
                render_frame();
                [NSThread sleepForTimeInterval:0.02];
            }
        }
    };
    settle();
    // GREENCODE_CAPTURE_INPUT: "x,y" clicks, "x,y>x,y" drags, "=text" types, "^enter" or
    // "^cmd+enter" presses, "x,y*2" double-clicks, "?x,y" hovers, "~x,y dx,dy" scrolls,
    // "@file.png" draws the frame there; ';' between. "-" reads such
    // steps from stdin, one a line, and keeps the app running until it closes.
    auto play = [&](const std::string& step) {
        @autoreleasepool {
            InputEvent ev{};
            Point to{};
            if (step.rfind('@', 0) == 0) {
                render_frame();
                std::printf("%s %s\n", metal_renderer_->write_capture(step.c_str() + 1) ? "drew" : "FAILED", step.c_str() + 1);
                std::fflush(stdout);
                return;
            }
            if (step.rfind('=', 0) == 0) {
                ev.type = InputEvent::Type::TextInput;
                ev.text = step.substr(1);
                on_event_(ev);
            } else if (step.rfind('^', 0) == 0) {
                ev.type = InputEvent::Type::KeyDown;
                ev.mods.cmd = step.rfind("^cmd+", 0) == 0;
                const std::string key = step.substr(ev.mods.cmd ? 5 : 1);
                ev.key = key == "enter" ? KeyCode::Enter : key == "esc" ? KeyCode::Escape
                         : key == "pageup" ? KeyCode::PageUp : key == "home" ? KeyCode::Home
                         : key.size() == 1 ? KeyCode::Char : KeyCode::Unknown;
                if (key.size() == 1) ev.codepoint = static_cast<unsigned char>(key[0]);
                on_event_(ev);
            } else if (std::sscanf(step.c_str(), "?%f,%f", &ev.pos.x, &ev.pos.y) == 2) {
                on_event_(ev);  // a MouseMove
            } else if (std::sscanf(step.c_str(), "~%f,%f %f,%f", &ev.pos.x, &ev.pos.y, &ev.delta.x, &ev.delta.y) == 4) {
                ev.type = InputEvent::Type::Scroll;
                on_event_(ev);
            } else if (const int n = std::sscanf(step.c_str(), "%f,%f>%f,%f", &ev.pos.x, &ev.pos.y,
                                                 &to.x, &to.y); n >= 2) {
                ev.type = InputEvent::Type::MouseDown;
                if (step.ends_with("*2")) ev.click_count = 2;
                on_event_(ev);
                if (n == 4) {
                    ev.type = InputEvent::Type::MouseMove;
                    ev.pos = to;
                    on_event_(ev);
                }
                ev.type = InputEvent::Type::MouseUp;
                on_event_(ev);
            }
            settle();
        }
    };
    if (const char* script = std::getenv("GREENCODE_CAPTURE_INPUT"); script && on_event_) {
        if (std::string_view(script) == "-") {
            std::string pending;
            for (char buf[4096];;) {
                pollfd in{STDIN_FILENO, POLLIN, 0};
                if (poll(&in, 1, 0) > 0) {
                    const ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
                    if (n <= 0) break;
                    pending.append(buf, static_cast<size_t>(n));
                }
                for (size_t nl; (nl = pending.find('\n')) != std::string::npos;) {
                    const std::string step = pending.substr(0, nl);
                    pending.erase(0, nl + 1);
                    play(step);
                }
                settle();
            }
        } else {
            std::istringstream steps(script);
            for (std::string step; std::getline(steps, step, ';');) play(step);
        }
    }
    const bool wrote = metal_renderer_->write_capture(path);

    std::vector<double> cpu;
    std::vector<double> gpu;
    const NSSize size = view_.bounds.size;
    for (int i = 0; i < 120; ++i) {
        @autoreleasepool {
            InputEvent scroll{};
            scroll.type = InputEvent::Type::Scroll;
            scroll.pos = {static_cast<float>(size.width * 0.5), static_cast<float>(size.height * 0.4)};
            scroll.delta = {0.f, i < 60 ? 24.f : -24.f};
            const double start = CACurrentMediaTime();
            if (on_event_) on_event_(scroll);
            render_frame();
            const double gpu_seconds = metal_renderer_->last_gpu_seconds();
            gpu.push_back(gpu_seconds * 1000.0);
            cpu.push_back(std::max(0.0, (CACurrentMediaTime() - start - gpu_seconds) * 1000.0));
        }
    }
    std::sort(cpu.begin(), cpu.end());
    std::sort(gpu.begin(), gpu.end());
    std::printf("%s cpu_ms p50=%.2f p95=%.2f gpu_ms p50=%.2f p95=%.2f\n",
                wrote ? "captured" : "FAILED", cpu[60], cpu[114], gpu[60], gpu[114]);
    std::fflush(stdout);
    std::_Exit(wrote ? 0 : 1);  // skip teardown: nothing in a capture run may be saved
}

void MacPlatformWindow::handle_resize(Size size) {
    InputEvent event{};
    event.type = InputEvent::Type::Resize;
    event.size = size;
    handle_event(event);
}

void MacPlatformWindow::render_frame() {
    @autoreleasepool {
        if (!renderer_ || !metal_renderer_) return;
        const NSSize size = view_.bounds.size;
        const Size viewport = {static_cast<float>(size.width), static_cast<float>(size.height)};
        if (viewport.w <= 0.f || viewport.h <= 0.f) return;
        CAMetalLayer* layer = (CAMetalLayer*)view_.layer;
        const float scale = std::getenv("GREENCODE_DUMP_FRAME")
                                ? 2.f
                                : static_cast<float>(window_.backingScaleFactor);
        layer.contentsScale = scale;
        const CGSize drawable_size = CGSizeMake(viewport.w * scale, viewport.h * scale);
        if (!CGSizeEqualToSize(layer.drawableSize, drawable_size)) {
            layer.drawableSize = drawable_size;
        }

        renderer_->set_scale_factor(scale);
        renderer_->set_animation_time(static_cast<float>(CACurrentMediaTime() - animation_start_));
        renderer_->begin_frame(viewport);
        if (on_render_) on_render_(*renderer_, viewport);
        const bool has_transitions = renderer_->has_active_transitions();
        const bool has_active_cont = renderer_->has_active_continuous_animation();
        if (view_) {
            [view_ setTransitionAnimating:(has_transitions ? YES : NO)];
            [view_ setContinuousAnimating:(has_active_cont ? YES : NO)];
            [view_ setCaretAnimating:(renderer_->has_caret_animation() ? YES : NO)];
        }
        if (has_transitions || has_active_cont || (view_ && [view_ hasActiveAnimation])) {
            last_activity_time_ = CACurrentMediaTime();
            idle_released_ = false;
        }
        const bool is_dark = renderer_->theme().variant == ThemeVariant::Dark;
        update_appearance(is_dark, renderer_->theme().glass_style);
        metal_renderer_->render(
            renderer_->arena(), renderer_->batches(), renderer_->atlas(), renderer_->images(),
            viewport, scale, is_dark);
    }
}

void MacPlatformWindow::wake_event_loop() {
    if (!running_.load(std::memory_order_acquire)) return;
    CFRunLoopWakeUp(CFRunLoopGetMain());
}

void MacPlatformWindow::request_redraw() {
    needs_redraw_.store(true, std::memory_order_release);
    CFRunLoopWakeUp(CFRunLoopGetMain());
}

void MacPlatformWindow::request_tick() {
    needs_tick_.store(true, std::memory_order_release);
    wake_event_loop();
}

void MacPlatformWindow::set_animating(bool active) {
    GCMetalView* view = view_;
    if (!view) return;
    if ([NSThread isMainThread]) {
        [view setAnimating:active];
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{
            [view setAnimating:active];
        });
    }
}

void MacPlatformWindow::set_cursor(CursorStyle style) {
    void (^apply_cursor)(void) = ^{
        NSCursor* cursor = [NSCursor arrowCursor];
        switch (style) {
            case CursorStyle::Arrow: cursor = [NSCursor arrowCursor]; break;
            case CursorStyle::IBeam: cursor = [NSCursor IBeamCursor]; break;
            case CursorStyle::PointingHand: cursor = [NSCursor pointingHandCursor]; break;
            case CursorStyle::ResizeLeftRight: cursor = [NSCursor resizeLeftRightCursor]; break;
        }
        [cursor set];
    };
    if ([NSThread isMainThread]) {
        apply_cursor();
    } else {
        dispatch_async(dispatch_get_main_queue(), apply_cursor);
    }
}

void MacPlatformWindow::set_ime_rect(Rect r) {
    GCMetalView* view = view_;
    if (!view) return;
    const NSRect rect = NSMakeRect(r.x, r.y, r.w, r.h);
    if ([NSThread isMainThread]) {
        [view setImeRect:rect];
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{
            [view setImeRect:rect];
        });
    }
}

void MacPlatformWindow::discard_ime_marked_text() {
    GCMetalView* view = view_;
    if (!view) return;
    if ([NSThread isMainThread]) {
        [view discardMarkedTextState];
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{
            [view discardMarkedTextState];
        });
    }
}

void MacPlatformWindow::begin_window_drag() {
    NSEvent* event = view_.lastMouseDownEvent;
    if (event) [window_ performWindowDragWithEvent:event];
}

void MacPlatformWindow::set_window_title(std::string_view title) {
    NSString* ns_title = string_from_view(title);
    window_.title = ns_title;
    NSString* accessibility_title = ns_title.length > 0 ? ns_title : @"GreenCode";
    window_.accessibilityTitle = accessibility_title;
    window_.accessibilityLabel = accessibility_title;
}

void MacPlatformWindow::set_accessibility_nodes(std::vector<AccessibilityNode> nodes) {
    if (![NSThread isMainThread]) {
        NSCAssert([NSThread isMainThread], @"Accessibility snapshots must be set on the main thread");
        return;
    }
    GCMetalView* view = view_;
    if (!view || accessibility_nodes_ == nodes) return;
    accessibility_nodes_ = nodes;
    [view setAccessibilityNodes:accessibility_nodes_];
}

void MacPlatformWindow::invalidate_accessibility_activation() {
    if (![NSThread isMainThread]) {
        NSCAssert([NSThread isMainThread], @"Accessibility invalidation must be on the main thread");
        return;
    }
    // Force the next identical snapshot through current-frame validation too.
    // The view keeps its identifier-keyed objects; only press validity closes.
    accessibility_nodes_.clear();
    GCMetalView* view = view_;
    if (view) [view invalidateAccessibilityActivation];
}

bool MacPlatformWindow::system_is_dark() const {
    return [view_ systemIsDark];
}

std::string MacPlatformWindow::clipboard_get() const {
    return string_from_ns([NSPasteboard.generalPasteboard stringForType:NSPasteboardTypeString]);
}

void MacPlatformWindow::clipboard_set(std::string_view utf8) {
    [NSPasteboard.generalPasteboard declareTypes:@[NSPasteboardTypeString] owner:nil];
    [NSPasteboard.generalPasteboard setString:string_from_view(utf8)
                                     forType:NSPasteboardTypeString];
}

std::optional<ImageAttachment> MacPlatformWindow::clipboard_image_get() {
    NSPasteboard* pasteboard = NSPasteboard.generalPasteboard;
    NSData* data = [pasteboard dataForType:NSPasteboardTypePNG];
    if (!data) data = [pasteboard dataForType:NSPasteboardTypeTIFF];
    if (!data || data.length == 0) return std::nullopt;
    NSImage* image = [[NSImage alloc] initWithData:data];
    if (!image) return std::nullopt;
    return encode_image_attachment(image, "Pasted image");
}

std::optional<ImageAttachment> MacPlatformWindow::load_image_file(const std::filesystem::path& path) {
    NSData* data = [NSData dataWithContentsOfFile:string_from_view(path.string())];
    if (!data || data.length == 0) return std::nullopt;
    NSImage* image = [[NSImage alloc] initWithData:data];
    if (!image) return std::nullopt;
    return encode_image_attachment(image, path.filename().string());
}

std::optional<std::string> MacPlatformWindow::open_folder_dialog() {
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    panel.canChooseDirectories = YES;
    panel.canChooseFiles = NO;
    panel.allowsMultipleSelection = NO;
    panel.canCreateDirectories = YES;
    if ([panel runModal] != NSModalResponseOK) return std::nullopt;
    return string_from_ns(panel.URL.path);
}

std::optional<std::string> MacPlatformWindow::open_file_dialog() {
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    panel.canChooseDirectories = NO;
    panel.canChooseFiles = YES;
    panel.allowsMultipleSelection = NO;
    if ([panel runModal] != NSModalResponseOK) return std::nullopt;
    return string_from_ns(panel.URL.path);
}

void MacPlatformWindow::open_url_external(std::string_view url) {
    NSURL* native_url = [NSURL URLWithString:string_from_view(url)];
    if (native_url) [[NSWorkspace sharedWorkspace] openURL:native_url];
}

void MacPlatformWindow::show_media(std::string_view path, Rect rect, bool video) {
    if (path.empty() || rect.empty()) {
        if (media_view_) {
            if ([media_view_ isKindOfClass:[AVPlayerView class]]) {
                [((AVPlayerView*)media_view_).player pause];
            }
            [media_view_ removeFromSuperview];
            media_view_ = nil;
            media_path_.clear();
            [window_ makeFirstResponder:view_];
        }
        return;
    }
    if (!media_view_ || media_path_ != path) {
        show_media({}, {}, false);
        NSString* ns_path = string_from_view(path);
        if (video) {
            AVPlayerView* pv = [[AVPlayerView alloc] initWithFrame:NSZeroRect];
            pv.player = [AVPlayer playerWithURL:[NSURL fileURLWithPath:ns_path]];
            pv.controlsStyle = AVPlayerViewControlsStyleInline;
            pv.showsFullScreenToggleButton = YES;
            pv.videoGravity = AVLayerVideoGravityResizeAspect;
            media_view_ = pv;
        } else {
            NSImageView* iv = [[NSImageView alloc] initWithFrame:NSZeroRect];
            iv.image = [[NSImage alloc] initWithContentsOfFile:ns_path];
            iv.imageScaling = NSImageScaleProportionallyDown;
            iv.animates = YES;
            media_view_ = iv;
        }
        media_path_ = std::string(path);
        [window_.contentView addSubview:media_view_ positioned:NSWindowAbove relativeTo:view_];
    }
    // Metal coordinates are top-left; the content view is bottom-left.
    const CGFloat h = window_.contentView.bounds.size.height;
    const NSRect frame = NSMakeRect(rect.x, h - rect.y - rect.h, rect.w, rect.h);
    if (!NSEqualRects(media_view_.frame, frame)) media_view_.frame = frame;
}

void MacPlatformWindow::show_browser(bool visible, Rect rect) {
    if (!visible || rect.empty()) {
        if (browser_view_) {
            browser_view_.hidden = YES;
            if ([window_.firstResponder isKindOfClass:[NSView class]] &&
                [(NSView*)window_.firstResponder isDescendantOf:browser_view_]) {
                [window_ makeFirstResponder:view_];
            }
        }
        return;
    }
    if (!browser_view_) {
        WKWebViewConfiguration* config = [[WKWebViewConfiguration alloc] init];
        browser_view_ = [[WKWebView alloc] initWithFrame:NSZeroRect configuration:config];
        browser_delegate_ = [[GCBrowserNavDelegate alloc] init];
        browser_delegate_.ownerContext = this;
        browser_view_.navigationDelegate = browser_delegate_;
        [window_.contentView addSubview:browser_view_ positioned:NSWindowAbove relativeTo:view_];
        if (!pending_browser_url_.empty()) {
            NSString* url_str = string_from_view(pending_browser_url_);
            NSURL* ns_url = [NSURL URLWithString:url_str];
            if (ns_url) [browser_view_ loadRequest:[NSURLRequest requestWithURL:ns_url]];
        }
    }
    const CGFloat h = window_.contentView.bounds.size.height;
    const NSRect frame = NSMakeRect(rect.x, h - rect.y - rect.h, rect.w, rect.h);
    if (!NSEqualRects(browser_view_.frame, frame)) browser_view_.frame = frame;
    if (browser_view_.hidden) browser_view_.hidden = NO;
}

void MacPlatformWindow::browser_navigate(std::string_view url) {
    size_t start = 0;
    size_t end = url.size();
    while (start < end && (url[start] == ' ' || url[start] == '\t' || url[start] == '\n' || url[start] == '\r')) ++start;
    while (end > start && (url[end - 1] == ' ' || url[end - 1] == '\t' || url[end - 1] == '\n' || url[end - 1] == '\r')) --end;
    if (start == end) return;
    std::string normalized(url.substr(start, end - start));
    if (normalized.find("://") == std::string::npos && normalized.rfind("about:", 0) != 0) {
        if (normalized.rfind("localhost", 0) == 0 ||
            normalized.rfind("127.0.0.1", 0) == 0 ||
            normalized.rfind("[::1]", 0) == 0) {
            normalized.insert(0, "http://");
        } else {
            normalized.insert(0, "https://");
        }
    }
    pending_browser_url_ = normalized;
    if (browser_view_) {
        NSString* url_str = string_from_view(normalized);
        NSURL* ns_url = [NSURL URLWithString:url_str];
        if (ns_url) [browser_view_ loadRequest:[NSURLRequest requestWithURL:ns_url]];
    }
    request_redraw();
}

void MacPlatformWindow::browser_back() {
    if (browser_view_ && browser_view_.canGoBack) {
        [browser_view_ goBack];
        request_redraw();
    }
}

void MacPlatformWindow::browser_forward() {
    if (browser_view_ && browser_view_.canGoForward) {
        [browser_view_ goForward];
        request_redraw();
    }
}

void MacPlatformWindow::browser_reload() {
    if (browser_view_) {
        [browser_view_ reload];
        request_redraw();
    }
}

PlatformWindow::BrowserState MacPlatformWindow::browser_state() const {
    BrowserState out;
    if (!browser_view_) {
        out.url = pending_browser_url_;
        return out;
    }
    out.url = string_from_ns(browser_view_.URL.absoluteString);
    if (out.url.empty()) out.url = pending_browser_url_;
    out.title = string_from_ns(browser_view_.title);
    out.loading = browser_view_.isLoading ? true : false;
    out.can_go_back = browser_view_.canGoBack ? true : false;
    out.can_go_forward = browser_view_.canGoForward ? true : false;
    return out;
}

std::optional<ImageAttachment> MacPlatformWindow::browser_screenshot() {
    if (!browser_view_ || ![NSThread isMainThread]) return std::nullopt;
    __block BOOL done = NO;
    __block NSImage* captured = nil;
    WKSnapshotConfiguration* cfg = [[WKSnapshotConfiguration alloc] init];
    [browser_view_ takeSnapshotWithConfiguration:cfg
                               completionHandler:^(NSImage* snapshotImage, NSError* error) {
                                   if (!error && snapshotImage) captured = snapshotImage;
                                   done = YES;
                               }];
    const double deadline = CACurrentMediaTime() + 3.0;
    while (!done && CACurrentMediaTime() < deadline) {
        [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                 beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    }
    if (!done || !captured) return std::nullopt;
    return encode_image_attachment(captured, "browser-screenshot.png");
}

std::string MacPlatformWindow::browser_eval_js(std::string_view script) {
    if (!browser_view_ || script.empty() || ![NSThread isMainThread]) return {};
    __block BOOL done = NO;
    __block NSString* result_str = nil;
    NSString* js = string_from_view(script);
    [browser_view_ evaluateJavaScript:js
                    completionHandler:^(id result, NSError* error) {
                        if (!error && result && result != [NSNull null]) {
                            result_str = [result description];
                        }
                        done = YES;
                    }];
    const double deadline = CACurrentMediaTime() + 3.0;
    while (!done && CACurrentMediaTime() < deadline) {
        [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                 beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    }
    if (!done || !result_str) return {};
    return string_from_ns(result_str);
}

std::vector<PlatformWindow::CapturableWindow> MacPlatformWindow::list_capturable_windows() {
    std::vector<CapturableWindow> out;
    @autoreleasepool {
        CFArrayRef list = CGWindowListCopyWindowInfo(
            kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
            kCGNullWindowID);
        if (!list) return out;
        const pid_t self_pid = ::getpid();
        NSArray* arr = (__bridge NSArray*)list;
        for (NSDictionary* info in arr) {
            if (out.size() >= 20) break;
            NSNumber* layer = info[(__bridge NSString*)kCGWindowLayer];
            if (!layer || layer.intValue != 0) continue;
            NSNumber* pid = info[(__bridge NSString*)kCGWindowOwnerPID];
            if (pid && pid.intValue == self_pid) continue;
            NSDictionary* bounds = info[(__bridge NSString*)kCGWindowBounds];
            const double w = bounds ? [bounds[@"Width"] doubleValue] : 0.0;
            const double h = bounds ? [bounds[@"Height"] doubleValue] : 0.0;
            if (w < 100.0 || h < 80.0) continue;
            NSNumber* wid = info[(__bridge NSString*)kCGWindowNumber];
            NSString* owner = info[(__bridge NSString*)kCGWindowOwnerName];
            NSString* name = info[(__bridge NSString*)kCGWindowName];
            if (!wid) continue;
            CapturableWindow cw;
            cw.window_id = wid.unsignedIntValue;
            cw.owner = owner ? string_from_ns(owner) : std::string();
            cw.title = name ? string_from_ns(name) : std::string();
            if (cw.owner.empty() && cw.title.empty()) continue;
            out.push_back(std::move(cw));
        }
        CFRelease(list);
    }
    return out;
}

std::optional<ImageAttachment> MacPlatformWindow::capture_window_image(uint32_t window_id) {
    if (window_id == 0) return std::nullopt;
    std::filesystem::path tmp;
    @autoreleasepool {
        NSString* path = [NSTemporaryDirectory()
            stringByAppendingPathComponent:[NSString stringWithFormat:@"gc-win-%u-%d.png", window_id, ::getpid()]];
        tmp = string_from_ns(path);
        NSTask* task = [[NSTask alloc] init];
        task.launchPath = @"/usr/sbin/screencapture";
        task.arguments = @[@"-l", [NSString stringWithFormat:@"%u", window_id], @"-x", @"-o", path];
        @try {
            [task launch];
            [task waitUntilExit];
        } @catch (NSException*) {
            return std::nullopt;
        }
        if (task.terminationStatus != 0) {
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            return std::nullopt;
        }
    }
    auto img = load_image_file(tmp);
    std::error_code ec;
    std::filesystem::remove(tmp, ec);
    return img;
}

bool MacPlatformWindow::voice_recording_active() const {
    return audio_recorder_ != nil && audio_recorder_.recording;
}

Result<void> MacPlatformWindow::start_voice_recording(const std::filesystem::path& output_wav) {
    if (voice_recording_active()) return Result<void>::success();
    const AVAuthorizationStatus status = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
    if (status == AVAuthorizationStatusDenied || status == AVAuthorizationStatusRestricted) {
        return Result<void>::failure("Microphone permission denied");
    }
    if (status == AVAuthorizationStatusNotDetermined) {
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL granted) {
            (void)granted;
        }];
        return Result<void>::failure("Microphone permission requested; click again after allowing");
    }
    std::error_code ec;
    if (!output_wav.parent_path().empty()) std::filesystem::create_directories(output_wav.parent_path(), ec);
    NSURL* url = [NSURL fileURLWithPath:string_from_view(output_wav.string())];
    NSDictionary* settings = @{
        AVFormatIDKey: @(kAudioFormatLinearPCM),
        AVSampleRateKey: @16000.0,
        AVNumberOfChannelsKey: @1,
        AVLinearPCMBitDepthKey: @16,
        AVLinearPCMIsFloatKey: @NO,
        AVLinearPCMIsBigEndianKey: @NO,
    };
    NSError* err = nil;
    AVAudioRecorder* rec = [[AVAudioRecorder alloc] initWithURL:url settings:settings error:&err];
    if (!rec || err) return Result<void>::failure("Could not initialize audio recorder");
    if (![rec record]) return Result<void>::failure("Could not start recording");
    audio_recorder_ = rec;
    audio_path_ = output_wav;
    return Result<void>::success();
}

Result<std::filesystem::path> MacPlatformWindow::stop_voice_recording() {
    if (!audio_recorder_) return Result<std::filesystem::path>::failure("Not recording");
    [audio_recorder_ stop];
    audio_recorder_ = nil;
    std::filesystem::path out = std::move(audio_path_);
    audio_path_.clear();
    std::error_code ec;
    if (!out.empty() && std::filesystem::is_regular_file(out, ec) &&
        std::filesystem::file_size(out, ec) > 44) {
        return Result<std::filesystem::path>::success(std::move(out));
    }
    return Result<std::filesystem::path>::failure("Recording empty");
}

void MacPlatformWindow::show_screen_frame(const ScreenOverlay& overlay) {
    if (overlay.rect.empty() || overlay.jpeg_bytes.empty()) {
        if (screen_host_) {
            screen_host_.hidden = YES;
        }
        if (screen_image_view_) {
            screen_image_view_.image = nil;
        }
        last_screen_seq_ = 0;
        last_screen_image_size_ = CGSizeZero;
        return;
    }
    if (!screen_host_) {
        screen_host_ = [[NSView alloc] initWithFrame:NSZeroRect];
        screen_host_.wantsLayer = YES;
        screen_host_.layer.backgroundColor = [NSColor colorWithCalibratedWhite:0.06 alpha:1.0].CGColor;
        screen_host_.layer.cornerRadius = 10.0;
        screen_host_.layer.masksToBounds = YES;
        screen_host_.layer.borderWidth = 1.0;
        screen_host_.layer.borderColor = [NSColor colorWithCalibratedWhite:1.0 alpha:0.08].CGColor;

        screen_image_view_ = [[NSImageView alloc] initWithFrame:NSZeroRect];
        screen_image_view_.imageScaling = NSImageScaleProportionallyUpOrDown;
        screen_image_view_.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [screen_host_ addSubview:screen_image_view_];

        screen_marker_layer_ = [CAShapeLayer layer];
        screen_marker_layer_.fillColor = [NSColor colorWithCalibratedRed:0.95 green:0.38 blue:0.18 alpha:0.22].CGColor;
        screen_marker_layer_.strokeColor = [NSColor colorWithCalibratedRed:0.95 green:0.38 blue:0.18 alpha:0.95].CGColor;
        screen_marker_layer_.lineWidth = 2.0;
        screen_marker_layer_.hidden = YES;
        [screen_host_.layer addSublayer:screen_marker_layer_];

        [window_.contentView addSubview:screen_host_ positioned:NSWindowAbove relativeTo:view_];
    }

    if (overlay.frame_seq != last_screen_seq_) {
        NSData* data = [NSData dataWithBytes:overlay.jpeg_bytes.data() length:overlay.jpeg_bytes.size()];
        NSImage* img = data ? [[NSImage alloc] initWithData:data] : nil;
        if (img) {
            screen_image_view_.image = img;
            last_screen_image_size_ = img.size;
            last_screen_seq_ = overlay.frame_seq;
        }
    }

    screen_host_.hidden = NO;
    const CGFloat h = window_.contentView.bounds.size.height;
    const NSRect host_frame = NSMakeRect(overlay.rect.x, h - overlay.rect.y - overlay.rect.h,
                                         overlay.rect.w, overlay.rect.h);
    if (!NSEqualRects(screen_host_.frame, host_frame)) {
        screen_host_.frame = host_frame;
        screen_image_view_.frame = screen_host_.bounds;
    }
    screen_host_.layer.borderColor = overlay.paused
        ? [NSColor colorWithCalibratedRed:0.96 green:0.71 blue:0.29 alpha:0.85].CGColor
        : [NSColor colorWithCalibratedWhite:1.0 alpha:0.08].CGColor;
    screen_host_.layer.borderWidth = overlay.paused ? 1.5 : 1.0;

    if (overlay.has_marker && last_screen_image_size_.width > 0 && last_screen_image_size_.height > 0) {
        const CGFloat bw = screen_host_.bounds.size.width;
        const CGFloat bh = screen_host_.bounds.size.height;
        const CGFloat img_aspect = last_screen_image_size_.width / last_screen_image_size_.height;
        const CGFloat box_aspect = (bh > 0) ? (bw / bh) : 1.0;
        CGFloat draw_w = bw, draw_h = bh, draw_x = 0, draw_y = 0;
        if (img_aspect > box_aspect) {
            draw_w = bw;
            draw_h = bw / img_aspect;
            draw_y = (bh - draw_h) * 0.5;
        } else {
            draw_h = bh;
            draw_w = bh * img_aspect;
            draw_x = (bw - draw_w) * 0.5;
        }
        // CoreAnimation layer coordinates on macOS NSView are bottom-left origin.
        const CGFloat mx = draw_x + overlay.marker_nx * draw_w;
        const CGFloat my = draw_y + (1.0 - overlay.marker_ny) * draw_h;
        const CGFloat r = 12.0;
        CGMutablePathRef path = CGPathCreateMutable();
        CGPathAddEllipseInRect(path, nullptr, CGRectMake(mx - r, my - r, r * 2.0, r * 2.0));
        screen_marker_layer_.path = path;
        CGPathRelease(path);
        screen_marker_layer_.hidden = NO;
    } else {
        screen_marker_layer_.hidden = YES;
    }
}

void MacPlatformWindow::release_unused_memory() {
    if (renderer_) renderer_->release_unused_memory();
    if (metal_renderer_) {
        metal_renderer_->release_unused_memory();
        if (renderer_) metal_renderer_->sync_released_atlases(renderer_->atlas());
    }
    if (screen_host_ && screen_host_.hidden && screen_image_view_) {
        screen_image_view_.image = nil;
        last_screen_seq_ = 0;
        last_screen_image_size_ = CGSizeZero;
    }
    malloc_zone_pressure_relief(nullptr, 0);
}

void MacPlatformWindow::quit() {
    if (may_quit_ && !may_quit_()) {
        request_redraw();
        return;
    }
    running_ = false;
    GCMetalView* view = view_;
    NSApplication* application = NSApp;
    void (^stop_app)(void) = ^{
        [view setAnimating:NO];
        [application stop:nil];
        NSEvent* wakeup = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                             location:NSZeroPoint
                                        modifierFlags:0
                                            timestamp:0
                                         windowNumber:0
                                              context:nil
                                              subtype:0
                                                data1:0
                                                data2:0];
        if (wakeup) [application postEvent:wakeup atStart:YES];
    };
    if ([NSThread isMainThread]) {
        stop_app();
    } else {
        dispatch_async(dispatch_get_main_queue(), stop_app);
    }
}

void MacPlatformWindow::layout_traffic_lights() {
    [view_ layoutTrafficLights];
}

std::unique_ptr<PlatformWindow> PlatformWindow::create(const WindowConfig& cfg) {
    @autoreleasepool {
        auto window = std::make_unique<MacPlatformWindow>(cfg);
        if (!window->valid()) return nullptr;
        return std::unique_ptr<PlatformWindow>(window.release());
    }
}

// The .app ships assets/fonts in Resources; dev builds read the source tree.
std::string bundled_font_path(std::string_view file) {
    @autoreleasepool {
        NSString* name = [[NSString alloc] initWithBytes:file.data() length:file.size() encoding:NSUTF8StringEncoding];
        NSString* path = [[NSBundle mainBundle] pathForResource:name ofType:nil inDirectory:@"fonts"];
        return path ? std::string(path.fileSystemRepresentation)
                    : std::string(GREENCODE_SOURCE_DIR "/assets/fonts/") + std::string(file);
    }
}

bool decode_base64_image(std::string_view data_base64, uint32_t max_dim, DecodedImage& out) {
    out = {};
    auto bytes = crypto::base64_decode(data_base64);
    if (!bytes || bytes->empty()) return false;

    @autoreleasepool {
        CFDataRef cf_data = CFDataCreateWithBytesNoCopy(
            kCFAllocatorDefault, bytes->data(), static_cast<CFIndex>(bytes->size()),
            kCFAllocatorNull);
        if (!cf_data) return false;
        CGImageSourceRef src = CGImageSourceCreateWithData(cf_data, nullptr);
        CFRelease(cf_data);
        if (!src) return false;

        CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(src, 0, nullptr);
        if (props) {
            int pw = 0, ph = 0, orient = 1;
            if (CFNumberRef nw = (CFNumberRef)CFDictionaryGetValue(props, kCGImagePropertyPixelWidth)) {
                CFNumberGetValue(nw, kCFNumberIntType, &pw);
            }
            if (CFNumberRef nh = (CFNumberRef)CFDictionaryGetValue(props, kCGImagePropertyPixelHeight)) {
                CFNumberGetValue(nh, kCFNumberIntType, &ph);
            }
            if (CFNumberRef no = (CFNumberRef)CFDictionaryGetValue(props, kCGImagePropertyOrientation)) {
                CFNumberGetValue(no, kCFNumberIntType, &orient);
            }
            if (orient >= 5 && orient <= 8) std::swap(pw, ph);
            if (pw > 0 && ph > 0) {
                out.orig_width = static_cast<uint32_t>(pw);
                out.orig_height = static_cast<uint32_t>(ph);
            }
            CFRelease(props);
        }

        const uint32_t target_max = max_dim > 0 ? max_dim : 2048;
        NSDictionary* opts = @{
            (__bridge NSString*)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
            (__bridge NSString*)kCGImageSourceCreateThumbnailWithTransform: @YES,
            (__bridge NSString*)kCGImageSourceThumbnailMaxPixelSize: @(target_max),
            (__bridge NSString*)kCGImageSourceShouldCache: @NO,
        };
        CGImageRef cg = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
        if (!cg) cg = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
        CFRelease(src);
        if (!cg) return false;

        const size_t w = CGImageGetWidth(cg);
        const size_t h = CGImageGetHeight(cg);
        if (w == 0 || h == 0) {
            CGImageRelease(cg);
            return false;
        }
        if (out.orig_width == 0 || out.orig_height == 0) {
            out.orig_width = static_cast<uint32_t>(w);
            out.orig_height = static_cast<uint32_t>(h);
        }

        out.width = static_cast<uint32_t>(w);
        out.height = static_cast<uint32_t>(h);
        out.rgba.assign(w * h * 4, 0);
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        const CGBitmapInfo bitmap_info =
            static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) |
            static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Big);
        CGContextRef ctx = CGBitmapContextCreate(out.rgba.data(), w, h, 8, w * 4, srgb, bitmap_info);
        CGColorSpaceRelease(srgb);
        if (!ctx) {
            CGImageRelease(cg);
            out = {};
            return false;
        }
        CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
        CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)), cg);
        CGContextRelease(ctx);
        CGImageRelease(cg);
        return true;
    }
}

bool rasterize_harness_icon(std::string_view name, uint32_t w, uint32_t h, std::vector<uint8_t>& alpha) {
    @autoreleasepool {
        NSString* file = [[NSString alloc] initWithBytes:name.data()
                                                  length:name.size()
                                                encoding:NSUTF8StringEncoding];
        const bool symbol = [file hasPrefix:@"sf:"];
        NSImage* image = nil;
        if (symbol) {
            NSImageSymbolConfiguration* config = [NSImageSymbolConfiguration
                configurationWithPointSize:std::min(w, h) * 0.80
                                    weight:NSFontWeightRegular];
            image = [[NSImage imageWithSystemSymbolName:[file substringFromIndex:3]
                               accessibilityDescription:nil] imageWithSymbolConfiguration:config];
        } else {
            // The .app ships assets/harness in Resources; dev builds read the source tree.
            NSString* path = [[NSBundle mainBundle] pathForResource:file ofType:@"svg" inDirectory:@"harness"];
            if (!path) path = [NSString stringWithFormat:@"%s/assets/harness/%@.svg", GREENCODE_SOURCE_DIR, file];
            image = [[NSImage alloc] initWithContentsOfFile:path];
        }
        const NSSize size = image ? image.size : NSZeroSize;
        if (size.width <= 0 || size.height <= 0) return false;

        // NSImage cannot draw into alpha-only contexts; render RGBA and keep the alpha.
        std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4, 0);
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(rgba.data(), w, h, 8, w * 4, space,
                                                 static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast));
        CGColorSpaceRelease(space);
        if (!ctx) return false;
        // Symbols keep their designed size so strokes match across icons.
        const CGFloat room = std::min(w / size.width, h / size.height);
        const CGFloat fit = symbol ? std::min<CGFloat>(1.0, room) : room;
        const NSRect dst = NSMakeRect((w - size.width * fit) * 0.5, (h - size.height * fit) * 0.5,
                                      size.width * fit, size.height * fit);
        [NSGraphicsContext saveGraphicsState];
        NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithCGContext:ctx flipped:NO];
        [image drawInRect:dst];
        [NSGraphicsContext restoreGraphicsState];
        CGContextRelease(ctx);

        alpha.resize(static_cast<size_t>(w) * h);
        for (size_t i = 0; i < alpha.size(); ++i) alpha[i] = rgba[i * 4 + 3];
        return true;
    }
}

}  // namespace greencode::ui
