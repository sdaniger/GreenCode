#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <utility>

#ifdef __APPLE__
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#endif

namespace greencode::ui {
namespace {

struct Utf8Char {
    uint32_t codepoint;
    size_t next;
};

Utf8Char decode_utf8(std::string_view text, size_t offset) {
    const auto first = static_cast<unsigned char>(text[offset]);
    if (first < 0x80) return {first, offset + 1};

    size_t length = 0;
    uint32_t codepoint = 0;
    uint32_t minimum = 0;
    if ((first & 0xe0) == 0xc0) {
        length = 2;
        codepoint = first & 0x1f;
        minimum = 0x80;
    } else if ((first & 0xf0) == 0xe0) {
        length = 3;
        codepoint = first & 0x0f;
        minimum = 0x800;
    } else if ((first & 0xf8) == 0xf0) {
        length = 4;
        codepoint = first & 0x07;
        minimum = 0x10000;
    } else {
        return {first, offset + 1};
    }

    if (offset + length > text.size()) return {first, offset + 1};
    for (size_t i = 1; i < length; ++i) {
        const auto next = static_cast<unsigned char>(text[offset + i]);
        if ((next & 0xc0) != 0x80) return {first, offset + 1};
        codepoint = (codepoint << 6) | (next & 0x3f);
    }
    if (codepoint < minimum || codepoint > 0x10ffff ||
        (codepoint >= 0xd800 && codepoint <= 0xdfff)) {
        return {first, offset + 1};
    }
    return {codepoint, offset + length};
}

bool is_cjk(uint32_t cp) {
    return (cp >= 0x3040 && cp <= 0x30ff) ||   // Hiragana / Katakana
           (cp >= 0x3400 && cp <= 0x4dbf) ||   // CJK extension A
           (cp >= 0x4e00 && cp <= 0x9fff) ||   // CJK unified ideographs
           (cp >= 0xf900 && cp <= 0xfaff) ||   // Compatibility ideographs
           (cp >= 0xff66 && cp <= 0xff9d) ||   // Half-width Katakana
           (cp >= 0x20000 && cp <= 0x3134f);
}

bool is_emoji(uint32_t cp) {
    return (cp >= 0x1f000 && cp <= 0x1faff) ||
           (cp >= 0x2600 && cp <= 0x27bf);
}

bool is_horizontal_space(uint32_t cp) {
    return cp == ' ' || cp == '\t';
}

#ifdef __APPLE__
size_t utf16_units(uint32_t cp) {
    return cp > 0xffff ? 2 : 1;
}

// Index N in the result is the UTF-8 byte offset for UTF-16 index N. An index
// between a surrogate pair maps to the scalar's first byte, never its middle.
std::vector<size_t> make_utf16_byte_map(std::string_view text) {
    std::vector<size_t> map;
    map.reserve(text.size() + 1);
    map.push_back(0);
    size_t offset = 0;
    while (offset < text.size()) {
        const Utf8Char decoded = decode_utf8(text, offset);
        if (utf16_units(decoded.codepoint) == 2) map.push_back(offset);
        offset = decoded.next;
        map.push_back(offset);
    }
    return map;
}

size_t byte_offset_for_utf16(
    const std::vector<size_t>& map,
    size_t utf16_index,
    size_t text_size) {
    if (map.empty()) return 0;
    if (utf16_index >= map.size()) return text_size;
    return map[utf16_index];
}
#endif

float fallback_line_height(float size_px) {
    return std::max(0.f, size_px) * 1.35f;
}

float fallback_char_width(uint32_t cp, float size_px, FontStyle style) {
    if (cp == '\n' || cp == '\r') return 0.f;
    if (cp == '\t') return size_px * 2.4f;
    const bool mono = style == FontStyle::Mono || style == FontStyle::MonoBold;
    if (mono) return size_px * 0.60f;
    if (is_cjk(cp)) return size_px;
    if (is_emoji(cp)) return size_px * 1.20f;
    if (cp == ' ') return size_px * 0.28f;
    if (cp >= '0' && cp <= '9') return size_px * 0.56f;
    if (cp >= 'A' && cp <= 'Z') return size_px * 0.62f;
    if (cp >= 'a' && cp <= 'z') return size_px * 0.52f;
    if (cp < 0x80) return size_px * 0.32f;
    return size_px * 0.55f;
}

Size fallback_measure(std::string_view text, float size_px, FontStyle style) {
    float width = 0.f;
    size_t offset = 0;
    while (offset < text.size()) {
        const Utf8Char decoded = decode_utf8(text, offset);
        width += fallback_char_width(decoded.codepoint, size_px, style);
        offset = decoded.next;
    }
    return {width, fallback_line_height(size_px)};
}

size_t fallback_char_offset(
    std::string_view text,
    float size_px,
    FontStyle style,
    float x) {
    if (x <= 0.f) return 0;
    float current_x = 0.f;
    size_t offset = 0;
    while (offset < text.size()) {
        const Utf8Char decoded = decode_utf8(text, offset);
        const float advance = fallback_char_width(decoded.codepoint, size_px, style);
        if (x < current_x + advance * 0.5f) return offset;
        current_x += advance;
        offset = decoded.next;
    }
    return text.size();
}

void append_trimmed_span(
    std::vector<ByteSpan>& out,
    std::string_view text,
    size_t start,
    size_t end) {
    while (end > start) {
        const unsigned char c = static_cast<unsigned char>(text[end - 1]);
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
        --end;
    }
    out.push_back({start, end});
}

std::vector<ByteSpan> fallback_wrap(
    std::string_view text,
    float max_width,
    float size_px,
    FontStyle style) {
    std::vector<ByteSpan> out;
    if (text.empty()) return out;
    if (max_width <= 0.f) {
        out.push_back({0, text.size()});
        return out;
    }

    size_t paragraph_start = 0;
    while (paragraph_start <= text.size()) {
        const size_t newline = text.find('\n', paragraph_start);
        const size_t paragraph_end = newline == std::string_view::npos ? text.size() : newline;
        size_t line_start = paragraph_start;
        size_t offset = paragraph_start;
        size_t last_break = std::numeric_limits<size_t>::max();
        float line_width = 0.f;

        while (offset < paragraph_end) {
            const Utf8Char decoded = decode_utf8(text, offset);
            if (decoded.next > paragraph_end) break;
            const float advance = fallback_char_width(decoded.codepoint, size_px, style);
            if (offset > line_start && line_width + advance > max_width) {
                const size_t break_at = last_break != std::numeric_limits<size_t>::max() &&
                                                last_break > line_start
                                            ? last_break
                                            : offset;
                append_trimmed_span(out, text, line_start, break_at);
                size_t next = break_at;
                while (next < paragraph_end &&
                       is_horizontal_space(static_cast<unsigned char>(text[next]))) {
                    ++next;
                }
                line_start = next;
                offset = next;
                line_width = 0.f;
                last_break = std::numeric_limits<size_t>::max();
                continue;
            }

            line_width += advance;
            offset = decoded.next;
            if (is_horizontal_space(decoded.codepoint) || is_cjk(decoded.codepoint)) {
                last_break = offset;
            }
        }
        append_trimmed_span(out, text, line_start, paragraph_end);

        if (newline == std::string_view::npos) break;
        paragraph_start = newline + 1;
        if (paragraph_start == text.size()) {
            out.push_back({text.size(), text.size()});
            break;
        }
    }
    return out;
}

#ifdef __APPLE__

CFAttributedStringRef create_attributed_string(std::string_view text, CTFontRef font) {
    if (text.empty()) return nullptr;
    CFStringRef string = CFStringCreateWithBytes(
        nullptr,
        reinterpret_cast<const UInt8*>(text.data()),
        static_cast<CFIndex>(text.size()),
        kCFStringEncodingUTF8,
        false);
    if (!string) return nullptr;

    const void* keys[] = {kCTFontAttributeName};
    const void* values[] = {font};
    CFDictionaryRef attributes = CFDictionaryCreate(
        nullptr,
        keys,
        values,
        1,
        &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef result = attributes
                                       ? CFAttributedStringCreate(nullptr, string, attributes)
                                       : nullptr;
    if (attributes) CFRelease(attributes);
    CFRelease(string);
    return result;
}

CTLineRef create_line(std::string_view text, CTFontRef font) {
    CFAttributedStringRef attributed = create_attributed_string(text, font);
    if (!attributed) return nullptr;
    CTLineRef line = CTLineCreateWithAttributedString(attributed);
    CFRelease(attributed);
    return line;
}

bool is_apple_horizontal_space(UniChar c) {
    return c == ' ' || c == '\t';
}

bool is_apple_line_break(UniChar c) {
    return c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029;
}

#endif

}  // namespace

struct FontAtlas::Impl {
    static constexpr uint32_t INITIAL_WIDTH = 1024;
    static constexpr uint32_t ATLAS_HEIGHT = 4096;
    static constexpr uint32_t MAX_WIDTH = 4096;
#ifdef __APPLE__
    static constexpr int SCRATCH_SIZE = 128;
#endif

