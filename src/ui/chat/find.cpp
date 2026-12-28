#include "internal.hpp"

#include <tuple>

// Find in thread: matches over the message text, stepping between them, and the
// panel in the corner. Drawing the marks lives with the text (markdown.cpp).

namespace greencode::ui::chat {
namespace {

constexpr float kFindW = 320.f;
constexpr float kFindRowH = 44.f;
constexpr float kFindBtn = 28.f;

// shortcut: ASCII-only case folding, use Unicode folding if other alphabets matter.
std::string fold_case(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

auto match_place(const FindMatch& m) { return std::tuple(m.turn, m.block, m.cell); }

void query_changed(ChatCtx& ctx) {
    ctx.find.active = 0;
    ctx.find.jump = true;
}

}  // namespace

std::span<const FindMatch> find_matches_in(const ChatCtx& ctx, size_t turn, size_t block, size_t cell) {
    if (!ctx.find.open || turn == std::string::npos) return {};
    struct Before {
        bool operator()(const FindMatch& m, const std::tuple<size_t, size_t, size_t>& p) const { return match_place(m) < p; }
        bool operator()(const std::tuple<size_t, size_t, size_t>& p, const FindMatch& m) const { return p < match_place(m); }
    };
    const auto [lo, hi] = std::equal_range(ctx.find.matches.begin(), ctx.find.matches.end(),
                                           std::tuple(turn, block, cell), Before{});
    return {lo, hi};
}

void find_update(ChatCtx& ctx) {
    FindState& f = ctx.find;
    const std::string needle = fold_case(trim_copy(f.query));
    uint64_t key = fnv1a(needle);
    for (const TurnLayout& L : ctx.turn_layouts) key = (key ^ L.hash) * 1099511628211ull;
    if (key == f.key) return;
    f.key = key;
    f.matches.clear();
    if (needle.empty()) return;
    for (size_t turn = 0; turn < ctx.turn_layouts.size(); ++turn) {
        const TurnLayout& L = ctx.turn_layouts[turn];
        auto search = [&](std::string_view text, size_t block, size_t cell) {
            const std::string hay = fold_case(text);
            for (size_t at = hay.find(needle); at != std::string::npos; at = hay.find(needle, at + needle.size()))
                f.matches.push_back({turn, block, cell, at, at + needle.size()});
        };
        const std::vector<MdBlock>& blocks = L.text_cache.blocks;
        for (size_t bi = 0; bi < blocks.size() && bi < L.geoms.size(); ++bi) {
            const BlockGeom& g = L.geoms[bi];
            if (blocks[bi].kind == MdBlockKind::CodeBlock) search(blocks[bi].code, bi, 0);
            else if (blocks[bi].kind != MdBlockKind::Table) search(g.plain, bi, 0);
            size_t cell = 0;
            for (const auto& row : g.cells)
                for (const BlockGeom& c : row) search(c.plain, bi, ++cell);
        }
    }
    f.active = std::min(f.active, f.matches.empty() ? 0 : f.matches.size() - 1);
}

void find_open(ChatCtx& ctx) {
    FindState& f = ctx.find;
    if (!f.open) f.key = 0;
    if (ctx.transcript_has_selection) {  // look for what is selected
        const std::string picked = trim_copy(transcript_selected_text(ctx));
        if (!picked.empty() && picked.size() <= 200 && picked.find('\n') == std::string::npos) {
            f.query = picked;
            query_changed(ctx);
        }
    }
    f.open = f.focused = true;
    ctx.composer.focused = false;
}

void find_close(ChatCtx& ctx) {
    ctx.find.open = ctx.find.focused = false;
    ctx.find.marked.clear();
    ctx.composer.focused = true;
}

void find_step(ChatCtx& ctx, int dir) {
    FindState& f = ctx.find;
    const size_t n = f.matches.size();
    if (n == 0) return;
    f.active = (f.active + (dir > 0 ? 1 : n - 1)) % n;
    f.jump = true;
}

bool find_handle_key(ChatCtx& ctx, const InputEvent& ev) {
    FindState& f = ctx.find;
    if (ev.key == KeyCode::Escape) {
        find_close(ctx);
        return true;
    }
    if (ev.key == KeyCode::Enter) {
        if (f.marked.empty()) find_step(ctx, ev.mods.shift ? -1 : 1);  // an IME owns Enter
        return true;
    }
    if (ev.key == KeyCode::Backspace) {
        if (f.query.empty() || !f.marked.empty()) return true;
        if (ev.mods.cmd || ev.mods.alt) f.query.clear();
        else f.query.resize(utf8_prev(f.query, f.query.size()));
        query_changed(ctx);
        return true;
    }
    if (ev.mods.cmd && ev.key == KeyCode::Char && ev.codepoint == 'v') {
        std::string text = ctx.state.window ? ctx.state.window->clipboard_get() : std::string();
        text.resize(std::min(text.find('\n'), text.size()));
        if (!text.empty()) {
            f.query += text;
            query_changed(ctx);
        }
        return true;
    }
    return false;
}

void find_handle_text(ChatCtx& ctx, const InputEvent& ev) {
    FindState& f = ctx.find;
    if (ev.type == InputEvent::Type::ImeMarkedText) {
        f.marked = ev.text;
        return;
    }
    const std::string added = ev.type == InputEvent::Type::ImeUnmark ? f.marked : ev.text;
    f.marked.clear();
    if (added.empty()) return;
    f.query += added;
    query_changed(ctx);
}

void render_find_bar(IRenderer& r, ChatCtx& ctx, Rect area) {
    FindState& f = ctx.find;
    f.appear.sync(f.open);
    f.rect = Rect{};
    if (!f.open) return;
    const Theme& tk = r.theme();
    const FadeSlide layer(r, appear_progress(r, f.appear, 0x0A11F14Dull, 28.f), 0.f, -6.f);
    const bool results = !trim_copy(f.query).empty();
    const float w = std::min(kFindW, area.w - 24.f);
    f.rect = Rect{area.right() - 12.f - w, area.y + 12.f, w, kFindRowH * (results ? 2.f : 1.f)};
    const Rect box = f.rect;
    r.push_popover(box, 22.f, 14.f);
    ctx.add_hit(box, HitKind::FindField);

    const float cy = box.y + kFindRowH * 0.5f;
    r.draw_icon(IconId::Search, Rect{box.x + 16.f, cy - 8.f, 16.f, 16.f}, tk.text_secondary);
    auto button = [&](Rect rc, IconId icon, HitKind kind, bool enabled) {
        const bool hov = enabled && rc.contains(ctx.mouse);
        if (hov) r.push_quad(rc, tk.list_hover, 8.f);
        r.draw_icon(icon, rc.inset(7.f), (hov ? tk.foreground : tk.text_secondary).mul_alpha(enabled ? 1.f : 0.4f));
        if (enabled) ctx.add_hit(rc, kind);
    };
    const Rect close{box.right() - 10.f - kFindBtn, cy - kFindBtn * 0.5f, kFindBtn, kFindBtn};
    button(close, IconId::Close, HitKind::FindClose, true);
    r.push_quad(Rect{close.x - 8.f, cy - 10.f, 1.f, 20.f}, tk.border);

    // The text keeps its end in view, where typing happens.
    const float size = metrics::TEXT_UI;
    const Rect field{box.x + 42.f, box.y, close.x - 18.f - (box.x + 42.f), kFindRowH};
    const std::string shown = f.query + f.marked;
    const float tw = text_width(r, shown, size);
    const float tx = field.x - std::max(0.f, tw + 2.f - field.w);
    const float nat = nat_line_h(r, size);
    r.push_clip(field);
    if (shown.empty()) {
        draw_text(r, tr(ctx.state, "Search chat", "チャットを検索"), tx, cy - nat * 0.5f, size, tk.text_tertiary);
    } else {
        draw_text(r, shown, tx, cy - nat * 0.5f, size, tk.foreground);
    }
    if (!f.marked.empty()) {
        const float mx = tx + text_width(r, f.query, size);
        r.push_quad(Rect{mx, cy + nat * 0.5f, tx + tw - mx, 1.f}, tk.foreground);
    }
    if (f.focused) {
        const Rect caret{tx + tw + 0.5f, cy - 8.f, 1.5f, 16.f};
        r.push_quad(caret, tk.foreground);
        if (ctx.state.window) ctx.state.window->set_ime_rect(caret);
    }
    r.pop_clip();

    if (!results) return;
    const float ry = box.y + kFindRowH;
    r.push_quad(Rect{box.x, ry, box.w, 1.f}, tk.border);
    const float by = ry + (kFindRowH - kFindBtn) * 0.5f;
    const size_t n = f.matches.size();
    button(Rect{box.x + 12.f, by, kFindBtn, kFindBtn}, IconId::ChevronUp, HitKind::FindPrev, n > 0);
    button(Rect{box.x + 12.f + kFindBtn + 4.f, by, kFindBtn, kFindBtn}, IconId::ChevronDown, HitKind::FindNext, n > 0);
    const std::string count = n == 0 ? std::string(tr(ctx.state, "No results", "結果なし"))
                                     : std::to_string(f.active + 1) + " / " + std::to_string(n);
    draw_text(r, count, box.right() - 16.f - text_width(r, count, metrics::TEXT_UI_SM),
              ry + (kFindRowH - nat_line_h(r, metrics::TEXT_UI_SM)) * 0.5f, metrics::TEXT_UI_SM, tk.text_secondary);
}

}  // namespace greencode::ui::chat
