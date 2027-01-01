#include "internal.hpp"

#include "greencode/core/side_chat.hpp"

// Transcript text selection: hit-testing, highlight range queries, and copy
// extraction. All selection state lives in content space (SelPoint), so it
// survives scrolling and append-only streaming; screen geometry is only
// consulted while hit-testing, mirroring render_transcript/render_turn.

namespace greencode::ui::chat {

namespace {

size_t line_index_at(const std::vector<LineGeom>& lines, float y_rel) {
    if (lines.empty()) return 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (y_rel < lines[i].y + lines[i].h) return i;
    }
    return lines.size() - 1;
}

// Byte offset within `text` for a single-font line list (user messages,
// error annotations, code blocks), clamped to the line extremes.
// When out_rect is set, receives the hit line's screen rect.
size_t hit_single_font_lines(IRenderer& r, const std::vector<LineGeom>& lines,
                             const std::string& text, float size, FontStyle style,
                             float x_rel, float y_rel, float screen_x,
                             float screen_y_base, Rect* out_rect) {
    if (lines.empty()) return 0;
    const size_t li = line_index_at(lines, y_rel);
    const LineGeom& ln = lines[li];
    const std::string_view piece(text.data() + ln.start, ln.end - ln.start);
    if (out_rect) {
        *out_rect = Rect{screen_x, screen_y_base + ln.y,
                         text_width(r, piece, size, style), ln.h};
    }
    if (y_rel < ln.y) return ln.start;
    if (y_rel >= ln.y + ln.h) return ln.end;
    if (x_rel <= 0.f) return ln.start;
    return ln.start + r.char_offset_at_x(piece, size, style, x_rel);
}

std::optional<SelPoint> hit_turn(ChatCtx& ctx, IRenderer& r, size_t idx, const TurnLayout& L,
                                 const TranscriptTurn& t, Point origin, float col_w, Point pos,
                                 Rect* out_rect) {
    if (t.kind == TranscriptTurn::Kind::User) {
        origin = {origin.x + col_w - L.user_card_w + kUserPadX, origin.y + kUserPadY + L.user_images_h};
        if (pos.y >= origin.y + L.user_text_h) return std::nullopt;  // folded text, the footer
    }

    // Assistant turn, in visual order: work log, blocks, error.
    if (L.worklog_h > 0.f && pos.y >= origin.y + L.worklog_y &&
        pos.y < origin.y + L.worklog_y + L.worklog_h) {
        return std::nullopt;  // interactive rows, never a selection target
    }
    if (L.subagents_y >= 0.f && pos.y >= origin.y + L.subagents_y &&
        pos.y < origin.y + L.subagents_y + L.subagents_h) {
        return std::nullopt;  // interactive subagent cards, never a selection target
    }

    const std::vector<MdBlock>& blocks = L.text_cache.blocks;
    const size_t count = std::min(blocks.size(), L.geoms.size());
    for (size_t bi = 0; bi < count; ++bi) {
        const BlockGeom& g = L.geoms[bi];
        const float by = origin.y + g.y;
        if (pos.y >= by + g.h) continue;  // a gap belongs to the block below it
        const MdBlock& b = blocks[bi];
        if (b.kind == MdBlockKind::CodeBlock) {
            const size_t off = hit_single_font_lines(r, g.code_lines, b.code, g.font_size,
                                                     FontStyle::Mono,
                                                     pos.x - (origin.x + g.text_x) + code_scroll_x(ctx, b.code, code_max_scroll(g)),
                                                     pos.y - by, origin.x + g.text_x, by, out_rect);
            return SelPoint{idx, SelSection::Block, bi, off};
        }
        if (b.kind == MdBlockKind::HorizontalRule) {
            return std::nullopt;
        }
        if (b.kind == MdBlockKind::Table) {
            if (g.cells.empty() || g.col_x.size() < 2 || g.row_y.size() < 2) return std::nullopt;
            const float ty = pos.y - by;
            size_t row = 0;
            for (size_t ri = 0; ri + 1 < g.row_y.size() && ri < g.cells.size(); ++ri) {
                if (ty >= g.row_y[ri]) row = ri;
            }
            const float tx = pos.x - origin.x;
            size_t col = 0;
            for (size_t ci = 0; ci + 1 < g.col_x.size() && ci < g.cells[row].size(); ++ci) {
                if (tx >= g.col_x[ci]) col = ci;
            }
            constexpr float kSelCellPadX = 16.f;
            constexpr float kSelCellPadY = 7.2f;
            const float pad_x = col > 0 ? kSelCellPadX : 0.f;
            const float pad_y = row > 0 ? kSelCellPadY : 0.f;
            const BlockGeom& cell = g.cells[row][col];
            const MdBlock& cell_blk = b.rows[row][col];
            const float cx = origin.x + g.col_x[col] + pad_x + cell.text_x;
            const float cy = by + g.row_y[row] + pad_y;
            const size_t base_off = (row < g.cell_plain_off.size() && col < g.cell_plain_off[row].size())
                                        ? g.cell_plain_off[row][col]
                                        : 0;
            if (cell.lines.empty()) {
                return SelPoint{idx, SelSection::Block, bi, base_off};
            }
            const float y_rel = pos.y - cy;
            const size_t li = line_index_at(cell.lines, y_rel);
            const LineGeom& ln = cell.lines[li];
            if (out_rect) {
                const std::string_view piece(cell.plain.data() + ln.start, ln.end - ln.start);
                *out_rect = Rect{cx, cy + ln.y,
                                 text_width(r, piece, cell.font_size, FontStyle::Ui), ln.h};
            }
            size_t off = ln.end;
            if (y_rel < ln.y) off = ln.start;
            else if (y_rel < ln.y + ln.h) off = text_block_hit_offset(r, cell_blk, cell, ln, pos.x - cx);
            return SelPoint{idx, SelSection::Block, bi, base_off + off};
        }
        const float y_rel = pos.y - by;
        const size_t li = line_index_at(g.lines, y_rel);
        const LineGeom& ln = g.lines[li];
        if (out_rect) {
            const std::string_view piece(g.plain.data() + ln.start, ln.end - ln.start);
            *out_rect = Rect{origin.x + g.text_x, by + ln.y,
                             text_width(r, piece, g.font_size, FontStyle::Ui), ln.h};
        }
        size_t off = ln.end;
        if (y_rel < ln.y) {
            off = ln.start;
        } else if (y_rel < ln.y + ln.h) {
            off = text_block_hit_offset(r, b, g, ln, pos.x - (origin.x + g.text_x));
        }
        return SelPoint{idx, SelSection::Block, bi, off};
    }

    if (L.edited_files_y >= 0.f && pos.y >= origin.y + L.edited_files_y &&
        pos.y < origin.y + L.edited_files_y + L.edited_files_h) {
        return std::nullopt;  // interactive card, never a selection target
    }
    if (L.error_y >= 0.f && pos.y >= origin.y + L.error_y &&
        pos.y < origin.y + L.error_y + L.error_h) {
        const float text_top = origin.y + L.error_y + kErrorPad;
        const size_t off = hit_single_font_lines(r, L.error_lines, t.error, metrics::TEXT_CHAT_SM,
                                                 FontStyle::Ui,
                                                 pos.x - (origin.x + kErrorPad + 18.f),
                                                 pos.y - text_top, origin.x + kErrorPad + 18.f,
                                                 text_top, out_rect);
        return SelPoint{idx, SelSection::Error, 0, off};
    }
    return std::nullopt;
}

}  // namespace