    uint32_t atlas_width = INITIAL_WIDTH;
    uint32_t atlas_height = ATLAS_HEIGHT;
    std::vector<uint8_t> pixels = std::vector<uint8_t>(INITIAL_WIDTH * ATLAS_HEIGHT, 0);
    uint64_t atlas_version = 1;
    float scale = 1.f;
    bool expanded = false;
    uint32_t shelf_x = 0;
    uint32_t shelf_y = 0;
    uint32_t shelf_height = 0;

#ifdef __APPLE__
    struct GlyphKey {
        uint32_t font_id = 0;
        CGGlyph glyph = 0;
        uint32_t size_quarter_px = 0;
        uint32_t subpixel = 0;  // quarter device pixels to the right

        bool operator<(const GlyphKey& other) const noexcept {
            if (font_id != other.font_id) return font_id < other.font_id;
            if (glyph != other.glyph) return glyph < other.glyph;
            if (size_quarter_px != other.size_quarter_px) return size_quarter_px < other.size_quarter_px;
            return subpixel < other.subpixel;
        }
    };

    struct GlyphEntry {
        uint32_t x = 0;
        uint32_t y = 0;
        uint32_t w = 0;
        uint32_t h = 0;
        float offset_x = 0.f;
        float offset_y = 0.f;
        bool color = false;  // lives in color_pixels
    };

