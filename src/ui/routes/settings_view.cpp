#include "internal.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "greencode/core/auth.hpp"
#include "greencode/ui/app.hpp"

#include "settings_logic.hpp"
#include "../../core/tools/computer.hpp"

namespace greencode::ui {

namespace {

constexpr float kTabBarHeight = 40.f;
constexpr float kRowHeight = 52.f;
constexpr float kSectionGap = 26.f;
constexpr float kCardPadX = 16.f;
constexpr float kContentMaxW = 720.f;
constexpr float kPagePadTop = 20.f;
constexpr float kDividerH = 1.f;
constexpr int kTabCount = 5;

// ---------------------------------------------------------------------------
// Hit recording: render records rects + actions while drawing, events consume
// them afterwards, so rendering and hit-testing can never drift apart.
// Hits recorded later sit on top (consumed in reverse order).
// ---------------------------------------------------------------------------

struct Hit {
    Rect rect;
    std::function<void(AppState&)> action;
    bool ibeam = false;  // show the text cursor over this hit
};

std::vector<Hit> g_hits;

void add_hit(Rect rect, std::function<void(AppState&)> action, bool ibeam = false) {
    g_hits.push_back({rect, std::move(action), ibeam});
}

// ---------------------------------------------------------------------------
// View state (persists across frames)
// ---------------------------------------------------------------------------

float g_scroll[kTabCount] = {};
float g_content_h[kTabCount] = {};
Point g_mouse{-1000.f, -1000.f};

// Inline editors: "max_tokens" | "compact_at" | "max_tool_calls" |
// "update_repo" | "key:<provider>".
std::string g_edit_key;
std::string g_edit_buffer;
bool g_edit_fresh = false;  // select-all-on-focus: first keystroke replaces
Rect g_edit_rect;  // the field being edited

// Model dropdowns: "model" | "subagent_model".
std::string g_dropdown;
Rect g_dropdown_anchor{};
Rect g_pop_rect{};
float g_pop_scroll = 0.f;

std::map<std::string, AuthStatus> g_auth;  // cached: Keychain lookups are slow per frame

constexpr const char* kSameAsActive = "(same as active)";

const char* settings_tab_label(SettingsTab tab) {
    switch (tab) {
        case SettingsTab::General: return "General";
        case SettingsTab::Providers: return "Providers";
        case SettingsTab::Models: return "Models";
        case SettingsTab::Permissions: return "Permissions";
        case SettingsTab::Appearance: return "Appearance";
    }
    return "";
}

void cancel_edit() {
    g_edit_key.clear();
    g_edit_buffer.clear();
    g_edit_fresh = false;
}

void save_cfg(AppState& st) {
    auto res = st.cfg.save();
    if (!res.ok) st.push_toast("Save failed", res.err, true);
    // Open threads use the new settings from their next turn on.
    for (auto& [id, rt] : st.runtimes)
        if (rt && rt->agent) rt->agent->update_config(st.cfg);
}

// ---------------------------------------------------------------------------
// Shared drawing helpers
// ---------------------------------------------------------------------------

// Draws text centered inside `box` on both axes. The text box is sized to the
// measured label so labels are never left-aligned or clipped mid-glyph.
void text_centered(IRenderer& r, std::string_view text, Rect box, float size, Color color,
                   FontStyle style) {
    const Size ts = r.measure_text(text, size, style);
    const float w = std::min(ts.w, box.w);
    Rect tb = {box.x + (box.w - w) * 0.5f, box.y, w, box.h};
    r.push_clipped_text(text, tb, size, color, style, true);
}

enum class BtnKind { Primary, Secondary, Ghost };

// Shared button: measures the label, sizes to label + padding (min width),
// 28px tall, RADIUS_SM, centered label, hover fill from the live mouse pos.
// `right`/`cy` anchor the button's right edge / vertical center.
Rect draw_button(IRenderer& r, float right, float cy, std::string_view label, BtnKind kind,
                 std::function<void(AppState&)> action) {
    auto& th = r.theme();
    const float size = metrics::TEXT_UI_SM;
    const Size ts = r.measure_text(label, size, FontStyle::UiMedium);
    const float w = std::max(64.f, ts.w + 24.f);
    const float h = 28.f;
    Rect btn = {right - w, cy - h * 0.5f, w, h};
    const bool hover = btn.contains(g_mouse);

    Color bg, fg, border;
    float border_w = 0.f;
    switch (kind) {
        case BtnKind::Primary:
            bg = hover ? Color::mix(th.btn_primary_bg, th.btn_primary_fg, 0.14f)
                       : th.btn_primary_bg;
            fg = th.btn_primary_fg;
            break;
        case BtnKind::Secondary:
            bg = hover ? th.btn_secondary_hover : th.btn_secondary_bg;
            fg = th.foreground;
            border = th.border;
            border_w = 1.f;
            break;
        case BtnKind::Ghost:
            bg = hover ? th.list_hover : Color{};
            fg = hover ? th.foreground : th.text_secondary;
            break;
    }
    r.push_quad(btn, bg, metrics::RADIUS_SM, border_w, border);
    text_centered(r, label, btn, size, fg, FontStyle::UiMedium);
    if (action) add_hit(btn, std::move(action));
    return btn;
}

// Small status pill: TEXT_UI_XS, 18px tall, tinted bg with matching text.
// Right-aligned at `right`; returns the badge rect.
Rect draw_badge(IRenderer& r, float right, float cy, std::string_view text, Color c) {
    const Size ts = r.measure_text(text, metrics::TEXT_UI_XS, FontStyle::UiMedium);
    Rect badge = {right - (ts.w + 14.f), cy - 9.f, ts.w + 14.f, 18.f};
    r.push_quad(badge, c.with_alpha(0.14f), 9.f);
    text_centered(r, text, badge, metrics::TEXT_UI_XS, c, FontStyle::UiMedium);
    return badge;
}

// Toggle switch anchored at the right edge; returns its rect.
Rect draw_toggle(IRenderer& r, float right, float cy, bool on) {
    auto& th = r.theme();
    const float w = 36.f, h = 20.f;
    Rect t = {right - w, cy - h * 0.5f, w, h};
    Color bg = on ? th.accent : th.border_heavy;
    if (t.contains(g_mouse)) bg = Color::mix(bg, th.foreground, 0.10f);
    r.push_quad(t, bg, h * 0.5f);
    const float knob_x = on ? t.right() - h + 2.f : t.x + 2.f;
    r.push_quad({knob_x, t.y + 2.f, h - 4.f, h - 4.f}, Color::rgba(1, 1, 1, 1),
                (h - 4.f) * 0.5f);
    return t;
}

// Radio dot centered at `c`.
void draw_radio(IRenderer& r, Point c, bool selected) {
    auto& th = r.theme();
    r.push_quad({c.x - 8.f, c.y - 8.f, 16.f, 16.f}, Color{}, 8.f, 1.5f,
                selected ? th.accent : th.border_heavy);
    if (selected) r.push_quad({c.x - 4.f, c.y - 4.f, 8.f, 8.f}, th.accent, 4.f);
}

void draw_section_header(IRenderer& r, float& y, Rect column, std::string_view title) {
    auto& th = r.theme();
    std::string upper(title);
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    r.push_text(upper, {column.x + 2.f, y}, metrics::TEXT_UI_XS, th.text_tertiary,
                FontStyle::UiSemiBold);
    y += 22.f;
}

// A section card: one rounded rect (RADIUS_LG, card_bg, 1px border) holding
// `count` rows separated by 1px surface_divider lines.
struct Card {
    IRenderer* r;
    Rect column;
    float top;
    float row_h;
    int index = 0;
    int count = 0;

