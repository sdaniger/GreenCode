#include "internal.hpp"

#include <cctype>

namespace greencode::ui::chat {
namespace {

struct PickerRow {
    enum Kind : uint8_t { Header, Model, Backend, Effort } kind = Header;
    std::string label;
    std::string sub;
    std::string payload;
    bool selected = false;
    bool disabled = false;
};

constexpr float kPickerW = 340.f;
constexpr float kPad = 8.f;
constexpr float kHeaderH = 26.f;
constexpr float kRowH = 30.f;
constexpr float kEffortH = 40.f;

float row_height(PickerRow::Kind k) {
    switch (k) {
        case PickerRow::Header: return kHeaderH;
        case PickerRow::Effort: return kEffortH;
        default: return kRowH;
    }
}

Color mode_color(const Theme& tk, PermissionMode m) {
    switch (m) {
        case PermissionMode::Full: return tk.full_access;
        case PermissionMode::Ask: return tk.text_secondary;
        case PermissionMode::Plan: return tk.purple;
        case PermissionMode::ReadOnly: return tk.text_tertiary;
    }
    return tk.text_secondary;
}

const char* mode_label(PermissionMode m) {
    switch (m) {
        case PermissionMode::Full: return "Full access";
        case PermissionMode::Ask: return "Ask before edits";
        case PermissionMode::Plan: return "Plan mode";
        case PermissionMode::ReadOnly: return "Read-only";
    }
    return "Ask before edits";
}

}  // namespace

void render_model_picker(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    const Theme& tk = r.theme();
    AppState& st = ctx.state;

    // --- Build the row model -------------------------------------------------
    std::vector<PickerRow> rows;
    const std::string cur_model = current_model_spec(ctx);
    const std::string cur_backend = current_backend(ctx);

    rows.push_back(PickerRow{PickerRow::Header, "Models", {}, {}, false, false});
    std::vector<std::string> models = st.cfg.all_picker_models();
    if (models.empty()) {
        rows.push_back(PickerRow{PickerRow::Model, "No models configured", {}, {}, false, true});
    } else {
        for (const std::string& m : models) {
            PickerRow row;
            row.kind = PickerRow::Model;
            row.label = humanize_model(m);
            row.sub = model_provider(m);
            row.payload = m;
            row.selected = (m == cur_model);
            rows.push_back(std::move(row));
        }
    }

    std::vector<const BackendCfg*> backends;
    for (const BackendCfg& b : st.cfg.backends) {
        if (b.available && b.enabled) backends.push_back(&b);
    }
    if (!backends.empty()) {
        rows.push_back(PickerRow{PickerRow::Header, "External backends", {}, {}, false, false});
        for (const BackendCfg* b : backends) {
            PickerRow row;
            row.kind = PickerRow::Backend;
            row.label = b->name;
            row.sub = "external";
            row.payload = b->name;
            row.selected = (b->name == cur_backend);
            rows.push_back(std::move(row));
        }
    }

    rows.push_back(PickerRow{PickerRow::Header, "Reasoning effort", {}, {}, false, false});
    rows.push_back(PickerRow{PickerRow::Effort, {}, {}, {}, false, false});

    // --- Geometry -------------------------------------------------------------
    float content_h = 2.f * kPad;
    for (const PickerRow& row : rows) content_h += row_height(row.kind);
    const float max_h = std::min(460.f, bounds.h - 180.f);
    const float pop_h = std::min(content_h, max_h);

    float x = ctx.model_button_rect.x;
    if (x + kPickerW > bounds.x + bounds.w - 8.f) x = bounds.x + bounds.w - 8.f - kPickerW;
    if (x < bounds.x + 8.f) x = bounds.x + 8.f;
    // Position above the entire tray (not just the control bar).
    const float bottom = ctx.tray_rect.y - 8.f;
    Rect pop{x, bottom - pop_h, kPickerW, pop_h};
    ctx.model_picker_rect = pop;

    const float max_scroll = std::max(0.f, content_h - pop_h);
    ctx.model_picker.scroll = clampf(ctx.model_picker.scroll, 0.f, max_scroll);

    r.push_quad(pop, tk.popover_bg, 14.f, 1.f, tk.popover_border, 24.f);
    r.push_clip(pop.inset(1.f));

    const float size = metrics::TEXT_UI_SM;
    float y = pop.y + kPad - ctx.model_picker.scroll;
    for (const PickerRow& row : rows) {
        const float rh = row_height(row.kind);
        const bool visible = (y + rh >= pop.y && y <= pop.y + pop.h);
        if (visible) {
            switch (row.kind) {
                case PickerRow::Header: {
                    draw_text(r, row.label, pop.x + 12.f,
                              y + (rh - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::UiSemiBold)) * 0.5f,
                              metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::UiSemiBold);
                    break;
                }
                case PickerRow::Model: {
                    Rect row_rect{pop.x + 4.f, y, kPickerW - 8.f, rh};
                    if (row.selected) r.push_quad(row_rect, tk.list_active, 7.f);
                    const float cy = y + rh * 0.5f;
                    float ix = row_rect.x + 8.f;
                    if (!row.disabled) {
                        r.draw_provider_badge(row.sub, Rect{ix, cy - 7.f, 14.f, 14.f}, tk.accent);
                        ix += 14.f + 8.f;
                    }
                    draw_text(r, row.label, ix, cy - nat_line_h(r, size, FontStyle::Ui) * 0.5f, size,
                              row.disabled ? tk.text_tertiary
                                           : (row.selected ? tk.foreground : tk.text_secondary),
                              row.selected ? FontStyle::UiSemiBold : FontStyle::Ui);
                    if (row.selected) {
                        r.draw_icon(IconId::Check,
                                    Rect{row_rect.x + row_rect.w - 20.f, cy - 6.f, 12.f, 12.f}, tk.success);
                    }
                    if (!row.disabled) {
                        ctx.add_hit(row_rect, HitKind::ModelSelect, 0, row.payload);
                    }
                    break;
                }
                case PickerRow::Backend: {
                    Rect row_rect{pop.x + 4.f, y, kPickerW - 8.f, rh};
                    if (row.selected) r.push_quad(row_rect, tk.list_active, 7.f);
                    const float cy = y + rh * 0.5f;
                    float ix = row_rect.x + 8.f;
                    r.draw_icon(IconId::Terminal, Rect{ix, cy - 7.f, 14.f, 14.f}, tk.text_tertiary);
                    ix += 14.f + 8.f;
                    draw_text(r, row.label, ix, cy - nat_line_h(r, size, FontStyle::Ui) * 0.5f, size,
                              row.selected ? tk.foreground : tk.text_secondary,
                              row.selected ? FontStyle::UiSemiBold : FontStyle::Ui);
                    ix += text_width(r, row.label, size, FontStyle::Ui) + 8.f;
                    draw_text(r, row.sub, ix, cy - nat_line_h(r, metrics::TEXT_UI_2XS, FontStyle::Ui) * 0.5f,
                              metrics::TEXT_UI_2XS, tk.text_tertiary, FontStyle::Ui);
                    if (row.selected) {
                        r.draw_icon(IconId::Check,
                                    Rect{row_rect.x + row_rect.w - 20.f, cy - 6.f, 12.f, 12.f}, tk.success);
                    }
                    // Integration contract: AppState::set_active_model() routes a
                    // spec equal to a configured backend name to AgentSession::set_backend.
                    ctx.add_hit(row_rect, HitKind::BackendSelect, 0, row.payload);
                    break;
                }
                case PickerRow::Effort: {
                    static const char* kEffortLabels[] = {"Low", "Medium", "High", "Max"};
                    static const char* kEffortValues[] = {"low", "medium", "high", "max"};
                    std::string cur = current_effort(ctx).value_or("");
                    for (char& c : cur) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    const float gap = 6.f;
                    const float inner_w = kPickerW - 2.f * kPad - 8.f;
                    const float pw = (inner_w - 3.f * gap) / 4.f;
                    const float ph = 26.f;
                    const float py = y + (rh - ph) * 0.5f;
                    for (int i = 0; i < 4; ++i) {
                        Rect pill{pop.x + kPad + 4.f + static_cast<float>(i) * (pw + gap), py, pw, ph};
                        const bool sel = (cur == kEffortValues[i]);
                        if (sel) {
                            r.push_quad(pill, Color::mix(tk.accent, tk.popover_bg, 0.22f), ph * 0.5f, 1.f,
                                        tk.accent.with_alpha(0.7f));
                        } else {
                            r.push_quad(pill, Color{}, ph * 0.5f, 1.f, tk.border);
                        }
                        float tw = text_width(r, kEffortLabels[i], metrics::TEXT_UI_XS, FontStyle::UiMedium);
                        draw_text(r, kEffortLabels[i], pill.x + (pw - tw) * 0.5f,
                                  pill.y + (ph - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::UiMedium)) * 0.5f,
                                  metrics::TEXT_UI_XS,
                                  sel ? tk.foreground : tk.text_tertiary, FontStyle::UiMedium);
                        ctx.add_hit(pill, HitKind::EffortSelect, 0, kEffortValues[i]);
                    }
                    break;
                }
            }
        }
        y += rh;
    }
    r.pop_clip();
}

