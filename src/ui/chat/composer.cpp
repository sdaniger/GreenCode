#include "internal.hpp"

#include <cctype>
#include <cmath>
#include <filesystem>

namespace greencode::ui::chat {
namespace {

constexpr float kComposerMaxW = 760.f;
constexpr float kBottomMargin = 16.f;
constexpr float kControlH = 30.f;
constexpr float kCardPadX = 14.f;
constexpr float kCardPadTop = 12.f;
constexpr float kCardPadBottom = 10.f;
constexpr float kBottomRowH = 28.f;
constexpr float kBottomRowGap = 10.f;
constexpr float kMaxVisualLines = 7.f;
constexpr float kBannerH = 44.f;
constexpr float kGap = 8.f;
constexpr size_t kAtMaxRows = 12;

struct SlashCmd {
    const char* name;
    const char* desc;
};

const SlashCmd kSlashCmds[] = {
    {"help", "Show keyboard shortcuts"},
    {"clear", "Start a fresh thread"},
    {"compact", "Compact the conversation context"},
    {"plan", "Switch to plan mode"},
    {"full", "Switch to full access"},
    {"ask", "Ask before edits"},
    {"model", "Open the model picker"},
    {"new", "Start a new thread"},
    {"fork", "Fork this thread"},
};
constexpr size_t kSlashCmdCount = sizeof(kSlashCmds) / sizeof(kSlashCmds[0]);

std::string lower_copy(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool heavy_dir(const std::string& name) {
    static const char* kHeavy[] = {"node_modules", "target", "build", "dist", "DerivedData",
                                   "__pycache__", "venv", "Pods", ".git", ".svn", ".hg"};
    for (const char* h : kHeavy) {
        if (name == h) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Caret / line helpers (operate on the cached layout; no renderer needed)
// ---------------------------------------------------------------------------

size_t line_index_for_offset(const ComposerState& c, size_t off) {
    size_t result = 0;
    for (size_t i = 0; i < c.visual_lines.size(); ++i) {
        const LineGeom& ln = c.visual_lines[i];
        if (off >= ln.start && off < ln.end) return i;
        if (off >= ln.start) result = i;
    }
    return result;
}

size_t logical_line_start(const std::string& t, size_t off) {
    if (off == 0) return 0;
    size_t p = t.rfind('\n', off - 1);
    return p == std::string::npos ? 0 : p + 1;
}

size_t logical_line_end(const std::string& t, size_t off) {
    size_t p = t.find('\n', off);
    return p == std::string::npos ? t.size() : p;
}

float caret_x_in_line(const ComposerState& c, size_t li, size_t off) {
    if (li >= c.line_cp_off.size() || c.line_cp_off[li].empty()) return 0.f;
    const auto& offs = c.line_cp_off[li];
    const auto& xs = c.line_cp_x[li];
    size_t best = 0;
    for (size_t i = 0; i < offs.size(); ++i) {
        if (offs[i] <= off) best = i;
        if (offs[i] == off) return xs[i];
    }
    return xs[best];
}

size_t closest_offset_in_line(const ComposerState& c, size_t li, float x) {
    if (li >= c.visual_lines.size()) return 0;
    if (li >= c.line_cp_off.size() || c.line_cp_off[li].empty()) return c.visual_lines[li].start;
    const auto& offs = c.line_cp_off[li];
    const auto& xs = c.line_cp_x[li];
    size_t best = 0;
    float best_d = std::fabs(xs[0] - x);
    for (size_t i = 1; i < xs.size(); ++i) {
        float d = std::fabs(xs[i] - x);
        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    return offs[best];
}

// ---------------------------------------------------------------------------
// Editing operations
// ---------------------------------------------------------------------------

void update_popups(ChatCtx& ctx);

void delete_range(ChatCtx& ctx, size_t s, size_t e) {
    ComposerState& c = ctx.composer;
    if (s >= e || e > c.text.size()) return;
    c.text.erase(s, e - s);
    c.cursor = s;
    c.clear_selection();
    c.hist_pos = std::string::npos;
    update_popups(ctx);
}

void history_prev(ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    if (c.history.empty()) return;
    if (c.hist_pos == std::string::npos) {
        c.live_saved = c.text;
        c.hist_pos = c.history.size();
    }
    if (c.hist_pos == 0) return;
    --c.hist_pos;
    c.text = c.history[c.hist_pos];
    c.cursor = c.text.size();
    c.clear_selection();
    update_popups(ctx);
}

void history_next(ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    if (c.hist_pos == std::string::npos) return;
    ++c.hist_pos;
    if (c.hist_pos >= c.history.size()) {
        c.hist_pos = std::string::npos;
        c.text = c.live_saved;
    } else {
        c.text = c.history[c.hist_pos];
    }
    c.cursor = c.text.size();
    c.clear_selection();
    update_popups(ctx);
}

void move_horizontal(ChatCtx& ctx, int dir, bool extend) {
    ComposerState& c = ctx.composer;
    if (extend && !c.has_selection) {
        c.sel_anchor = c.cursor;
        c.has_selection = true;
    }
    c.cursor = dir < 0 ? utf8_prev(c.text, c.cursor) : utf8_next(c.text, c.cursor);
    if (extend) {
        if (c.cursor == c.sel_anchor) c.has_selection = false;
    } else {
        c.clear_selection();
    }
}

void move_vertical(ChatCtx& ctx, int dir, bool extend) {
    ComposerState& c = ctx.composer;
    if (c.hist_pos != std::string::npos || c.visual_lines.empty()) {
        if (dir < 0) history_prev(ctx);
        else history_next(ctx);
        return;
    }
    size_t li = line_index_for_offset(c, c.cursor);
    size_t target = std::string::npos;
    if (dir < 0) {
        if (li > 0) target = li - 1;
    } else if (li + 1 < c.visual_lines.size()) {
        target = li + 1;
    }
    if (target == std::string::npos) {
        if (dir < 0) history_prev(ctx);
        else history_next(ctx);
        return;
    }
    float caret_x = caret_x_in_line(c, li, c.cursor);
    if (extend && !c.has_selection) {
        c.sel_anchor = c.cursor;
        c.has_selection = true;
    }
    c.cursor = closest_offset_in_line(c, target, caret_x);
    if (extend) {
        if (c.cursor == c.sel_anchor) c.has_selection = false;
    } else {
        c.clear_selection();
    }
}

// ---------------------------------------------------------------------------
// "@file" autocomplete
// ---------------------------------------------------------------------------

void refresh_at_candidates(ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    const uint64_t now = unix_time_ms();
    const std::string dir = ctx.state.active_cwd.string();
    if (dir == c.at_scan_dir && c.at_query == c.at_scan_query && now - c.at_scan_ms < 700) return;
    c.at_scan_dir = dir;
    c.at_scan_query = c.at_query;
    c.at_scan_ms = now;
    c.at_candidates.clear();
    if (dir.empty()) return;

    namespace fs = std::filesystem;
    const std::string qlower = lower_copy(c.at_query);
    const fs::path root(dir);
    std::error_code ec;

    struct Frame {
        fs::path dir;
        int depth;
    };
    std::vector<Frame> stack;
    stack.push_back(Frame{root, 0});
    size_t scanned = 0;
    while (!stack.empty() && scanned < 4000 && c.at_candidates.size() < 60) {
        Frame fr = std::move(stack.back());
        stack.pop_back();
        fs::directory_iterator it(fr.dir, ec);
        const fs::directory_iterator end;
        if (ec) continue;
        for (; it != end && scanned < 4000; it.increment(ec)) {
            if (ec) break;
            ++scanned;
            const fs::path p = it->path();
            std::string name = p.filename().string();
            if (name.empty() || name[0] == '.') continue;
            bool is_dir = it->is_directory(ec);
            if (ec) continue;
            if (is_dir) {
                if (fr.depth < 3 && !heavy_dir(name)) stack.push_back(Frame{p, fr.depth + 1});
                continue;
            }
            if (!it->is_regular_file(ec)) continue;
            std::string rel = p.lexically_relative(root).string();
            if (rel.empty()) continue;
            if (qlower.empty() || lower_copy(rel).find(qlower) != std::string::npos ||
                lower_copy(name).find(qlower) != std::string::npos) {
                c.at_candidates.push_back(std::move(rel));
                if (c.at_candidates.size() >= 60) break;
            }
        }
    }

    // Rank: basename prefix matches first, then substring matches, then shorter.
    std::sort(c.at_candidates.begin(), c.at_candidates.end(),
              [&](const std::string& a, const std::string& b) {
                  auto rank = [&](const std::string& s) {
                      std::string bl = lower_copy(fs::path(s).filename().string());
                      if (!qlower.empty() && bl.rfind(qlower, 0) == 0) return 0;
                      if (!qlower.empty() && bl.find(qlower) != std::string::npos) return 1;
                      return 2;
                  };
                  int ra = rank(a);
                  int rb = rank(b);
                  if (ra != rb) return ra < rb;
                  if (a.size() != b.size()) return a.size() < b.size();
                  return a < b;
              });
}

void update_popups(ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    if (!c.focused || c.ime_active) {
        c.at_open = false;
        c.slash_open = false;
        return;
    }
    // Token start: scan back to whitespace (ASCII delimiters are UTF-8 safe).
    size_t i = c.cursor;
    while (i > 0) {
        char ch = c.text[i - 1];
        if (ch == ' ' || ch == '\n' || ch == '\t') break;
        --i;
    }
    std::string_view tok(c.text.data() + i, c.cursor - i);

    if (!tok.empty() && tok[0] == '@') {
        std::string q(tok.substr(1));
        if (q != c.at_query) {
            c.at_query = q;
            c.at_index = 0;
        }
        c.at_token_start = i;
        refresh_at_candidates(ctx);
        c.at_open = !c.at_candidates.empty();
        if (c.at_index >= c.at_candidates.size()) c.at_index = 0;
        c.slash_open = false;
        return;
    }
    c.at_open = false;

    if (!tok.empty() && tok[0] == '/') {
        std::string q = lower_copy(tok.substr(1));
        if (q != c.slash_query) {
            c.slash_query = q;
            c.slash_index = 0;
        }
        c.slash_token_start = i;
        c.slash_matches.clear();
        for (size_t k = 0; k < kSlashCmdCount; ++k) {
            std::string name = lower_copy(kSlashCmds[k].name);
            if (q.empty() || name.rfind(q, 0) == 0) c.slash_matches.push_back(k);
        }
        c.slash_open = !c.slash_matches.empty();
        if (c.slash_index >= c.slash_matches.size()) c.slash_index = 0;
        return;
    }
    c.slash_open = false;
}

void accept_at_candidate(ChatCtx& ctx, const std::string& path) {
    ComposerState& c = ctx.composer;
    size_t start = c.at_token_start;
    size_t end = c.cursor;
    if (start > end || end > c.text.size()) return;
    std::string insert = "@" + path + " ";
    c.text.replace(start, end - start, insert);
    c.cursor = start + insert.size();
    c.clear_selection();
    c.hist_pos = std::string::npos;
    c.at_open = false;
    update_popups(ctx);
}

void accept_slash(ChatCtx& ctx, size_t match_pos) {
    ComposerState& c = ctx.composer;
    if (match_pos >= c.slash_matches.size()) return;
    std::string name = kSlashCmds[c.slash_matches[match_pos]].name;
    size_t start = c.slash_token_start;
    size_t end = c.cursor;
    if (start <= end && end <= c.text.size()) {
        c.text.erase(start, end - start);
        c.cursor = start;
    }
    c.slash_open = false;
    c.clear_selection();
    c.hist_pos = std::string::npos;
    run_slash_command(ctx, name);
    update_popups(ctx);
}

// ---------------------------------------------------------------------------
// Bottom-block rendering pieces
// ---------------------------------------------------------------------------

void render_permission_banner(IRenderer& r, ChatCtx& ctx, const PendingPermission& pp) {
    const Theme& tk = r.theme();
    Rect b = ctx.banner_rect;
    r.push_quad(b, Color::mix(tk.card_bg, tk.warning, 0.07f), 12.f, 1.f,
                Color::mix(tk.border, tk.warning, 0.45f));

    const float cy = b.y + b.h * 0.5f;
    const float size = metrics::TEXT_UI_SM;
    const float nat = nat_line_h(r, size, FontStyle::Ui);

    // Right-side decision pills.
    const float pill_h = 24.f;
    const float pad_x = 10.f;
    auto pill_w = [&](const char* label) {
        return text_width(r, label, size, FontStyle::UiMedium) + 2.f * pad_x;
    };
    const float w_allow = pill_w("Allow");
    const float w_always = pill_w("Always");
    const float w_deny = pill_w("Deny");
    Rect allow{b.x + b.w - 10.f - w_allow, cy - pill_h * 0.5f, w_allow, pill_h};
    Rect always{allow.x - 6.f - w_always, cy - pill_h * 0.5f, w_always, pill_h};
    Rect deny{always.x - 6.f - w_deny, cy - pill_h * 0.5f, w_deny, pill_h};

    auto draw_pill = [&](Rect rc, const char* label, Color fill, Color fg, Color border, HitKind kind) {
        r.push_quad(rc, fill, pill_h * 0.5f, border.a > 0.f ? 1.f : 0.f, border);
        float tw = text_width(r, label, size, FontStyle::UiMedium);
        draw_text(r, label, rc.x + (rc.w - tw) * 0.5f,
                  rc.y + (rc.h - nat_line_h(r, size, FontStyle::UiMedium)) * 0.5f, size, fg,
                  FontStyle::UiMedium);
        ctx.add_hit(rc, kind);
    };
    draw_pill(allow, "Allow", tk.btn_primary_bg, tk.btn_primary_fg, Color{}, HitKind::PermAllow);
    draw_pill(always, "Always", tk.btn_secondary_bg, tk.foreground, Color{}, HitKind::PermAlways);
    draw_pill(deny, "Deny", Color::mix(tk.card_bg, tk.destructive, 0.10f), tk.destructive,
              tk.destructive.with_alpha(0.5f), HitKind::PermDeny);

    // Left: shield + tool name + summary.
    float x = b.x + 12.f;
    r.draw_icon(IconId::Shield, Rect{x, cy - 7.5f, 15.f, 15.f}, tk.warning);
    x += 21.f;
    draw_text(r, pp.tool, x, cy - nat * 0.5f, size, tk.foreground, FontStyle::UiSemiBold);
    x += text_width(r, pp.tool, size, FontStyle::UiSemiBold) + 8.f;
    float avail = deny.x - 10.f - x;
    if (avail > 40.f && !pp.summary.empty()) {
        std::string summ = truncate_to_width(r, pp.summary, size, FontStyle::Ui, avail);
        draw_text(r, summ, x, cy - nat * 0.5f, size, tk.text_secondary, FontStyle::Ui);
    }
}

void render_control_strip(IRenderer& r, ChatCtx& ctx) {
    const Theme& tk = r.theme();
    Rect strip = ctx.control_rect;
    if (strip.empty()) return;
    auto rt = ctx.state.active_runtime();
    const float cy = strip.y + strip.h * 0.5f;
    const float size = metrics::TEXT_UI_SM;

    // --- Access mode button (left) ---
    PermissionMode mode = current_mode(ctx);
    const char* label = "Ask before edits";
    Color col = tk.text_secondary;
    switch (mode) {
        case PermissionMode::Full:
            label = "Full access";
            col = tk.full_access;
            break;
        case PermissionMode::Ask:
            label = "Ask before edits";
            col = tk.text_secondary;
            break;
        case PermissionMode::Plan:
            label = "Plan mode";
            col = tk.purple;
            break;
        case PermissionMode::ReadOnly:
            label = "Read-only";
            col = tk.text_tertiary;
            break;
    }
    float x = strip.x + 2.f;
    const float micon = 12.f;
    r.draw_icon(IconId::Shield, Rect{x, cy - micon * 0.5f, micon, micon}, col);
    x += micon + 5.f;
    draw_text(r, label, x, cy - nat_line_h(r, size, FontStyle::UiMedium) * 0.5f, size, col,
              FontStyle::UiMedium);
    x += text_width(r, label, size, FontStyle::UiMedium) + 4.f;
    r.draw_icon(IconId::ChevronDown, Rect{x, cy - 5.f, 10.f, 10.f}, tk.text_tertiary);
    x += 12.f;
    ctx.mode_button_rect = Rect{strip.x, strip.y, x - strip.x, strip.h};
    ctx.add_hit(ctx.mode_button_rect, HitKind::ModeButton);

    // --- Model / effort button (middle-left) ---
    x += 14.f;
    const std::string spec = current_model_spec(ctx);
    std::string provider = model_provider(spec);
    if (provider.empty()) provider = current_backend(ctx);
    const std::string name = humanize_model(spec);
    const std::string eff = effort_label(current_effort(ctx));
    const float badge = 15.f;
    r.draw_provider_badge(provider, Rect{x, cy - badge * 0.5f, badge, badge}, tk.accent);
    x += badge + 6.f;
    draw_text(r, name, x, cy - nat_line_h(r, size, FontStyle::UiMedium) * 0.5f, size, tk.foreground,
              FontStyle::UiMedium);
    x += text_width(r, name, size, FontStyle::UiMedium);
    if (!eff.empty()) {
        x += 7.f;
        const float eff_size = metrics::TEXT_UI_2XS;
        const float ew = text_width(r, eff, eff_size, FontStyle::UiMedium) + 14.f;
        Rect pill{x, cy - 9.f, ew, 18.f};
        r.push_quad(pill, tk.list_hover, 9.f);
        draw_text(r, eff, x + 7.f, cy - nat_line_h(r, eff_size, FontStyle::UiMedium) * 0.5f, eff_size,
                  tk.text_secondary, FontStyle::UiMedium);
        x += ew;
    }
    x += 4.f;
    r.draw_icon(IconId::ChevronDown, Rect{x, cy - 5.f, 10.f, 10.f}, tk.text_tertiary);
    x += 12.f;
    ctx.model_button_rect = Rect{ctx.mode_button_rect.x + ctx.mode_button_rect.w + 10.f, strip.y,
                                 x - ctx.mode_button_rect.x - ctx.mode_button_rect.w - 6.f, strip.h};
    ctx.add_hit(ctx.model_button_rect, HitKind::ModelButton);

    // --- Context meter (right) ---
    const uint64_t used = rt ? rt->usage.context() : 0;
    uint64_t limit = ctx.state.cfg.compact_at;
    if (limit == 0) limit = 250000;
    const float ratio = clampf(static_cast<float>(used) / static_cast<float>(limit), 0.f, 1.f);
    const std::string meter = format_count(used) + " / " + format_count(limit);
    const float meter_size = metrics::TEXT_UI_2XS;
    const float mw = text_width(r, meter, meter_size, FontStyle::Ui);
    const float ring_d = 15.f;
    Rect ring{strip.x + strip.w - ring_d - 2.f, cy - ring_d * 0.5f, ring_d, ring_d};
    Color arc = ratio < 0.7f ? tk.success : (ratio < 0.9f ? tk.warning : tk.destructive);
    r.push_ring(ring, 2.5f, tk.border_light, arc, ratio);
    draw_text(r, meter, ring.x - 8.f - mw, cy - nat_line_h(r, meter_size, FontStyle::Ui) * 0.5f,
              meter_size, tk.text_tertiary, FontStyle::Ui);
}

void render_at_popup(IRenderer& r, ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    const Theme& tk = r.theme();
    Rect card = ctx.composer_rect;
    if (card.empty()) return;

    const float w = std::min(420.f, card.w - 28.f);
    const float x = card.x + 14.f;
    const float row_h = 24.f;
    const size_t total = c.at_candidates.size();
    const size_t rows = std::min(total, kAtMaxRows);
    size_t first = 0;
    if (c.at_index >= kAtMaxRows) first = c.at_index - kAtMaxRows + 1;
    if (first + rows > total) first = total - rows;
    const float h = static_cast<float>(rows) * row_h + 8.f;
    Rect pop{x, card.y - kGap - h, w, h};

    r.push_quad(pop, tk.popover_bg, 12.f, 1.f, tk.popover_border, 16.f);
    r.push_clip(pop.inset(1.f));
    const float nat = nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::Ui);
    for (size_t i = 0; i < rows; ++i) {
        const size_t idx = first + i;
        Rect row{pop.x + 4.f, pop.y + 4.f + static_cast<float>(i) * row_h, w - 8.f, row_h};
        const bool sel = (idx == c.at_index);
        if (sel) r.push_quad(row, tk.list_active, 6.f);
        r.draw_icon(IconId::File, Rect{row.x + 6.f, row.y + (row_h - 12.f) * 0.5f, 12.f, 12.f},
                    tk.text_tertiary);
        draw_text(r, c.at_candidates[idx], row.x + 24.f, row.y + (row_h - nat) * 0.5f,
                  metrics::TEXT_UI_SM, sel ? tk.foreground : tk.text_secondary, FontStyle::Ui);
        ctx.add_hit(row, HitKind::AtSelect, 0, c.at_candidates[idx]);
    }
    r.pop_clip();
}

void render_slash_popup(IRenderer& r, ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    const Theme& tk = r.theme();
    Rect card = ctx.composer_rect;
    if (card.empty()) return;

    const float w = std::min(360.f, card.w - 28.f);
    const float x = card.x + 14.f;
    const float row_h = 26.f;
    const size_t rows = c.slash_matches.size();
    const float h = static_cast<float>(rows) * row_h + 8.f;
    Rect pop{x, card.y - kGap - h, w, h};

    r.push_quad(pop, tk.popover_bg, 12.f, 1.f, tk.popover_border, 16.f);
    r.push_clip(pop.inset(1.f));
    const float nat = nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::Ui);
    for (size_t i = 0; i < rows; ++i) {
        const SlashCmd& cmd = kSlashCmds[c.slash_matches[i]];
        Rect row{pop.x + 4.f, pop.y + 4.f + static_cast<float>(i) * row_h, w - 8.f, row_h};
        const bool sel = (i == c.slash_index);
        if (sel) r.push_quad(row, tk.list_active, 6.f);
        std::string name = "/";
        name += cmd.name;
        draw_text(r, name, row.x + 8.f, row.y + (row_h - nat) * 0.5f, metrics::TEXT_UI_SM,
                  sel ? tk.foreground : tk.text_secondary, FontStyle::Mono);
        float nw = text_width(r, name, metrics::TEXT_UI_SM, FontStyle::Mono);
        draw_text(r, cmd.desc, row.x + 8.f + nw + 12.f, row.y + (row_h - nat) * 0.5f,
                  metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::Ui);
        ctx.add_hit(row, HitKind::SlashSelect, static_cast<uint32_t>(i), cmd.name);
    }
    r.pop_clip();
}

// ---------------------------------------------------------------------------
// Slash command execution
// ---------------------------------------------------------------------------

void run_compact(ChatCtx& ctx) {
    AppState& st = ctx.state;
    auto rt = st.active_runtime();
    if (!rt || !rt->agent) {
        st.push_toast("Nothing to compact", "", true);
        return;
    }
    if (rt->running) {
        st.push_toast("Wait for the turn to finish", "", true);
        return;
    }
    rt->agent->wait_idle();
    std::vector<Message> msgs = rt->agent->messages();
    if (msgs.size() < 2) {
        st.push_toast("Nothing to compact");
        return;
    }
    const std::string model = rt->agent->meta().model;
    auto prov = ProviderRegistry::create_provider(st.cfg, model);
    if (!prov.ok) {
        st.push_toast("Compact failed", prov.err, true);
        return;
    }
    auto out = ContextCompactor::compact(prov.value().get(), model, msgs, st.cfg.compaction_method);
    if (!out.ok) {
        st.push_toast("Compact failed", out.err, true);
        return;
    }
    auto saved = st.store->rewrite_messages(rt->session_id, out.value());
    if (!saved.ok) {
        st.push_toast("Compact failed", saved.err, true);
        return;
    }
    rt->turns.clear();
    ctx.turn_layouts.clear();
    st.push_toast("Context compacted",
                  std::to_string(out.value().size()) + " messages kept");
}

}  // namespace

// ---------------------------------------------------------------------------
// Session-state accessors (shared with model_picker.cpp)
// ---------------------------------------------------------------------------

PermissionMode current_mode(const ChatCtx& ctx) {
    auto rt = ctx.state.active_runtime();
    if (rt && rt->agent) return rt->agent->meta().mode;
    return ctx.state.cfg.mode;
}

std::string current_model_spec(const ChatCtx& ctx) {
    auto rt = ctx.state.active_runtime();
    if (rt && rt->agent) return rt->agent->meta().model;
    return ctx.state.cfg.model;
}

std::string current_backend(const ChatCtx& ctx) {
    auto rt = ctx.state.active_runtime();
    if (rt && rt->agent) return rt->agent->meta().backend;
    return "native";
}

std::optional<std::string> current_effort(const ChatCtx& ctx) {
    return ctx.state.cfg.effort;
}

// ---------------------------------------------------------------------------
// Layout: measures the bottom block and fills the composer cache
// ---------------------------------------------------------------------------

void layout_composer(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    ComposerState& c = ctx.composer;
    auto rt = ctx.state.active_runtime();

    float card_w = std::min(kComposerMaxW, bounds.w - 32.f);
    if (card_w < 240.f) card_w = std::max(140.f, bounds.w - 16.f);
    const float card_x = bounds.x + (bounds.w - card_w) * 0.5f;

    Rect control{card_x, bounds.y + bounds.h - kBottomMargin - kControlH, card_w, kControlH};
    ctx.control_rect = control;

    // Text layout cache (also used by handle_event, which has no renderer).
    c.text_w = card_w - 2.f * kCardPadX;
    c.line_h = nat_line_h(r, metrics::TEXT_CHAT, FontStyle::Ui) + 4.f;
    c.visual_lines.clear();
    c.line_cp_off.clear();
    c.line_cp_x.clear();
    wrap_text_block(r, c.text, c.text_w, metrics::TEXT_CHAT, FontStyle::Ui, c.line_h, 0.f,
                    c.visual_lines);
    c.content_h = c.visual_lines.empty() ? c.line_h : c.visual_lines.back().y + c.line_h;
    c.view_h = std::min(c.content_h, kMaxVisualLines * c.line_h);
    if (c.view_h < c.line_h) c.view_h = c.line_h;

    // Codepoint boundary x tables for vertical navigation and click positioning.
    size_t cp_budget = 4000;
    for (size_t li = 0; li < c.visual_lines.size() && cp_budget > 0; ++li) {
        const LineGeom& ln = c.visual_lines[li];
        std::vector<size_t> offs;
        std::vector<float> xs;
        offs.push_back(ln.start);
        xs.push_back(0.f);
        float x = 0.f;
        size_t i = ln.start;
        while (i < ln.end && cp_budget > 0) {
            size_t nx = utf8_next(c.text, i);
            if (nx > ln.end) nx = ln.end;
            x += text_width(r, std::string_view(c.text.data() + i, nx - i), metrics::TEXT_CHAT,
                            FontStyle::Ui);
            i = nx;
            offs.push_back(i);
            xs.push_back(x);
            --cp_budget;
        }
        c.line_cp_off.push_back(std::move(offs));
        c.line_cp_x.push_back(std::move(xs));
    }

    // Keep the caret visible when the draft overflows the max height.
    const size_t caret_line = line_index_for_offset(c, c.cursor);
    const float caret_top = static_cast<float>(caret_line) * c.line_h;
    const float max_scroll = std::max(0.f, c.content_h - c.view_h);
    c.scroll = clampf(c.scroll, 0.f, max_scroll);
    if (caret_top < c.scroll) c.scroll = caret_top;
    else if (caret_top + c.line_h > c.scroll + c.view_h) c.scroll = caret_top + c.line_h - c.view_h;
    c.scroll = clampf(c.scroll, 0.f, max_scroll);

    const float card_h = kCardPadTop + c.view_h + kBottomRowGap + kBottomRowH + kCardPadBottom;
    Rect card{card_x, control.y - kGap - card_h, card_w, card_h};
    ctx.composer_rect = card;
    c.text_x = card.x + kCardPadX;
    c.text_y = card.y + kCardPadTop;

    // Permission banner docks directly above the card.
    if (rt && rt->pending_permission.has_value()) {
        Rect banner{card_x, card.y - kGap - kBannerH, card_w, kBannerH};
        ctx.banner_rect = banner;
        ctx.composer_block_top = banner.y;
    } else {
        ctx.banner_rect = Rect{};
        ctx.composer_block_top = card.y;
    }
}

// ---------------------------------------------------------------------------
// Render: permission banner + composer card + control strip
// ---------------------------------------------------------------------------

void render_composer(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    ComposerState& c = ctx.composer;
    const Theme& tk = r.theme();
    auto rt = ctx.state.active_runtime();
    Rect card = ctx.composer_rect;
    if (card.empty()) return;
    (void)bounds;

    // Display text: IME marked text renders inline at the caret.
    std::string disp_storage;
    std::string_view disp(c.text);
    size_t marked_begin = c.cursor;
    size_t marked_end = c.cursor;
    const bool composing = c.ime_active && !c.marked.empty();
    if (composing) {
        disp_storage.reserve(c.text.size() + c.marked.size());
        disp_storage.append(c.text, 0, c.cursor);
        marked_begin = disp_storage.size();
        disp_storage.append(c.marked);
        marked_end = disp_storage.size();
        disp_storage.append(c.text, c.cursor, std::string::npos);
        disp = disp_storage;
    }

    r.push_quad(card, tk.composer_bg, metrics::RADIUS_COMPOSER, 1.f,
                c.focused ? tk.border_focus : tk.border, c.focused ? 18.f : 10.f);
    ctx.add_hit(card, HitKind::ComposerArea);  // lowest priority: added first

    // --- Text area ---
    Rect text_area{c.text_x - 2.f, c.text_y, c.text_w + 4.f, c.view_h};
    ctx.add_hit(text_area, HitKind::ComposerArea);
    r.push_clip(text_area);

    std::vector<LineGeom> disp_lines_storage;
    const std::vector<LineGeom>* lines = &c.visual_lines;
    if (composing) {
        wrap_text_block(r, disp, c.text_w, metrics::TEXT_CHAT, FontStyle::Ui, c.line_h, 0.f,
                        disp_lines_storage);
        lines = &disp_lines_storage;
    }
    const float nat = nat_line_h(r, metrics::TEXT_CHAT, FontStyle::Ui);

    // Selection highlight.
    if (c.has_selection && !composing) {
        const auto sel = c.selection();
        for (const LineGeom& ln : *lines) {
            size_t a = std::max(ln.start, sel.first);
            size_t b = std::min(ln.end, sel.second);
            if (a >= b) continue;
            float x0 = c.text_x + text_width(r, disp.substr(ln.start, a - ln.start), metrics::TEXT_CHAT,
                                             FontStyle::Ui);
            float x1 = c.text_x + text_width(r, disp.substr(ln.start, b - ln.start), metrics::TEXT_CHAT,
                                             FontStyle::Ui);
            float sy = c.text_y + ln.y - c.scroll;
            r.push_quad(Rect{x0, sy + 1.f, x1 - x0, ln.h - 2.f}, tk.accent.with_alpha(0.25f), 3.f);
        }
    }

    // Text lines (+ IME marked-text underline).
    for (const LineGeom& ln : *lines) {
        float sy = c.text_y + ln.y - c.scroll;
        if (sy + ln.h < text_area.y || sy > text_area.y + text_area.h) continue;
        draw_text(r, disp.substr(ln.start, ln.end - ln.start), c.text_x, sy + (ln.h - nat) * 0.5f,
                  metrics::TEXT_CHAT, tk.foreground, FontStyle::Ui);
        if (composing) {
            size_t a = std::max(ln.start, marked_begin);
            size_t b = std::min(ln.end, marked_end);
            if (a < b) {
                float x0 = c.text_x + text_width(r, disp.substr(ln.start, a - ln.start),
                                                 metrics::TEXT_CHAT, FontStyle::Ui);
                float x1 = c.text_x + text_width(r, disp.substr(ln.start, b - ln.start),
                                                 metrics::TEXT_CHAT, FontStyle::Ui);
                float uy = sy + ln.h - 3.f;
                r.push_line(Point{x0, uy}, Point{x1, uy}, 1.5f, tk.accent);
            }
        }
    }
    r.pop_clip();

    // Caret + IME candidate-window anchor.
    if (c.focused && !lines->empty()) {
        const size_t caret_off = composing ? marked_end : c.cursor;
        size_t li = 0;
        for (size_t i = 0; i < lines->size(); ++i) {
            const LineGeom& ln = (*lines)[i];
            if (caret_off >= ln.start && caret_off < ln.end) {
                li = i;
                break;
            }
            if (caret_off >= ln.start) li = i;
        }
        const LineGeom& ln = (*lines)[li];
        const float caret_x =
            c.text_x + text_width(r, disp.substr(ln.start, caret_off - ln.start), metrics::TEXT_CHAT,
                                  FontStyle::Ui);
        const float caret_y = c.text_y + ln.y - c.scroll + (ln.h - nat) * 0.5f;
        const bool blink_on = composing || std::fmod(ctx.anim_t, 1.06f) < 0.53f;
        if (blink_on && caret_y + nat >= text_area.y && caret_y <= text_area.y + text_area.h) {
            r.push_quad(Rect{caret_x, caret_y, 2.f, nat}, tk.accent, 1.f);
        }
        if (ctx.state.window) {
            // macOS Japanese/Chinese candidate popup follows this rect.
            ctx.state.window->set_ime_rect(Rect{caret_x, caret_y - 2.f, 2.f, c.line_h + 4.f});
        }
    }

    // Ghost placeholder + Tab pill badge.
    if (c.text.empty() && !c.ime_active) {
        const char* kPlaceholder = "Ask anything, @ to mention files, / for commands";
        draw_text(r, kPlaceholder, c.text_x, c.text_y + (c.line_h - nat) * 0.5f, metrics::TEXT_CHAT,
                  tk.text_tertiary, FontStyle::Ui);
        const float ph_w = text_width(r, kPlaceholder, metrics::TEXT_CHAT, FontStyle::Ui);
        const float tab_size = metrics::TEXT_UI_2XS;
        const float tab_w = text_width(r, "Tab", tab_size, FontStyle::UiMedium) + 12.f;
        Rect tab_pill{c.text_x + ph_w + 10.f, c.text_y + (c.line_h - 18.f) * 0.5f, tab_w, 18.f};
        r.push_quad(tab_pill, tk.composer_bg, 5.f, 1.f, tk.border);
        draw_text(r, "Tab", tab_pill.x + 6.f,
                  tab_pill.y + (18.f - nat_line_h(r, tab_size, FontStyle::UiMedium)) * 0.5f, tab_size,
                  tk.text_tertiary, FontStyle::UiMedium);
    }

    // --- Bottom row: attach (left), mic + send/stop (right) ---
    const float row_y = card.y + kCardPadTop + c.view_h + kBottomRowGap;
    Rect attach_btn{card.x + kCardPadX - 5.f, row_y, kBottomRowH, kBottomRowH};
    r.draw_icon(IconId::Plus, attach_btn.inset(7.f), tk.text_tertiary);
    ctx.add_hit(attach_btn, HitKind::ComposerAttach);

    const bool running = rt && rt->running;
    Rect send_btn{card.x + card.w - 10.f - kBottomRowH, row_y, kBottomRowH, kBottomRowH};
    Rect mic_btn{send_btn.x - 6.f - kBottomRowH, row_y, kBottomRowH, kBottomRowH};
    r.draw_icon(IconId::Mic, mic_btn.inset(6.5f), tk.text_tertiary);
    ctx.add_hit(mic_btn, HitKind::ComposerMic);
    if (running) {
        r.push_quad(send_btn, tk.accent, kBottomRowH * 0.5f);
        r.draw_icon(IconId::StopSquare, send_btn.inset(8.f), Color::rgba(1.f, 1.f, 1.f, 0.95f));
        ctx.add_hit(send_btn, HitKind::ComposerStop);
    } else {
        const bool has_text = !trim_copy(c.text).empty();
        r.push_quad(send_btn, has_text ? tk.btn_primary_bg : tk.btn_secondary_bg,
                    kBottomRowH * 0.5f);
        r.draw_icon(IconId::SendUp, send_btn.inset(7.f),
                    has_text ? tk.btn_primary_fg : tk.text_tertiary);
        ctx.add_hit(send_btn, HitKind::ComposerSend);
    }

    // --- Permission banner (docked above the card) ---
    if (!ctx.banner_rect.empty() && rt && rt->pending_permission.has_value()) {
        render_permission_banner(r, ctx, *rt->pending_permission);
    }

    render_control_strip(r, ctx);
}

void render_composer_overlays(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    (void)bounds;
    ComposerState& c = ctx.composer;
    if (c.at_open && !c.at_candidates.empty()) {
        render_at_popup(r, ctx);
    } else if (c.slash_open && !c.slash_matches.empty()) {
        render_slash_popup(r, ctx);
    }
}

// ---------------------------------------------------------------------------
// Text input / IME
// ---------------------------------------------------------------------------

void composer_insert_text(ChatCtx& ctx, std::string_view text) {
    ComposerState& c = ctx.composer;
    if (text.empty()) return;
    const auto sel = c.selection();
    if (c.has_selection && sel.first < sel.second) {
        c.text.replace(sel.first, sel.second - sel.first, text);
        c.cursor = sel.first + text.size();
        c.clear_selection();
    } else {
        c.text.insert(c.cursor, text);
        c.cursor += text.size();
    }
    c.hist_pos = std::string::npos;
    update_popups(ctx);
}

bool composer_handle_text(ChatCtx& ctx, const InputEvent& ev) {
    ComposerState& c = ctx.composer;
    if (!c.focused) return false;
    switch (ev.type) {
        case InputEvent::Type::TextInput:
            // Committed text; any marked string was never part of `text`.
            c.marked.clear();
            c.ime_active = false;
            composer_insert_text(ctx, ev.text);
            return true;
        case InputEvent::Type::ImeMarkedText:
            c.marked = ev.text;
            c.ime_active = true;
            return true;
        case InputEvent::Type::ImeUnmark:
            if (c.ime_active && !c.marked.empty()) {
                const size_t at = c.cursor;
                c.text.insert(at, c.marked);
                c.cursor = at + c.marked.size();
                c.hist_pos = std::string::npos;
            }
            c.marked.clear();
            c.ime_active = false;
            update_popups(ctx);
            return true;
        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// Key handling
// ---------------------------------------------------------------------------

bool composer_handle_key(ChatCtx& ctx, const InputEvent& ev) {
    ComposerState& c = ctx.composer;
    const Modifiers& m = ev.mods;

    // Popup navigation first.
    if (c.at_open || c.slash_open) {
        switch (ev.key) {
            case KeyCode::Up:
                if (c.at_open) {
                    if (!c.at_candidates.empty())
                        c.at_index = (c.at_index + c.at_candidates.size() - 1) % c.at_candidates.size();
                } else if (!c.slash_matches.empty()) {
                    c.slash_index = (c.slash_index + c.slash_matches.size() - 1) % c.slash_matches.size();
                }
                return true;
            case KeyCode::Down:
                if (c.at_open) {
                    if (!c.at_candidates.empty())
                        c.at_index = (c.at_index + 1) % c.at_candidates.size();
                } else if (!c.slash_matches.empty()) {
                    c.slash_index = (c.slash_index + 1) % c.slash_matches.size();
                }
                return true;
            case KeyCode::Tab:
                if (c.at_open && !c.at_candidates.empty())
                    accept_at_candidate(ctx, c.at_candidates[c.at_index]);
                else if (c.slash_open && !c.slash_matches.empty())
                    accept_slash(ctx, c.slash_index);
                return true;
            case KeyCode::Enter:
                if (m.shift || m.alt) break;  // newline, fall through to editing
                if (c.at_open && !c.at_candidates.empty())
                    accept_at_candidate(ctx, c.at_candidates[c.at_index]);
                else if (c.slash_open && !c.slash_matches.empty())
                    accept_slash(ctx, c.slash_index);
                return true;
            case KeyCode::Escape:
                c.at_open = false;
                c.slash_open = false;
                return true;
            default:
                break;
        }
    }

    // While composing, the IME owns every key (Escape cancels the composition).
    if (c.ime_active) {
        if (ev.key == KeyCode::Escape) {
            c.marked.clear();
            c.ime_active = false;
        }
        return true;
    }

    if (m.cmd) {
        switch (ev.key) {
            case KeyCode::Char:
                switch (ev.codepoint) {
                    case 'a':
                        c.sel_anchor = 0;
                        c.cursor = c.text.size();
                        c.has_selection = !c.text.empty();
                        return true;
                    case 'c': {
                        const auto sel = c.selection();
                        if (sel.first < sel.second && ctx.state.window)
                            ctx.state.window->clipboard_set(c.text.substr(sel.first, sel.second - sel.first));
                        return true;
                    }
                    case 'x': {
                        const auto sel = c.selection();
                        if (sel.first < sel.second) {
                            if (ctx.state.window)
                                ctx.state.window->clipboard_set(
                                    c.text.substr(sel.first, sel.second - sel.first));
                            delete_range(ctx, sel.first, sel.second);
                        }
                        return true;
                    }
                    case 'v': {
                        if (ctx.state.window) {
                            std::string clip = ctx.state.window->clipboard_get();
                            if (!clip.empty()) composer_insert_text(ctx, clip);
                        }
                        return true;
                    }
                    default:
                        return false;  // leave other Cmd shortcuts to the shell
                }
            case KeyCode::Backspace:
                delete_range(ctx, logical_line_start(c.text, c.cursor), c.cursor);
                return true;
            case KeyCode::Left:
                c.cursor = logical_line_start(c.text, c.cursor);
                c.clear_selection();
                return true;
            case KeyCode::Right:
                c.cursor = logical_line_end(c.text, c.cursor);
                c.clear_selection();
                return true;
            case KeyCode::Up:
                c.cursor = 0;
                c.clear_selection();
                return true;
            case KeyCode::Down:
                c.cursor = c.text.size();
                c.clear_selection();
                return true;
            default:
                return false;
        }
    }
    if (m.ctrl) return false;

    switch (ev.key) {
        case KeyCode::Enter:
            if (m.shift || m.alt) composer_insert_text(ctx, "\n");
            else composer_send(ctx);
            return true;
        case KeyCode::Backspace: {
            const auto sel = c.selection();
            if (c.has_selection && sel.first < sel.second) {
                delete_range(ctx, sel.first, sel.second);
            } else if (c.cursor > 0) {
                delete_range(ctx, utf8_prev(c.text, c.cursor), c.cursor);
            }
            return true;
        }
        case KeyCode::Delete: {
            const auto sel = c.selection();
            if (c.has_selection && sel.first < sel.second) {
                delete_range(ctx, sel.first, sel.second);
            } else if (c.cursor < c.text.size()) {
                delete_range(ctx, c.cursor, utf8_next(c.text, c.cursor));
            }
            return true;
        }
        case KeyCode::Left:
            move_horizontal(ctx, -1, m.shift);
            return true;
        case KeyCode::Right:
            move_horizontal(ctx, 1, m.shift);
            return true;
        case KeyCode::Up:
            move_vertical(ctx, -1, m.shift);
            return true;
        case KeyCode::Down:
            move_vertical(ctx, 1, m.shift);
            return true;
        case KeyCode::Home:
            if (m.shift && !c.has_selection) {
                c.sel_anchor = c.cursor;
                c.has_selection = true;
            }
            c.cursor = c.visual_lines.empty() ? logical_line_start(c.text, c.cursor)
                                              : c.visual_lines[line_index_for_offset(c, c.cursor)].start;
            if (!m.shift) c.clear_selection();
            return true;
        case KeyCode::End:
            if (m.shift && !c.has_selection) {
                c.sel_anchor = c.cursor;
                c.has_selection = true;
            }
            c.cursor = c.visual_lines.empty() ? logical_line_end(c.text, c.cursor)
                                              : c.visual_lines[line_index_for_offset(c, c.cursor)].end;
            if (!m.shift) c.clear_selection();
            return true;
        case KeyCode::Tab:
            return true;  // popups handled above; otherwise a no-op
        case KeyCode::Escape:
            if (c.has_selection) {
                c.clear_selection();
                return true;
            }
            return false;
        case KeyCode::Char:
        case KeyCode::Space:
            // Printable input arrives via TextInput; consume the key so the
            // shell does not treat it as a shortcut while composing.
            return true;
        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// Send / slash commands
// ---------------------------------------------------------------------------

void composer_send(ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    std::string text = trim_copy(c.text);
    if (text.empty()) return;
    if (c.history.empty() || c.history.back() != text) c.history.push_back(text);
    if (c.history.size() > 100) c.history.erase(c.history.begin());
    c.text.clear();
    c.cursor = 0;
    c.clear_selection();
    c.marked.clear();
    c.ime_active = false;
    c.hist_pos = std::string::npos;
    c.at_open = false;
    c.slash_open = false;
    ctx.stick_bottom = true;
    ctx.state.send_user_prompt(text);
}

void run_slash_command(ChatCtx& ctx, const std::string& cmd) {
    AppState& st = ctx.state;
    if (cmd == "help") {
        st.shortcuts_modal_open = true;
        return;
    }
    if (cmd == "new" || cmd == "clear") {
        std::string id = st.create_new_thread(st.active_cwd);
        if (!id.empty()) st.open_thread(id);
        return;
    }
    if (cmd == "fork") {
        auto rt = st.active_runtime();
        if (!rt) return;
        auto forked = st.store->fork_session(rt->session_id);
        if (forked.ok) {
            st.open_thread(forked.value().id);
        } else {
            st.push_toast("Fork failed", forked.err, true);
        }
        return;
    }
    if (cmd == "plan") {
        st.set_active_mode(PermissionMode::Plan);
        return;
    }
    if (cmd == "full") {
        st.set_active_mode(PermissionMode::Full);
        return;
    }
    if (cmd == "ask") {
        st.set_active_mode(PermissionMode::Ask);
        return;
    }
    if (cmd == "readonly") {
        st.set_active_mode(PermissionMode::ReadOnly);
        return;
    }
    if (cmd == "model") {
        st.model_picker_open = true;
        return;
    }
    if (cmd == "compact") {
        run_compact(ctx);
        return;
    }
}

// ---------------------------------------------------------------------------
// Hit-region dispatch wrappers (used by chat_view.cpp)
// ---------------------------------------------------------------------------

void composer_focus_click(ChatCtx& ctx, Point pos) {
    ComposerState& c = ctx.composer;
    c.focused = true;
    if (c.visual_lines.empty()) return;
    if (pos.y < c.text_y - 6.f || pos.y > c.text_y + c.view_h + 6.f) return;  // focus only
    float ly = pos.y - c.text_y + c.scroll;
    size_t li = static_cast<size_t>(ly / c.line_h);
    if (li >= c.visual_lines.size()) li = c.visual_lines.size() - 1;
    c.cursor = closest_offset_in_line(c, li, pos.x - c.text_x);
    c.clear_selection();
    update_popups(ctx);
}

void composer_accept_at(ChatCtx& ctx, const std::string& path) {
    accept_at_candidate(ctx, path);
}

void composer_accept_slash(ChatCtx& ctx, size_t match_pos) {
    accept_slash(ctx, match_pos);
}

}  // namespace greencode::ui::chat