    float bottom() const {
        return top + count * row_h + (count > 1 ? (count - 1) * kDividerH : 0.f);
    }
};

Card card_begin(IRenderer& r, Rect column, float y, int count, float row_h = kRowHeight) {
    auto& th = r.theme();
    Card c{&r, column, y, row_h, 0, count};
    r.push_quad({column.x, y, column.w, c.bottom() - y}, th.card_bg, metrics::RADIUS_LG, 1.f,
                th.border);
    return c;
}

// Returns the next row rect inside the card, draws its divider + hover fill,
// and records the row-level hit (recorded before control hits so controls
// stacked on top win in reverse consumption order).
Rect card_row(Card& c, std::function<void(AppState&)> action = nullptr) {
    IRenderer& r = *c.r;
    auto& th = r.theme();
    const float y = c.top + c.index * (c.row_h + kDividerH);
    Rect row = {c.column.x, y, c.column.w, c.row_h};
    if (c.index > 0) {
        r.push_quad({row.x + kCardPadX, y - kDividerH, row.w - 2.f * kCardPadX, kDividerH},
                    th.surface_divider);
    }
    if (action && row.contains(g_mouse)) {
        const bool first = (c.index == 0);
        const bool last = (c.index == c.count - 1);
        Rect inner = row.inset(1.f);
        Radii radii = first && last ? Radii::all(metrics::RADIUS_LG - 1.f)
                      : first       ? Radii{metrics::RADIUS_LG - 1.f, metrics::RADIUS_LG - 1.f, 0.f, 0.f}
                      : last        ? Radii{0.f, 0.f, metrics::RADIUS_LG - 1.f, metrics::RADIUS_LG - 1.f}
                                    : Radii::all(0.f);
        r.push_quad_radii(inner, th.list_hover, radii);
    }
    if (action) add_hit(row, std::move(action));
    ++c.index;
    return row;
}

// Title (TEXT_UI_SM) + one-line description (TEXT_UI_XS, tertiary) on the left.
void draw_row_text(IRenderer& r, Rect row, std::string_view title, std::string_view desc,
                   float left_inset = 0.f, float right_reserve = 0.f) {
    auto& th = r.theme();
    const float x = row.x + kCardPadX + left_inset;
    const float w = row.w - 2.f * kCardPadX - left_inset - right_reserve;
    if (w <= 0.f) return;
    if (desc.empty()) {
        r.push_clipped_text(title, {x, row.y, w, row.h}, metrics::TEXT_UI_SM, th.foreground,
                            FontStyle::UiMedium, true);
    } else {
        r.push_clipped_text(title, {x, row.y + 7.f, w, 20.f}, metrics::TEXT_UI_SM,
                            th.foreground, FontStyle::UiMedium, true);
        r.push_clipped_text(desc, {x, row.y + 27.f, w, 18.f}, metrics::TEXT_UI_XS,
                            th.text_tertiary, FontStyle::Ui, true);
    }
}

// Right-aligned current value + chevron-down for dropdown rows.
void draw_value_chevron(IRenderer& r, Rect row, std::string_view value, float right) {
    auto& th = r.theme();
    const bool hover = row.contains(g_mouse);
    const Size vs = r.measure_text(value, metrics::TEXT_UI_SM, FontStyle::Ui);
    const float chev = 16.f;
    const float vx = right - chev - 6.f - vs.w;
    r.push_clipped_text(value, {vx, row.y, vs.w, row.h}, metrics::TEXT_UI_SM,
                        hover ? th.foreground : th.text_secondary, FontStyle::Ui, true);
    r.draw_icon(IconId::ChevronDown, {right - chev, row.y + (row.h - chev) * 0.5f, chev, chev},
                hover ? th.foreground : th.text_tertiary);
}

// Inline text field (numeric / repo spec / API key). Click to focus; Enter
// saves, Esc cancels. `seed` is the value loaded when focus begins.
void draw_inline_field(IRenderer& r, Rect row, const std::string& key, const std::string& seed,
                       std::string_view placeholder, float right, float width, bool mono) {
    auto& th = r.theme();
    const bool editing = (g_edit_key == key);
    const float h = 28.f;
    Rect field = {right - width, row.y + (row.h - h) * 0.5f, width, h};
    const bool hover = field.contains(g_mouse);
    if (editing) g_edit_rect = field;
    r.push_quad(field, th.content_bg, metrics::RADIUS_SM, 1.f,
                editing ? th.border_focus : (hover ? th.border_heavy : th.border));

    std::string shown;
    Color fg;
    if (editing) {
        if (!g_edit_buffer.empty()) {
            shown = g_edit_buffer;
            fg = th.foreground;
        } else {
            shown = std::string(placeholder);
            fg = th.text_tertiary;
        }
    } else {
        shown = seed.empty() ? std::string(placeholder) : seed;
        fg = seed.empty() ? th.text_tertiary : (hover ? th.foreground : th.text_secondary);
    }
    const FontStyle style = mono ? FontStyle::Mono : FontStyle::Ui;
    Rect text_box = field.inset(8.f, 0.f);
    r.push_clipped_text(shown, text_box, metrics::TEXT_UI_SM, fg, style, true);
    if (editing && !g_edit_buffer.empty()) {
        // Caret after the text.
        const Size ts = r.measure_text(g_edit_buffer, metrics::TEXT_UI_SM, style);
        const float cx = std::min(text_box.x + ts.w + 1.f, text_box.right() - 2.f);
        r.push_quad({cx, field.y + 6.f, 1.5f, h - 12.f}, th.accent);
    }
    add_hit(field,
            [key, seed](AppState&) {
                if (g_edit_key != key) {
                    g_edit_key = key;
                    g_edit_buffer = seed;
                    g_edit_fresh = true;
                    g_dropdown.clear();
                }
            },
            true);
}

// ---------------------------------------------------------------------------
// Model dropdown popover (drawn last, on top of everything)
// ---------------------------------------------------------------------------

void choose_model(AppState& st, const std::string& dd, const std::string& spec) {
    if (dd == "subagent_model") {
        const std::string cur = st.cfg.subagent_model.value_or(kSameAsActive);
        if (spec == cur) return;
        if (spec == kSameAsActive) st.cfg.subagent_model.reset();
        else st.cfg.subagent_model = spec;
    } else {
        st.set_default_model(spec);
    }
    save_cfg(st);
}

void toggle_dropdown(const std::string& id) {
    if (g_dropdown == id) {
        g_dropdown.clear();
    } else {
        g_dropdown = id;
        g_pop_scroll = 0.f;
        cancel_edit();
    }
}

void render_dropdown(IRenderer& r, Rect content, Rect column, AppState& state) {
    if (g_dropdown.empty() || g_dropdown_anchor.empty()) return;
    auto& th = r.theme();
    const bool subagent = (g_dropdown == "subagent_model");

    std::vector<std::string> options;
    if (subagent) options.emplace_back(kSameAsActive);
    for (const auto& m : state.cfg.all_picker_models()) options.push_back(m);
    if (options.empty()) options.push_back(state.cfg.model);
    const std::string current =
        subagent ? state.cfg.subagent_model.value_or(kSameAsActive) : state.cfg.thread_model();

    const float row_h = 28.f;
    const float pad = 6.f;
    const float w = std::min(360.f, column.w - 24.f);
    const float list_total = static_cast<float>(options.size()) * row_h;
    const float list_h = std::min(list_total, std::min(320.f, content.h - 24.f));
    const float pop_h = list_h + 2.f * pad;

    float px = column.right() - w;
    float py = g_dropdown_anchor.bottom() + 4.f;
    if (py + pop_h > content.bottom() - 8.f) py = g_dropdown_anchor.y - pop_h - 4.f;
    py = std::max(py, content.y + 8.f);
    Rect pop = {px, py, w, pop_h};
    g_pop_rect = pop;

    r.push_clip(content);
    r.push_quad(pop, th.popover_bg, metrics::RADIUS_MD, 1.f, th.popover_border, 12.f);
    Rect list = {pop.x + pad, pop.y + pad, pop.w - 2.f * pad, list_h};
    r.push_clip(list);
    g_pop_scroll = std::clamp(g_pop_scroll, 0.f, std::max(0.f, list_total - list_h));
    float oy = list.y - g_pop_scroll;
    for (const std::string& opt : options) {
        Rect orow = {list.x, oy, list.w, row_h};
        oy += row_h;
        if (orow.bottom() < list.y || orow.y > list.bottom()) continue;
        const bool hover = orow.contains(g_mouse);
        const bool sel = (opt == current);
        if (hover) r.push_quad(orow, th.list_hover, metrics::RADIUS_SM);
        r.push_clipped_text(opt, orow.inset(8.f, 0.f), metrics::TEXT_UI_SM,
                            sel ? th.accent : (hover ? th.foreground : th.text_secondary),
                            sel ? FontStyle::UiMedium : FontStyle::Ui, true);
        if (sel) {
            r.draw_icon(IconId::Check, {orow.right() - 22.f, orow.y + 8.f, 12.f, 12.f},
                        th.accent);
        }
        const std::string dd = g_dropdown;
        add_hit(orow, [dd, opt](AppState& st) {
            choose_model(st, dd, opt);
            g_dropdown.clear();
            g_pop_scroll = 0.f;
        });
    }
    r.pop_clip();
    r.pop_clip();
}

// Dropdown trigger row inside a card: value + chevron on the right, whole row
// clickable. Records the anchor used to position the popover while open.
void draw_dropdown_row(Card& c, IRenderer& r, const std::string& id, std::string_view title,
                       std::string_view desc, const std::string& value) {
    Rect row = card_row(c, [id](AppState&) { toggle_dropdown(id); });
    // Reserve only what the value needs so the description isn't cut short.
    const float value_w = r.measure_text(value, metrics::TEXT_UI_SM, FontStyle::Ui).w;
    draw_row_text(r, row, title, desc, 0.f, std::min(value_w + 40.f, 260.f));
    draw_value_chevron(r, row, value, row.right() - kCardPadX);
    if (g_dropdown == id) g_dropdown_anchor = row;
}

// ---------------------------------------------------------------------------
// Reasoning-effort segmented control
// ---------------------------------------------------------------------------

constexpr int kEffortSegments = kEffortLevelCount + 1;

// Resolves the harness id whose defaulting rules apply, mirroring the composer
// footer's current_effort() (chat/composer.cpp): the active thread's
// backend/model when a runtime exists, else the configured active
// backend/model; a "native" backend falls back to the model's provider prefix.
std::string active_effort_harness(AppState& state) {
    std::string model = state.cfg.model;
    std::string backend = state.active_backend.empty() ? "native" : state.active_backend;
    if (auto rt = state.active_runtime(); rt && rt->agent) {
        model = rt->agent->meta().model;
        backend = rt->agent->meta().backend;
    }
    std::string active_h = backend;
    if (active_h.empty() || active_h == "native") {
        const size_t slash = model.find('/');
        const std::string prov = (slash != std::string::npos) ? model.substr(0, slash) : "";
        if (!prov.empty()) active_h = prov;
    }
    return active_h;
}

// The effort level the "Default" segment inherits: the harness-scoped override
// when present, else the harness default. This is the value the composer footer
// shows while "Default" is selected (cfg.effort == nullopt), computed from the
// same Config defaulting rules (Config::default_harness_settings /
// Config::effective_effort) but excluding the global override, since "Default"
// means "no global override".
std::optional<std::string> default_inherited_effort(const Config& cfg,
                                                    const std::string& harness) {
    const auto it = cfg.harness_settings.find(harness);
    if (it != cfg.harness_settings.end() && it->second.effort.has_value()) {
        return it->second.effort;
    }
    return Config::default_harness_settings(harness).effort;
}

// Builds the segment labels ("Default" plus every level); the "Default" segment shows the effort it
// inherits so the control never contradicts the footer's effective value.
void build_effort_labels(AppState& state, std::string out[kEffortSegments]) {
    const std::string harness = active_effort_harness(state);
    out[0] = settings::default_effort_label(default_inherited_effort(state.cfg, harness));
    for (int i = 0; i < kEffortLevelCount; ++i) out[i + 1] = settings::effort_display_name(kEffortLevels[i]);
}

// Total pixel width of the segmented control for these labels (segments are
// label width + 20px padding, plus 4px gaps).
float effort_segmented_width(IRenderer& r, const std::string labels[kEffortSegments]) {
    float total = 4.f * (kEffortSegments - 1);
    for (int i = 0; i < kEffortSegments; ++i) {
        total += r.measure_text(labels[i], metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 20.f;
    }
    return total;
}

void draw_effort_segmented(IRenderer& r, Rect row, AppState& state, float right) {
    auto& th = r.theme();
    std::string labels[kEffortSegments];
    build_effort_labels(state, labels);
    const std::string current = state.cfg.effort.value_or("");

    const float h = 26.f;
    const float gap = 4.f;
    float widths[kEffortSegments];
    float total = 0.f;
    for (int i = 0; i < kEffortSegments; ++i) {
        widths[i] = r.measure_text(labels[i], metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 20.f;
        total += widths[i];
    }
    total += gap * (kEffortSegments - 1);
    float x = right - total;
    const float cy = row.y + row.h * 0.5f;
    for (int i = 0; i < kEffortSegments; ++i) {
        const std::string value = i == 0 ? "" : kEffortLevels[i - 1];
        Rect seg = {x, cy - h * 0.5f, widths[i], h};
        x += widths[i] + gap;
        const bool sel = (current == value);
        const bool hover = seg.contains(g_mouse);
        if (sel) {
            r.push_quad(seg, Color::mix(th.accent, th.card_bg, 0.18f), metrics::RADIUS_SM, 1.f,
                        th.accent.with_alpha(0.7f));
        } else if (hover) {
            r.push_quad(seg, th.list_hover, metrics::RADIUS_SM);
        }
        text_centered(r, labels[i], seg, metrics::TEXT_UI_XS,
                      sel ? th.foreground : (hover ? th.text_secondary : th.text_tertiary),
                      FontStyle::UiMedium);
        const std::string val = value;
        add_hit(seg, [val](AppState& st) {
            const std::string cur = st.cfg.effort.value_or("");
            if (cur == val) return;
            if (val.empty()) st.set_active_effort(std::nullopt);
            else st.set_active_effort(std::optional<std::string>(val));
            save_cfg(st);
        });
    }
}

// Draws the reasoning-effort row: title + description on the left, segmented
// control on the right. The description column reserves exactly the width the
// control needs (capped so the title keeps a readable minimum) so the wider
// "Default (<effort>)" segment never overlaps the title.
void draw_effort_row(IRenderer& r, Card& c, AppState& state, std::string_view title) {
    Rect row = card_row(c);
    std::string labels[kEffortSegments];
    build_effort_labels(state, labels);
    const float ctrl_w = effort_segmented_width(r, labels);
    const float max_reserve = std::max(0.f, row.w - 2.f * kCardPadX - 120.f);
    const float reserve = std::min(ctrl_w + 20.f, max_reserve);
    draw_row_text(r, row, title, "For API models and agents", 0.f, reserve);
    draw_effort_segmented(r, row, state, row.right() - kCardPadX);
}

// ---------------------------------------------------------------------------
// General tab
// ---------------------------------------------------------------------------

void render_general(IRenderer& r, Rect column, AppState& state, float& y) {
    auto& cfg = state.cfg;

    draw_section_header(r, y, column, "Model");
    {
        Card c = card_begin(r, column, y, 3);
        draw_dropdown_row(c, r, "model", "Default model",
                          "For new threads", cfg.thread_model());
        draw_dropdown_row(c, r, "subagent_model", "Subagent model",
                          "For tasks an API model delegates",
                          cfg.subagent_model.value_or(kSameAsActive));
        draw_effort_row(r, c, state, "Reasoning effort");
        y = c.bottom();
    }
    y += kSectionGap;

    draw_section_header(r, y, column, "Generation (API models)");
    {
        Card c = card_begin(r, column, y, 2);
        Rect row = card_row(c);
        draw_row_text(r, row, "Max output tokens", "Per reply, 1024 - 200000", 0.f, 160.f);
        draw_inline_field(r, row, "max_tokens", std::to_string(cfg.max_tokens), "Tokens",
                          row.right() - kCardPadX, 120.f, false);
        row = card_row(c);
        draw_row_text(r, row, "Max tool calls per turn", "0 = unlimited", 0.f, 160.f);
        draw_inline_field(r, row, "max_tool_calls", std::to_string(cfg.max_tool_calls),
                          "Unlimited", row.right() - kCardPadX, 120.f, false);
        y = c.bottom();
    }
    y += kSectionGap;

    draw_section_header(r, y, column, "Context and tools (API models)");
    {
        Card c = card_begin(r, column, y, 5);
        Rect row = card_row(c, [](AppState& st) {
            st.cfg.compaction_enabled = !st.cfg.compaction_enabled;
            save_cfg(st);
        });
        draw_row_text(r, row, "Auto compaction", "Summarize history near the context limit",
                      0.f, 80.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.compaction_enabled);

        row = card_row(c);
        draw_row_text(r, row, "Compact threshold", "Tokens before compaction, 10000 - 2000000",
                      0.f, 160.f);
        draw_inline_field(r, row, "compact_at", std::to_string(cfg.compact_at), "Tokens",
                          row.right() - kCardPadX, 120.f, false);

        row = card_row(c, [](AppState& st) {
            st.cfg.context_files = !st.cfg.context_files;
            save_cfg(st);
        });
        draw_row_text(r, row, "Load context files", "AGENTS.md / CLAUDE.md in the workspace",
                      0.f, 80.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.context_files);

        row = card_row(c, [](AppState& st) {
            st.cfg.skills_enabled = !st.cfg.skills_enabled;
            save_cfg(st);
        });
        draw_row_text(r, row, "Skills", "Enable agent skills", 0.f, 80.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.skills_enabled);

        row = card_row(c, [](AppState& st) {
            st.cfg.sandbox = !st.cfg.sandbox;
            save_cfg(st);
        });
        draw_row_text(r, row, "Shell sandbox", "Restrict bash to the workspace", 0.f, 80.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.sandbox);
        y = c.bottom();
    }
    y += kSectionGap;

    draw_section_header(r, y, column, "Updates");
    {
        Card c = card_begin(r, column, y, 1);
        Rect row = card_row(c);
        draw_row_text(r, row, "Update repository", "owner/repo - empty disables self-update",
                      0.f, 260.f);
        draw_inline_field(r, row, "update_repo", cfg.update_repo.value_or(""),
                          "owner/repo (empty = disabled)", row.right() - kCardPadX, 220.f, true);
        y = c.bottom();
    }
}

// ---------------------------------------------------------------------------
// Providers tab: harness CLIs + API keys
// ---------------------------------------------------------------------------

const AuthStatus& cached_status(const std::string& prov, const Config& cfg) {
    auto it = g_auth.find(prov);
    if (it == g_auth.end()) it = g_auth.emplace(prov, AuthStore::status(prov, cfg)).first;
    return it->second;
}

// Opens Terminal.app running `cmd` in a login shell (so the user's PATH applies).
void run_in_terminal(const std::string& name, const std::string& cmd) {
    auto path = std::filesystem::temp_directory_path() / ("greencode-" + name + ".command");
    {
        std::ofstream f(path, std::ios::trunc);
        f << "#!/bin/zsh -l\n" << cmd << "\necho\necho 'Done - close this window and press Rescan in GreenCode.'\n";
    }
    std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
    std::string open_cmd = "open -a Terminal '" + path.string() + "'";
    (void)std::system(open_cmd.c_str());
}

void save_key(AppState& st) {
    // g_edit_key == "key:<provider>"
    const std::string prov = g_edit_key.substr(4);
    auto res = AuthStore::set_secret(prov, g_edit_buffer);
    if (res.ok) st.push_toast("API key saved", prov);
    else st.push_toast("Save failed", res.err, true);
    g_auth.erase(prov);
    cancel_edit();
}

void render_providers(IRenderer& r, Rect column, AppState& state, float& y) {
    auto& th = r.theme();

    // --- Coding agents (harness CLIs) ---
    const float header_y = y;
    draw_section_header(r, y, column, "Coding agents (CLI harnesses)");
    draw_button(r, column.right(), header_y + 11.f, "Rescan", BtnKind::Secondary,
                [](AppState& st) {
                    st.cfg.detect_installed_backends();
                    g_auth.clear();
                    st.push_toast("Harnesses rescanned");
                });
    r.push_text("Install the CLI, sign in (opens Terminal), then pick it in the composer",
                {column.x + 2.f, y + 4.f}, metrics::TEXT_UI_XS, th.text_tertiary);
    y += 22.f;

    {
        const auto& defs = harness_defs();
        Card c = card_begin(r, column, y, static_cast<int>(defs.size()));
        for (const HarnessDef& h : defs) {
            const BackendCfg* b = nullptr;
            for (const auto& bc : state.cfg.backends)
                if (bc.name == h.name) b = &bc;
            const bool installed = b && b->available;

            bool signed_in = false;
            if (installed && (std::string_view(h.name) == "claude" ||
                              std::string_view(h.name) == "codex")) {
                // Only Claude/Codex logins are readable without spawning the CLI.
                const char* prov = (std::string_view(h.name) == "claude") ? "anthropic" : "openai";
                const auto& as = cached_status(prov, state.cfg);
                signed_in = as.signed_in &&
                            (as.source == "claude-cli" || as.source == "codex-cli");
            }

            Rect row = card_row(c);
            const float cy = row.y + row.h * 0.5f;
            const float right = row.right() - kCardPadX;
            draw_row_text(r, row, h.label, (std::string("$ ") + h.login), 0.f, 300.f);

            if (signed_in) {
                // Signed in: no big action button; a subtle Re-auth link on hover.
                Rect badge = draw_badge(r, right, cy, "signed in", th.success);
                if (row.contains(g_mouse)) {
                    const std::string name = h.name, login = h.login;
                    draw_button(r, badge.x - 8.f, cy, "Re-auth", BtnKind::Ghost,
                                [name, login](AppState&) { run_in_terminal(name, login); });
                }
            } else if (installed) {
                Rect badge = draw_badge(r, right, cy, "installed", th.text_secondary);
                const std::string name = h.name, login = h.login;
                draw_button(r, badge.x - 8.f, cy, "Sign in", BtnKind::Primary,
                            [name, login](AppState&) { run_in_terminal(name, login); });
            } else {
                Rect badge = draw_badge(r, right, cy, "not installed", th.text_tertiary);
                const std::string url = h.docs_url;
                draw_button(r, badge.x - 8.f, cy, "Install guide", BtnKind::Secondary,
                            [url](AppState& st) { st.open_link(url); });
            }
        }
        y = c.bottom();
    }
    y += kSectionGap;

    // --- API keys (direct providers) ---
    draw_section_header(r, y, column, "API keys (direct providers)");
    {
        const auto& defs = api_provider_defs();
        Card c = card_begin(r, column, y, static_cast<int>(defs.size()));
        for (const ApiProviderDef& p : defs) {
            const std::string name = p.name;
            const std::string key_id = "key:" + name;
            const bool editing = (g_edit_key == key_id);
            Rect row = card_row(c, editing ? std::function<void(AppState&)>([](AppState&) {})
                                          : nullptr);
            const float cy = row.y + row.h * 0.5f;
            const float right = row.right() - kCardPadX;

            if (editing) {
                // Field + Cancel/Save on the right; title clipped to the left.
                const float field_right = right - 140.f;
                const float field_w = std::max(120.f, row.w - 170.f - 150.f);
                const float field_x = field_right - field_w;
                draw_row_text(r, row, p.label, "", 0.f, row.right() - field_x);
                draw_inline_field(r, row, key_id, "",
                                  std::string("Paste key (") + p.env + ") - Enter saves, Esc cancels",
                                  field_right, field_w, true);
                Rect cancel = draw_button(r, right, cy, "Cancel", BtnKind::Secondary,
                                          [](AppState&) { cancel_edit(); });
                draw_button(r, cancel.x - 6.f, cy, "Save", BtnKind::Primary, [](AppState& st) {
                    if (!g_edit_buffer.empty()) save_key(st);
                });
                continue;
            }

            if (*p.env == '\0') {
                draw_row_text(r, row, p.label, "Local server - no key needed", 0.f, 260.f);
                Rect badge = draw_badge(r, right, cy, "no key needed", th.text_tertiary);
                const std::string url = p.key_url;
                draw_button(r, badge.x - 8.f, cy, "Download", BtnKind::Secondary,
                            [url](AppState& st) { st.open_link(url); });
                continue;
            }

            const AuthStatus& as = cached_status(name, state.cfg);
            draw_row_text(r, row, p.label, (std::string("Env: ") + p.env), 0.f,
                          std::min(400.f, row.w * 0.55f));
            Rect badge = draw_badge(r, right, cy,
                                    as.signed_in ? "connected via " + as.label : "not configured",
                                    as.signed_in ? th.success : th.text_tertiary);
            float bx = badge.x - 8.f;
            Rect set = draw_button(r, bx, cy, as.signed_in ? "Change key" : "Add key",
                                   as.signed_in ? BtnKind::Secondary : BtnKind::Primary,
                                   [key_id](AppState&) {
                                       g_edit_key = key_id;
                                       g_edit_buffer.clear();
                                       g_edit_fresh = true;
                                       g_dropdown.clear();
                                   });
            const std::string url = p.key_url;
            Rect get = draw_button(r, set.x - 6.f, cy, "Get key", BtnKind::Secondary,
                                   [url](AppState& st) { st.open_link(url); });
            if (as.signed_in && (as.source == "keychain" || as.source == "auth.json")) {
                draw_button(r, get.x - 6.f, cy, "Remove", BtnKind::Secondary, [name](AppState& st) {
                    auto res = AuthStore::clear_secret(name);
                    if (!res.ok) st.push_toast("Remove failed", res.err, true);
                    g_auth.erase(name);
                });
            }
        }
        y = c.bottom();
    }
    y += kSectionGap;

    // --- Import CLI logins ---
    {
        Card c = card_begin(r, column, y, 1);
        Rect row = card_row(c, [](AppState& st) {
            auto result = AuthStore::import_cli_logins();
            g_auth.clear();
            if (result.ok) st.push_toast("CLI logins imported");
            else st.push_toast("Import failed", result.err, true);
        });
        draw_row_text(r, row, "Import CLI logins",
                      "Read Claude Code / Codex credentials into GreenCode", 0.f, 140.f);
        draw_button(r, row.right() - kCardPadX, row.y + row.h * 0.5f, "Import",
                    BtnKind::Secondary, [](AppState& st) {
                        auto result = AuthStore::import_cli_logins();
                        g_auth.clear();
                        if (result.ok) st.push_toast("CLI logins imported");
                        else st.push_toast("Import failed", result.err, true);
                    });
        y = c.bottom();
    }
}

// ---------------------------------------------------------------------------
// Models tab
// ---------------------------------------------------------------------------

void render_models(IRenderer& r, Rect column, AppState& state, float& y) {
    auto& th = r.theme();
    auto& cfg = state.cfg;

    draw_section_header(r, y, column, "Default model");
    {
        Card c = card_begin(r, column, y, 1);
        draw_dropdown_row(c, r, "model", "Model", "Used for new threads", cfg.thread_model());
        y = c.bottom();
    }
    y += kSectionGap;

    draw_section_header(r, y, column, "Reasoning effort");
    {
        Card c = card_begin(r, column, y, 1);
        draw_effort_row(r, c, state, "Effort");
        y = c.bottom();
    }
    y += kSectionGap;

    draw_section_header(r, y, column, "Model catalog");
    {
        const auto models = cfg.all_picker_models();
        if (models.empty()) {
            r.push_text("No models configured - add a provider or API key first.",
                        {column.x + 2.f, y + 4.f}, metrics::TEXT_UI_XS, th.text_tertiary);
            y += 24.f;
            return;
        }
        Card c = card_begin(r, column, y, static_cast<int>(models.size()), 36.f);
        for (const std::string& m : models) {
            Rect row = card_row(c, [m](AppState& st) { choose_model(st, "model", m); });
            const bool active = (m == cfg.thread_model());
            r.push_clipped_text(m, {row.x + kCardPadX, row.y, row.w - 2.f * kCardPadX - 90.f,
                                    row.h},
                                metrics::TEXT_UI_SM,
                                active ? th.foreground : th.text_secondary,
                                active ? FontStyle::MonoBold : FontStyle::Mono, true);
            if (active) draw_badge(r, row.right() - kCardPadX, row.y + row.h * 0.5f, "default",
                                   th.accent);
        }
        y = c.bottom();
    }
}

// ---------------------------------------------------------------------------
// Permissions tab
// ---------------------------------------------------------------------------

void render_permissions(IRenderer& r, Rect column, AppState& state, float& y) {
    auto& th = r.theme();
    auto& cfg = state.cfg;

    draw_section_header(r, y, column, "Permission mode");
    {
        struct ModeDef {
            PermissionMode mode;
            const char* label;
            const char* detail;
        };
        static const ModeDef kModes[] = {
            {PermissionMode::Ask, "Ask", "Prompt before edits and commands"},
            {PermissionMode::Full, "Full", "Auto-approve all tool calls"},
            {PermissionMode::Plan, "Plan", "Read-only with plan approval"},
            {PermissionMode::ReadOnly, "Read Only", "Block all write operations"},
        };
        Card c = card_begin(r, column, y, 4);
        for (const auto& mc : kModes) {
            const PermissionMode mode = mc.mode;
            Rect row = card_row(c, [mode](AppState& st) {
                st.set_active_mode(mode);
                save_cfg(st);
            });
            const bool selected = (cfg.mode == mode);
            if (selected) {
                r.push_quad(row.inset(1.f), Color::mix(th.accent, th.card_bg, 0.07f),
                            metrics::RADIUS_MD);
            }
            draw_radio(r, {row.x + kCardPadX + 8.f, row.y + row.h * 0.5f}, selected);
            draw_row_text(r, row, mc.label, mc.detail, 28.f, 0.f);
        }
        y = c.bottom();
    }
    y += kSectionGap;

    draw_section_header(r, y, column, "Sandbox");
    {
        Card c = card_begin(r, column, y, 1);
        Rect row = card_row(c, [](AppState& st) {
            st.cfg.sandbox = !st.cfg.sandbox;
            save_cfg(st);
        });
        draw_row_text(r, row, "Shell sandbox", "API models: restrict bash to the workspace (Codex always sandboxes)", 0.f,
                      80.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.sandbox);
        y = c.bottom();
    }
    y += kSectionGap;

    draw_section_header(r, y, column, "Computer use");
    {
        // TCC lookups are cheap but not free; refresh at most every 2 s.
        static computer::Permissions perms;
        static uint64_t checked_ms = 0;
        const uint64_t now = unix_time_ms();
        if (now - checked_ms > 2000) {
            perms = computer::computer_permissions();
            checked_ms = now;
        }
        Card c = card_begin(r, column, y, 3);
        Rect row = card_row(c, [](AppState& st) {
            st.cfg.computer_use = !st.cfg.computer_use;
            save_cfg(st);
        });
        draw_row_text(r, row, "Let agents use the computer",
                      "Screenshots, clicks and typing on an explicitly selected display (new threads)",
                      0.f, 80.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.computer_use);

        struct PermRow {
            const char* title;
            const char* desc;
            const char* kind;
            bool granted;
        };
        const PermRow rows[] = {
            {"Accessibility", "Needed to click, type and move windows", "accessibility",
             perms.accessibility},
            {"Screen Recording", "Needed to take screenshots", "screen_recording",
             perms.screen_recording},
        };
        for (const auto& pr : rows) {
            const std::string kind = pr.kind;
            row = card_row(c, [kind](AppState&) {
                computer::open_privacy_settings(kind);
                checked_ms = 0;  // re-check after the user returns
            });
            draw_row_text(r, row, pr.title, pr.granted ? pr.desc : "Click to open System Settings",
                          0.f, 110.f);
            draw_badge(r, row.right() - kCardPadX, row.y + row.h * 0.5f,
                       pr.granted ? "granted" : "not granted",
                       pr.granted ? th.success : th.warning);
        }
        y = c.bottom();
    }
}

// ---------------------------------------------------------------------------
// Appearance tab
// ---------------------------------------------------------------------------

void select_theme(AppState& st, ThemeVariant v, bool system) {
    st.theme_variant = v;
    st.cfg.theme = system ? "system" : (v == ThemeVariant::Dark ? "dark" : "light");
    save_cfg(st);
    if (st.window) st.window->request_redraw();
}

void render_appearance(IRenderer& r, Rect column, AppState& state, float& y) {
    auto& th = r.theme();

    draw_section_header(r, y, column, "Theme");

    struct ThemeOpt {
        ThemeVariant variant;
        const char* label;
        bool system;
    };
    std::vector<ThemeOpt> opts = {
        {ThemeVariant::Dark, "Dark", false},
        {ThemeVariant::Light, "Light", false},
    };
    if (state.window) opts.push_back({ThemeVariant::Dark, "System", true});

    const float gap = 12.f;
    const float card_w = (column.w - gap * static_cast<float>(opts.size() - 1)) /
                         static_cast<float>(opts.size());
    const float card_h = 132.f;
    const bool system_active = (state.cfg.theme == "system");

    float cx = column.x;
    for (const auto& opt : opts) {
        Rect card = {cx, y, card_w, card_h};
        cx += card_w + gap;
        const bool selected =
            opt.system ? system_active
                       : (!system_active && state.theme_variant == opt.variant);
        const ThemeVariant pv_variant =
            opt.system ? (state.window->system_is_dark() ? ThemeVariant::Dark : ThemeVariant::Light)
                       : opt.variant;
        const Theme pv = Theme::for_variant(pv_variant);

        r.push_quad(card, th.card_bg, metrics::RADIUS_LG, selected ? 1.5f : 1.f,
                    selected ? th.accent : th.border);

        // Miniature preview: fake sidebar + content lines + accent line, all
        // inset so the preview's rounded corners stay clean.
        Rect prev = {card.x + 8.f, card.y + 8.f, card.w - 16.f, 80.f};
        r.push_quad(prev, pv.content_bg, metrics::RADIUS_MD);
        Rect inner = prev.inset(6.f);
        const float sidebar_w = inner.w * 0.26f;
        r.push_quad({inner.x, inner.y, sidebar_w, inner.h}, pv.sidebar_bg, metrics::RADIUS_SM);
        const float content_x = inner.x + sidebar_w + 6.f;
        const float content_w = inner.right() - content_x;
        r.push_quad({content_x, inner.y + 2.f, content_w * 0.7f, 6.f}, pv.card_bg,
                    metrics::RADIUS_SM);
        r.push_quad({content_x, inner.y + 14.f, content_w, 6.f}, pv.border, metrics::RADIUS_SM);
        r.push_quad({content_x, inner.y + 26.f, content_w * 0.85f, 6.f}, pv.border,
                    metrics::RADIUS_SM);
        r.push_quad({content_x, inner.y + 40.f, content_w * 0.5f, 6.f}, pv.accent,
                    metrics::RADIUS_SM);

        // Label row BELOW the preview, on the page theme surface so the text
        // is always readable regardless of the previewed variant.
        Rect label_row = {card.x + 12.f, prev.bottom() + 8.f, card.w - 24.f, 24.f};
        draw_radio(r, {label_row.x + 8.f, label_row.y + label_row.h * 0.5f}, selected);
        r.push_clipped_text(opt.label, {label_row.x + 24.f, label_row.y, label_row.w - 24.f,
                                        label_row.h},
                            metrics::TEXT_UI_SM,
                            selected ? th.foreground : th.text_secondary,
                            selected ? FontStyle::UiMedium : FontStyle::Ui, true);

        const ThemeVariant v = opt.variant;
        const bool is_system = opt.system;
        add_hit(card, [v, is_system, selected](AppState& st) {
            if (selected) return;
            // "System" resolves to the live system appearance at click time.
            if (is_system && st.window) {
                select_theme(st,
                             st.window->system_is_dark() ? ThemeVariant::Dark : ThemeVariant::Light,
                             true);
            } else {
                select_theme(st, v, is_system);
            }
        });
    }
    y += card_h;
}

}  // namespace

// ---------------------------------------------------------------------------
// Page frame: tab bar + centered scrollable column + popover on top
// ---------------------------------------------------------------------------

void render_settings_page(IRenderer& r, Rect bounds, AppState& state) {
    if (bounds.empty()) return;
    auto& th = r.theme();
    g_hits.clear();

    static constexpr SettingsTab kTabs[] = {
        SettingsTab::General, SettingsTab::Providers, SettingsTab::Models,
        SettingsTab::Permissions, SettingsTab::Appearance,
    };

    // Tab bar across the top.
    Rect tab_bar = {bounds.x, bounds.y, bounds.w, kTabBarHeight};
    r.push_quad(tab_bar, th.content_bg);
    float tx = tab_bar.x + 16.f;
    for (SettingsTab tab : kTabs) {
        const char* label = settings_tab_label(tab);
        const Size ls = r.measure_text(label, metrics::TEXT_UI_SM, FontStyle::UiMedium);
        Rect tr = {tx, tab_bar.y + 4.f, ls.w + 20.f, kTabBarHeight - 8.f};
        tx = tr.right() + 4.f;
        const bool active = (state.settings_tab == tab);
        const bool hover = !active && tr.contains(g_mouse);
        if (active) r.push_quad(tr, th.card_bg, metrics::RADIUS_SM, 1.f, th.border);
        else if (hover) r.push_quad(tr, th.list_hover, metrics::RADIUS_SM);
        text_centered(r, label, tr, metrics::TEXT_UI_SM,
                      active ? th.foreground
                             : (hover ? th.text_secondary : th.text_tertiary),
                      active ? FontStyle::UiSemiBold : FontStyle::Ui);
        add_hit(tr, [tab](AppState& st) {
            if (st.settings_tab == tab) return;
            st.settings_tab = tab;
            g_dropdown.clear();
            cancel_edit();
        });
    }
    Rect sep = {bounds.x, tab_bar.bottom(), bounds.w, 1.f};
    r.push_quad(sep, th.surface_divider);

    Rect content = {bounds.x, sep.bottom(), bounds.w, bounds.bottom() - sep.bottom()};
    if (content.empty()) return;

    // Centered column, capped at a comfortable reading width.
    const float col_w = std::min(content.w - 32.f, kContentMaxW);
    Rect column = {content.x + (content.w - col_w) * 0.5f, content.y, col_w, content.h};

    const int ti = static_cast<int>(state.settings_tab);
    r.push_clip(content);
    float y = column.y + kPagePadTop - g_scroll[ti];
    const float y0 = y;
    switch (state.settings_tab) {
        case SettingsTab::General: render_general(r, column, state, y); break;
        case SettingsTab::Providers: render_providers(r, column, state, y); break;
        case SettingsTab::Models: render_models(r, column, state, y); break;
        case SettingsTab::Permissions: render_permissions(r, column, state, y); break;
        case SettingsTab::Appearance: render_appearance(r, column, state, y); break;
    }
    g_content_h[ti] = (y - y0) + kPagePadTop;
    r.pop_clip();

    const float max_scroll = std::max(0.f, g_content_h[ti] - content.h);
    if (g_scroll[ti] > max_scroll) g_scroll[ti] = max_scroll;

    // Dropdown popover draws last so it sits on top of the page.
    render_dropdown(r, content, column, state);
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

namespace {

void append_input(std::string_view text) {
    if (g_edit_fresh) {
        g_edit_buffer.clear();
        g_edit_fresh = false;
    }
    g_edit_buffer += settings::filter_input(g_edit_key, text);
}

void apply_edit(AppState& st) {
    const std::string key = g_edit_key;
    const std::string buf = g_edit_buffer;
    if (key == "max_tokens") {
        if (auto v = settings::parse_max_tokens(buf)) {
            cancel_edit();
            if (st.cfg.max_tokens != *v) {
                st.cfg.max_tokens = *v;
                save_cfg(st);
            }
        }
    } else if (key == "compact_at") {
        if (auto v = settings::parse_compact_at(buf)) {
            cancel_edit();
            if (st.cfg.compact_at != *v) {
                st.cfg.compact_at = *v;
                save_cfg(st);
            }
        }
    } else if (key == "max_tool_calls") {
        if (auto v = settings::parse_max_tool_calls(buf)) {
            cancel_edit();
            if (st.cfg.max_tool_calls != *v) {
                st.cfg.max_tool_calls = *v;
                save_cfg(st);
            }
        }
    } else if (key == "update_repo") {
        if (!settings::valid_repo_spec(buf)) {
            st.push_toast("Invalid repository", "Use the owner/repo format", true);
            return;
        }
        cancel_edit();
        const std::optional<std::string> next =
            buf.empty() ? std::nullopt : std::optional<std::string>(buf);
        if (st.cfg.update_repo != next) {
            st.cfg.update_repo = next;
            save_cfg(st);
        }
    } else if (key.rfind("key:", 0) == 0) {
        if (!buf.empty()) save_key(st);
    }
    // Invalid numeric input keeps the editor open so the user can fix it.
    if (g_edit_key == key) st.push_toast("Enter a number", "Only digits are accepted here", true);
}

// Clicking elsewhere keeps what was typed, except a half-typed key.
void leave_edit(AppState& st) {
    if (!g_edit_key.empty() && !g_edit_fresh && g_edit_key.rfind("key:", 0) != 0) apply_edit(st);
    cancel_edit();
}

}  // namespace

bool handle_settings_event(const InputEvent& ev, Rect bounds, AppState& state) {
    if (bounds.empty()) return false;

    Rect tab_bar = {bounds.x, bounds.y, bounds.w, kTabBarHeight};
    Rect sep = {bounds.x, tab_bar.bottom(), bounds.w, 1.f};
    Rect content = {bounds.x, sep.bottom(), bounds.w, bounds.bottom() - sep.bottom()};
    const int ti = static_cast<int>(state.settings_tab);

    switch (ev.type) {
        case InputEvent::Type::MouseMove: {
            g_mouse = ev.pos;
            if (state.window && bounds.contains(ev.pos)) {
                CursorStyle cur = CursorStyle::Arrow;
                for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) {
                    if (it->rect.contains(ev.pos)) {
                        cur = it->ibeam ? CursorStyle::IBeam : CursorStyle::PointingHand;
                        break;
                    }
                }
                state.window->set_cursor(cur);
            }
            return bounds.contains(ev.pos);  // redraw so hover feedback tracks the mouse
        }

        case InputEvent::Type::Scroll: {
            if (!g_dropdown.empty() && g_pop_rect.contains(ev.pos)) {
                g_pop_scroll = std::max(0.f, g_pop_scroll - ev.delta.y);
                return true;
            }
            if (content.contains(ev.pos)) {
                const float max_scroll = std::max(0.f, g_content_h[ti] - content.h);
                g_scroll[ti] = std::clamp(g_scroll[ti] - ev.delta.y, 0.f, max_scroll);
                return true;
            }
            return false;
        }

        case InputEvent::Type::TextInput: {
            if (g_edit_key.empty()) return false;
            append_input(ev.text);
            return true;
        }

        case InputEvent::Type::KeyDown: {
            if (!g_edit_key.empty()) {
                if (ev.key == KeyCode::Escape) {
                    cancel_edit();
                } else if (ev.key == KeyCode::Enter) {
                    apply_edit(state);
                } else if (ev.key == KeyCode::Backspace) {
                    // Select-all-on-focus: the first Backspace clears the field.
                    if (g_edit_fresh) {
                        g_edit_buffer.clear();
                        g_edit_fresh = false;
                    } else if (!g_edit_buffer.empty()) {
                        size_t sz = g_edit_buffer.size() - 1;
                        while (sz > 0 && (static_cast<unsigned char>(g_edit_buffer[sz]) & 0xC0) == 0x80) --sz;
                        g_edit_buffer.resize(sz);
                    }
                } else if (ev.mods.cmd && ev.key == KeyCode::Char && ev.codepoint == 'v' &&
                           state.window) {
                    append_input(state.window->clipboard_get());
                }
                return true;
            }
            if (ev.key == KeyCode::Escape && !g_dropdown.empty()) {
                g_dropdown.clear();
                return true;
            }
            return false;
        }

        case InputEvent::Type::MouseDown: {
            if (ev.button != 0) return false;
            for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) {
                if (!it->rect.contains(ev.pos)) continue;
                const std::string open_before = g_dropdown;
                auto action = it->action;  // copied: the action may clear g_hits
                if (!g_edit_key.empty() && g_edit_key.rfind("key:", 0) != 0 && !g_edit_rect.contains(ev.pos))
                    leave_edit(state);
                action(state);
                // Dismiss a popover that was already open and untouched by the
                // action when the click landed outside it (clicks that just
                // opened/switched a dropdown keep it open).
                if (!open_before.empty() && g_dropdown == open_before &&
                    !g_pop_rect.contains(ev.pos) && !g_dropdown_anchor.contains(ev.pos)) {
                    g_dropdown.clear();
                }
                return true;
            }
            // Empty-space click: dismiss transient UI (popover padding clicks
            // inside an open popover are absorbed instead).
            if (!g_dropdown.empty() && g_pop_rect.contains(ev.pos)) return true;
            g_dropdown.clear();
            if (!g_edit_key.empty()) leave_edit(state);
            return content.contains(ev.pos) || tab_bar.contains(ev.pos);
        }

        default:
            return false;
    }
}

}  // namespace greencode::ui