    CTFontDescriptorRef mono_descriptor = nullptr;
    // Emoji keep their own colors in a second, RGBA atlas.
    std::vector<uint8_t> color_pixels;
    uint64_t color_version = 0;
    uint32_t color_x = 0, color_y = 0, color_row = 0;
    CGColorSpaceRef gray_color_space = nullptr;
    CGContextRef scratch_context = nullptr;
    std::vector<uint8_t> scratch_pixels = std::vector<uint8_t>(SCRATCH_SIZE * SCRATCH_SIZE, 0);
    std::map<uint64_t, CTFontRef> font_cache;
    std::vector<CTFontRef> identified_fonts;
    std::map<GlyphKey, GlyphEntry> glyph_cache;
    std::map<std::pair<std::string, uint32_t>, GlyphEntry> icon_cache;  // w == 0: no such icon
    std::vector<CGGlyph> glyph_buffer;
    std::vector<CGPoint> position_buffer;
    std::vector<CFIndex> string_index_buffer;
    std::vector<CGSize> advance_buffer;

    Impl() {
        const std::string mono = bundled_font_path("JetBrainsMono.woff2");
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(
            nullptr, reinterpret_cast<const UInt8*>(mono.data()), static_cast<CFIndex>(mono.size()), false);
        CFArrayRef found = url ? CTFontManagerCreateFontDescriptorsFromURL(url) : nullptr;
        if (found && CFArrayGetCount(found) > 0) {
            mono_descriptor = static_cast<CTFontDescriptorRef>(CFArrayGetValueAtIndex(found, 0));
            CFRetain(mono_descriptor);
        }
        if (found) CFRelease(found);
        if (url) CFRelease(url);
        gray_color_space = CGColorSpaceCreateDeviceGray();
        if (gray_color_space) {
            scratch_context = CGBitmapContextCreate(
                scratch_pixels.data(),
                SCRATCH_SIZE,
                SCRATCH_SIZE,
                8,
                SCRATCH_SIZE,
                gray_color_space,
                kCGImageAlphaNone);
        }
    }

    ~Impl() {
        if (mono_descriptor) CFRelease(mono_descriptor);
        if (scratch_context) CFRelease(scratch_context);
        if (gray_color_space) CFRelease(gray_color_space);
        for (const auto& [key, font] : font_cache) CFRelease(font);
        for (CTFontRef font : identified_fonts) CFRelease(font);
    }

    // Fonts are made at their logical size and scaled while drawing: the system
    // font picks its letter shapes and spacing by size, so a doubled size would
    // give small text the tight spacing of a headline.
    static float font_size(float size_px) {
        return std::max(1.f, std::round(size_px * 4.f) / 4.f);
    }

    CTFontRef create_bundled_mono(float size, bool bold) {
        if (!mono_descriptor) return nullptr;
        const int axis = 0x77676874;  // 'wght'
        const float wght = bold ? 700.f : 400.f;
        CFNumberRef axis_key = CFNumberCreate(nullptr, kCFNumberIntType, &axis);
        CFNumberRef axis_value = CFNumberCreate(nullptr, kCFNumberFloatType, &wght);
        CFDictionaryRef variation = CFDictionaryCreate(
            nullptr, reinterpret_cast<const void**>(&axis_key), reinterpret_cast<const void**>(&axis_value), 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        // The bundled file covers Latin only; Menlo keeps box drawing on the grid.
        CTFontDescriptorRef menlo = CTFontDescriptorCreateWithNameAndSize(CFSTR("Menlo-Regular"), size);
        CFArrayRef cascade = CFArrayCreate(nullptr, reinterpret_cast<const void**>(&menlo), 1, &kCFTypeArrayCallBacks);
        const void* keys[] = {kCTFontVariationAttribute, kCTFontCascadeListAttribute};
        const void* values[] = {variation, cascade};
        CFDictionaryRef attributes = CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                                        &kCFTypeDictionaryValueCallBacks);
        CTFontDescriptorRef d = CTFontDescriptorCreateCopyWithAttributes(mono_descriptor, attributes);
        CTFontRef font = d ? CTFontCreateWithFontDescriptor(d, size, nullptr) : nullptr;
        if (d) CFRelease(d);
        CFRelease(attributes);
        CFRelease(cascade);
        CFRelease(menlo);
        CFRelease(variation);
        CFRelease(axis_value);
        CFRelease(axis_key);
        return font;
    }

