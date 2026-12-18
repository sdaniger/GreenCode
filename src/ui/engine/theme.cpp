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
    t.code_block_bg = Color::hex(0x121212);
    t.user_msg_bg = white_alpha(0.026f);
    t.popover_bg = Color::hex(0x171717);
    t.popover_border = white_alpha(0.072f);

    t.foreground = Color::hex(0xfcfcfc);
    t.muted_foreground = white_alpha(0.65f);
    t.text_secondary = white_alpha(0.58f);
    t.text_tertiary = white_alpha(0.33f);

    t.border = white_alpha(0.072f);
    t.border_light = white_alpha(0.046f);
    t.border_heavy = white_alpha(0.118f);
    t.border_focus = Color::hex(0xf58056);
    t.rail_seam = Color::rgba(1.f, 1.f, 1.f, 0.05f);
    t.rail_inset_border = Color::rgba(1.f, 1.f, 1.f, 0.09f);

    t.accent = Color::hex(0xf2612d);
    t.full_access = Color::hex(0xfe8549);
    t.success = Color::hex(0x00a240);
    t.destructive = Color::hex(0xe02e2a);
    t.purple = Color::hex(0xb06dff);
    t.warning = Color::hex(0xf5b44a);
    t.blue = Color::hex(0x3b82f6);
    t.claude_accent = Color::hex(0xd97757);

    t.list_hover = white_alpha(0.039f);
    t.list_active = white_alpha(0.06f);
    t.btn_primary_bg = Color::hex(0xfcfcfc);
    t.btn_primary_fg = Color::hex(0x111111);
    t.btn_secondary_bg = white_alpha(0.03f);
    t.btn_secondary_hover = white_alpha(0.06f);
    t.diff_added_bg = Color::rgba8(0, 162, 64, 0.18f);
    t.diff_deleted_bg = Color::rgba8(224, 46, 42, 0.18f);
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
    t.code_block_bg = Color::hex(0xf8f8f9);
    t.user_msg_bg = black_alpha(0.04f);
    t.popover_bg = Color::hex(0xffffff);
    t.popover_border = black_alpha(0.08f);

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
    return t;
}

}  // namespace greencode::ui
