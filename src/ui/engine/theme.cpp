#include "greencode/ui/engine.hpp"

namespace greencode::ui {
namespace {

constexpr Color white_alpha(float alpha) {
    return Color::hex(0xfcfcfc, alpha);
}

constexpr Color black_alpha(float alpha) {
    return Color::hex(0x0d0d0d, alpha);
}

}  // namespace

Theme Theme::dark() {
    Theme t;
    t.variant = ThemeVariant::Dark;

    t.window_bg = Color::hex(0x101010);
    t.shell_bg = Color::hex(0x101010);
    t.sidebar_bg = Color::hex(0x111111);
    t.content_bg = Color::hex(0x111111);
    t.card_bg = Color::hex(0x131313);
    t.composer_bg = Color::hex(0x171717);
    t.editor_bg = Color::hex(0x212121);
    t.code_block_bg = Color::hex(0x131316, 1.0f);
    t.user_msg_bg = Color::hex(0x25252a, 0.95f);
    t.popover_bg = Color::hex(0x1b1b1f, 0.98f);
    t.popover_border = white_alpha(0.105f);

    t.foreground = Color::hex(0xfcfcfc);
    t.muted_foreground = white_alpha(0.65f);
    t.text_secondary = white_alpha(0.66f);
    t.text_tertiary = white_alpha(0.42f);

    t.border = white_alpha(0.082f);
    t.border_light = white_alpha(0.055f);
    t.border_heavy = white_alpha(0.118f);
    t.border_focus = Color::hex(0xf58056);
    t.rail_seam = Color::rgba(1.f, 1.f, 1.f, 0.05f);
    t.rail_inset_border = Color::rgba8(255, 255, 255, 0.095f);

    t.accent = Color::hex(0xf2612d);
    t.full_access = Color::hex(0xfe8549);
    t.success = Color::hex(0x00a240);
    t.destructive = Color::hex(0xe02e2a);
    t.purple = Color::hex(0xb06dff);
    t.warning = Color::hex(0xf5b44a);
    t.blue = Color::hex(0x3b82f6);
    t.claude_accent = Color::hex(0xd97757);

    t.list_hover = Color::rgba8(255, 255, 255, 0.055f);
    t.list_active = Color::hex(0x2b2b31, 1.0f);
    t.btn_primary_bg = Color::hex(0xfcfcfc);
    t.btn_primary_fg = Color::hex(0x111111);
    t.btn_secondary_bg = white_alpha(0.03f);
    t.btn_secondary_hover = white_alpha(0.06f);
    t.diff_added_bg = Color::rgba8(0, 162, 64, 0.18f);
    t.diff_deleted_bg = Color::rgba8(224, 46, 42, 0.18f);

    t.rail_shell_bg = Color::rgba8(20, 20, 23, 0.72f);
    t.rail_panel_bg = Color::rgba8(24, 24, 28, 0.82f);
    t.chat_surface_bg = Color::rgba8(18, 18, 21, 0.96f);
    t.tab_active_bg = Color::hex(0x2d2d33, 1.0f);
    t.composer_tray_bg = Color::hex(0x151518, 0.97f);
    t.composer_tray_border = Color::rgba8(255, 255, 255, 0.085f);
    t.composer_inner_bg = Color::hex(0x1e1e23, 0.99f);
    t.chrome_divider = Color::rgba8(255, 255, 255, 0.08f);
    t.surface_divider = Color::rgba8(255, 255, 255, 0.065f);
    t.open_btn_bg = Color::hex(0x26262b, 1.0f);
    t.open_btn_border = Color::rgba8(255, 255, 255, 0.12f);
    t.glass_style = GlassStyle::Frosted;
    t.ambient_primary = Color::hex(0xf2612d);
    t.ambient_secondary = Color::hex(0x8b5cf6);
    return t;
}

Theme Theme::light() {
    Theme t;
    t.variant = ThemeVariant::Light;

    t.window_bg = Color::hex(0xffffff);
    t.shell_bg = Color::hex(0xffffff);
    t.sidebar_bg = Color::hex(0xffffff);
    t.content_bg = Color::hex(0xffffff);
    t.card_bg = Color::hex(0xffffff);
    t.composer_bg = Color::hex(0xf7f7f8);
    t.editor_bg = Color::hex(0xf3f3f4);
    t.code_block_bg = Color::hex(0xf6f7f9);
    t.user_msg_bg = black_alpha(0.04f);
    t.popover_bg = Color::hex(0xffffff, 0.99f);
    t.popover_border = black_alpha(0.10f);

    t.foreground = Color::hex(0x0d0d0d);
    t.muted_foreground = black_alpha(0.65f);
    t.text_secondary = black_alpha(0.60f);
    t.text_tertiary = black_alpha(0.48f);

    t.border = black_alpha(0.08f);
    t.border_light = black_alpha(0.05f);
    t.border_heavy = black_alpha(0.14f);
    t.border_focus = Color::hex(0xc74614);
    t.rail_seam = black_alpha(0.06f);
    t.rail_inset_border = black_alpha(0.08f);

    t.accent = Color::hex(0xc74614);
    t.full_access = Color::hex(0xd9531e);
    t.success = Color::hex(0x00a240);
    t.destructive = Color::hex(0xe02e2a);
    t.purple = Color::hex(0x751ed9);
    t.warning = Color::hex(0xd97706);
    t.blue = Color::hex(0x3b82f6);
    t.claude_accent = Color::hex(0xd97757);

    t.list_hover = black_alpha(0.04f);
    t.list_active = black_alpha(0.06f);
    t.btn_primary_bg = Color::hex(0x0d0d0d);
    t.btn_primary_fg = Color::hex(0xffffff);
    t.btn_secondary_bg = black_alpha(0.03f);
    t.btn_secondary_hover = black_alpha(0.06f);
    t.diff_added_bg = Color::rgba8(0, 162, 64, 0.18f);
    t.diff_deleted_bg = Color::rgba8(224, 46, 42, 0.18f);

    t.rail_shell_bg = Color::rgba8(236, 237, 241, 0.78f);
    t.rail_panel_bg = Color::rgba8(246, 247, 250, 0.86f);
    t.chat_surface_bg = Color::rgba8(255, 255, 255, 0.98f);
    t.tab_active_bg = Color::hex(0xffffff, 1.0f);
    t.composer_tray_bg = Color::hex(0xf2f3f6, 0.98f);
    t.composer_tray_border = Color::rgba8(13, 13, 13, 0.07f);
    t.composer_inner_bg = Color::hex(0xffffff, 1.0f);
    t.chrome_divider = Color::rgba8(13, 13, 13, 0.08f);
    t.surface_divider = Color::rgba8(13, 13, 13, 0.07f);
    t.open_btn_bg = Color::hex(0xffffff, 1.0f);
    t.open_btn_border = Color::rgba8(13, 13, 13, 0.12f);
    t.glass_style = GlassStyle::Frosted;
    t.ambient_primary = Color::hex(0xf97316);
    t.ambient_secondary = Color::hex(0x818cf8);
    return t;
}

GlassStyle parse_glass_style(std::string_view s) noexcept {
    if (s == "solid") return GlassStyle::Solid;
    if (s == "liquid") return GlassStyle::Liquid;
    return GlassStyle::Frosted;
}

const char* glass_style_id(GlassStyle s) noexcept {
    switch (s) {
        case GlassStyle::Solid: return "solid";
        case GlassStyle::Frosted: return "frosted";
        case GlassStyle::Liquid: return "liquid";
    }
    return "frosted";
}

const std::vector<ThemePresetInfo>& Theme::presets() {
    static const std::vector<ThemePresetInfo> kPresets = {
        {"greencode-dark", "GreenCode Dark", "GreenCode ダーク", ThemeVariant::Dark,
         0x151516, 0x1c1c1d, 0x4c9a70, 0x4c9a70, true},
        {"greencode-light", "GreenCode Light", "GreenCode ライト", ThemeVariant::Light,
         0xf2f2f3, 0xe8e8ea, 0x2b7350, 0x2b7350, true},
        // Dark palettes (6)
        {"graphite-ember", "Graphite Ember", "グラファイト", ThemeVariant::Dark,
         0x121215, 0x18181c, 0xf2612d, 0x8b5cf6},
        {"emerald-glass", "Emerald Glass", "エメラルドグラス", ThemeVariant::Dark,
         0x0d1513, 0x111c19, 0x10b981, 0x06b6d4},
        {"midnight-ocean", "Midnight Ocean", "ミッドナイトオーシャン", ThemeVariant::Dark,
         0x0d1421, 0x111a2c, 0x38bdf8, 0x6366f1},
        {"aurora-violet", "Aurora Violet", "オーロラバイオレット", ThemeVariant::Dark,
         0x141020, 0x1a1428, 0xa78bfa, 0xec4899},
        {"sakura-dusk", "Sakura Dusk", "サクラダスク", ThemeVariant::Dark,
         0x1b1217, 0x22171d, 0xfb7185, 0xf59e0b},
        {"nordic-frost", "Nordic Frost", "ノルディックフロスト", ThemeVariant::Dark,
         0x181e28, 0x1d2430, 0x88c0d0, 0x81a1c1},
        // Light palettes (4)
        {"porcelain-glass", "Porcelain Glass", "ポーセリングラス", ThemeVariant::Light,
         0xf6f7fa, 0xebedf2, 0xc74614, 0x818cf8},
        {"sage-dew", "Sage Dew", "セージデュー", ThemeVariant::Light,
         0xf4faf7, 0xe8f3ed, 0x059669, 0x38bdf8},
        {"sky-mist", "Sky Mist", "スカイミスト", ThemeVariant::Light,
         0xf3f8ff, 0xe5effc, 0x0284c7, 0x818cf8},
        {"warm-sand", "Warm Sand", "ウォームサンド", ThemeVariant::Light,
         0xfbf8f3, 0xf1e9dd, 0xd97706, 0xfb7185},
    };
    return kPresets;
}

const std::vector<AccentSwatchInfo>& Theme::accent_swatches() {
    static const std::vector<AccentSwatchInfo> kSwatches = {
        {"theme", "Theme", "テーマ標準", 0xf2612d, 0xc74614, 0xf58056, 0xc74614},
        {"ember", "Ember", "エンバー", 0xf2612d, 0xc74614, 0xf58056, 0xd9531e},
        {"emerald", "Emerald", "エメラルド", 0x10b981, 0x059669, 0x34d399, 0x10b981},
        {"ocean", "Ocean", "オーシャン", 0x38bdf8, 0x0284c7, 0x7dd3fc, 0x0ea5e9},
        {"violet", "Violet", "バイオレット", 0xa78bfa, 0x7c3aed, 0xc4b5fd, 0x8b5cf6},
        {"rose", "Rose", "ローズ", 0xfb7185, 0xe11d48, 0xfda4af, 0xf43f5e},
        {"amber", "Amber", "アンバー", 0xf59e0b, 0xd97706, 0xfbbf24, 0xea580c},
        {"monochrome", "Mono", "モノクロ", 0xe5e7eb, 0x18181b, 0xf9fafb, 0x27272a},
    };
    return kSwatches;
}

const ThemePresetInfo* Theme::find_preset(std::string_view id) {
    for (const auto& p : presets()) {
        if (id == p.id) return &p;
    }
    return nullptr;
}

std::string_view Theme::offered_preset(std::string_view id, ThemeVariant variant) noexcept {
    const ThemePresetInfo* p = find_preset(id);
    if (p && p->offered && p->variant == variant) return p->id;
    return variant == ThemeVariant::Light ? "greencode-light" : "greencode-dark";
}

std::string_view Theme::counterpart_preset(std::string_view id, ThemeVariant target_variant) noexcept {
    if (const ThemePresetInfo* p = find_preset(id)) {
        if (p->variant == target_variant) return p->id;
    }
    if (id == "greencode-dark" || id == "greencode-light") {
        return target_variant == ThemeVariant::Light ? "greencode-light" : "greencode-dark";
    }
    if (target_variant == ThemeVariant::Light) {
        if (id == "emerald-glass") return "sage-dew";
        if (id == "midnight-ocean" || id == "nordic-frost") return "sky-mist";
        if (id == "sakura-dusk") return "warm-sand";
        return "porcelain-glass";
    }
    if (id == "sage-dew") return "emerald-glass";
    if (id == "sky-mist") return "midnight-ocean";
    if (id == "warm-sand") return "sakura-dusk";
    return "graphite-ember";
}

namespace {

void apply_dark_surface_palette(
    Theme& t,
    uint32_t win_rgb,
    uint32_t side_rgb,
    uint32_t card_rgb,
    uint32_t raised_rgb,
    uint32_t fg_rgb,
    uint32_t accent_rgb,
    uint32_t focus_rgb,
    uint32_t glow_a,
    uint32_t glow_b) {
    t.window_bg = Color::hex(win_rgb);
    t.shell_bg = Color::hex(win_rgb);
    t.sidebar_bg = Color::hex(side_rgb);
    t.content_bg = Color::hex(side_rgb);
    t.card_bg = Color::hex(card_rgb);
    t.composer_bg = Color::hex(raised_rgb);
    t.editor_bg = Color::mix(Color::hex(raised_rgb), Color::hex(fg_rgb), 0.05f);
    t.code_block_bg = Color::hex(side_rgb, 1.0f);
    t.user_msg_bg = Color::mix(Color::hex(raised_rgb), Color::hex(fg_rgb), 0.08f).with_alpha(0.92f);
    t.popover_bg = Color::mix(Color::hex(card_rgb), Color::hex(fg_rgb), 0.04f).with_alpha(0.96f);
    t.popover_border = Color::hex(fg_rgb, 0.12f);

    t.foreground = Color::hex(fg_rgb);
    t.muted_foreground = Color::hex(fg_rgb, 0.68f);
    t.text_secondary = Color::hex(fg_rgb, 0.68f);
    t.text_tertiary = Color::hex(fg_rgb, 0.46f);

    t.border = Color::hex(fg_rgb, 0.075f);
    t.border_light = Color::hex(fg_rgb, 0.048f);
    t.border_heavy = Color::hex(fg_rgb, 0.12f);
    t.border_focus = Color::hex(focus_rgb);
    t.rail_seam = Color::hex(fg_rgb, 0.055f);
    t.rail_inset_border = Color::hex(fg_rgb, 0.085f);

    t.accent = Color::hex(accent_rgb);
    t.full_access = Color::hex(focus_rgb);
    t.list_hover = Color::hex(fg_rgb, 0.055f);
    t.list_active = Color::mix(Color::hex(raised_rgb), Color::hex(fg_rgb), 0.08f);
    t.btn_primary_bg = Color::hex(fg_rgb);
    t.btn_primary_fg = Color::hex(win_rgb);
    t.btn_secondary_bg = Color::hex(fg_rgb, 0.035f);
    t.btn_secondary_hover = Color::hex(fg_rgb, 0.07f);

    t.rail_shell_bg = Color::hex(win_rgb, 0.72f);
    t.rail_panel_bg = Color::hex(side_rgb, 0.82f);
    t.chat_surface_bg = Color::hex(card_rgb, 0.96f);
    t.tab_active_bg = Color::mix(Color::hex(raised_rgb), Color::hex(fg_rgb), 0.09f);
    t.composer_tray_bg = Color::hex(side_rgb, 0.96f);
    t.composer_tray_border = Color::hex(fg_rgb, 0.08f);
    t.composer_inner_bg = Color::hex(raised_rgb, 0.98f);
    t.chrome_divider = Color::hex(fg_rgb, 0.08f);
    t.surface_divider = Color::hex(fg_rgb, 0.07f);
    t.open_btn_bg = Color::mix(Color::hex(raised_rgb), Color::hex(fg_rgb), 0.05f);
    t.open_btn_border = Color::hex(fg_rgb, 0.13f);
    t.ambient_primary = Color::hex(glow_a);
    t.ambient_secondary = Color::hex(glow_b);
}

void apply_light_surface_palette(
    Theme& t,
    uint32_t win_rgb,
    uint32_t side_rgb,
    uint32_t card_rgb,
    uint32_t fg_rgb,
    uint32_t accent_rgb,
    uint32_t focus_rgb,
    uint32_t glow_a,
    uint32_t glow_b) {
    t.window_bg = Color::hex(win_rgb);
    t.shell_bg = Color::hex(win_rgb);
    t.sidebar_bg = Color::hex(side_rgb);
    t.content_bg = Color::hex(card_rgb);
    t.card_bg = Color::hex(card_rgb);
    t.composer_bg = Color::mix(Color::hex(card_rgb), Color::hex(side_rgb), 0.45f);
    t.editor_bg = Color::mix(Color::hex(side_rgb), Color::hex(fg_rgb), 0.03f);
    t.code_block_bg = Color::mix(Color::hex(side_rgb), Color::hex(card_rgb), 0.35f);
    t.user_msg_bg = Color::hex(fg_rgb, 0.05f);
    t.popover_bg = Color::hex(card_rgb, 0.98f);
    t.popover_border = Color::hex(fg_rgb, 0.11f);

    t.foreground = Color::hex(fg_rgb);
    t.muted_foreground = Color::hex(fg_rgb, 0.66f);
    t.text_secondary = Color::hex(fg_rgb, 0.62f);
    t.text_tertiary = Color::hex(fg_rgb, 0.48f);

    t.border = Color::hex(fg_rgb, 0.085f);
    t.border_light = Color::hex(fg_rgb, 0.055f);
    t.border_heavy = Color::hex(fg_rgb, 0.145f);
    t.border_focus = Color::hex(focus_rgb);
    t.rail_seam = Color::hex(fg_rgb, 0.06f);
    t.rail_inset_border = Color::hex(fg_rgb, 0.09f);

    t.accent = Color::hex(accent_rgb);
    t.full_access = Color::hex(focus_rgb);
    t.list_hover = Color::hex(fg_rgb, 0.045f);
    t.list_active = Color::hex(fg_rgb, 0.065f);
    t.btn_primary_bg = Color::hex(fg_rgb);
    t.btn_primary_fg = Color::hex(card_rgb);
    t.btn_secondary_bg = Color::hex(fg_rgb, 0.035f);
    t.btn_secondary_hover = Color::hex(fg_rgb, 0.07f);

    t.rail_shell_bg = Color::hex(side_rgb, 0.78f);
    t.rail_panel_bg = Color::mix(Color::hex(side_rgb), Color::hex(card_rgb), 0.50f).with_alpha(0.86f);
    t.chat_surface_bg = Color::hex(card_rgb, 0.96f);
    t.tab_active_bg = Color::hex(card_rgb, 1.0f);
    t.composer_tray_bg = Color::mix(Color::hex(side_rgb), Color::hex(card_rgb), 0.40f).with_alpha(0.96f);
    t.composer_tray_border = Color::hex(fg_rgb, 0.08f);
    t.composer_inner_bg = Color::hex(card_rgb, 1.0f);
    t.chrome_divider = Color::hex(fg_rgb, 0.085f);
    t.surface_divider = Color::hex(fg_rgb, 0.075f);
    t.open_btn_bg = Color::hex(card_rgb, 1.0f);
    t.open_btn_border = Color::hex(fg_rgb, 0.12f);
    t.ambient_primary = Color::hex(glow_a);
    t.ambient_secondary = Color::hex(glow_b);
}

void apply_glass_style(Theme& t, GlassStyle glass) {
    const bool dark = t.variant == ThemeVariant::Dark;
    t.glass_style = glass;
    switch (glass) {
        case GlassStyle::Solid:
            if (dark) {
                t.rail_shell_bg.a = 0.96f;
                t.rail_panel_bg.a = 0.98f;
                t.chat_surface_bg.a = 0.995f;
                t.composer_tray_bg.a = 0.99f;
                t.composer_inner_bg.a = 1.00f;
                t.popover_bg.a = 0.995f;
            } else {
                t.rail_shell_bg.a = 0.96f;
                t.rail_panel_bg.a = 0.985f;
                t.chat_surface_bg.a = 0.995f;
                t.composer_tray_bg.a = 0.99f;
                t.composer_inner_bg.a = 1.00f;
                t.popover_bg.a = 0.995f;
            }
            break;
        case GlassStyle::Frosted:
            if (dark) {
                t.rail_shell_bg.a = 0.44f;
                t.rail_panel_bg.a = 0.60f;
                t.chat_surface_bg.a = 0.88f;
                t.composer_tray_bg.a = 0.96f;
                t.composer_inner_bg.a = 0.99f;
                t.popover_bg.a = 0.985f;
                t.rail_inset_border = t.rail_inset_border.with_alpha(0.13f);
                t.composer_tray_border = t.composer_tray_border.with_alpha(0.085f);
            } else {
                t.rail_shell_bg.a = 0.46f;
                t.rail_panel_bg.a = 0.62f;
                t.chat_surface_bg.a = 0.90f;
                t.composer_tray_bg.a = 0.96f;
                t.composer_inner_bg.a = 0.995f;
                t.popover_bg.a = 0.99f;
                t.rail_inset_border = t.rail_inset_border.with_alpha(0.08f);
                t.composer_tray_border = t.composer_tray_border.with_alpha(0.075f);
            }
            break;
        case GlassStyle::Liquid:
            if (dark) {
                t.rail_shell_bg.a = 0.26f;
                t.rail_panel_bg.a = 0.42f;
                t.chat_surface_bg.a = 0.76f;
                t.composer_tray_bg.a = 0.88f;
                t.composer_inner_bg.a = 0.93f;
                t.popover_bg.a = 0.95f;
                t.card_bg.a = 0.92f;
                t.code_block_bg.a = 0.94f;
                t.user_msg_bg.a = 0.92f;
                t.rail_inset_border = t.rail_inset_border.with_alpha(0.16f);
                t.composer_tray_border = t.composer_tray_border.with_alpha(0.105f);
                t.popover_glass = 0.60f;
                t.popover_border = t.popover_border.with_alpha(0.12f);
            } else {
                t.rail_shell_bg.a = 0.28f;
                t.rail_panel_bg.a = 0.44f;
                t.chat_surface_bg.a = 0.80f;
                t.composer_tray_bg.a = 0.90f;
                t.composer_inner_bg.a = 0.95f;
                t.popover_bg.a = 0.96f;
                t.card_bg.a = 0.92f;
                t.code_block_bg.a = 0.94f;
                t.popover_glass = 0.64f;
                t.rail_inset_border = t.rail_inset_border.with_alpha(0.10f);
                t.composer_tray_border = t.composer_tray_border.with_alpha(0.09f);
            }
            break;
    }
    if (glass != GlassStyle::Solid) {  // selections let the glass through too
        if (dark) t.list_active = t.foreground.with_alpha(0.12f);
        t.text_tertiary = t.foreground.with_alpha(0.54f);  // the desktop's colours eat into faint text
        t.tab_active_bg = dark ? t.foreground.with_alpha(0.13f) : t.tab_active_bg.with_alpha(0.80f);
    }
}

}  // namespace

Theme Theme::resolve(
    std::string_view preset_id,
    ThemeVariant fallback_variant,
    std::string_view accent_override,
    GlassStyle glass) {
    const ThemePresetInfo* info = find_preset(preset_id);
    std::string_view effective_id = info ? info->id
                                         : (fallback_variant == ThemeVariant::Light
                                                ? "greencode-light"
                                                : "greencode-dark");
    if (info && info->variant != fallback_variant) {
        effective_id = counterpart_preset(effective_id, fallback_variant);
    }

    Theme t = fallback_variant == ThemeVariant::Light ? Theme::light() : Theme::dark();

    if (effective_id == "greencode-dark" || effective_id == "greencode-light") {
        // Neutral greys. Colour is kept for things that need the user:
        // access level, approvals, failures and diff counts.
        if (t.variant == ThemeVariant::Dark) {
            apply_dark_surface_palette(
                t, 0x151516, 0x19191a, 0x1c1c1d, 0x272728, 0xececed,
                0x4c9a70, 0x6fae8b, 0x4c9a70, 0x4c9a70);
            t.full_access = Color::hex(0xfe8549);
            t.success = Color::hex(0x46c979);
            t.destructive = Color::hex(0xf0716d);
        } else {
            apply_light_surface_palette(
                t, 0xf2f2f3, 0xe8e8ea, 0xfdfdfd, 0x1c1c1e,
                0x2b7350, 0x2b7350, 0x2b7350, 0x2b7350);
            t.full_access = Color::hex(0xc2500f);
            t.success = Color::hex(0x16a34a);
            t.destructive = Color::hex(0xdc2626);
        }
    } else if (effective_id == "emerald-glass") {
        t = Theme::dark();
        apply_dark_surface_palette(
            t, 0x0b1110, 0x0d1513, 0x111c19, 0x172924, 0xf2fbf7,
            0x10b981, 0x34d399, 0x10b981, 0x06b6d4);
    } else if (effective_id == "midnight-ocean") {
        t = Theme::dark();
        apply_dark_surface_palette(
            t, 0x0a0f18, 0x0d1421, 0x111a2c, 0x17243c, 0xf1f6ff,
            0x38bdf8, 0x7dd3fc, 0x38bdf8, 0x6366f1);
    } else if (effective_id == "aurora-violet") {
        t = Theme::dark();
        apply_dark_surface_palette(
            t, 0x100c18, 0x141020, 0x1a1428, 0x241c39, 0xf7f4ff,
            0xa78bfa, 0xc4b5fd, 0xa855f7, 0xec4899);
    } else if (effective_id == "sakura-dusk") {
        t = Theme::dark();
        apply_dark_surface_palette(
            t, 0x150e12, 0x1b1217, 0x22171d, 0x2e1f27, 0xfdf4f6,
            0xfb7185, 0xfda4af, 0xfb7185, 0xf59e0b);
    } else if (effective_id == "nordic-frost") {
        t = Theme::dark();
        apply_dark_surface_palette(
            t, 0x131820, 0x181e28, 0x1d2430, 0x263040, 0xeceff4,
            0x88c0d0, 0xbae6fd, 0x88c0d0, 0x81a1c1);
    } else if (effective_id == "sage-dew") {
        t = Theme::light();
        apply_light_surface_palette(
            t, 0xf4faf7, 0xedf6f1, 0xffffff, 0x0c1f17,
            0x059669, 0x10b981, 0x10b981, 0x38bdf8);
    } else if (effective_id == "sky-mist") {
        t = Theme::light();
        apply_light_surface_palette(
            t, 0xf3f8ff, 0xebf3fe, 0xffffff, 0x0b172a,
            0x0284c7, 0x0ea5e9, 0x38bdf8, 0x818cf8);
    } else if (effective_id == "warm-sand") {
        t = Theme::light();
        apply_light_surface_palette(
            t, 0xfbf8f3, 0xf5efe6, 0xfffdf9, 0x1f1912,
            0xd97706, 0xea580c, 0xf59e0b, 0xfb7185);
    }

    if (!accent_override.empty() && accent_override != "theme") {
        for (const auto& sw : accent_swatches()) {
            if (accent_override == sw.id) {
                const bool dark = t.variant == ThemeVariant::Dark;
                t.accent = Color::hex(dark ? sw.dark_rgb : sw.light_rgb);
                t.border_focus = Color::hex(dark ? sw.dark_focus_rgb : sw.light_focus_rgb);
                t.full_access = Color::mix(t.accent, t.foreground, dark ? 0.14f : 0.08f);
                t.ambient_primary = Color::mix(t.ambient_primary, t.accent, 0.72f);
                break;
            }
        }
    }

    apply_glass_style(t, glass);
    return t;
}

}  // namespace greencode::ui