    CTFontRef create_font(FontStyle style, float size) {
        CTFontRef base = nullptr;
        if (style == FontStyle::Mono || style == FontStyle::MonoBold) {
            // CoreText answers an unknown name with Helvetica, never null, so
            // check what came back. SF Mono is only there when installed by hand.
            const bool bold = style == FontStyle::MonoBold;
            if (CTFontRef font = create_bundled_mono(size, bold)) return font;
            for (CFStringRef name : {bold ? CFSTR("SFMono-Bold") : CFSTR("SFMono-Regular"),
                                     bold ? CFSTR("Menlo-Bold") : CFSTR("Menlo-Regular")}) {
                CTFontRef font = CTFontCreateWithName(name, size, nullptr);
                CFStringRef actual = font ? CTFontCopyPostScriptName(font) : nullptr;
                const bool found = actual && CFEqual(actual, name);
                if (actual) CFRelease(actual);
                if (found) return font;
                if (font) CFRelease(font);
            }
            return CTFontCreateUIFontForLanguage(kCTFontUIFontUserFixedPitch, size, nullptr);
        } else {
            base = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, size, nullptr);
            if (!base) {
                base = CTFontCreateWithName(CFSTR(".AppleSystemUIFont"), size, nullptr);
            }
        }
        if (!base) return nullptr;
        if (style == FontStyle::UiItalic) {
            CTFontRef italic = CTFontCreateCopyWithSymbolicTraits(base, size, nullptr, kCTFontTraitItalic,
                                                                  kCTFontTraitItalic);
            if (!italic) return base;
            CFRelease(base);
            return italic;
        }

        float weight = 0.f;
        switch (style) {
            case FontStyle::UiMedium: weight = 0.23f; break;
            case FontStyle::UiSemiBold: weight = 0.30f; break;
            case FontStyle::UiBold: weight = 0.40f; break;
            default: return base;
        }

        CTFontDescriptorRef descriptor = CTFontCopyFontDescriptor(base);
        CFNumberRef number = CFNumberCreate(nullptr, kCFNumberFloatType, &weight);
        const void* trait_keys[] = {kCTFontWeightTrait};
        const void* trait_values[] = {number};
        CFDictionaryRef traits = number
                                     ? CFDictionaryCreate(
                                           nullptr,
                                           trait_keys,
                                           trait_values,
                                           1,
                                           &kCFTypeDictionaryKeyCallBacks,
                                           &kCFTypeDictionaryValueCallBacks)
                                     : nullptr;
        const void* attribute_keys[] = {kCTFontTraitsAttribute};
        const void* attribute_values[] = {traits};
        CFDictionaryRef attributes = traits
                                         ? CFDictionaryCreate(
                                               nullptr,
                                               attribute_keys,
                                               attribute_values,
                                               1,
                                               &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks)
                                         : nullptr;
        CTFontDescriptorRef weighted_descriptor =
            attributes ? CTFontDescriptorCreateCopyWithAttributes(descriptor, attributes)
                       : nullptr;
        CTFontRef weighted = weighted_descriptor
                                 ? CTFontCreateWithFontDescriptor(
                                       weighted_descriptor, size, nullptr)
                                 : nullptr;
        if (weighted_descriptor) CFRelease(weighted_descriptor);
        if (attributes) CFRelease(attributes);
        if (traits) CFRelease(traits);
        if (number) CFRelease(number);
        if (descriptor) CFRelease(descriptor);
        if (weighted) {
            CFRelease(base);
            return weighted;
        }
        return base;
    }

    CTFontRef font_for(FontStyle style, float size_px) {
        const float size = font_size(size_px);
        const uint32_t size_key = static_cast<uint32_t>(std::lround(size * 4.f));
        const uint64_t key = (static_cast<uint64_t>(style) << 32) | size_key;
        if (auto it = font_cache.find(key); it != font_cache.end()) return it->second;
        CTFontRef font = create_font(style, size);
        if (font) font_cache.emplace(key, font);
        return font;
    }

    uint32_t identify_font(CTFontRef font) {
        for (size_t i = 0; i < identified_fonts.size(); ++i) {
            if (identified_fonts[i] == font || CFEqual(identified_fonts[i], font)) {
                return static_cast<uint32_t>(i);
            }
        }
        CFRetain(font);
        identified_fonts.push_back(font);
        return static_cast<uint32_t>(identified_fonts.size() - 1);
    }

    bool expand_atlas() {
        if (expanded || atlas_width != INITIAL_WIDTH) return false;
        const uint32_t old_width = atlas_width;
        const uint32_t new_width = MAX_WIDTH;
        pixels.resize(static_cast<size_t>(new_width) * atlas_height, 0);
        // resize() preserves the old tightly packed rows at the start. Move
        // bottom-up so the wider destination stride cannot overwrite a source.
        for (size_t y = atlas_height - 1; y > 0; --y) {
            std::memmove(
                pixels.data() + y * new_width,
                pixels.data() + y * old_width,
                old_width);
        }
        atlas_width = new_width;
        expanded = true;
        ++atlas_version;
        return true;
    }