void transcript_clear_selection(ChatCtx& ctx) {
    ctx.transcript_selecting = false;
    ctx.transcript_has_selection = false;
    ctx.transcript_sel_anchor = SelPoint{};
    ctx.transcript_sel_focus = SelPoint{};
    ctx.transcript_sel_session.clear();
}

bool transcript_selection_valid(ChatCtx& ctx) {
    if (!ctx.transcript_has_selection && !ctx.transcript_selecting) return false;
    auto rt = ctx.state.active_runtime();
    const size_t n = rt ? rt->turns.size() : 0;
    const bool session_ok = !ctx.transcript_sel_session.empty() &&
                            ctx.transcript_sel_session == ctx.layout_session;
    const bool turns_ok = ctx.transcript_sel_anchor.turn < n &&
                          ctx.transcript_sel_focus.turn < n && ctx.turn_layouts.size() >= n;
    if (!session_ok || !turns_ok) {
        transcript_clear_selection(ctx);
        return false;
    }
    return true;
}

std::optional<SelPoint> transcript_hit_test(ChatCtx& ctx, Point pos, Rect* focus_line_rect) {
    if (focus_line_rect) *focus_line_rect = Rect{};
    if (!ctx.renderer) return std::nullopt;
    auto rt = ctx.state.active_runtime();
    if (!rt || rt->turns.empty()) return std::nullopt;
    const Rect area = ctx.transcript_rect;
    if (area.empty()) return std::nullopt;
    const size_t n = rt->turns.size();
    if (ctx.turn_layouts.size() < n) return std::nullopt;
    IRenderer& r = *ctx.renderer;

    float col_w = std::min(kColumnMax, area.w - 48.f);
    if (col_w < 240.f) col_w = std::max(120.f, area.w - 24.f);
    const float col_x = area.x + (area.w - col_w) * 0.5f;

    // First/last selectable caret of a turn, for clamping outside content.
    auto edge = [&](size_t idx, bool start) -> std::optional<SelPoint> {
        ensure_turn_hydrated(ctx, idx);
        const TurnLayout& L = ctx.turn_layouts[idx];
        const TranscriptTurn& t = rt->turns[idx];
        const std::vector<MdBlock>& blocks = L.text_cache.blocks;
        const size_t count = std::min(blocks.size(), L.geoms.size());
        if (start) {
            for (size_t bi = 0; bi < count; ++bi) {
                if (blocks[bi].kind == MdBlockKind::HorizontalRule) continue;
                return SelPoint{idx, SelSection::Block, bi, 0};
            }
            if (L.error_y >= 0.f) return SelPoint{idx, SelSection::Error, 0, 0};
            return std::nullopt;
        }
        if (L.error_y >= 0.f) return SelPoint{idx, SelSection::Error, 0, t.error.size()};
        for (size_t bi = count; bi-- > 0;) {
            const MdBlock& b = blocks[bi];
            if (b.kind == MdBlockKind::HorizontalRule) continue;
            const size_t len = b.kind == MdBlockKind::CodeBlock ? b.code.size()
                                                                : L.geoms[bi].plain.size();
            return SelPoint{idx, SelSection::Block, bi, len};
        }
        return std::nullopt;
    };

    float y = area.y + kContentPadTop - ctx.scroll_y;
    for (size_t i = 0; i < n; ++i) {
        const TurnLayout& L = ctx.turn_layouts[i];
        if (!L.valid) return std::nullopt;
        if (pos.y >= y && pos.y < y + L.height) {
            ensure_turn_hydrated(ctx, i);
            return hit_turn(ctx, r, i, ctx.turn_layouts[i], rt->turns[i], Point{col_x, y}, col_w,
                            pos, focus_line_rect);
        }
        y += L.height + kTurnGap;
    }
    if (pos.y < area.y + kContentPadTop - ctx.scroll_y) return edge(0, true);
    return edge(n - 1, false);
}

