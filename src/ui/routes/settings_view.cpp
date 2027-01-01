#include "internal.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "greencode/core/auth.hpp"
#include "greencode/core/provider.hpp"
#include "greencode/ui/app.hpp"

#include "settings_logic.hpp"
#include "../../core/tools/computer.hpp"

namespace greencode::ui {

namespace {

constexpr float kTabBarHeight = 40.f;
constexpr float kSettingsHeaderH = 68.f;
constexpr float kRowHeight = 52.f;
constexpr float kSectionGap = 24.f;
constexpr float kCardPadX = 16.f;
constexpr float kContentMaxW = 780.f;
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
// "update_repo" | "key:<provider>" | "url:<provider>" | "prov_search" |
// "model_search" | "cp:*" | "ch:*".
std::string g_edit_key;
std::string g_edit_buffer;
std::string g_edit_marked;  // IME composition preedit
bool g_edit_fresh = false;  // select-all-on-focus: first keystroke replaces
Rect g_edit_rect;  // the field being edited

// Model dropdowns: "model" | "subagent:<role>".
std::string g_dropdown;
Rect g_dropdown_anchor{};
Rect g_pop_rect{};
float g_pop_scroll = 0.f;
std::string g_pop_query;   // typed while a dropdown is open
std::string g_pop_marked;  // IME composition preedit inside dropdown search
int g_pop_active = -1;     // keyboard-highlighted option index
std::vector<std::string> g_pop_options;

std::map<std::string, AuthStatus> g_auth;  // cached: Keychain lookups are slow per frame

enum class ProviderFilter { All, Connected, Harnesses, Cloud, Asia, Gateways, Local, Custom };
enum class ModelFilter { All, Favorites, Connected };

struct ProviderTestResult {
    bool testing = false;
    bool ok = false;
    std::string text;
};

struct ProviderTestSync {
    std::mutex mu;
    std::map<std::string, ProviderTestResult> results;
    std::atomic<bool> any_ok{false};
};

struct HarnessProbeSync {
    std::mutex mu;
    uint64_t generation = 0;
    std::map<std::string, bool> in_flight;
    std::map<std::string, AuthStatus> results;
    std::atomic<bool> dirty{false};
};

std::shared_ptr<HarnessProbeSync> g_harness_probe = std::make_shared<HarnessProbeSync>();

void reset_harness_probes() {
    std::lock_guard<std::mutex> lk(g_harness_probe->mu);
    ++g_harness_probe->generation;
    g_harness_probe->in_flight.clear();
    g_harness_probe->results.clear();
    g_harness_probe->dirty.store(false);
}

ProviderFilter g_prov_filter = ProviderFilter::All;
std::string g_prov_search;
ModelFilter g_model_filter = ModelFilter::All;
std::string g_model_search;
bool g_show_add_provider = false;
std::string g_cp_id;
std::string g_cp_url;
std::string g_cp_key;
std::string g_cp_models;
WireKind g_cp_wire = WireKind::OpenAI;
bool g_show_add_harness = false;
std::string g_ch_id;
std::string g_ch_cmd;
ExternalProtocol g_ch_proto = ExternalProtocol::Acp;
std::shared_ptr<ProviderTestSync> g_test_sync = std::make_shared<ProviderTestSync>();


const char* settings_tab_label(SettingsTab tab, const AppState& st) {
    switch (tab) {
        case SettingsTab::General: return tr(st, "General", "一般");
        case SettingsTab::Providers: return tr(st, "Providers", "プロバイダ");
        case SettingsTab::Models: return tr(st, "Models", "モデル");
        case SettingsTab::Permissions: return tr(st, "Permissions", "権限");
        case SettingsTab::Appearance: return tr(st, "Appearance", "外観");
    }
    return "";
}

IconId settings_tab_icon(SettingsTab tab) {
    switch (tab) {
        case SettingsTab::General: return IconId::Settings;
        case SettingsTab::Providers: return IconId::Plugins;
        case SettingsTab::Models: return IconId::Sparkles;
        case SettingsTab::Permissions: return IconId::Shield;
        case SettingsTab::Appearance: return IconId::Sun;
    }
    return IconId::Settings;
}

const char* settings_tab_subtitle(SettingsTab tab, const AppState& st) {
    switch (tab) {
        case SettingsTab::General:
            return tr(st, "Model defaults, orchestration, context, and limits",
                      "既定モデル、オーケストレーション、コンテキスト、制限");
        case SettingsTab::Providers:
            return tr(st, "Connect CLI harnesses, API keys, and local runtimes",
                      "CLI ハーネス、API キー、ローカル実行環境を接続");
        case SettingsTab::Models:
            return tr(st, "Browse available models, search, and pin favorites",
                      "利用可能なモデルを検索・お気に入り登録して既定に設定");
        case SettingsTab::Permissions:
            return tr(st, "Control approvals, shell sandbox, and computer use",
                      "確認モード、シェルサンドボックス、Computer Use を管理");
        case SettingsTab::Appearance:
            return tr(st, "Theme mode, color palettes, glass style, and language",
                      "モード、配色、ガラス質感、表示言語を設定");
    }
    return "";
}

Color glass_card_bg(const Theme& th) {
    const bool glass_on = th.glass_style != GlassStyle::Solid;
    const bool dark = th.variant == ThemeVariant::Dark;
    return th.card_bg.with_alpha(glass_on ? (dark ? 0.68f : 0.86f) : 1.f);
}

std::string settings_ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string settings_model_brand(std::string_view spec) {
    if (spec.empty()) return "native";
    const size_t slash = spec.find('/');
    if (slash == std::string_view::npos) return std::string(spec);
    return std::string(spec.substr(0, slash));
}

Color settings_brand_color(std::string_view brand, const Theme& th) {
    if (brand == "claude" || brand == "anthropic") return th.claude_accent;
    if (brand == "codex" || brand == "openai") return Color::hex(0x10a37f);
    if (brand == "antigravity" || brand == "gemini" || brand == "google") return th.blue;
    if (brand == "vibe" || brand == "mistral") return Color::hex(0xf2612d);
    if (brand == "opencode") return th.purple;
    if (brand == "native" || brand == "greencode") return th.success;
    return th.text_secondary;
}

std::string settings_humanize_model(std::string_view spec) {
    if (spec.empty()) return {};
    std::string_view name = spec;
    const size_t slash = name.rfind('/');
    if (slash != std::string_view::npos) name = name.substr(slash + 1);
    std::string out;
    size_t i = 0;
    bool prev_digit = false;
    while (i < name.size()) {
        size_t j = i;
        while (j < name.size() && name[j] != '-' && name[j] != '_' && name[j] != '.') ++j;
        const std::string_view tok = name.substr(i, j - i);
        const bool digit = !tok.empty() &&
                           std::all_of(tok.begin(), tok.end(), [](char c) {
                               return std::isdigit(static_cast<unsigned char>(c));
                           });
        if (!out.empty()) out += (digit && prev_digit) ? '.' : ' ';
        if (digit) {
            out.append(tok);
        } else {
            std::string w(tok);
            const std::string low = settings_ascii_lower(w);
            if (low == "gpt" || low == "llm" || low == "ai" || low == "api" || low == "ui") {
                for (char& c : w) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            } else if (!w.empty()) {
                w[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(w[0])));
            }
            out += w;
        }
        prev_digit = digit;
        i = (j < name.size()) ? j + 1 : j;
    }
    return out.empty() ? std::string(spec) : out;
}

std::string settings_model_source_label(std::string_view spec) {
    const std::string brand = settings_model_brand(spec);
    if (const HarnessDef* h = find_harness(brand)) return h->label;
    if (const ApiProviderDef* p = find_api_provider(brand)) return p->label;
    if (brand == "native" || brand.empty()) return "Native";
    std::string out = brand;
    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

void cancel_edit() {
    g_edit_key.clear();
    g_edit_buffer.clear();
    g_edit_marked.clear();
    g_edit_fresh = false;
}

void close_dropdown() {
    g_dropdown.clear();
    g_pop_scroll = 0.f;
    g_pop_marked.clear();
    g_pop_active = -1;
    g_pop_options.clear();
}

void save_cfg(AppState& st) { st.save_and_apply_config(); }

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
void draw_radio(IRenderer& r, Point c, bool selected, Color accent_override = Color{}) {
    auto& th = r.theme();
    const Color ac = accent_override.a > 0.f ? accent_override : th.accent;
    r.push_quad({c.x - 8.f, c.y - 8.f, 16.f, 16.f}, Color{}, 8.f, 1.5f,
                selected ? ac : th.border_heavy);
    if (selected) r.push_quad({c.x - 4.f, c.y - 4.f, 8.f, 8.f}, ac, 4.f);
}

void draw_section_header(IRenderer& r, float& y, Rect column, std::string_view title,
                         std::string_view subtitle = {}) {
    auto& th = r.theme();
    r.push_text(title, {column.x + 2.f, y}, metrics::TEXT_UI_SM, th.foreground,
                FontStyle::UiSemiBold);
    if (subtitle.empty()) {
        y += 24.f;
    } else {
        r.push_clipped_text(subtitle, {column.x + 2.f, y + 18.f, column.w - 4.f, 16.f},
                            metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::Ui, true);
        y += 38.f;
    }
}

// A section card: one rounded rect (RADIUS_LG, translucent glass card_bg, 1px
// border) holding `count` rows (uniform or variable height) separated by 1px
// surface_divider lines.
struct Card {
    IRenderer* r;
    Rect column;
    float top;
    float row_h;
    std::vector<float> row_heights;
    float cur_y = 0.f;
    int index = 0;
    int count = 0;

    float height_of(int i) const {
        if (i >= 0 && static_cast<size_t>(i) < row_heights.size()) {
            return row_heights[static_cast<size_t>(i)];
        }
        return row_h;
    }

    float bottom() const {
        if (row_heights.empty()) {
            return top + count * row_h + (count > 1 ? (count - 1) * kDividerH : 0.f);
        }
        float h = 0.f;
        for (size_t i = 0; i < row_heights.size(); ++i) {
            if (i > 0) h += kDividerH;
            h += row_heights[i];
        }
        return top + h;
    }
};

Card card_begin(IRenderer& r, Rect column, float y, int count, float row_h = kRowHeight) {
    auto& th = r.theme();
    Card c{&r, column, y, row_h, {}, y, 0, count};
    r.push_quad({column.x, y, column.w, c.bottom() - y}, glass_card_bg(th), metrics::RADIUS_LG,
                1.f, th.border);
    return c;
}

Card card_begin_rows(IRenderer& r, Rect column, float y, std::initializer_list<float> heights) {
    auto& th = r.theme();
    Card c{&r, column, y, kRowHeight, heights, y, 0, static_cast<int>(heights.size())};
    r.push_quad({column.x, y, column.w, c.bottom() - y}, glass_card_bg(th), metrics::RADIUS_LG,
                1.f, th.border);
    return c;
}

// Returns the next row rect inside the card, draws its divider + hover fill,
// and records the row-level hit (recorded before control hits so controls
// stacked on top win in reverse consumption order).
Rect card_row(Card& c, std::function<void(AppState&)> action = nullptr) {
    IRenderer& r = *c.r;
    auto& th = r.theme();
    const float h = c.height_of(c.index);
    const float y = c.cur_y;
    Rect row = {c.column.x, y, c.column.w, h};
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
    c.cur_y += h + kDividerH;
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

// Inline text field (numeric / repo spec / API key). Click to focus; Enter
// saves, Esc cancels. `seed` is the value loaded when focus begins.
void draw_inline_field(IRenderer& r, Rect row, const std::string& key, const std::string& seed,
                       std::string_view placeholder, float right, float width, bool mono,
                       float cy_override = -1.f) {
    auto& th = r.theme();
    const bool editing = (g_edit_key == key);
    const float h = 28.f;
    const float cy = (cy_override >= 0.f) ? cy_override : (row.y + row.h * 0.5f);
    Rect field = {right - width, cy - h * 0.5f, width, h};
    const bool hover = field.contains(g_mouse);
    if (editing) g_edit_rect = field;
    r.push_quad(field, th.content_bg.with_alpha(th.glass_style != GlassStyle::Solid ? 0.72f : 1.f),
                metrics::RADIUS_SM, 1.f,
                editing ? th.border_focus : (hover ? th.border_heavy : th.border));

    const FontStyle style = mono ? FontStyle::Mono : FontStyle::Ui;
    Rect text_box = field.inset(8.f, 0.f);
    if (editing) {
        const std::string full = g_edit_buffer + g_edit_marked;
        if (full.empty()) {
            r.push_clipped_text(placeholder, text_box, metrics::TEXT_UI_SM, th.text_tertiary, style, true);
        } else {
            if (g_edit_fresh && g_edit_marked.empty()) {
                const float sel_w = std::min(r.measure_text(g_edit_buffer, metrics::TEXT_UI_SM, style).w + 4.f,
                                             text_box.w);
                r.push_quad({text_box.x - 2.f, field.y + 5.f, sel_w, h - 10.f},
                            th.accent.with_alpha(0.22f), 3.f);
            }
            r.push_clipped_text(full, text_box, metrics::TEXT_UI_SM, th.foreground, style, true);
            const float buf_w = r.measure_text(g_edit_buffer, metrics::TEXT_UI_SM, style).w;
            if (!g_edit_marked.empty()) {
                const float mk_w = r.measure_text(g_edit_marked, metrics::TEXT_UI_SM, style).w;
                const float ux = std::min(text_box.x + buf_w, text_box.right());
                const float uw = std::min(mk_w, std::max(0.f, text_box.right() - ux));
                if (uw > 0.f) r.push_quad({ux, field.bottom() - 5.f, uw, 1.5f}, th.accent);
            }
            const float full_w = r.measure_text(full, metrics::TEXT_UI_SM, style).w;
            const float cx = std::min(text_box.x + full_w + 1.f, text_box.right() - 2.f);
            r.push_quad({cx, field.y + 6.f, 1.5f, h - 12.f}, th.accent);
        }
    } else {
        const std::string shown = seed.empty() ? std::string(placeholder) : seed;
        const Color fg = seed.empty() ? th.text_tertiary : (hover ? th.foreground : th.text_secondary);
        r.push_clipped_text(shown, text_box, metrics::TEXT_UI_SM, fg, style, true);
    }
    add_hit(field,
            [key, seed](AppState&) {
                if (g_edit_key != key) {
                    g_edit_key = key;
                    g_edit_buffer = seed;
                    g_edit_marked.clear();
                    g_edit_fresh = true;
                    close_dropdown();
                }
            },
            true);
}

void draw_search_input(IRenderer& r, Rect srow, const std::string& key,
                       const std::string& query, std::string_view placeholder,
                       const std::string& clear_label, std::function<void(AppState&)> on_clear) {
    auto& th = r.theme();
    const bool editing = (g_edit_key == key);
    const bool clear_visible = !query.empty();
    const float clear_w = clear_visible ? 62.f : 0.f;
    r.push_quad(srow, glass_card_bg(th), metrics::RADIUS_MD, 1.f,
                editing ? th.border_focus : th.border);
    r.draw_icon(IconId::Search, {srow.x + 11.f, srow.y + (srow.h - 14.f) * 0.5f, 14.f, 14.f},
                editing ? th.accent : th.text_tertiary);
    Rect text_box{srow.x + 32.f, srow.y, std::max(0.f, srow.w - 42.f - clear_w), srow.h};
    if (editing) g_edit_rect = srow;
    const std::string shown_live = editing ? (g_edit_buffer + g_edit_marked) : query;
    if (shown_live.empty()) {
        r.push_clipped_text(placeholder, text_box, metrics::TEXT_UI_SM, th.text_tertiary,
                            FontStyle::Ui, true);
    } else {
        r.push_clipped_text(shown_live, text_box, metrics::TEXT_UI_SM, th.foreground,
                            FontStyle::Ui, true);
        if (editing && !g_edit_marked.empty()) {
            const float bw = r.measure_text(g_edit_buffer, metrics::TEXT_UI_SM, FontStyle::Ui).w;
            const float mw = r.measure_text(g_edit_marked, metrics::TEXT_UI_SM, FontStyle::Ui).w;
            const float ux = std::min(text_box.x + bw, text_box.right());
            const float uw = std::min(mw, std::max(0.f, text_box.right() - ux));
            if (uw > 0.f) r.push_quad({ux, srow.bottom() - 6.f, uw, 1.5f}, th.accent);
        }
    }
    if (editing) {
        const float cw = r.measure_text(shown_live, metrics::TEXT_UI_SM, FontStyle::Ui).w;
        const float cx = std::min(text_box.x + cw + 1.f, text_box.right() - 2.f);
        r.push_quad({cx, srow.y + 8.f, 1.5f, srow.h - 16.f}, th.accent);
    }
    add_hit(srow,
            [key, query](AppState&) {
                g_edit_key = key;
                g_edit_buffer = query;
                g_edit_marked.clear();
                g_edit_fresh = false;
                close_dropdown();
            },
            true);
    if (clear_visible && on_clear) {
        Rect clr{srow.right() - 56.f, srow.y + 5.f, 50.f, srow.h - 10.f};
        const bool chover = clr.contains(g_mouse);
        r.push_quad(clr, chover ? th.list_hover : th.card_bg.with_alpha(0.55f), metrics::RADIUS_SM,
                    1.f, th.border);
        text_centered(r, clear_label, clr, metrics::TEXT_UI_XS,
                      chover ? th.foreground : th.text_secondary, FontStyle::UiMedium);
        add_hit(clr, std::move(on_clear));
    }
}

// ---------------------------------------------------------------------------
// Model dropdown popover (drawn last, on top of everything)
// ---------------------------------------------------------------------------

constexpr std::string_view kSubagentDropdown = "subagent:";

// Label of the "" choice.
std::string unset_subagent(const AppState& st, const std::string& role) {
    if (role != "task" && !st.cfg.subagent_choice("task").model.empty())
        return tr(st, "Same as implementation", "実装と同じ");
    return tr(st, "Same as main", "メインと同じ");
}

void choose_model(AppState& st, const std::string& dd, const std::string& spec) {
    if (dd.starts_with(kSubagentDropdown)) {
        const std::string role = dd.substr(kSubagentDropdown.size());
        const SubagentChoice before = st.cfg.subagent_choice(role);
        if (spec == before.model) return;
        st.cfg.set_subagent(role, {spec, before.effort});
    } else {
        st.set_default_model(spec);
    }
    save_cfg(st);
}

void toggle_dropdown(const std::string& id) {
    if (g_dropdown == id) {
        close_dropdown();
    } else {
        g_dropdown = id;
        g_pop_scroll = 0.f;
        g_pop_query.clear();
        g_pop_marked.clear();
        g_pop_active = 0;
        g_pop_options.clear();
        cancel_edit();
    }
}

void render_dropdown(IRenderer& r, Rect content, Rect column, AppState& state) {
    if (g_dropdown.empty() || g_dropdown_anchor.empty()) return;
    auto& th = r.theme();
    // Every agent's and API's models: any of them can lead or do any role.
    std::vector<std::string> options = state.cfg.models_for_harness("all");
    std::string current = state.cfg.thread_model();
    std::string unset;
    if (g_dropdown.starts_with(kSubagentDropdown)) {
        const std::string role = g_dropdown.substr(kSubagentDropdown.size());
        current = state.cfg.subagent_choice(role).model;
        unset = unset_subagent(state, role);
        options.insert(options.begin(), "");
    }
    if (std::find(options.begin(), options.end(), current) == options.end()) options.push_back(current);
    const std::string query = settings_ascii_lower(g_pop_query);
    if (!query.empty()) {
        std::erase_if(options, [&](const std::string& o) {
            return settings_ascii_lower(o).find(query) == std::string::npos &&
                   settings_ascii_lower(settings_humanize_model(o)).find(query) == std::string::npos &&
                   settings_ascii_lower(settings_model_source_label(o)).find(query) == std::string::npos;
        });
    }
    g_pop_options = options;
    if (options.empty()) {
        g_pop_active = -1;
    } else if (g_pop_active < 0) {
        g_pop_active = 0;
    } else if (g_pop_active >= static_cast<int>(options.size())) {
        g_pop_active = static_cast<int>(options.size()) - 1;
    }

    auto row_height_for = [](const std::string& o) { return o.empty() ? 32.f : 40.f; };
    float list_total = 0.f;
    for (const std::string& opt : options) list_total += row_height_for(opt);
    const float pad = 6.f;
    const float w = std::min(380.f, std::max(240.f, column.w - 24.f));
    const float list_h = std::min(std::max(list_total, 36.f), std::min(340.f, std::max(80.f, content.h - 60.f)));
    const float search_h = 34.f;
    const float pop_h = search_h + list_h + 2.f * pad;

    float px = column.right() - w;
    float py = g_dropdown_anchor.bottom() + 4.f;
    if (py + pop_h > content.bottom() - 8.f) py = g_dropdown_anchor.y - pop_h - 4.f;
    py = std::max(py, content.y + 8.f);
    Rect pop = {px, py, w, pop_h};
    g_pop_rect = pop;

    r.push_clip(content);
    r.push_popover(pop, metrics::RADIUS_MD, 12.f);
    const Rect search = {pop.x + pad, pop.y, pop.w - 2.f * pad, search_h};
    r.draw_icon(IconId::Search, {search.x + 8.f, search.y + (search_h - 13.f) * 0.5f, 13.f, 13.f},
                th.text_tertiary);
    const Rect search_box = {search.x + 26.f, search.y, std::max(0.f, search.w - 34.f), search_h};
    const std::string live_q = g_pop_query + g_pop_marked;
    if (live_q.empty()) {
        r.push_clipped_text(tr(state, "Type to search models...", "モデル名を検索..."),
                            search_box, metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui, true);
    } else {
        r.push_clipped_text(live_q, search_box, metrics::TEXT_UI_SM, th.foreground, FontStyle::Ui, true);
        if (!g_pop_marked.empty()) {
            const float bw = r.measure_text(g_pop_query, metrics::TEXT_UI_SM, FontStyle::Ui).w;
            const float mw = r.measure_text(g_pop_marked, metrics::TEXT_UI_SM, FontStyle::Ui).w;
            const float ux = std::min(search_box.x + bw, search_box.right());
            const float uw = std::min(mw, std::max(0.f, search_box.right() - ux));
            if (uw > 0.f) r.push_quad({ux, search.bottom() - 6.f, uw, 1.5f}, th.accent);
        }
    }
    const float q_w = r.measure_text(live_q, metrics::TEXT_UI_SM, FontStyle::Ui).w;
    const float q_cx = std::min(search_box.x + q_w + 1.f, search_box.right() - 2.f);
    r.push_quad({q_cx, search.y + 9.f, 1.5f, search_h - 18.f}, th.accent);

    r.push_quad({pop.x, search.bottom(), pop.w, 1.f}, th.surface_divider);
    Rect list = {pop.x + pad, search.bottom() + pad, pop.w - 2.f * pad, list_h};
    r.push_clip(list);
    if (options.empty()) {
        text_centered(r, tr(state, "No matching models", "一致するモデルがありません"),
                      list, metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::Ui);
    } else {
        g_pop_scroll = std::clamp(g_pop_scroll, 0.f, std::max(0.f, list_total - list_h));
        float oy = list.y - g_pop_scroll;
        for (int idx = 0; idx < static_cast<int>(options.size()); ++idx) {
            const std::string& opt = options[static_cast<size_t>(idx)];
            const float rh = row_height_for(opt);
            Rect orow = {list.x, oy, list.w, rh};
            oy += rh;
            if (orow.bottom() < list.y || orow.y > list.bottom()) continue;
            const bool hover = orow.contains(g_mouse);
            const bool active_kb = (idx == g_pop_active);
            const bool sel = (opt == current);
            if (hover || active_kb) {
                r.push_quad(orow, sel ? th.accent.with_alpha(0.12f) : th.list_hover,
                            metrics::RADIUS_SM);
            } else if (sel) {
                r.push_quad(orow, th.accent.with_alpha(0.08f), metrics::RADIUS_SM);
            }
            const float right_pad = sel ? 26.f : 8.f;
            if (opt.empty()) {
                r.push_clipped_text(unset, {orow.x + 10.f, orow.y, orow.w - 10.f - right_pad, orow.h},
                                    metrics::TEXT_UI_SM,
                                    sel ? th.accent : (hover ? th.foreground : th.text_secondary),
                                    sel ? FontStyle::UiSemiBold : FontStyle::Ui, true);
            } else {
                const std::string brand = settings_model_brand(opt);
                r.draw_provider_badge(brand, {orow.x + 8.f, orow.y + (orow.h - 16.f) * 0.5f, 16.f, 16.f},
                                      settings_brand_color(brand, th));
                const float tx = orow.x + 32.f;
                const float tw = std::max(0.f, orow.w - 32.f - right_pad);
                r.push_clipped_text(settings_humanize_model(opt), {tx, orow.y + 4.f, tw, 17.f},
                                    metrics::TEXT_UI_SM,
                                    sel ? th.accent : th.foreground,
                                    sel ? FontStyle::UiSemiBold : FontStyle::UiMedium, true);
                r.push_clipped_text(opt, {tx, orow.y + 21.f, tw, 15.f},
                                    metrics::TEXT_UI_2XS, th.text_tertiary, FontStyle::Mono, true);
            }
            if (sel) {
                r.draw_icon(IconId::Check, {orow.right() - 20.f, orow.y + (orow.h - 12.f) * 0.5f, 12.f, 12.f},
                            th.accent);
            }
            const std::string dd = g_dropdown;
            add_hit(orow, [dd, opt](AppState& st) {
                choose_model(st, dd, opt);
                close_dropdown();
            });
        }
    }
    r.pop_clip();
    r.pop_clip();
}

void draw_model_dropdown_row(Card& c, IRenderer& r, const std::string& id, std::string_view title,
                             std::string_view desc, const std::string& model_spec,
                             const std::string& display_value) {
    auto& th = r.theme();
    Rect row = card_row(c, [id](AppState&) { toggle_dropdown(id); });
    const bool hover = row.contains(g_mouse);
    const float chev = 16.f;
    const float right = row.right() - kCardPadX;
    const bool has_badge = !model_spec.empty();
    const float badge_sz = has_badge ? 16.f : 0.f;
    const float badge_gap = has_badge ? 8.f : 0.f;
    const float max_val_w = std::max(80.f, std::min(250.f, row.w * 0.44f));
    const float val_w = std::min(r.measure_text(display_value, metrics::TEXT_UI_SM, FontStyle::UiMedium).w,
                                 max_val_w);
    const float total_right_w = chev + 6.f + val_w + badge_gap + badge_sz;
    draw_row_text(r, row, title, desc, 0.f, total_right_w + 16.f);

    const float vx = right - chev - 6.f - val_w;
    if (has_badge) {
        const std::string brand = settings_model_brand(model_spec);
        r.draw_provider_badge(brand, {vx - badge_gap - badge_sz, row.y + (row.h - badge_sz) * 0.5f, badge_sz, badge_sz},
                              settings_brand_color(brand, th));
    }
    r.push_clipped_text(display_value, {vx, row.y, val_w, row.h}, metrics::TEXT_UI_SM,
                        hover ? th.foreground : th.text_secondary, FontStyle::UiMedium, true);
    r.draw_icon(IconId::ChevronDown, {right - chev, row.y + (row.h - chev) * 0.5f, chev, chev},
                hover ? th.foreground : th.text_tertiary);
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

// Builds the segment labels ("Default"/"既定" plus every level); the default segment shows the effort it
// inherits so the control never contradicts the footer's effective value.
void build_effort_labels(AppState& state, std::string out[kEffortSegments]) {
    const std::string harness = active_effort_harness(state);
    const auto inherited = default_inherited_effort(state.cfg, harness);
    if (is_ja(state)) {
        out[0] = (inherited.has_value() && !inherited->empty())
                     ? ("既定 (" + settings::effort_display_name(*inherited) + ")")
                     : "既定";
    } else {
        out[0] = settings::default_effort_label(inherited);
    }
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

void draw_effort_segmented(IRenderer& r, Rect row, AppState& state, float right,
                           float cy_override = -1.f, bool left_align = false) {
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
    float x = left_align ? (row.x + kCardPadX) : (right - total);
    const float cy = (cy_override >= 0.f) ? cy_override : (row.y + row.h * 0.5f);
    for (int i = 0; i < kEffortSegments; ++i) {
        const std::string value = i == 0 ? "" : kEffortLevels[i - 1];
        Rect seg = {x, cy - h * 0.5f, widths[i], h};
        x += widths[i] + gap;
        const bool sel = (current == value);
        const bool hover = seg.contains(g_mouse);
        if (sel) {
            const bool dark = th.variant == ThemeVariant::Dark;
            r.push_quad(seg, th.accent.with_alpha(dark ? 0.20f : 0.14f), metrics::RADIUS_SM, 1.f,
                        th.accent.with_alpha(0.65f));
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

bool effort_row_wraps(IRenderer& r, Rect column, AppState& state) {
    if (column.w < 580.f) return true;
    std::string labels[kEffortSegments];
    build_effort_labels(state, labels);
    return effort_segmented_width(r, labels) + 210.f > column.w - 2.f * kCardPadX;
}

float effort_row_height(IRenderer& r, Rect column, AppState& state) {
    return effort_row_wraps(r, column, state) ? 80.f : 54.f;
}

// Draws the reasoning-effort row: single line when wide, or controls stacked on
// line 2 when narrow so labels never collide.
void draw_effort_row(IRenderer& r, Card& c, AppState& state, std::string_view title) {
    Rect row = card_row(c);
    std::string labels[kEffortSegments];
    build_effort_labels(state, labels);
    const bool wrapped = effort_row_wraps(r, c.column, state);
    if (wrapped) {
        draw_row_text(r, row, title, tr(state, "For API models and agents", "APIモデルとエージェントに共通"));
        draw_effort_segmented(r, row, state, row.right() - kCardPadX, row.y + 60.f, true);
    } else {
        const float ctrl_w = effort_segmented_width(r, labels);
        const float max_reserve = std::max(0.f, row.w - 2.f * kCardPadX - 140.f);
        const float reserve = std::min(ctrl_w + 20.f, max_reserve);
        draw_row_text(r, row, title, tr(state, "For API models and agents", "APIモデルとエージェントに共通"),
                      0.f, reserve);
        draw_effort_segmented(r, row, state, row.right() - kCardPadX);
    }
}

// Follow-up segmented control: what a plain mid-turn submit does. Writing
// through save_cfg() also marks the choice as explicit in config.toml.
float follow_up_segmented_width(IRenderer& r, AppState& state) {
    const float w0 = r.measure_text(tr(state, "Steer", "割り込み指示"), metrics::TEXT_UI_XS,
                                    FontStyle::UiMedium).w + 20.f;
    const float w1 = r.measure_text(tr(state, "Queue", "キューに追加"), metrics::TEXT_UI_XS,
                                    FontStyle::UiMedium).w + 20.f;
    return w0 + w1 + 4.f;
}

void draw_follow_up_segmented(IRenderer& r, Rect row, AppState& state, float right,
                              float cy_override = -1.f, bool left_align = false) {
    auto& th = r.theme();
    struct Option {
        const char* value;
        const char* label_en;
        const char* label_ja;
    };
    static constexpr Option kOptions[] = {
        {"steer", "Steer", "割り込み指示"},
        {"queue", "Queue", "キューに追加"},
    };
    const float h = 26.f;
    const float gap = 4.f;
    float widths[2];
    float total = gap;
    for (int i = 0; i < 2; ++i) {
        const char* lbl = tr(state, kOptions[i].label_en, kOptions[i].label_ja);
        widths[i] = r.measure_text(lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 20.f;
        total += widths[i];
    }
    float x = left_align ? (row.x + kCardPadX) : (right - total);
    const float cy = (cy_override >= 0.f) ? cy_override : (row.y + row.h * 0.5f);
    for (int i = 0; i < 2; ++i) {
        const char* lbl = tr(state, kOptions[i].label_en, kOptions[i].label_ja);
        Rect seg = {x, cy - h * 0.5f, widths[i], h};
        x += widths[i] + gap;
        const std::string value = kOptions[i].value;
        const bool sel = state.cfg.follow_up == value;
        const bool hover = seg.contains(g_mouse);
        if (sel) {
            const bool dark = th.variant == ThemeVariant::Dark;
            r.push_quad(seg, th.accent.with_alpha(dark ? 0.20f : 0.14f), metrics::RADIUS_SM, 1.f,
                        th.accent.with_alpha(0.65f));
        } else if (hover) {
            r.push_quad(seg, th.list_hover, metrics::RADIUS_SM);
        }
        text_centered(r, lbl, seg, metrics::TEXT_UI_XS,
                      sel ? th.foreground : (hover ? th.text_secondary : th.text_tertiary),
                      FontStyle::UiMedium);
        add_hit(seg, [value](AppState& st) {
            if (st.cfg.follow_up == value) return;
            st.cfg.follow_up = value;
            save_cfg(st);
        });
    }
}

void draw_compaction_method_segmented(IRenderer& r, Rect row, AppState& state, float right,
                                      float cy_override = -1.f, bool left_align = false) {
    auto& th = r.theme();
    struct Option {
        const char* value;
        const char* label_en;
        const char* label_ja;
    };
    static constexpr Option kOptions[] = {
        {"summary", "Summary", "要約"},
        {"snap", "Snap", "Snap"},
    };
    const float h = 26.f;
    const float gap = 4.f;
    float widths[2];
    float total = gap;
    for (int i = 0; i < 2; ++i) {
        const char* lbl = tr(state, kOptions[i].label_en, kOptions[i].label_ja);
        widths[i] = r.measure_text(lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 20.f;
        total += widths[i];
    }
    float x = left_align ? (row.x + kCardPadX) : (right - total);
    const float cy = (cy_override >= 0.f) ? cy_override : (row.y + row.h * 0.5f);
    for (int i = 0; i < 2; ++i) {
        const char* lbl = tr(state, kOptions[i].label_en, kOptions[i].label_ja);
        Rect seg = {x, cy - h * 0.5f, widths[i], h};
        x += widths[i] + gap;
        const std::string value = kOptions[i].value;
        const bool sel = state.cfg.compaction_method == value;
        const bool hover = seg.contains(g_mouse);
        if (sel) {
            const bool dark = th.variant == ThemeVariant::Dark;
            r.push_quad(seg, th.accent.with_alpha(dark ? 0.20f : 0.14f), metrics::RADIUS_SM, 1.f,
                        th.accent.with_alpha(0.65f));
        } else if (hover) {
            r.push_quad(seg, th.list_hover, metrics::RADIUS_SM);
        }
        text_centered(r, lbl, seg, metrics::TEXT_UI_XS,
                      sel ? th.foreground : (hover ? th.text_secondary : th.text_tertiary),
                      FontStyle::UiMedium);
        add_hit(seg, [value](AppState& st) {
            if (st.cfg.compaction_method == value) return;
            st.cfg.compaction_method = value;
            save_cfg(st);
        });
    }
}

void draw_pill_btn(IRenderer& r, Rect pill, std::string_view label, bool active,
                   std::function<void(AppState&)> action);

// ---------------------------------------------------------------------------
// General tab
// ---------------------------------------------------------------------------

const AuthStatus& cached_status(const std::string& prov, const Config& cfg);

const char* subagent_role_desc(std::string_view role_id, const AppState& st) {
    if (role_id == "task") {
        return tr(st, "Subagent model — writes code and tests",
                  "コード実装とテスト実行を担当");
    }
    if (role_id == "sonic") {
        return tr(st, "Subagent model — small mechanical edits",
                  "判断が不要な小さな機械的修正");
    }
    if (role_id == "scout") {
        return tr(st, "Subagent model — read-only code lookup",
                  "変更を加えずコードベースを調査");
    }
    if (role_id == "reviewer") {
        return tr(st, "Subagent model — read-only change check",
                  "変更を加えず差分や不具合を確認");
    }
    return tr(st, "Subagent model", "サブエージェント");
}

void render_general(IRenderer& r, Rect column, AppState& state, float& y) {
    auto& cfg = state.cfg;

    // 1. Chat & model
    draw_section_header(r, y, column,
                        tr(state, "Chat & model", "チャットとモデル"),
                        tr(state, "Default model, thinking depth, and mid-turn input",
                           "既定モデル、思考の深さ、実行中の送信動作"));
    {
        const float effort_h = effort_row_height(r, column, state);
        const bool follow_wrap = (column.w < 540.f);
        Card c = card_begin_rows(r, column, y, {54.f, effort_h, follow_wrap ? 78.f : 52.f});

        const std::string def_spec = cfg.thread_model();
        const std::string def_label = def_spec.empty()
                                          ? std::string(tr(state, "Select model", "モデルを選択"))
                                          : settings_humanize_model(def_spec);
        draw_model_dropdown_row(c, r, "model", tr(state, "Default model", "メインモデル"),
                                tr(state, "For new threads", "新しいスレッドで使用"),
                                def_spec, def_label);

        draw_effort_row(r, c, state, tr(state, "Reasoning effort", "思考の深さ"));

        Rect row = card_row(c);
        if (follow_wrap) {
            draw_row_text(r, row, tr(state, "While a turn is running", "実行中の Enter 送信"),
                          tr(state, "What Enter does when you send mid-turn",
                             "ターン実行中に送信したときの動作"));
            draw_follow_up_segmented(r, row, state, row.right() - kCardPadX, row.y + 59.f, true);
        } else {
            draw_row_text(r, row, tr(state, "While a turn is running", "実行中の Enter 送信"),
                          tr(state, "What Enter does when you send mid-turn",
                             "ターン実行中に送信したときの動作"),
                          0.f, follow_up_segmented_width(r, state) + 20.f);
            draw_follow_up_segmented(r, row, state, row.right() - kCardPadX);
        }
        y = c.bottom();
    }
    y += kSectionGap;

    // 2. Orchestration
    draw_section_header(r, y, column,
                        tr(state, "Orchestration", "オーケストレーション"),
                        tr(state, "Split planning, implementation, research, and review across models",
                           "計画・実装・調査・レビューをモデルごとに分担"));
    {
        const auto& roles = subagent_roles();
        Card c = card_begin(r, column, y, 2 + static_cast<int>(roles.size()), 52.f);
        Rect row = card_row(c, [](AppState& st) {
            st.cfg.orchestration = !st.cfg.orchestration;
            save_cfg(st);
        });
        draw_row_text(r, row, tr(state, "Orchestration", "オーケストレーション"),
                      tr(state, "The main model plans and reviews, subagents write the code",
                         "メインが計画と確認をし、サブエージェントが実装します"),
                      0.f, 60.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.orchestration);

        for (const SubagentRole& role : roles) {
            const SubagentChoice choice = cfg.subagent_choice(role.id);
            const std::string val =
                choice.model.empty()
                    ? unset_subagent(state, role.id)
                    : (choice.effort.empty()
                           ? settings_humanize_model(choice.model)
                           : (settings_humanize_model(choice.model) + " · " +
                              settings::effort_display_name(choice.effort)));
            draw_model_dropdown_row(c, r, std::string(kSubagentDropdown) + role.id,
                                    tr(state, role.label, role.label_ja),
                                    subagent_role_desc(role.id, state), choice.model, val);
        }

        row = card_row(c);
        const char* preset_btn = tr(state, "Apply preset", "節約構成を適用");
        const float preset_btn_w =
            std::max(64.f, r.measure_text(preset_btn, metrics::TEXT_UI_SM, FontStyle::UiMedium).w + 24.f);
        draw_row_text(r, row, tr(state, "Token-saving preset", "トークン節約プリセット"),
                      tr(state, "Light helper models, 100k snap compaction, keeps main model",
                         "メイン維持・役割軽量化・100k snap 圧縮を適用"),
                      0.f, preset_btn_w + 20.f);
        draw_button(r, row.right() - kCardPadX, row.y + row.h * 0.5f, preset_btn, BtnKind::Secondary,
                    [](AppState& st) {
                        const TokenSavingPresetSummary sum = st.cfg.apply_token_saving_preset(
                            [&](std::string_view p) {
                                return cached_status(std::string(p), st.cfg).signed_in;
                            });
                        save_cfg(st);
                        int roles_set = 0;
                        if (!sum.task_spec.empty()) ++roles_set;
                        if (!sum.sonic_spec.empty()) ++roles_set;
                        if (!sum.scout_spec.empty()) ++roles_set;
                        if (!sum.reviewer_spec.empty()) ++roles_set;
                        const std::string detail =
                            is_ja(st)
                                ? ("圧縮 " + std::to_string(sum.compact_at / 1000) + "k / " +
                                   sum.compaction_method + " · 思考 " + sum.effort + " · 役割 " +
                                   std::to_string(roles_set) + "件")
                                : (std::to_string(sum.compact_at / 1000) + "k " +
                                   sum.compaction_method + " · effort " + sum.effort + " · " +
                                   std::to_string(roles_set) + " roles");
                        st.push_toast(
                            tr(st, "Token-saving preset applied", "トークン節約プリセットを適用しました"),
                            detail);
                    });
        y = c.bottom();
    }
    y += kSectionGap;

    // 3. Context & performance
    draw_section_header(r, y, column,
                        tr(state, "Context & performance", "コンテキストとパフォーマンス"),
                        tr(state, "Token usage, compaction, and workspace context (API models)",
                           "トークン消費・圧縮・ワークスペース文脈（API モデル向け）"));
    {
        const bool compact_wrap = (column.w < 580.f);
        Card c = card_begin_rows(r, column, y, {52.f, compact_wrap ? 80.f : 54.f, 52.f, 52.f, 52.f, 52.f});

        Rect row = card_row(c, [](AppState& st) {
            st.cfg.compaction_enabled = !st.cfg.compaction_enabled;
            save_cfg(st);
        });
        draw_row_text(r, row, tr(state, "Auto compaction", "自動圧縮"),
                      tr(state, "Summarize history near the context limit",
                         "上限に近づいたら会話履歴を圧縮"),
                      0.f, 80.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.compaction_enabled);

        row = card_row(c);
        struct PresetThreshold {
            uint64_t val;
            const char* label;
        };
        static constexpr PresetThreshold kPresets[] = {
            {60000, "60k"},
            {100000, "100k"},
            {200000, "200k"},
        };
        const float field_w = 104.f;
        const float pill_h = 26.f;
        const float pill_gap = 4.f;
        float pills_w = 0.f;
        float pw[3] = {};
        for (int i = 0; i < 3; ++i) {
            pw[i] = r.measure_text(kPresets[i].label, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 16.f;
            pills_w += pw[i] + (i > 0 ? pill_gap : 0.f);
        }
        const float ctrl_total_w = pills_w + 8.f + field_w;
        if (compact_wrap) {
            draw_row_text(r, row, tr(state, "Compact threshold", "圧縮のしきい値"),
                          tr(state, "Tokens before compaction, 10000 - 2000000",
                             "圧縮を始めるトークン数（10000〜2000000）"));
            const float cy2 = row.y + 60.f;
            float px = row.x + kCardPadX;
            for (int i = 0; i < 3; ++i) {
                const uint64_t pv = kPresets[i].val;
                draw_pill_btn(r, {px, cy2 - pill_h * 0.5f, pw[i], pill_h}, kPresets[i].label,
                              cfg.compact_at == pv, [pv](AppState& st) {
                                  if (st.cfg.compact_at == pv) return;
                                  st.cfg.compact_at = pv;
                                  cancel_edit();
                                  save_cfg(st);
                              });
                px += pw[i] + pill_gap;
            }
            draw_inline_field(r, row, "compact_at", std::to_string(cfg.compact_at),
                              tr(state, "Tokens", "トークン"),
                              row.right() - kCardPadX, field_w, false, cy2);
        } else {
            draw_row_text(r, row, tr(state, "Compact threshold", "圧縮のしきい値"),
                          tr(state, "Tokens before compaction, 10000 - 2000000",
                             "圧縮を始めるトークン数（10000〜2000000）"),
                          0.f, ctrl_total_w + 20.f);
            const float field_right = row.right() - kCardPadX;
            draw_inline_field(r, row, "compact_at", std::to_string(cfg.compact_at),
                              tr(state, "Tokens", "トークン"),
                              field_right, field_w, false);
            float px = field_right - field_w - 8.f - pills_w;
            const float cy = row.y + row.h * 0.5f;
            for (int i = 0; i < 3; ++i) {
                const uint64_t pv = kPresets[i].val;
                draw_pill_btn(r, {px, cy - pill_h * 0.5f, pw[i], pill_h}, kPresets[i].label,
                              cfg.compact_at == pv, [pv](AppState& st) {
                                  if (st.cfg.compact_at == pv) return;
                                  st.cfg.compact_at = pv;
                                  cancel_edit();
                                  save_cfg(st);
                              });
                px += pw[i] + pill_gap;
            }
        }

        row = card_row(c);
        const float sum_w =
            r.measure_text(tr(state, "Summary", "要約"), metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 20.f;
        const float snap_w =
            r.measure_text(tr(state, "Snap", "Snap"), metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 20.f;
        draw_row_text(r, row, tr(state, "Compaction method", "圧縮方式"),
                      tr(state, "Snap skips an extra model call when compacting",
                         "Snap は圧縮時の追加モデル呼び出しを省きます"),
                      0.f, sum_w + snap_w + 24.f);
        draw_compaction_method_segmented(r, row, state, row.right() - kCardPadX);

        row = card_row(c, [](AppState& st) {
            st.cfg.old_read_previews = !st.cfg.old_read_previews;
            save_cfg(st);
        });
        draw_row_text(r, row, tr(state, "Deduplicate unchanged reads", "変更のない再読み込みを省略"),
                      tr(state, "Skip repeating identical file reads in context without breaking cache",
                         "キャッシュを壊さず同一ファイルの重複読み込みを省略"),
                      0.f, 80.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.old_read_previews);

        row = card_row(c, [](AppState& st) {
            st.cfg.context_files = !st.cfg.context_files;
            save_cfg(st);
        });
        draw_row_text(r, row, tr(state, "Load context files", "プロジェクト設定を読み込む"),
                      tr(state, "AGENTS.md / CLAUDE.md in the workspace",
                         "ワークスペース内の AGENTS.md / CLAUDE.md"),
                      0.f, 80.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.context_files);

        row = card_row(c, [](AppState& st) {
            st.cfg.skills_enabled = !st.cfg.skills_enabled;
            save_cfg(st);
        });
        draw_row_text(r, row, tr(state, "Skills", "スキル"),
                      tr(state, "Enable agent skills", "エージェントスキルを有効化"),
                      0.f, 80.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.skills_enabled);
        y = c.bottom();
    }
    y += kSectionGap;

    // 4. Advanced
    draw_section_header(r, y, column,
                        tr(state, "Advanced", "詳細設定"),
                        tr(state, "Generation limits, shell safety, and updates",
                           "出力上限、シェル安全制限、アプリ更新"));
    {
        const bool repo_wrap = (column.w < 560.f);
        Card c = card_begin_rows(r, column, y, {52.f, 52.f, 52.f, repo_wrap ? 78.f : 52.f});

        Rect row = card_row(c);
        draw_row_text(r, row, tr(state, "Max output tokens", "最大出力トークン"),
                      tr(state, "Per reply, 1024 - 200000", "1回の応答あたり 1024〜200000"),
                      0.f, 150.f);
        draw_inline_field(r, row, "max_tokens", std::to_string(cfg.max_tokens),
                          tr(state, "Tokens", "トークン"),
                          row.right() - kCardPadX, 120.f, false);

        row = card_row(c);
        draw_row_text(r, row, tr(state, "Max tool calls per turn", "1ターンの最大ツール呼び出し"),
                      tr(state, "0 = unlimited", "0 で無制限"),
                      0.f, 150.f);
        draw_inline_field(r, row, "max_tool_calls", std::to_string(cfg.max_tool_calls),
                          tr(state, "Unlimited", "無制限"),
                          row.right() - kCardPadX, 120.f, false);

        row = card_row(c, [](AppState& st) {
            st.cfg.sandbox = !st.cfg.sandbox;
            save_cfg(st);
        });
        draw_row_text(r, row, tr(state, "Shell sandbox", "シェルサンドボックス"),
                      tr(state, "Restrict bash to the workspace", "bash 実行をワークスペース内に制限"),
                      0.f, 80.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.sandbox);

        row = card_row(c);
        if (repo_wrap) {
            draw_row_text(r, row, tr(state, "Update repository", "更新リポジトリ"),
                          tr(state, "owner/repo - empty disables self-update",
                             "owner/repo（空欄で自動更新を無効化）"));
            draw_inline_field(r, row, "update_repo", cfg.update_repo.value_or(""),
                              tr(state, "owner/repo (empty = disabled)", "owner/repo（空欄で無効）"),
                              row.x + kCardPadX + std::min(300.f, row.w - 2.f * kCardPadX),
                              std::min(300.f, row.w - 2.f * kCardPadX), true, row.y + 58.f);
        } else {
            draw_row_text(r, row, tr(state, "Update repository", "更新リポジトリ"),
                          tr(state, "owner/repo - empty disables self-update",
                             "owner/repo（空欄で自動更新を無効化）"),
                          0.f, 250.f);
            draw_inline_field(r, row, "update_repo", cfg.update_repo.value_or(""),
                              tr(state, "owner/repo (empty = disabled)", "owner/repo（空欄で無効）"),
                              row.right() - kCardPadX, 220.f, true);
        }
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

const AuthStatus& cached_harness_status(const std::string& harness,
                                        const Config& cfg,
                                        AppState& state,
                                        bool& out_checking) {
    out_checking = false;
    if (g_harness_probe->dirty.exchange(false)) {
        std::lock_guard<std::mutex> lk(g_harness_probe->mu);
        for (const auto& [name, st] : g_harness_probe->results) {
            g_auth["harness:" + name] = st;
        }
    }

    const std::string cache_key = "harness:" + harness;
    if (auto it = g_auth.find(cache_key); it != g_auth.end()) {
        return it->second;
    }

    // Preserve pre-seeded auth cache compatibility for claude/codex unit tests.
    if (harness == "claude") {
        if (auto it = g_auth.find("anthropic"); it != g_auth.end()) {
            if ((it->second.signed_in && it->second.source == "claude-cli") ||
                (!it->second.signed_in && it->second.source.empty())) {
                return it->second;
            }
        }
    } else if (harness == "codex") {
        if (auto it = g_auth.find("openai"); it != g_auth.end()) {
            if ((it->second.signed_in && it->second.source == "codex-cli") ||
                (!it->second.signed_in && it->second.source.empty())) {
                return it->second;
            }
        }
    }

    AuthStatus fast = AuthStore::harness_status(harness, cfg);
    if (fast.signed_in || !AuthStore::harness_needs_probe(harness)) {
        return g_auth.emplace(cache_key, std::move(fast)).first->second;
    }

    {
        std::lock_guard<std::mutex> lk(g_harness_probe->mu);
        if (auto rit = g_harness_probe->results.find(harness); rit != g_harness_probe->results.end()) {
            return g_auth.emplace(cache_key, rit->second).first->second;
        }
        if (!g_harness_probe->in_flight[harness]) {
            g_harness_probe->in_flight[harness] = true;
            const uint64_t gen = g_harness_probe->generation;
            auto sync = g_harness_probe;
            Config cfg_copy = cfg;
            PlatformWindow* win = state.window;
            std::thread([sync, gen, harness, cfg_copy = std::move(cfg_copy), win]() {
                AuthStatus probed = AuthStore::probe_harness_status(harness, cfg_copy);
                {
                    std::lock_guard<std::mutex> lk(sync->mu);
                    if (sync->generation == gen) {
                        sync->results[harness] = std::move(probed);
                        sync->in_flight.erase(harness);
                        sync->dirty.store(true);
                    }
                }
                if (win) win->request_redraw();
            }).detach();
        }
    }
    out_checking = true;
    static const AuthStatus kUnchecked{};
    return kUnchecked;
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

void ensure_provider_entry(Config& cfg, const std::string& prov) {
    auto it = cfg.providers.find(prov);
    if (it != cfg.providers.end()) {
        it->second.enabled = true;
        return;
    }
    if (const ApiProviderDef* def = find_api_provider(prov)) {
        ProviderCfg p;
        p.name = def->name;
        p.wire = def->wire;
        p.base_url = def->base_url;
        p.api_key_env = def->env;
        p.enabled = true;
        cfg.providers[def->name] = std::move(p);
    }
}

void save_key(AppState& st) {
    // g_edit_key == "key:<provider>"
    const std::string prov = g_edit_key.substr(4);
    auto res = AuthStore::set_secret(prov, g_edit_buffer);
    if (res.ok) {
        ensure_provider_entry(st.cfg, prov);
        save_cfg(st);
        ++st.providers_revision;
        st.push_toast(tr(st, "API key saved", "APIキーを保存しました"), prov);
    } else {
        st.push_toast(tr(st, "Save failed", "保存に失敗しました"), res.err, true);
    }
    g_auth.erase(prov);
    {
        std::lock_guard<std::mutex> lk(g_test_sync->mu);
        g_test_sync->results.erase(prov);
    }
    cancel_edit();
}

void save_url(AppState& st, const std::string& prov, const std::string& url) {
    if (!settings::valid_base_url(url)) {
        st.push_toast(tr(st, "Invalid Base URL", "無効な Base URL です"),
                      tr(st, "Use http:// or https:// (or leave empty to reset)",
                         "http:// または https:// で始めてください（空欄で既定値にリセット）"),
                      true);
        return;
    }
    const ApiProviderDef* def = find_api_provider(prov);
    if (url.empty()) {
        if (def) {
            ensure_provider_entry(st.cfg, prov);
            st.cfg.providers[prov].base_url = def->base_url;
        } else if (auto it = st.cfg.providers.find(prov); it != st.cfg.providers.end()) {
            it->second.base_url.clear();
        }
    } else {
        ensure_provider_entry(st.cfg, prov);
        st.cfg.providers[prov].base_url = url;
    }
    save_cfg(st);
    ++st.providers_revision;
    {
        std::lock_guard<std::mutex> lk(g_test_sync->mu);
        g_test_sync->results.erase(prov);
    }
    cancel_edit();
    st.push_toast(url.empty() ? tr(st, "Base URL reset", "Base URL をリセットしました")
                              : tr(st, "Base URL saved", "Base URL を保存しました"),
                  prov);
}

void start_provider_test(AppState& st, const std::string& prov) {
    {
        std::lock_guard<std::mutex> lk(g_test_sync->mu);
        auto& tr_res = g_test_sync->results[prov];
        if (tr_res.testing) return;
        tr_res.testing = true;
        tr_res.ok = false;
        tr_res.text = tr(st, "testing...", "テスト中...");
    }
    const bool ja = is_ja(st);
    std::thread([cfg = st.cfg, prov, sync = g_test_sync, win = st.window, ja]() {
        auto res = ProviderRegistry::list_models(cfg, prov);
        {
            std::lock_guard<std::mutex> lk(sync->mu);
            auto& out = sync->results[prov];
            out.testing = false;
            if (res.ok) {
                out.ok = true;
                out.text = std::to_string(res.value().size()) + (ja ? " モデル" : " models");
                sync->any_ok = true;
            } else {
                out.ok = false;
                std::string msg = res.err;
                const auto colon = msg.find(": ");
                if (colon != std::string::npos) msg = msg.substr(colon + 2);
                if (msg.size() > 36) msg = msg.substr(0, 33) + "...";
                out.text = std::move(msg);
            }
        }
        if (win) win->request_redraw();
    }).detach();
}

std::string ascii_lower_str(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool match_search(std::string_view q_lo, std::initializer_list<std::string_view> fields) {
    if (q_lo.empty()) return true;
    for (std::string_view f : fields) {
        if (!f.empty() && ascii_lower_str(f).find(q_lo) != std::string::npos) return true;
    }
    return false;
}

std::vector<std::string> split_commas(std::string_view s) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t comma = s.find(',', pos);
        if (comma == std::string_view::npos) comma = s.size();
        std::string_view tok = s.substr(pos, comma - pos);
        while (!tok.empty() && tok.front() == ' ') tok.remove_prefix(1);
        while (!tok.empty() && tok.back() == ' ') tok.remove_suffix(1);
        if (!tok.empty()) out.emplace_back(tok);
        if (comma == s.size()) break;
        pos = comma + 1;
    }
    return out;
}

std::vector<std::string> split_spaces(std::string_view s) {
    std::vector<std::string> out;
    std::istringstream iss{std::string(s)};
    std::string tok;
    while (iss >> tok) out.push_back(std::move(tok));
    return out;
}

const char* wire_short_label(WireKind w) {
    switch (w) {
        case WireKind::OpenAI: return "OpenAI";
        case WireKind::Anthropic: return "Anthropic";
        case WireKind::Responses: return "Responses";
        case WireKind::Gemini: return "Gemini";
        case WireKind::Mistral: return "Mistral";
        case WireKind::Bedrock: return "Bedrock";
    }
    return "OpenAI";
}

const char* proto_short_label(ExternalProtocol p) {
    switch (p) {
        case ExternalProtocol::Acp: return "ACP";
        case ExternalProtocol::CliStream: return "CLI";
        case ExternalProtocol::Pi: return "Pi";
        case ExternalProtocol::Native: return "Native";
    }
    return "ACP";
}

void draw_pill_btn(IRenderer& r, Rect pill, std::string_view label, bool active,
                   std::function<void(AppState&)> action) {
    auto& th = r.theme();
    const bool hover = !active && pill.contains(g_mouse);
    const Color bg = active ? th.accent.with_alpha(0.16f)
                            : (hover ? th.list_hover : glass_card_bg(th));
    const Color border = active ? th.accent.with_alpha(0.55f) : th.border;
    const Color fg = active ? th.foreground : (hover ? th.text_secondary : th.text_tertiary);
    r.push_quad(pill, bg, metrics::RADIUS_SM, 1.f, border);
    text_centered(r, label, pill, metrics::TEXT_UI_XS, fg,
                  active ? FontStyle::UiSemiBold : FontStyle::UiMedium);
    if (action) add_hit(pill, std::move(action));
}

void render_custom_provider_form(IRenderer& r, Rect column, AppState& state, float& y) {
    auto& th = r.theme();
    draw_section_header(r, y, column, tr(state, "New custom API provider", "新規カスタム API プロバイダ"));
    Card c = card_begin(r, column, y, 6);

    {
        Rect row = card_row(c);
        draw_row_text(r, row, tr(state, "Provider ID", "プロバイダ ID"),
                      tr(state, "Lowercase slug, e.g. my-gateway", "英小文字スラッグ（例: my-gateway）"),
                      0.f, 260.f);
        draw_inline_field(r, row, "cp:id", g_cp_id, "my-gateway", row.right() - kCardPadX, 240.f, true);
    }
    {
        Rect row = card_row(c);
        draw_row_text(r, row, tr(state, "Wire protocol", "通信プロトコル"), "", 0.f, 390.f);
        static const WireKind kWires[] = {WireKind::OpenAI, WireKind::Anthropic, WireKind::Responses,
                                          WireKind::Gemini, WireKind::Mistral};
        float rx = row.right() - kCardPadX;
        for (int i = 4; i >= 0; --i) {
            const WireKind w = kWires[i];
            const char* lbl = wire_short_label(w);
            const float pw = std::max(58.f, r.measure_text(lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 18.f);
            Rect pill{rx - pw, row.y + (row.h - 24.f) * 0.5f, pw, 24.f};
            draw_pill_btn(r, pill, lbl, g_cp_wire == w, [w](AppState&) { g_cp_wire = w; });
            rx = pill.x - 5.f;
        }
    }
    {
        Rect row = card_row(c);
        draw_row_text(r, row, "Base URL",
                      tr(state, "e.g. https://api.example.com/v1", "例: https://api.example.com/v1"),
                      0.f, 330.f);
        draw_inline_field(r, row, "cp:url", g_cp_url, "https://.../v1",
                          row.right() - kCardPadX, 310.f, true);
    }
    {
        Rect row = card_row(c);
        draw_row_text(r, row, tr(state, "API key", "API キー"),
                      tr(state, "Optional for local servers (stored in Keychain)",
                         "ローカルサーバーでは省略可（Keychain に保存）"),
                      0.f, 330.f);
        draw_inline_field(r, row, "cp:key", g_cp_key,
                          tr(state, "sk-... (optional)", "sk-...（省略可）"),
                          row.right() - kCardPadX, 310.f, true);
    }
    {
        Rect row = card_row(c);
        draw_row_text(r, row, tr(state, "Default models", "既定モデル"),
                      tr(state, "Optional comma-separated model IDs",
                         "省略可・カンマ区切りのモデル ID"),
                      0.f, 330.f);
        draw_inline_field(r, row, "cp:models", g_cp_models, "model-a,model-b",
                          row.right() - kCardPadX, 310.f, true);
    }
    {
        Rect row = card_row(c);
        const float cy = row.y + row.h * 0.5f;
        r.push_clipped_text(
            tr(state, "Works with any OpenAI / Anthropic / Gemini / Mistral compatible endpoint",
               "OpenAI / Anthropic / Gemini / Mistral 互換エンドポイントに対応"),
            {row.x + kCardPadX, row.y, std::max(0.f, row.w - 230.f), row.h},
            metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::Ui, true);
        Rect cancel = draw_button(r, row.right() - kCardPadX, cy, tr(state, "Cancel", "キャンセル"),
                                  BtnKind::Secondary, [](AppState&) {
                                      g_show_add_provider = false;
                                      cancel_edit();
                                  });
        draw_button(r, cancel.x - 6.f, cy, tr(state, "Save provider", "保存"), BtnKind::Primary,
                    [](AppState& st) {
                        if (!settings::valid_provider_id(g_cp_id)) {
                            st.push_toast(tr(st, "Invalid provider ID", "無効なプロバイダ ID"),
                                          tr(st, "Use lowercase letters, digits, -, _, or .",
                                             "英小文字・数字・-・_・. を使用してください"),
                                          true);
                            return;
                        }
                        if (g_cp_url.empty() || !settings::valid_base_url(g_cp_url)) {
                            st.push_toast(tr(st, "Invalid Base URL", "無効な Base URL"),
                                          tr(st, "Enter an http:// or https:// URL",
                                             "http:// または https:// で始まる URL を入力してください"),
                                          true);
                            return;
                        }
                        ProviderCfg p;
                        p.name = g_cp_id;
                        p.wire = g_cp_wire;
                        p.base_url = g_cp_url;
                        p.enabled = true;
                        p.models = split_commas(g_cp_models);
                        const bool local = g_cp_url.find("://localhost") != std::string::npos ||
                                           g_cp_url.find("://127.0.0.1") != std::string::npos ||
                                           g_cp_url.find("://[::1]") != std::string::npos;
                        if (!local) {
                            std::string upper = g_cp_id;
                            for (char& ch : upper) {
                                if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
                                else if (ch == '-' || ch == '.') ch = '_';
                            }
                            p.api_key_env = upper + "_API_KEY";
                        }
                        st.cfg.providers[p.name] = std::move(p);
                        if (!g_cp_key.empty()) {
                            (void)AuthStore::set_secret(g_cp_id, g_cp_key);
                        }
                        save_cfg(st);
                        g_auth.erase(g_cp_id);
                        ++st.providers_revision;
                        st.push_toast(tr(st, "Custom provider added", "カスタムプロバイダを追加しました"),
                                      g_cp_id);
                        g_cp_id.clear();
                        g_cp_url.clear();
                        g_cp_key.clear();
                        g_cp_models.clear();
                        g_cp_wire = WireKind::OpenAI;
                        g_show_add_provider = false;
                        cancel_edit();
                    });
    }
    y = c.bottom() + kSectionGap;
}

void render_custom_harness_form(IRenderer& r, Rect column, AppState& state, float& y) {
    auto& th = r.theme();
    draw_section_header(r, y, column, tr(state, "New custom agent harness", "新規カスタムエージェントハーネス"));
    Card c = card_begin(r, column, y, 4);

    {
        Rect row = card_row(c);
        draw_row_text(r, row, tr(state, "Harness ID", "ハーネス ID"),
                      tr(state, "Lowercase slug, e.g. my-acp", "英小文字スラッグ（例: my-acp）"),
                      0.f, 260.f);
        draw_inline_field(r, row, "ch:id", g_ch_id, "my-acp", row.right() - kCardPadX, 240.f, true);
    }
    {
        Rect row = card_row(c);
        draw_row_text(r, row, tr(state, "Protocol", "プロトコル"), "", 0.f, 240.f);
        static const ExternalProtocol kProtos[] = {ExternalProtocol::Acp,
                                                   ExternalProtocol::CliStream,
                                                   ExternalProtocol::Pi};
        float rx = row.right() - kCardPadX;
        for (int i = 2; i >= 0; --i) {
            const ExternalProtocol p = kProtos[i];
            const char* lbl = proto_short_label(p);
            const float pw = std::max(54.f, r.measure_text(lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 18.f);
            Rect pill{rx - pw, row.y + (row.h - 24.f) * 0.5f, pw, 24.f};
            draw_pill_btn(r, pill, lbl, g_ch_proto == p, [p](AppState&) { g_ch_proto = p; });
            rx = pill.x - 5.f;
        }
    }
    {
        Rect row = card_row(c);
        draw_row_text(r, row, tr(state, "Launch command", "起動コマンド"),
                      tr(state, "Executable and arguments, e.g. my-agent acp",
                         "実行ファイルと引数（例: my-agent acp）"),
                      0.f, 330.f);
        draw_inline_field(r, row, "ch:cmd", g_ch_cmd, "my-agent acp",
                          row.right() - kCardPadX, 310.f, true);
    }
    {
        Rect row = card_row(c);
        const float cy = row.y + row.h * 0.5f;
        r.push_clipped_text(
            tr(state, "Saved to config.toml under [[backends]]",
               "config.toml の [[backends]] に保存されます"),
            {row.x + kCardPadX, row.y, std::max(0.f, row.w - 230.f), row.h},
            metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::Ui, true);
        Rect cancel = draw_button(r, row.right() - kCardPadX, cy, tr(state, "Cancel", "キャンセル"),
                                  BtnKind::Secondary, [](AppState&) {
                                      g_show_add_harness = false;
                                      cancel_edit();
                                  });
        draw_button(r, cancel.x - 6.f, cy, tr(state, "Save harness", "保存"), BtnKind::Primary,
                    [](AppState& st) {
                        if (!settings::valid_provider_id(g_ch_id) || find_api_provider(g_ch_id)) {
                            st.push_toast(tr(st, "Invalid harness ID", "無効なハーネス ID"),
                                          tr(st, "Pick a unique lowercase slug",
                                             "重複しない英小文字スラッグを入力してください"),
                                          true);
                            return;
                        }
                        auto cmd = split_spaces(g_ch_cmd);
                        if (cmd.empty()) {
                            st.push_toast(tr(st, "Command required", "コマンドが必要です"),
                                          tr(st, "Example: my-agent acp", "例: my-agent acp"),
                                          true);
                            return;
                        }
                        BackendCfg bc;
                        bc.name = g_ch_id;
                        bc.protocol = g_ch_proto;
                        bc.command = std::move(cmd);
                        bc.available = Config::find_executable(bc.command[0]).has_value();
                        bc.enabled = true;
                        bool updated = false;
                        for (auto& existing : st.cfg.backends) {
                            if (existing.name == bc.name) {
                                existing = bc;
                                updated = true;
                                break;
                            }
                        }
                        if (!updated) st.cfg.backends.push_back(std::move(bc));
                        st.cfg.detect_installed_backends();
                        save_cfg(st);
                        ++st.providers_revision;
                        st.push_toast(tr(st, "Custom harness saved", "カスタムハーネスを保存しました"),
                                      g_ch_id);
                        g_ch_id.clear();
                        g_ch_cmd.clear();
                        g_ch_proto = ExternalProtocol::Acp;
                        g_show_add_harness = false;
                        cancel_edit();
                    });
    }
    y = c.bottom() + kSectionGap;
}

void draw_provider_badge_slot(IRenderer& r, Rect row, const std::string& id) {
    auto& th = r.theme();
    const float sz = 16.f;
    r.draw_provider_badge(id, {row.x + kCardPadX, row.y + (row.h - sz) * 0.5f, sz, sz}, th.accent);
}

void render_providers(IRenderer& r, Rect column, AppState& state, float& y) {
    auto& th = r.theme();
    if (g_test_sync->any_ok.exchange(false)) {
        ++state.providers_revision;
    }

    const auto& h_defs = harness_defs();
    const auto& p_defs = api_provider_defs();

    // Collect custom harnesses and custom providers.
    std::vector<const BackendCfg*> custom_harnesses;
    for (const BackendCfg& b : state.cfg.backends) {
        if (!find_harness(b.name)) custom_harnesses.push_back(&b);
    }
    std::vector<const ProviderCfg*> custom_providers;
    for (const auto& [name, p] : state.cfg.providers) {
        if (!find_api_provider(name)) custom_providers.push_back(&p);
    }

    // Count summary stats & categories.
    int count_connected = 0;
    int count_installed = 0;
    int count_cloud = 0, count_asia = 0, count_gateway = 0, count_local = 0;
    for (const HarnessDef& h : h_defs) {
        for (const auto& bc : state.cfg.backends) {
            if (bc.name == h.name && bc.available) {
                ++count_installed;
                break;
            }
        }
    }
    for (const BackendCfg* b : custom_harnesses) {
        if (b->available) ++count_installed;
    }
    for (const ApiProviderDef& p : p_defs) {
        switch (p.category) {
            case ProviderCategory::Cloud: ++count_cloud; break;
            case ProviderCategory::AsiaFrontier: ++count_asia; break;
            case ProviderCategory::Gateway: ++count_gateway; break;
            case ProviderCategory::Local: ++count_local; break;
        }
        if (*p.env != '\0' && cached_status(p.name, state.cfg).signed_in) {
            ++count_connected;
        }
    }
    for (const ProviderCfg* cp : custom_providers) {
        if (cached_status(cp->name, state.cfg).signed_in ||
            cp->base_url.find("://localhost") != std::string::npos ||
            cp->base_url.find("://127.0.0.1") != std::string::npos) {
            ++count_connected;
        }
    }

    // --- Header + action buttons (wrap cleanly on narrow widths) ---
    const char* title_str = tr(state, "Providers & harnesses", "プロバイダとハーネス");
    const char* rescan_lbl = tr(state, "Rescan", "再スキャン");
    const char* add_h_lbl = tr(state, "+ Harness", "+ ハーネス");
    const char* add_p_lbl = tr(state, "+ Custom Provider", "+ カスタムプロバイダ");
    auto btn_w = [&](const char* lbl) {
        return std::max(64.f, r.measure_text(lbl, metrics::TEXT_UI_SM, FontStyle::UiMedium).w + 24.f);
    };
    const float btns_total_w = btn_w(rescan_lbl) + btn_w(add_h_lbl) + btn_w(add_p_lbl) + 12.f;
    const float title_w = r.measure_text(title_str, metrics::TEXT_UI_SM, FontStyle::UiSemiBold).w;
    const bool wrap_btns = (title_w + btns_total_w + 24.f > column.w);

    const float header_y = y;
    draw_section_header(r, y, column, title_str);
    auto draw_header_btns = [&](float cy, float right_edge) {
        Rect rescan = draw_button(r, right_edge, cy, rescan_lbl, BtnKind::Secondary,
                                  [](AppState& st) {
                                      st.cfg.detect_installed_backends();
                                      g_auth.clear();
                                      reset_harness_probes();
                                      {
                                          std::lock_guard<std::mutex> lk(g_test_sync->mu);
                                          g_test_sync->results.clear();
                                      }
                                      ++st.providers_revision;
                                      st.push_toast(tr(st, "Providers & harnesses rescanned",
                                                       "プロバイダとハーネスを再スキャンしました"));
                                  });
        Rect add_h = draw_button(r, rescan.x - 6.f, cy, add_h_lbl, BtnKind::Secondary,
                                 [](AppState&) {
                                     g_show_add_harness = !g_show_add_harness;
                                     if (g_show_add_harness) g_show_add_provider = false;
                                     cancel_edit();
                                 });
        draw_button(r, add_h.x - 6.f, cy, add_p_lbl, BtnKind::Primary,
                    [](AppState&) {
                        g_show_add_provider = !g_show_add_provider;
                        if (g_show_add_provider) g_show_add_harness = false;
                        cancel_edit();
                    });
    };
    if (!wrap_btns) draw_header_btns(header_y + 10.f, column.right());
    const std::string summary =
        is_ja(state)
            ? (std::to_string(h_defs.size() + custom_harnesses.size()) + " ハーネス（" +
               std::to_string(count_installed) + " 導入済）・" +
               std::to_string(p_defs.size() + custom_providers.size()) + " API プロバイダ（" +
               std::to_string(count_connected) + " 接続済）")
            : (std::to_string(h_defs.size() + custom_harnesses.size()) + " harnesses (" +
               std::to_string(count_installed) + " installed) · " +
               std::to_string(p_defs.size() + custom_providers.size()) + " API providers (" +
               std::to_string(count_connected) + " connected)");
    r.push_text(summary, {column.x + 2.f, y - 2.f}, metrics::TEXT_UI_XS, th.text_tertiary);
    y += 20.f;
    if (wrap_btns) {
        draw_header_btns(y + 14.f, column.x + btns_total_w);
        y += 38.f;
    }

    // --- Search bar ---
    {
        const float sh = 34.f;
        draw_search_input(r, {column.x, y, column.w, sh}, "prov_search", g_prov_search,
                          tr(state, "Search harnesses, providers, env vars, or URLs...",
                             "ハーネス・プロバイダ・環境変数・URL で検索..."),
                          tr(state, "Clear", "クリア"), [](AppState&) {
                              g_prov_search.clear();
                              if (g_edit_key == "prov_search") {
                                  g_edit_buffer.clear();
                                  g_edit_marked.clear();
                              }
                          });
        y += sh + 10.f;
    }

    // --- Category filter pills (flow-wrapped) ---
    {
        struct FilterDef {
            ProviderFilter f;
            std::string label;
        };
        const int total_all = static_cast<int>(h_defs.size() + custom_harnesses.size() +
                                               p_defs.size() + custom_providers.size());
        const int total_h = static_cast<int>(h_defs.size() + custom_harnesses.size());
        const int total_custom = static_cast<int>(custom_harnesses.size() + custom_providers.size());
        std::vector<FilterDef> filters = {
            {ProviderFilter::All, tr(state, "All", "すべて") + std::string(" (") + std::to_string(total_all) + ")"},
            {ProviderFilter::Connected, tr(state, "Connected", "接続済") + std::string(" (") + std::to_string(count_connected + count_installed) + ")"},
            {ProviderFilter::Harnesses, tr(state, "Harnesses", "ハーネス") + std::string(" (") + std::to_string(total_h) + ")"},
            {ProviderFilter::Cloud, tr(state, "Cloud", "クラウド") + std::string(" (") + std::to_string(count_cloud) + ")"},
            {ProviderFilter::Asia, tr(state, "Asia / DSH", "アジア / DSH") + std::string(" (") + std::to_string(count_asia) + ")"},
            {ProviderFilter::Gateways, tr(state, "Gateways", "ゲートウェイ") + std::string(" (") + std::to_string(count_gateway) + ")"},
            {ProviderFilter::Local, tr(state, "Local", "ローカル") + std::string(" (") + std::to_string(count_local) + ")"},
            {ProviderFilter::Custom, tr(state, "Custom", "カスタム") + std::string(" (") + std::to_string(total_custom) + ")"},
        };
        float px = column.x;
        float py = y;
        const float ph = 25.f;
        for (const auto& fd : filters) {
            const float pw =
                r.measure_text(fd.label, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 18.f;
            if (px > column.x && px + pw > column.right()) {
                px = column.x;
                py += ph + 6.f;
            }
            const ProviderFilter pf = fd.f;
            draw_pill_btn(r, {px, py, pw, ph}, fd.label, g_prov_filter == pf,
                          [pf](AppState&) { g_prov_filter = pf; });
            px += pw + 6.f;
        }
        y = py + ph + 16.f;
    }

    // --- Inline creation cards ---
    if (g_show_add_provider) render_custom_provider_form(r, column, state, y);
    if (g_show_add_harness) render_custom_harness_form(r, column, state, y);

    const std::string q_lo = ascii_lower_str(g_prov_search);
    const bool show_harnesses =
        g_prov_filter == ProviderFilter::All || g_prov_filter == ProviderFilter::Connected ||
        g_prov_filter == ProviderFilter::Harnesses || g_prov_filter == ProviderFilter::Custom;

    // --- Coding agents (harness CLIs & ACP) ---
    if (show_harnesses) {
        std::vector<const HarnessDef*> vis_defs;
        if (g_prov_filter != ProviderFilter::Custom) {
            for (const HarnessDef& h : h_defs) {
                const BackendCfg* b = nullptr;
                for (const auto& bc : state.cfg.backends)
                    if (bc.name == h.name) b = &bc;
                const bool installed = b && b->available;
                if (g_prov_filter == ProviderFilter::Connected && !installed) continue;
                if (!match_search(q_lo, {h.name, h.label, h.executable, h.login})) continue;
                vis_defs.push_back(&h);
            }
        }
        std::vector<const BackendCfg*> vis_custom_h;
        for (const BackendCfg* b : custom_harnesses) {
            if (g_prov_filter == ProviderFilter::Connected && !b->available) continue;
            const std::string cmd0 = b->command.empty() ? std::string() : b->command[0];
            if (!match_search(q_lo, {b->name, cmd0})) continue;
            vis_custom_h.push_back(b);
        }

        if (!vis_defs.empty() || !vis_custom_h.empty()) {
            auto harness_rank = [&](const HarnessDef& h) -> int {
                const BackendCfg* b = nullptr;
                for (const auto& bc : state.cfg.backends)
                    if (bc.name == h.name) b = &bc;
                const bool installed = b && b->available;
                if (!installed) return 2;
                bool checking = false;
                const AuthStatus& as = cached_harness_status(h.name, state.cfg, state, checking);
                if (as.signed_in) return 0;
                return 1;
            };
            std::stable_sort(vis_defs.begin(), vis_defs.end(),
                             [&](const HarnessDef* a, const HarnessDef* b) {
                                 return harness_rank(*a) < harness_rank(*b);
                             });
            std::stable_sort(vis_custom_h.begin(), vis_custom_h.end(),
                             [](const BackendCfg* a, const BackendCfg* b) {
                                 return (a->available ? 0 : 1) < (b->available ? 0 : 1);
                             });

            draw_section_header(r, y, column,
                                tr(state, "Coding agents (CLI / ACP harnesses)",
                                   "コーディングエージェント（CLI / ACP ハーネス）"),
                                tr(state, "Install the CLI, sign in via Terminal, then pick it in the composer",
                                   "CLI をインストールしてターミナルでサインインすると、コンポーザーから選択できます"));

            Card c = card_begin(r, column, y,
                                static_cast<int>(vis_defs.size() + vis_custom_h.size()));
            for (const HarnessDef* hp : vis_defs) {
                const HarnessDef& h = *hp;
                const BackendCfg* b = nullptr;
                for (const auto& bc : state.cfg.backends)
                    if (bc.name == h.name) b = &bc;
                const bool installed = b && b->available;

                bool signed_in = false;
                bool checking = false;
                if (installed) {
                    const AuthStatus& as = cached_harness_status(h.name, state.cfg, state, checking);
                    signed_in = as.signed_in;
                }

                Rect row = card_row(c);
                const float cy = row.y + row.h * 0.5f;
                const float right = row.right() - kCardPadX;
                draw_provider_badge_slot(r, row, h.name);

                float bx = right;
                if (signed_in) {
                    Rect badge = draw_badge(r, right, cy, tr(state, "signed in", "サインイン済"),
                                            th.success);
                    bx = badge.x;
                    if (row.contains(g_mouse)) {
                        const std::string name = h.name, login = h.login;
                        Rect btn = draw_button(r, badge.x - 8.f, cy, tr(state, "Re-auth", "再認証"),
                                               BtnKind::Ghost,
                                               [name, login](AppState&) { run_in_terminal(name, login); });
                        bx = btn.x;
                    }
                } else if (installed && checking) {
                    Rect badge = draw_badge(r, right, cy, tr(state, "checking...", "確認中..."),
                                            th.text_tertiary);
                    bx = badge.x;
                } else if (installed) {
                    Rect badge = draw_badge(r, right, cy, tr(state, "installed", "導入済"),
                                            th.text_secondary);
                    const std::string name = h.name, login = h.login;
                    Rect btn = draw_button(r, badge.x - 8.f, cy, tr(state, "Sign in", "サインイン"),
                                           BtnKind::Primary,
                                           [name, login](AppState&) { run_in_terminal(name, login); });
                    bx = btn.x;
                } else {
                    Rect badge = draw_badge(r, right, cy, tr(state, "not installed", "未導入"),
                                            th.text_tertiary);
                    const std::string url = h.docs_url;
                    Rect btn = draw_button(r, badge.x - 8.f, cy, tr(state, "Install guide", "導入ガイド"),
                                           BtnKind::Secondary, [url](AppState& st) { st.open_link(url); });
                    bx = btn.x;
                }
                const float reserve = std::max(0.f, right - bx + 12.f);
                draw_row_text(r, row, h.label, std::string("$ ") + h.login, 26.f, reserve);
            }
            for (const BackendCfg* bp : vis_custom_h) {
                const BackendCfg& b = *bp;
                std::string cmd_str;
                for (size_t i = 0; i < b.command.size(); ++i) {
                    if (i > 0) cmd_str.push_back(' ');
                    cmd_str += b.command[i];
                }
                Rect row = card_row(c);
                const float cy = row.y + row.h * 0.5f;
                const float right = row.right() - kCardPadX;
                draw_provider_badge_slot(r, row, b.name);
                Rect badge = draw_badge(r, right, cy,
                                        b.available ? tr(state, "installed", "導入済")
                                                    : tr(state, "not found", "未検出"),
                                        b.available ? th.success : th.text_tertiary);
                const std::string bname = b.name;
                Rect del = draw_button(r, badge.x - 8.f, cy, tr(state, "Delete", "削除"), BtnKind::Secondary,
                                       [bname](AppState& st) {
                                           std::erase_if(st.cfg.backends,
                                                         [&](const BackendCfg& x) { return x.name == bname; });
                                           save_cfg(st);
                                           ++st.providers_revision;
                                           st.push_toast(tr(st, "Harness removed", "ハーネスを削除しました"),
                                                         bname);
                                       });
                const float reserve = std::max(0.f, right - del.x + 12.f);
                draw_row_text(r, row, b.name,
                              std::string(proto_short_label(b.protocol)) + " · $ " + cmd_str,
                              26.f, reserve);
            }
            y = c.bottom() + kSectionGap;
        }
    }

    // Helper to draw a single API provider row (shared by custom & built-in cards).
    auto draw_api_row = [&](Card& c, const std::string& name, const std::string& label,
                            const std::string& env_str, const std::string& default_url,
                            const std::string& docs_url, bool is_local, bool is_custom,
                            WireKind wire) {
        const std::string key_id = "key:" + name;
        const std::string url_id = "url:" + name;
        const bool editing_key = (g_edit_key == key_id);
        const bool editing_url = (g_edit_key == url_id);
        auto cfg_it = state.cfg.providers.find(name);
        const std::string cur_url =
            (cfg_it != state.cfg.providers.end() && !cfg_it->second.base_url.empty())
                ? cfg_it->second.base_url
                : default_url;
        const bool url_overridden = !is_custom && !cur_url.empty() && cur_url != default_url;

        Rect row = card_row(c);
        const float cy = row.y + row.h * 0.5f;
        const float right = row.right() - kCardPadX;
        draw_provider_badge_slot(r, row, name);

        if (editing_key) {
            const float field_right = right - 148.f;
            const float field_w = std::max(120.f, row.w - 196.f - 156.f);
            const float field_x = field_right - field_w;
            draw_row_text(r, row, label, "", 26.f, row.right() - field_x);
            draw_inline_field(r, row, key_id, "",
                              env_str.empty()
                                  ? tr(state, "Paste API key - Enter saves", "キーを貼り付け (Enter で保存)")
                                  : (tr(state, "Paste key (", "キーを貼り付け (") + env_str + ")"),
                              field_right, field_w, true);
            Rect cancel = draw_button(r, right, cy, tr(state, "Cancel", "キャンセル"),
                                      BtnKind::Secondary, [](AppState&) { cancel_edit(); });
            draw_button(r, cancel.x - 6.f, cy, tr(state, "Save", "保存"), BtnKind::Primary,
                        [](AppState& st) {
                            if (g_edit_buffer.empty()) {
                                st.push_toast(tr(st, "API key required", "API キーが必要です"),
                                              tr(st, "Paste a key, or press Esc to cancel",
                                                 "キーを貼り付けるか Esc でキャンセルしてください"),
                                              true);
                                return;
                            }
                            save_key(st);
                        });
            return;
        }

        if (editing_url) {
            const float field_right = right - 148.f;
            const float field_w = std::max(140.f, row.w - 196.f - 156.f);
            const float field_x = field_right - field_w;
            draw_row_text(r, row, label, "", 26.f, row.right() - field_x);
            draw_inline_field(r, row, url_id, cur_url,
                              is_custom ? "https://.../v1" : default_url,
                              field_right, field_w, true);
            Rect cancel = draw_button(r, right, cy, tr(state, "Cancel", "キャンセル"),
                                      BtnKind::Secondary, [](AppState&) { cancel_edit(); });
            draw_button(r, cancel.x - 6.f, cy, tr(state, "Save", "保存"), BtnKind::Primary,
                        [name](AppState& st) { save_url(st, name, g_edit_buffer); });
            return;
        }

        ProviderTestResult test_res;
        bool has_test = false;
        {
            std::lock_guard<std::mutex> lk(g_test_sync->mu);
            if (auto it = g_test_sync->results.find(name); it != g_test_sync->results.end()) {
                test_res = it->second;
                has_test = true;
            }
        }

        const AuthStatus& as = cached_status(name, state.cfg);
        std::string sub;
        if (is_custom) {
            sub = std::string(wire_short_label(wire)) + " · " + cur_url;
        } else if (is_local) {
            sub = tr(state, "Local · ", "ローカル · ") + cur_url;
        } else if (url_overridden) {
            sub = "URL: " + cur_url;
        } else {
            sub = std::string("Env: ") + env_str;
        }

        std::string badge_text;
        Color badge_col = th.text_tertiary;
        if (has_test) {
            badge_text = test_res.text;
            badge_col = test_res.testing ? th.text_secondary
                                         : (test_res.ok ? th.success : th.destructive);
        } else if (is_local) {
            badge_text = tr(state, "local", "ローカル");
            badge_col = th.text_secondary;
        } else if (as.signed_in) {
            badge_text = tr(state, "connected · ", "接続済 · ") + as.label;
            badge_col = th.success;
        } else {
            badge_text = tr(state, "not configured", "未設定");
            badge_col = th.text_tertiary;
        }

        Rect badge = draw_badge(r, right, cy, badge_text, badge_col);
        float bx = badge.x - 8.f;
        float leftmost_x = badge.x;

        if (!is_local) {
            Rect set_btn = draw_button(r, bx, cy,
                                       as.signed_in ? tr(state, "Key", "キー")
                                                    : tr(state, "Add key", "キー追加"),
                                       as.signed_in ? BtnKind::Secondary : BtnKind::Primary,
                                       [key_id](AppState&) {
                                           g_edit_key = key_id;
                                           g_edit_buffer.clear();
                                           g_edit_marked.clear();
                                           g_edit_fresh = true;
                                           close_dropdown();
                                       });
            leftmost_x = set_btn.x;
            bx = set_btn.x - 6.f;
        }

        Rect url_btn = draw_button(r, bx, cy, "URL", BtnKind::Ghost,
                                   [url_id, cur_url](AppState&) {
                                       g_edit_key = url_id;
                                       g_edit_buffer = cur_url;
                                       g_edit_marked.clear();
                                       g_edit_fresh = true;
                                       close_dropdown();
                                   });
        leftmost_x = url_btn.x;
        bx = url_btn.x - 6.f;

        if (is_local || as.signed_in) {
            Rect test_btn = draw_button(r, bx, cy, tr(state, "Test", "テスト"), BtnKind::Secondary,
                                        [name](AppState& st) { start_provider_test(st, name); });
            leftmost_x = test_btn.x;
            bx = test_btn.x - 6.f;
        }

        if (!docs_url.empty() && !as.signed_in) {
            Rect docs_btn = draw_button(r, bx, cy,
                                        is_local ? tr(state, "Docs", "公式")
                                                 : tr(state, "Get key", "取得"),
                                        BtnKind::Secondary,
                                        [docs_url](AppState& st) { st.open_link(docs_url); });
            leftmost_x = docs_btn.x;
            bx = docs_btn.x - 6.f;
        }

        if (is_custom) {
            Rect rm_btn = draw_button(r, bx, cy, tr(state, "Remove", "削除"), BtnKind::Ghost,
                                      [name](AppState& st) {
                                          (void)AuthStore::clear_secret(name);
                                          st.cfg.providers.erase(name);
                                          save_cfg(st);
                                          g_auth.erase(name);
                                          {
                                              std::lock_guard<std::mutex> lk(g_test_sync->mu);
                                              g_test_sync->results.erase(name);
                                          }
                                          ++st.providers_revision;
                                          st.push_toast(tr(st, "Provider removed", "プロバイダを削除しました"),
                                                        name);
                                      });
            leftmost_x = rm_btn.x;
        } else if (as.signed_in && (as.source == "keychain" || as.source == "auth.json")) {
            Rect rm_btn = draw_button(r, bx, cy, tr(state, "Remove", "削除"), BtnKind::Ghost,
                                      [name](AppState& st) {
                                          auto res = AuthStore::clear_secret(name);
                                          if (!res.ok) {
                                              st.push_toast(tr(st, "Remove failed", "削除に失敗しました"),
                                                            res.err, true);
                                          }
                                          g_auth.erase(name);
                                          {
                                              std::lock_guard<std::mutex> lk(g_test_sync->mu);
                                              g_test_sync->results.erase(name);
                                          }
                                          ++st.providers_revision;
                                      });
            leftmost_x = rm_btn.x;
        }
        const float reserve = std::max(0.f, right - leftmost_x + 12.f);
        draw_row_text(r, row, label, sub, 26.f, reserve);
    };

    // --- Custom API providers ---
    const bool show_custom_p =
        g_prov_filter == ProviderFilter::All || g_prov_filter == ProviderFilter::Connected ||
        g_prov_filter == ProviderFilter::Custom;
    if (show_custom_p && !custom_providers.empty()) {
        std::vector<const ProviderCfg*> vis_cp;
        for (const ProviderCfg* cp : custom_providers) {
            const bool is_local = cp->base_url.find("://localhost") != std::string::npos ||
                                  cp->base_url.find("://127.0.0.1") != std::string::npos ||
                                  cp->base_url.find("://[::1]") != std::string::npos;
            const bool conn = is_local || cached_status(cp->name, state.cfg).signed_in;
            if (g_prov_filter == ProviderFilter::Connected && !conn) continue;
            if (!match_search(q_lo, {cp->name, cp->base_url, cp->api_key_env})) continue;
            vis_cp.push_back(cp);
        }
        if (!vis_cp.empty()) {
            draw_section_header(r, y, column,
                                tr(state, "Custom API providers", "カスタム API プロバイダ"));
            Card c = card_begin(r, column, y, static_cast<int>(vis_cp.size()));
            for (const ProviderCfg* cp : vis_cp) {
                const bool is_local = cp->api_key_env.empty() &&
                                      (cp->base_url.find("://localhost") != std::string::npos ||
                                       cp->base_url.find("://127.0.0.1") != std::string::npos ||
                                       cp->base_url.find("://[::1]") != std::string::npos);
                draw_api_row(c, cp->name, cp->name, cp->api_key_env, cp->base_url, "",
                             is_local, true, cp->wire);
            }
            y = c.bottom() + kSectionGap;
        }
    }

    // --- Built-in API providers grouped by category ---
    auto render_category_section = [&](ProviderCategory cat, const char* title_en,
                                       const char* title_ja) {
        const bool cat_ok =
            g_prov_filter == ProviderFilter::All || g_prov_filter == ProviderFilter::Connected ||
            (g_prov_filter == ProviderFilter::Cloud && cat == ProviderCategory::Cloud) ||
            (g_prov_filter == ProviderFilter::Asia && cat == ProviderCategory::AsiaFrontier) ||
            (g_prov_filter == ProviderFilter::Gateways && cat == ProviderCategory::Gateway) ||
            (g_prov_filter == ProviderFilter::Local && cat == ProviderCategory::Local);
        if (!cat_ok) return;

        std::vector<const ApiProviderDef*> vis;
        for (const ApiProviderDef& p : p_defs) {
            if (p.category != cat) continue;
            const bool is_local = (*p.env == '\0');
            if (g_prov_filter == ProviderFilter::Connected &&
                (is_local || !cached_status(p.name, state.cfg).signed_in)) {
                continue;
            }
            std::string cfg_url;
            if (auto it = state.cfg.providers.find(p.name); it != state.cfg.providers.end()) {
                cfg_url = it->second.base_url;
            }
            if (!match_search(q_lo, {p.name, p.label, p.env, p.alt_env, p.base_url, cfg_url})) {
                continue;
            }
            vis.push_back(&p);
        }
        if (vis.empty()) return;

        if (cat != ProviderCategory::Local) {
            std::stable_sort(vis.begin(), vis.end(),
                             [&](const ApiProviderDef* a, const ApiProviderDef* b) {
                                 const int ra = cached_status(a->name, state.cfg).signed_in ? 0 : 1;
                                 const int rb = cached_status(b->name, state.cfg).signed_in ? 0 : 1;
                                 return ra < rb;
                             });
        }

        draw_section_header(r, y, column, tr(state, title_en, title_ja));
        Card c = card_begin(r, column, y, static_cast<int>(vis.size()));
        for (const ApiProviderDef* pp : vis) {
            const ApiProviderDef& p = *pp;
            draw_api_row(c, p.name, p.label, p.env, p.base_url, p.key_url,
                         *p.env == '\0', false, p.wire);
        }
        y = c.bottom() + kSectionGap;
    };

    render_category_section(ProviderCategory::Cloud, "Cloud API providers", "クラウド API プロバイダ");
    render_category_section(ProviderCategory::AsiaFrontier,
                            "Asia frontier & DSH providers", "アジアフロンティア・DSH プロバイダ");
    render_category_section(ProviderCategory::Gateway,
                            "Gateways & fast inference", "ゲートウェイ・高速推論");
    render_category_section(ProviderCategory::Local,
                            "Local runtimes (no key needed)", "ローカル実行（キー不要）");

    // --- Import CLI logins ---
    {
        Card c = card_begin(r, column, y, 1);
        Rect row = card_row(c, [](AppState& st) {
            auto result = AuthStore::import_cli_logins();
            g_auth.clear();
            reset_harness_probes();
            ++st.providers_revision;
            if (result.ok) st.push_toast(tr(st, "CLI logins imported", "CLI ログインをインポートしました"));
            else st.push_toast(tr(st, "Import failed", "インポートに失敗しました"), result.err, true);
        });
        draw_row_text(r, row, tr(state, "Import CLI logins", "CLI ログインをインポート"),
                      tr(state, "Read Claude Code / Codex credentials into GreenCode",
                         "Claude Code / Codex の認証情報を読み込みます"),
                      0.f, 140.f);
        draw_button(r, row.right() - kCardPadX, row.y + row.h * 0.5f,
                    tr(state, "Import", "インポート"), BtnKind::Secondary, [](AppState& st) {
                        auto result = AuthStore::import_cli_logins();
                        g_auth.clear();
                        reset_harness_probes();
                        ++st.providers_revision;
                        if (result.ok)
                            st.push_toast(tr(st, "CLI logins imported", "CLI ログインをインポートしました"));
                        else
                            st.push_toast(tr(st, "Import failed", "インポートに失敗しました"),
                                          result.err, true);
                    });
        y = c.bottom();
    }
}

// ---------------------------------------------------------------------------
// Models tab
// ---------------------------------------------------------------------------

bool is_model_connected(const Config& cfg, std::string_view spec) {
    const std::string brand = settings_model_brand(spec);
    for (const auto& b : cfg.backends) {
        if (b.name == brand && b.available && b.enabled) return true;
    }
    if (const ApiProviderDef* p = find_api_provider(brand)) {
        if (*p->env == '\0') return true;
        if (cached_status(p->name, cfg).signed_in) return true;
    }
    if (auto it = cfg.providers.find(brand); it != cfg.providers.end()) {
        if (it->second.base_url.find("://localhost") != std::string::npos ||
            it->second.base_url.find("://127.0.0.1") != std::string::npos ||
            it->second.base_url.find("://[::1]") != std::string::npos ||
            cached_status(brand, cfg).signed_in) {
            return true;
        }
    }
    return false;
}

bool is_favorite_model(const Config& cfg, std::string_view spec) {
    return std::find(cfg.favorite_models.begin(), cfg.favorite_models.end(), spec) !=
           cfg.favorite_models.end();
}

void toggle_favorite_model(AppState& st, const std::string& spec) {
    auto it = std::find(st.cfg.favorite_models.begin(), st.cfg.favorite_models.end(), spec);
    if (it != st.cfg.favorite_models.end()) st.cfg.favorite_models.erase(it);
    else st.cfg.favorite_models.push_back(spec);
    save_cfg(st);
}

void render_models(IRenderer& r, Rect column, AppState& state, float& y) {
    auto& th = r.theme();
    auto& cfg = state.cfg;

    draw_section_header(r, y, column,
                        tr(state, "Active defaults", "既定の設定"),
                        tr(state, "Model and thinking depth used for new threads",
                           "新しいスレッドで使うモデルと思考の深さ"));
    {
        Card c = card_begin_rows(r, column, y, {54.f, effort_row_height(r, column, state)});
        const std::string def_spec = cfg.thread_model();
        const std::string def_label = def_spec.empty()
                                          ? std::string(tr(state, "Select model", "モデルを選択"))
                                          : settings_humanize_model(def_spec);
        draw_model_dropdown_row(c, r, "model", tr(state, "Default model", "メインモデル"),
                                tr(state, "Used for new threads", "新しいスレッドで使用"),
                                def_spec, def_label);
        draw_effort_row(r, c, state, tr(state, "Reasoning effort", "思考の深さ"));
        y = c.bottom();
    }
    y += kSectionGap;

    const std::vector<std::string> all_models = cfg.models_for_harness("all");
    int count_fav = 0;
    int count_conn = 0;
    for (const std::string& m : all_models) {
        if (is_favorite_model(cfg, m)) ++count_fav;
        if (is_model_connected(cfg, m)) ++count_conn;
    }

    draw_section_header(r, y, column,
                        tr(state, "Model catalog", "モデル一覧"),
                        tr(state, "Click a model to set it as default, or pin favorites with the star",
                           "行をクリックして既定モデルに設定、星でお気に入り登録"));

    // Search bar
    const float sh = 34.f;
    draw_search_input(r, {column.x, y, column.w, sh}, "model_search", g_model_search,
                      tr(state, "Search models, providers, or IDs...",
                         "モデル名・プロバイダ・ID で検索..."),
                      tr(state, "Clear", "クリア"), [](AppState&) {
                          g_model_search.clear();
                          if (g_edit_key == "model_search") {
                              g_edit_buffer.clear();
                              g_edit_marked.clear();
                          }
                      });
    y += sh + 10.f;

    // Filter pills
    {
        struct MFilterDef {
            ModelFilter f;
            std::string label;
        };
        std::vector<MFilterDef> filters = {
            {ModelFilter::All, tr(state, "All", "すべて") + std::string(" (") +
                                   std::to_string(all_models.size()) + ")"},
            {ModelFilter::Favorites, tr(state, "Favorites", "お気に入り") + std::string(" (") +
                                         std::to_string(count_fav) + ")"},
            {ModelFilter::Connected, tr(state, "Connected", "接続済") + std::string(" (") +
                                         std::to_string(count_conn) + ")"},
        };
        float px = column.x;
        const float ph = 25.f;
        for (const auto& fd : filters) {
            const float pw =
                r.measure_text(fd.label, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 18.f;
            const ModelFilter mf = fd.f;
            draw_pill_btn(r, {px, y, pw, ph}, fd.label, g_model_filter == mf,
                          [mf](AppState&) { g_model_filter = mf; });
            px += pw + 6.f;
        }
        y += ph + 12.f;
    }

    const std::string q_lo = settings_ascii_lower(g_model_search);
    std::vector<std::string> visible;
    for (const std::string& m : all_models) {
        if (g_model_filter == ModelFilter::Favorites && !is_favorite_model(cfg, m)) continue;
        if (g_model_filter == ModelFilter::Connected && !is_model_connected(cfg, m)) continue;
        if (!q_lo.empty() &&
            !match_search(q_lo, {m, settings_humanize_model(m), settings_model_source_label(m)})) {
            continue;
        }
        visible.push_back(m);
    }

    if (visible.empty()) {
        Card c = card_begin(r, column, y, 1, 64.f);
        Rect row = card_row(c);
        const char* msg =
            all_models.empty()
                ? tr(state, "No models configured — add a provider or API key first.",
                     "利用可能なモデルがありません。先にプロバイダまたは API キーを追加してください。")
                : (g_model_filter == ModelFilter::Favorites && q_lo.empty()
                       ? tr(state, "No favorite models yet — click a star to pin one.",
                            "お気に入りモデルはまだありません。星をクリックして追加してください。")
                       : tr(state, "No models match this filter.",
                            "条件に一致するモデルがありません。"));
        text_centered(r, msg, row.inset(kCardPadX, 0.f), metrics::TEXT_UI_SM,
                      th.text_tertiary, FontStyle::Ui);
        y = c.bottom();
        return;
    }

    Card c = card_begin(r, column, y, static_cast<int>(visible.size()), 44.f);
    for (const std::string& m : visible) {
        Rect row = card_row(c, [m](AppState& st) { choose_model(st, "model", m); });
        const bool active = (m == cfg.thread_model());
        const bool fav = is_favorite_model(cfg, m);
        const float cy = row.y + row.h * 0.5f;
        const float right = row.right() - kCardPadX;

        // Favorite star toggle (recorded after row hit so it captures clicks).
        Rect star_hit = {right - 28.f, cy - 14.f, 28.f, 28.f};
        const bool star_hover = star_hit.contains(g_mouse);
        if (star_hover) r.push_quad(star_hit, th.list_hover, metrics::RADIUS_SM);
        r.draw_icon(fav ? IconId::StarFilled : IconId::Star,
                    {star_hit.x + 7.f, star_hit.y + 7.f, 14.f, 14.f},
                    fav ? th.warning : (star_hover ? th.foreground : th.text_tertiary));
        add_hit(star_hit, [m](AppState& st) { toggle_favorite_model(st, m); });

        float left_of_controls = star_hit.x - 8.f;
        if (active) {
            Rect badge = draw_badge(r, left_of_controls, cy,
                                    tr(state, "Default", "既定"), th.accent);
            left_of_controls = badge.x - 8.f;
        }

        const std::string brand = settings_model_brand(m);
        r.draw_provider_badge(brand, {row.x + kCardPadX, cy - 8.f, 16.f, 16.f},
                              settings_brand_color(brand, th));
        const float tx = row.x + kCardPadX + 26.f;
        const float tw = std::max(0.f, left_of_controls - tx);
        r.push_clipped_text(settings_humanize_model(m), {tx, row.y + 5.f, tw, 18.f},
                            metrics::TEXT_UI_SM, active ? th.foreground : th.text_secondary,
                            active ? FontStyle::UiSemiBold : FontStyle::UiMedium, true);
        r.push_clipped_text(m, {tx, row.y + 23.f, tw, 16.f}, metrics::TEXT_UI_2XS,
                            th.text_tertiary, FontStyle::Mono, true);
    }
    y = c.bottom();
}

// ---------------------------------------------------------------------------
// Permissions tab
// ---------------------------------------------------------------------------

void render_permissions(IRenderer& r, Rect column, AppState& state, float& y) {
    auto& th = r.theme();
    auto& cfg = state.cfg;

    draw_section_header(r, y, column,
                        tr(state, "Permission mode", "権限モード"),
                        tr(state, "Choose how much autonomy agents get before editing or running commands",
                           "編集やコマンド実行前にどれだけ確認を求めるかを設定"));
    {
        struct ModeDef {
            PermissionMode mode;
            const char* label_en;
            const char* label_ja;
            const char* detail_en;
            const char* detail_ja;
        };
        static const ModeDef kModes[] = {
            {PermissionMode::Ask, "Ask", "確認",
             "Prompt before edits and commands", "編集やコマンド実行前に確認します"},
            {PermissionMode::AutoApprove, "Approve for me", "自動で判断して承認",
             "Allow routine edits and safe commands; prompt on destructive actions",
             "通常の編集と安全なコマンドは自動承認し、危険な操作のみ確認します"},
            {PermissionMode::Full, "Full", "フル",
             "Auto-approve all tool calls", "すべてのツール呼び出しを自動承認します"},
            {PermissionMode::Plan, "Plan", "プラン",
             "Read-only with plan approval", "読み取り専用で計画を確認します"},
            {PermissionMode::ReadOnly, "Read Only", "読み取り専用",
             "Block all write operations", "すべての書き込み操作をブロックします"},
        };
        auto mode_color = [&](PermissionMode m) -> Color {
            switch (m) {
                case PermissionMode::Full: return th.full_access;
                case PermissionMode::AutoApprove: return th.accent;
                case PermissionMode::Plan: return th.purple;
                case PermissionMode::Ask:
                case PermissionMode::ReadOnly: return th.accent;
            }
            return th.accent;
        };
        Card c = card_begin(r, column, y, 5);
        for (int mi = 0; mi < 5; ++mi) {
            const auto& mc = kModes[mi];
            const PermissionMode mode = mc.mode;
            const Color mc_col = mode_color(mode);
            Rect row = card_row(c, [mode](AppState& st) {
                st.set_active_mode(mode);
                save_cfg(st);
            });
            const bool selected = (cfg.mode == mode);
            if (selected) {
                const bool dark = th.variant == ThemeVariant::Dark;
                const bool first = (mi == 0);
                const bool last = (mi == 4);
                const Radii radii = first
                                        ? Radii{metrics::RADIUS_LG - 1.f, metrics::RADIUS_LG - 1.f, 0.f, 0.f}
                                    : last
                                        ? Radii{0.f, 0.f, metrics::RADIUS_LG - 1.f, metrics::RADIUS_LG - 1.f}
                                        : Radii::all(0.f);
                r.push_quad_radii(row.inset(1.f), mc_col.with_alpha(dark ? 0.12f : 0.10f), radii);
            }
            draw_radio(r, {row.x + kCardPadX + 8.f, row.y + row.h * 0.5f}, selected, mc_col);
            const float title_dot_x = row.x + kCardPadX + 28.f;
            r.push_quad({title_dot_x, row.y + 14.f, 6.f, 6.f}, mc_col, 3.f);
            draw_row_text(r, row, tr(state, mc.label_en, mc.label_ja),
                          tr(state, mc.detail_en, mc.detail_ja), 40.f, 0.f);
        }
        y = c.bottom();
    }
    y += kSectionGap;

    draw_section_header(r, y, column,
                        tr(state, "Sandbox", "サンドボックス"),
                        tr(state, "Restrict command execution boundaries",
                           "コマンド実行の範囲を制限"));
    {
        Card c = card_begin(r, column, y, 1);
        Rect row = card_row(c, [](AppState& st) {
            st.cfg.sandbox = !st.cfg.sandbox;
            save_cfg(st);
        });
        draw_row_text(r, row, tr(state, "Shell sandbox", "シェルサンドボックス"),
                      tr(state, "API models: restrict bash to the workspace (Codex always sandboxes)",
                         "API モデル: bash 実行をワークスペース内に制限（Codex は常に有効）"),
                      0.f, 64.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.sandbox);
        y = c.bottom();
    }
    y += kSectionGap;

    draw_section_header(r, y, column,
                        tr(state, "Computer use", "Computer Use"),
                        tr(state, "macOS permissions required for screen inspection and input",
                           "画面キャプチャや操作に必要な macOS 権限"));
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
        draw_row_text(r, row, tr(state, "Let agents use the computer", "エージェントに画面操作を許可"),
                      tr(state, "Screenshots, clicks and typing on an explicitly selected display (new threads)",
                         "指定したディスプレイで撮影・クリック・入力を許可（新規スレッド）"),
                      0.f, 64.f);
        draw_toggle(r, row.right() - kCardPadX, row.y + row.h * 0.5f, cfg.computer_use);

        struct PermRow {
            const char* title_en;
            const char* title_ja;
            const char* desc_en;
            const char* desc_ja;
            const char* kind;
            bool granted;
        };
        const PermRow rows[] = {
            {"Accessibility", "アクセシビリティ",
             "Needed to click, type and move windows", "クリック・入力・ウィンドウ移動に必要",
             "accessibility", perms.accessibility},
            {"Screen Recording", "画面収録",
             "Needed to take screenshots", "スクリーンショット撮影に必要",
             "screen_recording", perms.screen_recording},
        };
        for (const auto& pr : rows) {
            const std::string kind = pr.kind;
            row = card_row(c, [kind](AppState&) {
                computer::open_privacy_settings(kind);
                checked_ms = 0;  // re-check after the user returns
            });
            Rect badge = draw_badge(r, row.right() - kCardPadX, row.y + row.h * 0.5f,
                                    pr.granted ? tr(state, "granted", "許可済")
                                               : tr(state, "not granted", "未許可"),
                                    pr.granted ? th.success : th.warning);
            const float reserve = std::max(0.f, (row.right() - kCardPadX) - badge.x + 12.f);
            draw_row_text(r, row, tr(state, pr.title_en, pr.title_ja),
                          pr.granted ? tr(state, pr.desc_en, pr.desc_ja)
                                     : tr(state, "Click to open System Settings",
                                          "クリックしてシステム設定を開く"),
                          0.f, reserve);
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
    if (!system) {
        st.cfg.color_theme = std::string(Theme::counterpart_preset(st.cfg.color_theme, v));
    }
    save_cfg(st);
    if (st.window) st.window->request_redraw();
}

void draw_preset_card(IRenderer& r, Rect card, const ThemePresetInfo& preset, bool selected,
                      AppState& state) {
    auto& th = r.theme();
    const bool hover = !selected && card.contains(g_mouse);
    const Theme pv = Theme::resolve(preset.id, preset.variant, "theme", GlassStyle::Frosted);
    const bool dark_pv = preset.variant == ThemeVariant::Dark;
    const Color border = selected ? th.accent : (hover ? th.border_heavy : th.border);
    const Color card_fill = glass_card_bg(th);
    r.push_quad(card, hover ? Color::mix(card_fill, th.foreground, 0.025f) : card_fill,
                metrics::RADIUS_LG, selected ? 1.5f : 1.f, border);

    // Clean flat editorial miniature macOS window preview.
    Rect prev = {card.x + 7.f, card.y + 7.f, card.w - 14.f, 52.f};
    r.push_quad(prev, Color::hex(preset.preview_bg), metrics::RADIUS_SM, 0.5f,
                dark_pv ? Color::hex(0xffffff, 0.10f) : Color::hex(0x000000, 0.09f));

    // Tiny quiet titlebar strip with 3 muted window dots.
    const float bar_h = 10.f;
    r.push_quad({prev.x, prev.y + bar_h, prev.w, 0.5f},
                dark_pv ? Color::hex(0xffffff, 0.07f) : Color::hex(0x000000, 0.06f));
    const Color dot_col = dark_pv ? Color::hex(0xffffff, 0.18f) : Color::hex(0x000000, 0.16f);
    for (int d = 0; d < 3; ++d) {
        r.push_quad({prev.x + 5.f + static_cast<float>(d) * 5.5f, prev.y + 3.5f, 3.f, 3.f},
                    dot_col, 1.5f);
    }

    Rect inner{prev.x + 4.f, prev.y + bar_h + 4.f, prev.w - 8.f, prev.h - bar_h - 8.f};
    const float sw = std::max(16.f, inner.w * 0.25f);
    r.push_quad({inner.x, inner.y, sw, inner.h},
                Color::hex(preset.preview_sidebar), 3.f);
    const float cx = inner.x + sw + 5.f;
    const float cw = std::max(8.f, inner.right() - cx);
    r.push_quad({cx, inner.y + 3.f, cw * 0.72f, 4.f},
                pv.foreground.with_alpha(dark_pv ? 0.24f : 0.16f), 2.f);
    r.push_quad({cx, inner.y + 11.f, cw * 0.92f, 3.5f},
                pv.foreground.with_alpha(dark_pv ? 0.12f : 0.09f), 1.75f);
    r.push_quad({cx, inner.y + 18.f, cw * 0.76f, 3.5f},
                pv.foreground.with_alpha(dark_pv ? 0.12f : 0.09f), 1.75f);
    r.push_quad({cx, inner.bottom() - 6.f, 18.f, 5.f},
                Color::hex(preset.preview_accent), 2.5f);

    Rect label_row = {card.x + 9.f, prev.bottom() + 6.f, card.w - 18.f, 22.f};
    draw_radio(r, {label_row.x + 8.f, label_row.y + label_row.h * 0.5f}, selected);
    const char* name = is_ja(state) ? preset.name_ja : preset.name_en;
    r.push_clipped_text(name, {label_row.x + 22.f, label_row.y, label_row.w - 22.f, label_row.h},
                        metrics::TEXT_UI_XS,
                        selected ? th.foreground : th.text_secondary,
                        selected ? FontStyle::UiSemiBold : FontStyle::UiMedium, true);

    const std::string preset_id = preset.id;
    const ThemeVariant variant = preset.variant;
    add_hit(card, [preset_id, variant](AppState& st) {
        st.cfg.color_theme = preset_id;
        st.theme_variant = variant;
        st.cfg.theme = variant == ThemeVariant::Dark ? "dark" : "light";
        save_cfg(st);
        if (st.window) st.window->request_redraw();
    });
}

void render_appearance(IRenderer& r, Rect column, AppState& state, float& y) {
    auto& th = r.theme();
    const bool dark = th.variant == ThemeVariant::Dark;

    // 1. Mode (Dark / Light / System) — kept at the top with exact "Light" label
    //    so quick switching and existing Appearance tests work without scrolling.
    draw_section_header(r, y, column, tr(state, "Theme", "モード"));

    struct ThemeOpt {
        ThemeVariant variant;
        const char* label;
        bool system;
    };
    std::vector<ThemeOpt> opts = {
        {ThemeVariant::Dark, tr(state, "Dark", "ダーク"), false},
        {ThemeVariant::Light, tr(state, "Light", "ライト"), false},
    };
    if (state.window) opts.push_back({ThemeVariant::Dark, tr(state, "System", "システム"), true});

    const float gap = 12.f;
    const float card_w = (column.w - gap * static_cast<float>(opts.size() - 1)) /
                         static_cast<float>(opts.size());
    const float card_h = 84.f;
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
        const Theme pv = Theme::resolve(
            state.cfg.color_theme, pv_variant, state.cfg.accent_color, parse_glass_style(state.cfg.glass_style));

        r.push_quad(card, glass_card_bg(th), metrics::RADIUS_LG, selected ? 1.5f : 1.f,
                    selected ? th.accent : th.border);

        Rect prev = {card.x + 8.f, card.y + 8.f, card.w - 16.f, 40.f};
        r.push_quad(prev, pv.content_bg, metrics::RADIUS_SM, 0.5f,
                    pv_variant == ThemeVariant::Dark ? Color::hex(0xffffff, 0.08f)
                                                     : Color::hex(0x000000, 0.08f));
        Rect inner = prev.inset(5.f);
        const float sidebar_w = inner.w * 0.25f;
        r.push_quad({inner.x, inner.y, sidebar_w, inner.h}, pv.sidebar_bg, 3.f);
        const float content_x = inner.x + sidebar_w + 5.f;
        const float content_w = inner.right() - content_x;
        r.push_quad({content_x, inner.y + 2.f, content_w * 0.72f, 5.f},
                    pv.foreground.with_alpha(0.22f), 2.5f);
        r.push_quad({content_x, inner.y + 11.f, content_w * 0.9f, 4.f},
                    pv.border_heavy, 2.f);
        r.push_quad({content_x, inner.bottom() - 6.f, content_w * 0.48f, 5.f},
                    pv.accent, 2.5f);

        Rect label_row = {card.x + 12.f, prev.bottom() + 6.f, card.w - 24.f, 22.f};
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
            if (is_system && st.window) {
                select_theme(st,
                             st.window->system_is_dark() ? ThemeVariant::Dark : ThemeVariant::Light,
                             true);
            } else {
                select_theme(st, v, is_system);
            }
        });
    }
    y += card_h + kSectionGap;

    // 2. Color theme gallery
    draw_section_header(r, y, column, tr(state, "Color themes", "カラーテーマ"));
    const auto& presets = Theme::presets();
    const std::string_view active_preset = Theme::active_preset(state.cfg.color_theme, state.theme_variant);

    // Dark palettes
    r.push_text(tr(state, "Dark palettes", "ダークパレット"), {column.x + 2.f, y},
                metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::UiMedium);
    y += 20.f;
    {
        std::vector<const ThemePresetInfo*> dark_presets;
        for (const auto& p : presets) {
            if (p.variant == ThemeVariant::Dark) dark_presets.push_back(&p);
        }
        const int cols = (column.w < 540.f) ? 2 : 3;
        const float pgap = 10.f;
        const float pw = (column.w - pgap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
        const float ph = 92.f;
        for (size_t i = 0; i < dark_presets.size(); ++i) {
            const int col = static_cast<int>(i) % cols;
            const int row = static_cast<int>(i) / cols;
            Rect rc{column.x + static_cast<float>(col) * (pw + pgap),
                    y + static_cast<float>(row) * (ph + pgap), pw, ph};
            draw_preset_card(r, rc, *dark_presets[i], active_preset == dark_presets[i]->id, state);
        }
        const int rows = static_cast<int>((dark_presets.size() + cols - 1) / cols);
        y += static_cast<float>(rows) * ph + static_cast<float>(std::max(0, rows - 1)) * pgap + 14.f;
    }

    // Light palettes
    r.push_text(tr(state, "Light palettes", "ライトパレット"), {column.x + 2.f, y},
                metrics::TEXT_UI_XS, th.text_tertiary, FontStyle::UiMedium);
    y += 20.f;
    {
        std::vector<const ThemePresetInfo*> light_presets;
        for (const auto& p : presets) {
            if (p.variant == ThemeVariant::Light) light_presets.push_back(&p);
        }
        const int cols = (column.w < 540.f) ? 2 : 4;
        const float pgap = 10.f;
        const float pw = (column.w - pgap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
        const float ph = 92.f;
        for (size_t i = 0; i < light_presets.size(); ++i) {
            const int col = static_cast<int>(i) % cols;
            const int row = static_cast<int>(i) / cols;
            Rect rc{column.x + static_cast<float>(col) * (pw + pgap),
                    y + static_cast<float>(row) * (ph + pgap), pw, ph};
            draw_preset_card(r, rc, *light_presets[i], active_preset == light_presets[i]->id, state);
        }
        const int rows = static_cast<int>((light_presets.size() + cols - 1) / cols);
        y += static_cast<float>(rows) * ph + static_cast<float>(std::max(0, rows - 1)) * pgap + kSectionGap;
    }

    // 3. Accent Color Swatches (4x2 grid inside a glass card)
    draw_section_header(r, y, column, tr(state, "Accent color", "アクセントカラー"));
    {
        const auto& swatches = Theme::accent_swatches();
        const int cols = (column.w < 540.f) ? 2 : 4;
        const int rows = static_cast<int>((swatches.size() + cols - 1) / cols);
        const float pad = 12.f;
        const float sw_h = 34.f;
        const float sw_gap = 8.f;
        const float box_h = pad * 2.f + static_cast<float>(rows) * sw_h +
                            static_cast<float>(std::max(0, rows - 1)) * sw_gap;
        Rect box{column.x, y, column.w, box_h};
        r.push_quad(box, glass_card_bg(th), metrics::RADIUS_LG, 1.f, th.border);

        const ThemePresetInfo* cur_preset = Theme::find_preset(active_preset);
        const float sw_w = (column.w - pad * 2.f - sw_gap * static_cast<float>(cols - 1)) /
                           static_cast<float>(cols);
        for (size_t i = 0; i < swatches.size(); ++i) {
            const auto& sw = swatches[i];
            const int col = static_cast<int>(i) % cols;
            const int row = static_cast<int>(i) / cols;
            Rect pill{box.x + pad + static_cast<float>(col) * (sw_w + sw_gap),
                      box.y + pad + static_cast<float>(row) * (sw_h + sw_gap), sw_w, sw_h};
            const bool sel = (state.cfg.accent_color == sw.id) ||
                             (state.cfg.accent_color.empty() && std::string_view(sw.id) == "theme");
            const bool hover = !sel && pill.contains(g_mouse);
            const uint32_t dot_rgb =
                std::string_view(sw.id) == "theme" && cur_preset
                    ? cur_preset->preview_accent
                    : (dark ? sw.dark_rgb : sw.light_rgb);
            const Color dot = Color::hex(dot_rgb);
            if (sel) {
                r.push_quad(pill, Color::mix(dot, th.card_bg, dark ? 0.78f : 0.86f),
                            metrics::RADIUS_SM, 1.25f, dot.with_alpha(0.75f));
            } else {
                r.push_quad(pill, hover ? th.list_hover : th.foreground.with_alpha(dark ? 0.03f : 0.02f),
                            metrics::RADIUS_SM, 1.f, th.border_light);
            }
            const float dot_r = 5.5f;
            const float dot_cx = pill.x + 14.f;
            const float dot_cy = pill.y + pill.h * 0.5f;
            r.push_quad({dot_cx - dot_r, dot_cy - dot_r, dot_r * 2.f, dot_r * 2.f},
                        dot, dot_r, sel ? 1.5f : 0.f, Color::rgba(1.f, 1.f, 1.f, 0.45f));
            const char* label = is_ja(state) ? sw.name_ja : sw.name_en;
            r.push_clipped_text(label, {dot_cx + dot_r + 8.f, pill.y, pill.right() - (dot_cx + dot_r + 14.f), pill.h},
                                metrics::TEXT_UI_XS,
                                sel ? th.foreground : (hover ? th.text_secondary : th.text_tertiary),
                                sel ? FontStyle::UiSemiBold : FontStyle::UiMedium, true);
            const std::string sw_id = sw.id;
            add_hit(pill, [sw_id](AppState& st) {
                if (st.cfg.accent_color == sw_id) return;
                st.cfg.accent_color = sw_id;
                save_cfg(st);
                if (st.window) st.window->request_redraw();
            });
        }
        y = box.bottom() + kSectionGap;
    }

    // 4. Window glass intensity and aurora
    draw_section_header(r, y, column, tr(state, "Glass & atmosphere", "ガラス質感・雰囲気"));
    {
        struct GlassOpt {
            const char* id;
            const char* label_en;
            const char* label_ja;
        };
        static constexpr GlassOpt kGlassOpts[] = {
            {"solid", "Solid", "不透明"},
            {"frosted", "Frosted", "フロスト"},
            {"liquid", "Liquid Glass", "リキッド"},
        };
        const float sh = 26.f;
        const float sgap = 4.f;
        float sw[3] = {};
        float total = sgap * 2.f;
        for (int i = 0; i < 3; ++i) {
            const char* lbl = is_ja(state) ? kGlassOpts[i].label_ja : kGlassOpts[i].label_en;
            sw[i] = r.measure_text(lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 20.f;
            total += sw[i];
        }
        const bool glass_wrap = (column.w < 560.f) || (total + 200.f > column.w - 2.f * kCardPadX);
        Card c = card_begin_rows(r, column, y, {glass_wrap ? 76.f : 54.f, 54.f});
        Rect glass_row = card_row(c);
        if (glass_wrap) {
            draw_row_text(r, glass_row, tr(state, "Window glass", "ウィンドウの透明感"),
                          tr(state, "Adjust translucency and macOS blur",
                             "透明感と macOS ブラー強度を調整"));
        } else {
            draw_row_text(r, glass_row, tr(state, "Window glass", "ウィンドウの透明感"),
                          tr(state, "Adjust translucency and macOS blur",
                             "透明感と macOS ブラー強度を調整"),
                          0.f, total + 20.f);
        }
        float sx = glass_wrap ? (glass_row.x + kCardPadX)
                              : (glass_row.right() - kCardPadX - total);
        const float scy = glass_wrap ? (glass_row.y + 57.f) : (glass_row.y + glass_row.h * 0.5f);
        const std::string cur_glass = glass_style_id(parse_glass_style(state.cfg.glass_style));
        for (int i = 0; i < 3; ++i) {
            Rect seg{sx, scy - sh * 0.5f, sw[i], sh};
            sx += sw[i] + sgap;
            const bool sel = (cur_glass == kGlassOpts[i].id);
            const bool hover = !sel && seg.contains(g_mouse);
            if (sel) {
                r.push_quad(seg, Color::mix(th.accent, th.card_bg, dark ? 0.72f : 0.84f),
                            metrics::RADIUS_SM, 1.f, th.accent.with_alpha(0.75f));
            } else if (hover) {
                r.push_quad(seg, th.list_hover, metrics::RADIUS_SM);
            }
            const char* lbl = is_ja(state) ? kGlassOpts[i].label_ja : kGlassOpts[i].label_en;
            text_centered(r, lbl, seg, metrics::TEXT_UI_XS,
                          sel ? th.foreground : (hover ? th.text_secondary : th.text_tertiary),
                          FontStyle::UiMedium);
            const std::string gid = kGlassOpts[i].id;
            add_hit(seg, [gid](AppState& st) {
                if (st.cfg.glass_style == gid) return;
                st.cfg.glass_style = gid;
                save_cfg(st);
                if (st.window) st.window->request_redraw();
            });
        }

        Rect glow_row = card_row(c, [](AppState& st) {
            st.cfg.ambient_glow = !st.cfg.ambient_glow;
            save_cfg(st);
            if (st.window) st.window->request_redraw();
        });
        draw_row_text(r, glow_row, tr(state, "Ambient aurora glow", "アンビエントオーロラ光"),
                      tr(state, "Soft theme-coloured light behind the glass",
                         "ガラスの裏からテーマ色の淡い光を当てます"),
                      0.f, 64.f);
        draw_toggle(r, glow_row.right() - kCardPadX, glow_row.y + glow_row.h * 0.5f, state.cfg.ambient_glow);

        y = c.bottom() + kSectionGap;
    }

    draw_section_header(r, y, column, tr(state, "Language", "表示言語"));
    {
        Card c = card_begin(r, column, y, 1);
        Rect row = card_row(c);
        draw_row_text(r, row, tr(state, "Interface language", "UI の表示言語"),
                      tr(state, "Switch between English and Japanese immediately",
                         "英語と日本語をすぐに切り替えます"),
                      0.f, 200.f);
        const struct {
            const char* code;
            const char* label;
        } kLangs[] = {
            {"en", "English"},
            {"ja", "日本語"},
        };
        const float h = 26.f;
        const float gap = 4.f;
        float widths[2] = {};
        float total = gap;
        for (int i = 0; i < 2; ++i) {
            widths[i] = r.measure_text(kLangs[i].label, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 22.f;
            total += widths[i];
        }
        float x = row.right() - kCardPadX - total;
        const float cy = row.y + row.h * 0.5f;
        const std::string cur_lang = state.cfg.ui_language == "ja" ? "ja" : "en";
        for (int i = 0; i < 2; ++i) {
            Rect seg{x, cy - h * 0.5f, widths[i], h};
            x += widths[i] + gap;
            const bool sel = (cur_lang == kLangs[i].code);
            const bool hover = seg.contains(g_mouse);
            if (sel) {
                r.push_quad(seg, th.accent.with_alpha(dark ? 0.20f : 0.14f), metrics::RADIUS_SM, 1.f,
                            th.accent.with_alpha(0.65f));
            } else if (hover) {
                r.push_quad(seg, th.list_hover, metrics::RADIUS_SM);
            }
            text_centered(r, kLangs[i].label, seg, metrics::TEXT_UI_XS,
                          sel ? th.foreground : (hover ? th.text_secondary : th.text_tertiary),
                          FontStyle::UiMedium);
            const std::string code = kLangs[i].code;
            add_hit(seg, [code](AppState& st) {
                if (st.cfg.ui_language == code) return;
                st.cfg.ui_language = code;
                save_cfg(st);
                if (st.window) st.window->request_redraw();
            });
        }
        y = c.bottom();
    }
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

    const bool show_top_tabs = !state.sidebar_open;
    float top_bar_h = 0.f;
    if (show_top_tabs) {
        // When the sidebar is collapsed, show the horizontal tab switcher.
        Rect tab_bar = {bounds.x, bounds.y, bounds.w, kTabBarHeight};
        r.push_quad(tab_bar, th.chat_surface_bg.with_alpha(0.f));
        float tx = tab_bar.x + 16.f;
        for (SettingsTab tab : kTabs) {
            const char* label = settings_tab_label(tab, state);
            const Size ls = r.measure_text(label, metrics::TEXT_UI_SM, FontStyle::UiMedium);
            Rect tr = {tx, tab_bar.y + 4.f, ls.w + 20.f, kTabBarHeight - 8.f};
            tx = tr.right() + 4.f;
            const bool active = (state.settings_tab == tab);
            const bool hover = !active && tr.contains(g_mouse);
            if (active) r.push_quad(tr, glass_card_bg(th), metrics::RADIUS_SM, 1.f, th.border);
            else if (hover) r.push_quad(tr, th.list_hover, metrics::RADIUS_SM);
            text_centered(r, label, tr, metrics::TEXT_UI_SM,
                          active ? th.foreground
                                 : (hover ? th.text_secondary : th.text_tertiary),
                          active ? FontStyle::UiSemiBold : FontStyle::Ui);
            add_hit(tr, [tab](AppState& st) {
                if (st.settings_tab == tab) return;
                st.settings_tab = tab;
                close_dropdown();
                cancel_edit();
            });
        }
        Rect sep = {bounds.x, tab_bar.bottom(), bounds.w, 1.f};
        r.push_quad(sep, th.surface_divider);
        top_bar_h = kTabBarHeight + 1.f;
    }

    Rect content = {bounds.x, bounds.y + top_bar_h, bounds.w, std::max(0.f, bounds.h - top_bar_h)};
    if (content.empty()) return;

    // Centered column, capped at a comfortable reading width.
    const float col_w = std::max(120.f, std::min(content.w - 32.f, kContentMaxW));
    Rect column = {content.x + (content.w - col_w) * 0.5f, content.y, col_w, content.h};

    const int ti = static_cast<int>(state.settings_tab);
    r.push_clip(content);
    float y = column.y + kPagePadTop - g_scroll[ti];
    const float y0 = y;
    if (!show_top_tabs) {
        // Page header when navigation lives in the sidebar.
        const Rect badge_rect{column.x, y + 6.f, 28.f, 28.f};
        r.push_quad(badge_rect, th.accent.with_alpha(0.14f), metrics::RADIUS_SM, 1.f,
                    th.accent.with_alpha(0.28f));
        r.draw_icon(settings_tab_icon(state.settings_tab),
                    {badge_rect.x + 6.f, badge_rect.y + 6.f, 16.f, 16.f}, th.accent);
        const float tx = badge_rect.right() + 12.f;
        const float tw = std::max(0.f, column.right() - tx);
        r.push_clipped_text(settings_tab_label(state.settings_tab, state),
                            {tx, y + 1.f, tw, 24.f}, metrics::TEXT_UI_XL, th.foreground,
                            FontStyle::UiBold, true);
        r.push_clipped_text(settings_tab_subtitle(state.settings_tab, state),
                            {tx, y + 26.f, tw, 18.f}, metrics::TEXT_UI_XS, th.text_tertiary,
                            FontStyle::Ui, true);
        r.push_quad({column.x, y + kSettingsHeaderH - 12.f, column.w, 1.f}, th.surface_divider);
        y += kSettingsHeaderH;
    }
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
    if (g_content_h[ti] > content.h) {
        const float track_h = std::max(28.f, content.h - 12.f);
        const float ratio = std::clamp(content.h / g_content_h[ti], 0.08f, 1.f);
        const float thumb_h = std::max(28.f, track_h * ratio);
        const float thumb_travel = std::max(0.f, track_h - thumb_h);
        const float scroll_frac = (max_scroll > 0.f) ? (g_scroll[ti] / max_scroll) : 0.f;
        const float thumb_y = content.y + 6.f + thumb_travel * scroll_frac;
        r.push_quad({bounds.right() - 7.f, thumb_y, 4.f, thumb_h},
                    th.foreground.with_alpha(0.22f), 2.f);
    }

    // Dropdown popover draws last so it sits on top of the page.
    render_dropdown(r, content, column, state);
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

namespace {

void sync_live_field_buffer() {
    if (g_edit_key == "prov_search") g_prov_search = g_edit_buffer;
    else if (g_edit_key == "model_search") g_model_search = g_edit_buffer;
    else if (g_edit_key == "cp:id") g_cp_id = g_edit_buffer;
    else if (g_edit_key == "cp:url") g_cp_url = g_edit_buffer;
    else if (g_edit_key == "cp:key") g_cp_key = g_edit_buffer;
    else if (g_edit_key == "cp:models") g_cp_models = g_edit_buffer;
    else if (g_edit_key == "ch:id") g_ch_id = g_edit_buffer;
    else if (g_edit_key == "ch:cmd") g_ch_cmd = g_edit_buffer;
}

bool is_live_form_editor(std::string_view key) {
    return key == "prov_search" || key == "model_search" || key.rfind("cp:", 0) == 0 ||
           key.rfind("ch:", 0) == 0;
}

void append_input(std::string_view text) {
    if (g_edit_fresh) {
        g_edit_buffer.clear();
        g_edit_fresh = false;
    }
    if (g_edit_key == "model_search") {
        g_edit_buffer += settings::filter_input("prov_search", text);
    } else {
        g_edit_buffer += settings::filter_input(g_edit_key, text);
    }
    sync_live_field_buffer();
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
            st.push_toast(tr(st, "Invalid repository", "無効なリポジトリです"),
                          tr(st, "Use the owner/repo format", "owner/repo の形式で入力してください"),
                          true);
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
        return;
    } else if (key.rfind("url:", 0) == 0) {
        save_url(st, key.substr(4), buf);
        return;
    } else if (is_live_form_editor(key)) {
        sync_live_field_buffer();
        cancel_edit();
        return;
    }
    // Invalid numeric input keeps the editor open so the user can fix it.
    if (g_edit_key == key &&
        (key == "max_tokens" || key == "compact_at" || key == "max_tool_calls")) {
        st.push_toast(tr(st, "Enter a number", "数値を入力してください"),
                      tr(st, "Only digits are accepted here", "ここでは数字のみ入力できます"),
                      true);
    }
}

// Clicking elsewhere keeps what was typed, except a half-typed key.
void leave_edit(AppState& st) {
    if (!g_edit_key.empty() && !g_edit_fresh && g_edit_key.rfind("key:", 0) != 0) {
        if (is_live_form_editor(g_edit_key)) sync_live_field_buffer();
        else apply_edit(st);
    }
    cancel_edit();
}

}  // namespace

bool handle_settings_event(const InputEvent& ev, Rect bounds, AppState& state) {
    if (bounds.empty()) return false;

    const float top_bar_h = state.sidebar_open ? 0.f : (kTabBarHeight + 1.f);
    Rect tab_bar = {bounds.x, bounds.y, bounds.w, state.sidebar_open ? 0.f : kTabBarHeight};
    Rect content = {bounds.x, bounds.y + top_bar_h, bounds.w, std::max(0.f, bounds.h - top_bar_h)};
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

        case InputEvent::Type::ImeMarkedText: {
            if (!g_edit_key.empty()) {
                if (g_edit_fresh) {
                    g_edit_buffer.clear();
                    g_edit_fresh = false;
                }
                g_edit_marked = ev.text;
                return true;
            }
            if (!g_dropdown.empty()) {
                g_pop_marked = ev.text;
                return true;
            }
            return false;
        }

        case InputEvent::Type::ImeUnmark: {
            if (!g_edit_key.empty()) {
                g_edit_marked.clear();
                return true;
            }
            if (!g_dropdown.empty()) {
                g_pop_marked.clear();
                return true;
            }
            return false;
        }

        case InputEvent::Type::TextInput: {
            if (g_edit_key.empty() && !g_dropdown.empty()) {
                g_pop_marked.clear();
                g_pop_query += ev.text;
                g_pop_scroll = 0.f;
                g_pop_active = 0;
                return true;
            }
            if (g_edit_key.empty()) return false;
            g_edit_marked.clear();
            append_input(ev.text);
            return true;
        }

        case InputEvent::Type::KeyDown: {
            if (!g_edit_key.empty()) {
                if (ev.key == KeyCode::Escape) {
                    cancel_edit();
                } else if (ev.key == KeyCode::Enter) {
                    if (g_edit_marked.empty()) apply_edit(state);
                } else if (ev.key == KeyCode::Backspace) {
                    if (!g_edit_marked.empty()) {
                        return true;
                    }
                    // Select-all-on-focus: the first Backspace clears the field.
                    if (g_edit_fresh) {
                        g_edit_buffer.clear();
                        g_edit_fresh = false;
                    } else if (!g_edit_buffer.empty()) {
                        size_t sz = g_edit_buffer.size() - 1;
                        while (sz > 0 && (static_cast<unsigned char>(g_edit_buffer[sz]) & 0xC0) == 0x80) --sz;
                        g_edit_buffer.resize(sz);
                    }
                    sync_live_field_buffer();
                } else if (ev.mods.cmd && ev.key == KeyCode::Char && ev.codepoint == 'a') {
                    if (!g_edit_buffer.empty()) g_edit_fresh = true;
                } else if (ev.mods.cmd && ev.key == KeyCode::Char && ev.codepoint == 'c' &&
                           state.window) {
                    state.window->clipboard_set(g_edit_buffer);
                } else if (ev.mods.cmd && ev.key == KeyCode::Char && ev.codepoint == 'v' &&
                           state.window) {
                    append_input(state.window->clipboard_get());
                }
                return true;
            }
            if (!g_dropdown.empty()) {
                if (ev.key == KeyCode::Down && !g_pop_options.empty()) {
                    const int max_idx = static_cast<int>(g_pop_options.size()) - 1;
                    g_pop_active = std::min(max_idx, std::max(0, g_pop_active + 1));
                    float oy = 0.f;
                    for (int i = 0; i < g_pop_active; ++i) {
                        oy += g_pop_options[static_cast<size_t>(i)].empty() ? 32.f : 40.f;
                    }
                    const float oh = g_pop_options[static_cast<size_t>(g_pop_active)].empty() ? 32.f : 40.f;
                    const float view_h = std::max(40.f, g_pop_rect.h - 46.f);
                    if (oy + oh > g_pop_scroll + view_h) g_pop_scroll = oy + oh - view_h;
                    return true;
                }
                if (ev.key == KeyCode::Up && !g_pop_options.empty()) {
                    g_pop_active = std::max(0, g_pop_active - 1);
                    float oy = 0.f;
                    for (int i = 0; i < g_pop_active; ++i) {
                        oy += g_pop_options[static_cast<size_t>(i)].empty() ? 32.f : 40.f;
                    }
                    if (oy < g_pop_scroll) g_pop_scroll = oy;
                    return true;
                }
                if (ev.key == KeyCode::Enter) {
                    if (g_pop_marked.empty() && g_pop_active >= 0 &&
                        static_cast<size_t>(g_pop_active) < g_pop_options.size()) {
                        choose_model(state, g_dropdown, g_pop_options[static_cast<size_t>(g_pop_active)]);
                        close_dropdown();
                    }
                    return true;
                }
                if (ev.key == KeyCode::Backspace) {
                    if (!g_pop_marked.empty()) return true;
                    while (!g_pop_query.empty() && (static_cast<unsigned char>(g_pop_query.back()) & 0xC0) == 0x80)
                        g_pop_query.pop_back();
                    if (!g_pop_query.empty()) g_pop_query.pop_back();
                    g_pop_active = 0;
                    return true;
                }
                if (ev.key == KeyCode::Escape) {
                    close_dropdown();
                    return true;
                }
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
                    close_dropdown();
                }
                return true;
            }
            // Empty-space click: dismiss transient UI (popover padding clicks
            // inside an open popover are absorbed instead).
            if (!g_dropdown.empty() && g_pop_rect.contains(ev.pos)) return true;
            close_dropdown();
            if (!g_edit_key.empty()) leave_edit(state);
            return content.contains(ev.pos) || tab_bar.contains(ev.pos);
        }

        default:
            return false;
    }
}

}  // namespace greencode::ui