    bool allocate_glyph(uint32_t w, uint32_t h, uint32_t& out_x, uint32_t& out_y) {
        const uint32_t packed_w = w + 2;
        const uint32_t packed_h = h + 2;
        for (int attempt = 0; attempt < 3; ++attempt) {
            uint32_t x = shelf_x;
            uint32_t y = shelf_y;
            uint32_t row_height = shelf_height;
            if (x + packed_w > atlas_width) {
                x = 0;
                y += row_height;
                row_height = 0;
            }
            if (y + packed_h <= atlas_height && x + packed_w <= atlas_width) {
                out_x = x + 1;
                out_y = y + 1;
                shelf_x = x + packed_w;
                shelf_y = y;
                shelf_height = std::max(row_height, packed_h);
                return true;
            }
            if (attempt == 0 && expand_atlas()) continue;
            if (attempt <= 1) {
                // Atlas is full and cannot grow further (or is still full after
                // growing): reset so active glyphs re-rasterize. Must also run
                // when attempt == 0 and expansion is exhausted — otherwise the
                // loop breaks here and every later glyph fails forever.
                // icon_cache holds atlas coordinates too, so it must be dropped
                // alongside glyph_cache or icons keep sampling stale texels.
                std::erase_if(glyph_cache, [](const auto& g) { return !g.second.color; });
                icon_cache.clear();
                std::fill(pixels.begin(), pixels.end(), uint8_t{0});
                shelf_x = 0;
                shelf_y = 0;
                shelf_height = 0;
                ++atlas_version;
                continue;
            }
            break;
        }
        return false;
    }

    // Draws the glyph `subpixel` quarters of a device pixel right of a pixel edge,
    // so the bitmap can be copied to the screen pixel for pixel.
    bool rasterize_glyph(CTFontRef font, const GlyphKey& key, GlyphEntry& entry) {
        CGRect b = CTFontGetBoundingRectsForGlyphs(font, kCTFontOrientationDefault, &key.glyph, nullptr, 1);
        if (CGRectIsNull(b) || CGRectIsInfinite(b) || b.size.width <= 0.01f || b.size.height <= 0.01f) return false;
        const CGFloat shift = key.subpixel * 0.25;
        constexpr int pad = 1;
        const int left = static_cast<int>(std::floor(b.origin.x * scale + shift)) - pad;
        const int right = static_cast<int>(std::ceil(CGRectGetMaxX(b) * scale + shift)) + pad;
        const int bottom = static_cast<int>(std::floor(b.origin.y * scale)) - pad;
        const int top = static_cast<int>(std::ceil(CGRectGetMaxY(b) * scale)) + pad;
        const int w = right - left, h = top - bottom;
        if (w <= 0 || h <= 0 || w > SCRATCH_SIZE || h > SCRATCH_SIZE) return false;

        entry.color = (CTFontGetSymbolicTraits(font) & kCTFontTraitColorGlyphs) != 0;
        std::vector<uint8_t> rgba;
        CGContextRef context = scratch_context;
        if (entry.color) {
            rgba.assign(static_cast<size_t>(w) * h * 4, 0);
            CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            context = CGBitmapContextCreate(rgba.data(), w, h, 8, w * 4, rgb,
                                            static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast));
            CGColorSpaceRelease(rgb);
        } else {
            std::memset(scratch_pixels.data(), 0, scratch_pixels.size());
        }
        if (!context) return false;
        CGContextSaveGState(context);
        CGContextSetTextMatrix(context, CGAffineTransformIdentity);
        CGContextSetGrayFillColor(context, 1.f, 1.f);
        CGContextSetShouldAntialias(context, true);
        CGContextSetShouldSmoothFonts(context, false);  // no stem dilation
        CGContextSetAllowsFontSubpixelPositioning(context, true);
        CGContextSetShouldSubpixelPositionFonts(context, true);
        CGContextSetAllowsFontSubpixelQuantization(context, false);
        CGContextSetShouldSubpixelQuantizeFonts(context, false);
        CGContextTranslateCTM(context, shift - left, -bottom);
        CGContextScaleCTM(context, scale, scale);
        const CGPoint origin = CGPointZero;
        CTFontDrawGlyphs(font, &key.glyph, &origin, 1, context);
        CGContextRestoreGState(context);

        entry.w = static_cast<uint32_t>(w);
        entry.h = static_cast<uint32_t>(h);
        entry.offset_x = static_cast<float>(left);
        entry.offset_y = static_cast<float>(-top);
        if (entry.color) {
            CGContextRelease(context);
            return store_color(rgba, entry);
        }
        if (!allocate_glyph(entry.w, entry.h, entry.x, entry.y)) return false;
        // The raw rows of a CGBitmapContext run top to bottom; the glyph sits in
        // the lower left corner of the scratch bitmap.
        for (int row = 0; row < h; ++row) {
            std::memcpy(pixels.data() + (static_cast<size_t>(entry.y) + row) * atlas_width + entry.x,
                        scratch_pixels.data() + static_cast<size_t>(SCRATCH_SIZE - h + row) * SCRATCH_SIZE, w);
        }
        ++atlas_version;
        return true;
    }