void transcript_select_word(ChatCtx& ctx, Point pos, bool whole_line) {
    const auto pt = transcript_hit_test(ctx, pos, &ctx.transcript_sel_focus_rect);
    if (!pt) return;
    ensure_turn_hydrated(ctx, pt->turn);
    const TurnLayout& L = ctx.turn_layouts[pt->turn];
    const std::string& text = pt->section == SelSection::Error ? ctx.state.active_runtime()->turns[pt->turn].error
                              : L.text_cache.blocks[pt->block].kind == MdBlockKind::CodeBlock
                                  ? L.text_cache.blocks[pt->block].code
                                  : L.geoms[pt->block].plain;
    auto stop = [&](char c) { return whole_line ? c == '\n' : word_break_char(c); };
    SelPoint a = *pt, b = *pt;
    for (size_t p = utf8_prev(text, a.off); a.off > 0 && !stop(text[p]); p = utf8_prev(text, p)) a.off = p;
    while (b.off < text.size() && !stop(text[b.off])) b.off = utf8_next(text, b.off);
    ctx.transcript_sel_anchor = a;
    ctx.transcript_sel_focus = b;
    ctx.transcript_has_selection = !(a == b);
    ctx.transcript_selecting = false;
    ctx.transcript_sel_session = ctx.layout_session;
}