void render_mode_menu(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    const Theme& tk = r.theme();
    static const PermissionMode kModes[] = {
        PermissionMode::Full,
        PermissionMode::Ask,
        PermissionMode::Plan,
        PermissionMode::ReadOnly,
    };
    const PermissionMode cur = current_mode(ctx);

    const float w = 230.f;
    const float row_h = 30.f;
    const float h = 2.f * kPad + 4.f * row_h;
    float x = ctx.mode_button_rect.x;
    if (x + w > bounds.x + bounds.w - 8.f) x = bounds.x + bounds.w - 8.f - w;
    if (x < bounds.x + 8.f) x = bounds.x + 8.f;
    // Position above the entire tray (not just the control bar).
    const float bottom = ctx.tray_rect.y - 8.f;
    Rect pop{x, bottom - h, w, h};
    ctx.mode_menu_rect = pop;

    r.push_quad(pop, tk.popover_bg, 12.f, 1.f, tk.popover_border, 20.f);
    const float size = metrics::TEXT_UI_SM;
    for (size_t i = 0; i < 4; ++i) {
        Rect row{pop.x + 4.f, pop.y + kPad + static_cast<float>(i) * row_h, w - 8.f, row_h};
        const bool sel = (kModes[i] == cur);
        if (sel) r.push_quad(row, tk.list_active, 7.f);
        const float cy = row.y + row_h * 0.5f;
        Color col = mode_color(tk, kModes[i]);
        r.draw_icon(IconId::Shield, Rect{row.x + 8.f, cy - 6.5f, 13.f, 13.f}, col);
        draw_text(r, mode_label(kModes[i]), row.x + 27.f,
                  cy - nat_line_h(r, size, FontStyle::Ui) * 0.5f, size,
                  sel ? tk.foreground : tk.text_secondary,
                  sel ? FontStyle::UiSemiBold : FontStyle::Ui);
        if (sel) {
            r.draw_icon(IconId::Check, Rect{row.x + row.w - 20.f, cy - 6.f, 12.f, 12.f}, tk.success);
        }
        ctx.add_hit(row, HitKind::ModeSelect, static_cast<uint32_t>(i));
    }
}

}  // namespace greencode::ui::chat