    bool store_color(const std::vector<uint8_t>& rgba, GlyphEntry& entry) {
        constexpr uint32_t side = FontAtlas::COLOR_SIZE;
        if (color_x + entry.w + 1 > side) {
            color_x = 0;
            color_y += color_row;
            color_row = 0;
        }
        if (color_pixels.empty() || color_y + entry.h + 1 > side) {
            color_pixels.assign(static_cast<size_t>(side) * side * 4, 0);
            std::erase_if(glyph_cache, [](const auto& g) { return g.second.color; });
            color_x = color_y = color_row = 0;
        }
        entry.x = color_x;
        entry.y = color_y;
        for (uint32_t row = 0; row < entry.h; ++row) {
            std::memcpy(color_pixels.data() + ((static_cast<size_t>(entry.y) + row) * side + entry.x) * 4,
                        rgba.data() + static_cast<size_t>(row) * entry.w * 4, entry.w * 4);
        }
        color_x += entry.w + 1;
        color_row = std::max(color_row, entry.h + 1);
        ++color_version;
        return true;
    }

    bool glyph_for(CTFontRef font, CGGlyph glyph, uint32_t subpixel, GlyphEntry& entry) {
        const GlyphKey key = {
            identify_font(font),
            glyph,
            static_cast<uint32_t>(std::lround(CTFontGetSize(font) * scale * 4.f)),
            subpixel,
        };
        if (auto it = glyph_cache.find(key); it != glyph_cache.end()) {
            entry = it->second;
            return true;
        }
        if (!rasterize_glyph(font, key, entry)) return false;
        glyph_cache.emplace(key, entry);
        return true;
    }
#endif
};

FontAtlas::FontAtlas() : impl_(std::make_unique<Impl>()) {}
FontAtlas::~FontAtlas() = default;

void FontAtlas::set_raster_scale(float scale) noexcept {
    if (!std::isfinite(scale) || scale <= 0.f) scale = 1.f;
    impl_->scale = std::clamp(scale, 0.25f, 4.f);
}

float FontAtlas::raster_scale() const noexcept {
    return impl_->scale;
}

uint64_t FontAtlas::version() const noexcept {
    return impl_->atlas_version;
}

const uint8_t* FontAtlas::data() const noexcept {
    return impl_->pixels.data();
}

const uint8_t* FontAtlas::color_data() const noexcept {
#ifdef __APPLE__
    return impl_->color_pixels.data();
#else
    return nullptr;
#endif
}

uint64_t FontAtlas::color_version() const noexcept {
#ifdef __APPLE__
    return impl_->color_version;
#else
    return 0;
#endif
}

uint32_t FontAtlas::width() const noexcept {
    return impl_->atlas_width;
}

uint32_t FontAtlas::height() const noexcept {
    return impl_->atlas_height;
}

void FontAtlas::release_unused_memory() {
#ifdef __APPLE__
    if (impl_->glyph_buffer.capacity() > 4096) impl_->glyph_buffer.shrink_to_fit();
    if (impl_->position_buffer.capacity() > 4096) impl_->position_buffer.shrink_to_fit();
    if (impl_->string_index_buffer.capacity() > 4096) {
        impl_->string_index_buffer.shrink_to_fit();
    }
    if (impl_->advance_buffer.capacity() > 4096) impl_->advance_buffer.shrink_to_fit();
#endif
}

bool FontAtlas::emit_icon(
    std::string_view name,
    Rect rect,
    Color color,
    Rect clip,
    std::vector<GlyphCmd>& out) {
#ifdef __APPLE__
    const float side = std::min(rect.w, rect.h);
    const float scale = impl_->scale;
    const auto px = static_cast<uint32_t>(std::lround(side * scale));
    if (px == 0 || px > 256 || clip.empty()) return false;
    auto key = std::make_pair(std::string(name), px);
    auto it = impl_->icon_cache.find(key);
    if (it == impl_->icon_cache.end()) {
        Impl::GlyphEntry entry;
        std::vector<uint8_t> alpha;
        if (rasterize_harness_icon(name, px, px, alpha)) {
            // A full atlas is not cached as missing: it may only be full for now.
            if (!impl_->allocate_glyph(px, px, entry.x, entry.y)) return false;
            for (uint32_t row = 0; row < px; ++row) {
                std::memcpy(
                    impl_->pixels.data() + (static_cast<size_t>(entry.y) + row) * impl_->atlas_width + entry.x,
                    alpha.data() + static_cast<size_t>(row) * px,
                    px);
            }
            entry.w = entry.h = px;
            ++impl_->atlas_version;
        }
        it = impl_->icon_cache.emplace(std::move(key), entry).first;
    }
    const Impl::GlyphEntry& e = it->second;
    if (e.w == 0) return false;
    const float size = static_cast<float>(px) / scale;
    GlyphCmd command{};
    command.x = std::round((rect.x + (rect.w - size) * 0.5f) * scale) / scale;
    command.y = std::round((rect.y + (rect.h - size) * 0.5f) * scale) / scale;
    command.w = command.h = size;
    const auto aw = static_cast<float>(impl_->atlas_width);
    const auto ah = static_cast<float>(impl_->atlas_height);
    command.u0 = static_cast<float>(e.x) / aw;
    command.v0 = static_cast<float>(e.y) / ah;
    command.u1 = static_cast<float>(e.x + e.w) / aw;
    command.v1 = static_cast<float>(e.y + e.h) / ah;
    command.clip_x = clip.x;
    command.clip_y = clip.y;
    command.clip_w = clip.w;
    command.clip_h = clip.h;
    command.color = color;
    out.push_back(command);
    return true;
#else
    return false;
#endif
}