bool sel_subrange(const ChatCtx& ctx, size_t turn, SelSection section, size_t block,
                  size_t ps, size_t pe, size_t& s, size_t& e) {
    if (!ctx.transcript_has_selection) return false;
    SelPoint a = ctx.transcript_sel_anchor;
    SelPoint b = ctx.transcript_sel_focus;
    if (b < a) std::swap(a, b);
    const SelPoint lo{turn, section, block, ps};
    const SelPoint hi{turn, section, block, pe};
    const SelPoint ss = (a < lo) ? lo : a;  // max(a, lo)
    const SelPoint ee = (hi < b) ? hi : b;  // min(b, hi)
    if (!(ss < ee)) return false;
    // Offsets are only meaningful when both endpoints lie in this container.
    if (ss.turn != turn || ss.section != section || ss.block != block) return false;
    if (ee.turn != turn || ee.section != section || ee.block != block) return false;
    s = ss.off;
    e = ee.off;
    return s < e;
}

std::string transcript_selected_text(ChatCtx& ctx) {
    if (!transcript_selection_valid(ctx)) return "";
    auto rt = ctx.state.active_runtime();
    if (!rt) return "";
    SelPoint a = ctx.transcript_sel_anchor;
    SelPoint b = ctx.transcript_sel_focus;
    if (b < a) std::swap(a, b);

    std::string out;
    for (size_t turn = a.turn; turn <= b.turn && turn < rt->turns.size(); ++turn) {
        const TranscriptTurn& t = rt->turns[turn];
        ensure_turn_hydrated(ctx, turn);
        const TurnLayout& L = ctx.turn_layouts[turn];
        struct Container {
            SelSection section;
            size_t block;
            std::string_view text;
        };
        std::vector<Container> containers;
        const std::vector<MdBlock>& blocks = L.text_cache.blocks;
        const size_t count = std::min(blocks.size(), L.geoms.size());
        for (size_t bi = 0; bi < count; ++bi) {
            const MdBlock& blk = blocks[bi];
            if (blk.kind == MdBlockKind::HorizontalRule) continue;
            containers.push_back({SelSection::Block, bi, blk.kind == MdBlockKind::CodeBlock
                                                             ? std::string_view(blk.code)
                                                             : std::string_view(L.geoms[bi].plain)});
        }
        if (L.error_y >= 0.f) {
            containers.push_back({SelSection::Error, 0, std::string_view(t.error)});
        }

        std::string turn_text;
        for (const Container& c : containers) {
            const SelPoint cstart{turn, c.section, c.block, 0};
            const SelPoint cend{turn, c.section, c.block, c.text.size()};
            if (!(cstart < b) || !(a < cend)) continue;  // no overlap with [a, b)
            size_t s = 0;
            size_t e = c.text.size();
            if (a.turn == turn && a.section == c.section && a.block == c.block) {
                s = std::min(a.off, c.text.size());
            }
            if (b.turn == turn && b.section == c.section && b.block == c.block) {
                e = std::min(b.off, c.text.size());
            }
            if (s >= e) continue;
            if (!turn_text.empty()) turn_text += '\n';
            turn_text.append(c.text.substr(s, e - s));
        }
        if (turn_text.empty()) continue;
        if (!out.empty()) out += "\n\n";
        out += turn_text;
    }
    return out;
}