void FontAtlas::shape_and_emit(
    std::string_view utf8,
    Point pos,
    float size_px,
    Color color,
    FontStyle style,
    Rect clip,
    std::vector<GlyphCmd>& out) {
    if (utf8.empty() || size_px <= 0.f || color.a <= 0.f || clip.empty()) return;
#ifdef __APPLE__
    CTFontRef base_font = impl_->font_for(style, size_px);
    CTLineRef line = base_font ? create_line(utf8, base_font) : nullptr;
    if (!line) return;

    // Whole device pixels, and the same baseline whatever fallback fonts a piece
    // of the line needs: neighbors stay level and the glyphs stay sharp.
    const float scale = impl_->scale;
    const float baseline = std::round(pos.y * scale + static_cast<float>(CTFontGetAscent(base_font)) * scale);
    CFArrayRef runs = CTLineGetGlyphRuns(line);
    const CFIndex run_count = runs ? CFArrayGetCount(runs) : 0;
    out.reserve(out.size() + static_cast<size_t>(CTLineGetGlyphCount(line)));

    for (CFIndex run_index = 0; run_index < run_count; ++run_index) {
        auto run = static_cast<CTRunRef>(CFArrayGetValueAtIndex(runs, run_index));
        const CFIndex count = CTRunGetGlyphCount(run);
        if (count <= 0) continue;
        impl_->glyph_buffer.resize(static_cast<size_t>(count));
        impl_->position_buffer.resize(static_cast<size_t>(count));
        impl_->string_index_buffer.resize(static_cast<size_t>(count));
        const CFRange range = CFRangeMake(0, count);
        CTRunGetGlyphs(run, range, impl_->glyph_buffer.data());
        CTRunGetPositions(run, range, impl_->position_buffer.data());
        CTRunGetStringIndices(run, range, impl_->string_index_buffer.data());

        CTFontRef run_font = base_font;
        CFDictionaryRef attributes = CTRunGetAttributes(run);
        if (attributes) {
            const void* value = CFDictionaryGetValue(attributes, kCTFontAttributeName);
            if (value) run_font = static_cast<CTFontRef>(value);
        }
        for (CFIndex glyph_index = 0; glyph_index < count; ++glyph_index) {
            const CGGlyph glyph = impl_->glyph_buffer[static_cast<size_t>(glyph_index)];
            const CGPoint position = impl_->position_buffer[static_cast<size_t>(glyph_index)];
            // Full-width glyphs sit on whole pixels, or kanji would fill the atlas four times over.
            const CGFloat advance = CTFontGetAdvancesForGlyphs(run_font, kCTFontOrientationDefault, &glyph, nullptr, 1);
            const float steps = advance >= CTFontGetSize(run_font) * 0.95 ? 1.f : 4.f;
            const float x = std::round((pos.x + static_cast<float>(position.x)) * scale * steps) / steps;
            const float left = std::floor(x);
            Impl::GlyphEntry entry;
            if (!impl_->glyph_for(run_font, glyph, static_cast<uint32_t>((x - left) * 4.f), entry)) continue;
            const float aw = entry.color ? COLOR_SIZE : static_cast<float>(impl_->atlas_width);
            const float ah = entry.color ? COLOR_SIZE : static_cast<float>(impl_->atlas_height);
            const float page = entry.color ? 2.f : 0.f;  // the shader reads u >= 2 from the color atlas
            GlyphCmd command{};
            command.x = (left + entry.offset_x) / scale;
            command.y = (baseline + std::round(static_cast<float>(-position.y) * scale) + entry.offset_y) / scale;
            command.w = static_cast<float>(entry.w) / scale;
            command.h = static_cast<float>(entry.h) / scale;
            command.u0 = page + static_cast<float>(entry.x) / aw;
            command.v0 = static_cast<float>(entry.y) / ah;
            command.u1 = page + static_cast<float>(entry.x + entry.w) / aw;
            command.v1 = static_cast<float>(entry.y + entry.h) / ah;
            command.clip_x = clip.x;
            command.clip_y = clip.y;
            command.clip_w = clip.w;
            command.clip_h = clip.h;
            command.color = color;
            out.push_back(command);
        }
    }
    CFRelease(line);
#else
    // Linux has no system text rasterizer in this target. Measurement and
    // wrapping remain functional; PlatformWindow::create returns nullptr.
#endif
}

Size FontAtlas::measure_text(std::string_view utf8, float size_px, FontStyle style) {
    if (size_px <= 0.f) return {};
    if (utf8.empty()) return {0.f, line_height(size_px, style)};
#ifdef __APPLE__
    CTFontRef font = impl_->font_for(style, size_px);
    CTLineRef line = font ? create_line(utf8, font) : nullptr;
    if (!line) return fallback_measure(utf8, size_px, style);

    double width = 0.0;
    CFArrayRef runs = CTLineGetGlyphRuns(line);
    const CFIndex run_count = runs ? CFArrayGetCount(runs) : 0;
    for (CFIndex run_index = 0; run_index < run_count; ++run_index) {
        auto run = static_cast<CTRunRef>(CFArrayGetValueAtIndex(runs, run_index));
        const CFIndex count = CTRunGetGlyphCount(run);
        if (count <= 0) continue;
        impl_->advance_buffer.resize(static_cast<size_t>(count));
        CTRunGetAdvances(
            run, CFRangeMake(0, count), impl_->advance_buffer.data());
        for (const CGSize& advance : impl_->advance_buffer) width += advance.width;
    }
    CFRelease(line);
    return {static_cast<float>(width), line_height(size_px, style)};
#else
    return fallback_measure(utf8, size_px, style);
#endif
}

float FontAtlas::line_height(float size_px, FontStyle style) {
    if (size_px <= 0.f) return 0.f;
#ifdef __APPLE__
    CTFontRef font = impl_->font_for(style, size_px);
    if (font) {
        const float height = static_cast<float>(
                                 CTFontGetAscent(font) + CTFontGetDescent(font) +
                                 CTFontGetLeading(font));
        if (height > 0.f) return height;
    }
#endif
    return fallback_line_height(size_px);
}

size_t FontAtlas::char_offset_at_x(
    std::string_view utf8,
    float size_px,
    FontStyle style,
    float x) {
    if (utf8.empty() || x <= 0.f) return 0;
#ifdef __APPLE__
    CTFontRef font = impl_->font_for(style, size_px);
    CTLineRef line = font ? create_line(utf8, font) : nullptr;
    if (line) {
        const CFIndex index = CTLineGetStringIndexForPosition(
            line, CGPointMake(static_cast<CGFloat>(x), 0));
        CFRelease(line);
        if (index != kCFNotFound && index >= 0) {
            const auto map = make_utf16_byte_map(utf8);
            return byte_offset_for_utf16(
                map, static_cast<size_t>(index), utf8.size());
        }
    }
#endif
    return fallback_char_offset(utf8, size_px, style, x);
}

std::vector<ByteSpan> FontAtlas::wrap_text(
    std::string_view utf8,
    float max_width,
    float size_px,
    FontStyle style) {
    if (utf8.empty()) return {};
    if (max_width <= 0.f || size_px <= 0.f) return {{0, utf8.size()}};
#ifdef __APPLE__
    CTFontRef font = impl_->font_for(style, size_px);
    CFAttributedStringRef attributed = font ? create_attributed_string(utf8, font) : nullptr;
    CTTypesetterRef typesetter =
        attributed ? CTTypesetterCreateWithAttributedString(attributed) : nullptr;
    if (!typesetter) {
        if (attributed) CFRelease(attributed);
        return fallback_wrap(utf8, max_width, size_px, style);
    }

    CFStringRef string = CFAttributedStringGetString(attributed);
    const CFIndex length = CFStringGetLength(string);
    const auto byte_map = make_utf16_byte_map(utf8);
    std::vector<ByteSpan> out;
    CFIndex start = 0;
    while (start < length) {
        CFIndex count = CTTypesetterSuggestLineBreak(
            typesetter, start, static_cast<double>(max_width));
        if (count <= 0) {
            count = CTTypesetterSuggestClusterBreak(
                typesetter, start, static_cast<double>(max_width));
        }
        if (count <= 0) count = 1;
        CFIndex end = std::min(length, start + count);

        // Never split a surrogate pair even if a typesetter fallback returns
        // an unusual boundary.
        if (end < length && end > start) {
            const UniChar previous = CFStringGetCharacterAtIndex(string, end - 1);
            const UniChar next = CFStringGetCharacterAtIndex(string, end);
            if (previous >= 0xd800 && previous <= 0xdbff && next >= 0xdc00 && next <= 0xdfff) {
                ++end;
            }
        }

        CFIndex content_end = end;
        while (content_end > start) {
            const UniChar c = CFStringGetCharacterAtIndex(string, content_end - 1);
            if (!is_apple_horizontal_space(c) && !is_apple_line_break(c)) break;
            --content_end;
        }
        out.push_back({
            byte_offset_for_utf16(byte_map, static_cast<size_t>(start), utf8.size()),
            byte_offset_for_utf16(byte_map, static_cast<size_t>(content_end), utf8.size()),
        });

        CFIndex next = end;
        while (next < length && is_apple_horizontal_space(CFStringGetCharacterAtIndex(string, next))) {
            ++next;
        }
        if (next <= start) next = end;
        if (next <= start) ++next;  // Defensive progress for malformed input.
        start = next;
    }
    CFRelease(typesetter);
    CFRelease(attributed);
    return out;
#else
    return fallback_wrap(utf8, max_width, size_px, style);
#endif
}

}  // namespace greencode::ui