bool quote_selection_into_composer(ChatCtx& ctx) {
    const std::string text = transcript_selected_text(ctx);
    if (text.empty()) return false;
    const std::string quoted = side_chat_quote(text);
    if (quoted.empty()) return false;
    ComposerState& c = ctx.composer;
    const auto sel = c.selection();
    // Start the quote on its own line and leave a blank line after it, so the
    // cursor lands where a comment would be typed.
    std::string insert;
    if (sel.first > 0 && c.text[sel.first - 1] != '\n') insert = "\n\n";
    insert += quoted;
    insert += "\n\n";
    composer_insert_text(ctx, insert);
    c.focused = true;
    transcript_clear_selection(ctx);
    ctx.transcript_sel_focus_rect = Rect{};
    if (ctx.state.window) ctx.state.window->request_redraw();
    return true;
}

void render_selection_menu(IRenderer& r, ChatCtx& ctx, Rect area) {
    const Theme& tk = r.theme();
    const float appear = appear_progress(r, ctx.selection_appear, 0x0A11CE06ull, 28.f);
    const FadeSlide layer(r, appear, 0.f, 3.f);
    const Rect anchor = ctx.transcript_sel_focus_rect;
    const float size = metrics::TEXT_UI_XS;
    const float btn_h = 24.f;
    const float pad_x = 10.f;
    const float pad = 5.f;
    const float gap = 4.f;
    const char* copy_lbl = tr(ctx.state, "Copy", "コピー");
    const char* quote_lbl = tr(ctx.state, "Quote", "引用");
    const float copy_w = text_width(r, copy_lbl, size, FontStyle::UiMedium) + 2.f * pad_x;
    const float quote_w = text_width(r, quote_lbl, size, FontStyle::UiMedium) + 2.f * pad_x;
    const float w = pad * 2.f + copy_w + gap + quote_w;
    const float h = btn_h + pad * 2.f;
    float x = anchor.x;
    float y = anchor.bottom() + 6.f;
    if (y + h > area.bottom() - 4.f) y = anchor.y - h - 6.f;  // flip above the line
    x = clampf(x, area.x + 4.f, std::max(area.x + 4.f, area.right() - w - 4.f));
    y = clampf(y, area.y + 4.f, std::max(area.y + 4.f, area.bottom() - h - 4.f));
    const Rect menu{x, y, w, h};
    ctx.sel_menu_rect = menu;
    r.push_popover(menu, 10.f, 10.f);
    const Rect copy_btn{x + pad, y + pad, copy_w, btn_h};
    const Rect quote_btn{copy_btn.right() + gap, y + pad, quote_w, btn_h};
    const float cht = r.animate_value(0x5E100001ull, copy_btn.contains(ctx.mouse) ? 1.f : 0.f, 22.f);
    const float qht = r.animate_value(0x5E100002ull, quote_btn.contains(ctx.mouse) ? 1.f : 0.f, 22.f);
    if (cht > 0.01f) r.push_quad(copy_btn, tk.list_hover.mul_alpha(cht), 6.f);
    r.push_quad(quote_btn, Color::mix(tk.foreground.with_alpha(0.07f), tk.list_active, qht),
                6.f, 0.5f, tk.border_light);
    const float nat = nat_line_h(r, size, FontStyle::UiMedium);
    const float copy_tw = text_width(r, copy_lbl, size, FontStyle::UiMedium);
    const float quote_tw = text_width(r, quote_lbl, size, FontStyle::UiMedium);
    draw_text(r, copy_lbl, copy_btn.x + (copy_btn.w - copy_tw) * 0.5f,
              copy_btn.y + (btn_h - nat) * 0.5f, size,
              Color::mix(tk.text_secondary, tk.foreground, cht), FontStyle::UiMedium);
    draw_text(r, quote_lbl, quote_btn.x + (quote_btn.w - quote_tw) * 0.5f,
              quote_btn.y + (btn_h - nat) * 0.5f, size, tk.foreground, FontStyle::UiMedium);
    ctx.add_hit(copy_btn, HitKind::SelMenuCopy);
    ctx.add_hit(quote_btn, HitKind::SelMenuQuote);
}

}  // namespace greencode::ui::chat
