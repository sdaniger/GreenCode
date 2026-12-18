#include "internal.hpp"

namespace greencode::ui::chat {
namespace {

constexpr float kStripH = 26.f;
constexpr float kCardH = 30.f;
constexpr float kCardGap = 3.f;
constexpr float kNoteGap = 6.f;
constexpr size_t kOutputMaxChars = 1600;
constexpr size_t kOutputMaxLines = 12;

uint64_t turn_duration_ms(const TranscriptTurn& t) {
    if (t.duration_ms > 0) return t.duration_ms;
    uint64_t started = 0;
    uint64_t finished = 0;
    for (const WorkLogEntry& e : t.work_logs) {
        if (e.started_ms > 0 && (started == 0 || e.started_ms < started)) started = e.started_ms;
        if (e.finished_ms > finished) finished = e.finished_ms;
    }
    if (started == 0) return 0;
    if (turn_any_running(t)) {
        uint64_t now = unix_time_ms();
        return now > started ? now - started : 0;
    }
    return finished > started ? finished - started : 0;
}

// Truncated, line-capped output preview shared by measure + render so both
// always agree on height.
std::string output_preview(const WorkLogEntry& e) {
    std::string out = e.output;
    if (out.size() > kOutputMaxChars) {
        size_t cap = kOutputMaxChars;
        while (cap > 0 && (static_cast<unsigned char>(out[cap]) & 0xC0) == 0x80) --cap;
        out.resize(cap);
        out += "\n...";
    }
    size_t lines = 1;
    for (char c : out) {
        if (c == '\n') ++lines;
    }
    if (lines > kOutputMaxLines) {
        // Keep the first kOutputMaxLines lines.
        size_t pos = 0;
        for (size_t i = 0; i < kOutputMaxLines; ++i) {
            size_t nl = out.find('\n', pos);
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        out.resize(pos);
        out += "...";
    }
    return out;
}

float output_preview_height(IRenderer& r, const std::string& preview) {
    float line_h = nat_line_h(r, metrics::TEXT_CHAT_SM, FontStyle::Mono) + 2.f;
    size_t lines = 1;
    for (char c : preview) {
        if (c == '\n') ++lines;
    }
    return static_cast<float>(lines) * line_h + 12.f;  // 6px padding top + bottom
}

void draw_status_icon(IRenderer& r, const WorkLogEntry& e, Rect box, float anim_t) {
    const Theme& tk = r.theme();
    if (e.running) {
        r.draw_icon(IconId::Spinner, box, tk.accent, anim_t * 7.f);
    } else if (e.is_error) {
        r.draw_icon(IconId::Close, box, tk.destructive);
    } else {
        r.draw_icon(IconId::Check, box, tk.success);
    }
}

}  // namespace

float measure_work_log(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, float col_w, TurnLayout& L) {
    L.notes.clear();
    if (t.work_logs.empty()) return 0.f;
    float h = kStripH;
    if (!t.work_logs_expanded && !L.worklog_live) return h;
    h += 4.f;
    for (const WorkLogEntry& e : t.work_logs) {
        if (e.note) {
            TurnLayout::Note& n = L.notes.emplace_back();
            for (const MdBlock& b : parse_markdown_cached(n.cache, e.summary)) {
                BlockGeom g = layout_block(r, b, col_w);
                g.y = n.h;
                n.h += g.h + block_gap_after(b.kind);
                n.geoms.push_back(std::move(g));
            }
            if (!n.cache.blocks.empty()) n.h -= block_gap_after(n.cache.blocks.back().kind);
            h += n.h + kNoteGap * 2.f;
            continue;
        }
        h += kCardH + kCardGap;
        if (ctx.expanded_outputs.count(e.id) != 0 && !e.output.empty()) {
            h += output_preview_height(r, output_preview(e)) + kCardGap;
        }
    }
    return h;
}

void render_work_log(IRenderer& r, ChatCtx& ctx, TranscriptTurn& t, const TurnLayout& L, size_t turn_idx,
                     Point origin, float col_w, Rect view) {
    if (t.work_logs.empty()) return;
    const Theme& tk = r.theme();
    const bool running = L.worklog_live || turn_any_running(t);
    const float strip_y = origin.y;

    // --- Summary strip: minimalist Synara row ------------------------------
    // Collapsed: "Worked for 2m 51s  ›" in muted 12.5px tertiary (no icon clutter).
    // Running: subtle spinner + "Working..." only.
    const bool strip_visible = !(strip_y + kStripH < view.y || strip_y > view.y + view.h);
    if (strip_visible) {
        const float summary_size = 12.5f;
        float x = origin.x + 2.f;
        float cy = strip_y + kStripH * 0.5f;

        if (running) {
            // Subtle spinner only while actively running.
            const float icon = 12.f;
            r.draw_icon(IconId::Spinner, Rect{x, cy - icon * 0.5f, icon, icon}, tk.text_tertiary,
                        ctx.anim_t * 7.f);
            x += icon + 6.f;
            const char* label = "Working...";
            draw_text(r, label, x, cy - nat_line_h(r, summary_size, FontStyle::Ui) * 0.5f,
                      summary_size, tk.text_tertiary, FontStyle::Ui);
            x += text_width(r, label, summary_size, FontStyle::Ui);
        } else {
            // Minimalist: just the duration text + chevron, no checkmark icon.
            std::string label = "Worked for " + format_duration_ms(turn_duration_ms(t));
            draw_text(r, label, x, cy - nat_line_h(r, summary_size, FontStyle::Ui) * 0.5f,
                      summary_size, tk.text_tertiary, FontStyle::Ui);
            x += text_width(r, label, summary_size, FontStyle::Ui);
        }

        // Chevron affordance (› when collapsed, ⌄ when expanded).
        const float chev = 11.f;
        x += 5.f;
        r.draw_icon(t.work_logs_expanded || L.worklog_live ? IconId::ChevronDown : IconId::ChevronRightSm,
                    Rect{x, cy - chev * 0.5f, chev, chev}, tk.text_tertiary);
        x += chev + 2.f;

        ctx.add_hit_clipped(Rect{origin.x - 4.f, strip_y, x - origin.x + 8.f, kStripH}, view,
                            HitKind::ToggleWorkLog, static_cast<uint32_t>(turn_idx));
    }

    if (!t.work_logs_expanded && !L.worklog_live) return;

    // --- Expanded narration + tool cards ------------------------------------
    float y = strip_y + kStripH + 4.f;
    size_t note_i = 0;
    for (const WorkLogEntry& e : t.work_logs) {
        if (e.note) {
            if (note_i >= L.notes.size()) break;  // layout predates this entry
            const TurnLayout::Note& n = L.notes[note_i++];
            y += kNoteGap;
            if (y + n.h >= view.y && y <= view.y + view.h) {
                const size_t count = std::min(n.cache.blocks.size(), n.geoms.size());
                for (size_t bi = 0; bi < count; ++bi)
                    render_block(r, ctx, n.cache.blocks[bi], n.geoms[bi], Point{origin.x, y + n.geoms[bi].y}, view);
            }
            y += n.h + kNoteGap;
            continue;
        }
        bool out_expanded = ctx.expanded_outputs.count(e.id) != 0 && !e.output.empty();
        float card_block_h = kCardH + (out_expanded ? output_preview_height(r, output_preview(e)) + kCardGap : 0.f);
        if (y + card_block_h >= view.y && y <= view.y + view.h) {
            Rect card{origin.x, y, col_w, kCardH};
            r.push_quad(card, tk.card_bg, metrics::RADIUS_MD, 1.f, tk.border);

            const float sicon = 13.f;
            draw_status_icon(r, e, Rect{card.x + 9.f, y + (kCardH - sicon) * 0.5f, sicon, sicon}, ctx.anim_t);

            float tx = card.x + 9.f + sicon + 8.f;
            float name_size = metrics::TEXT_CHAT_SM;
            // Right-side expand affordance when there is output to show.
            float right_reserve = 20.f;
            // ACP agents title tools with the whole command line; keep it inside the card.
            const std::string name = truncate_to_width(r, e.tool_name, name_size, FontStyle::Mono,
                                                       std::max(30.f, card.x + col_w - right_reserve - tx));
            draw_text(r, name, tx, y + (kCardH - nat_line_h(r, name_size, FontStyle::Mono)) * 0.5f,
                      name_size, tk.foreground, FontStyle::Mono);
            tx += text_width(r, name, name_size, FontStyle::Mono) + 10.f;

            if (out_expanded || !e.output.empty()) {
                const float ch = 10.f;
                r.draw_icon(out_expanded ? IconId::ChevronDown : IconId::ChevronRightSm,
                            Rect{card.x + col_w - 8.f - ch, y + (kCardH - ch) * 0.5f, ch, ch},
                            tk.text_tertiary);
            }
            // ACP titles often already name the target ("read: a.txt"); don't repeat it.
            if (!e.summary.empty() && e.tool_name.find(e.summary) == std::string::npos) {
                float avail = card.x + col_w - right_reserve - tx;
                if (avail > 30.f) {
                    std::string summ = truncate_to_width(r, e.summary, name_size, FontStyle::Ui, avail);
                    draw_text(r, summ, tx, y + (kCardH - nat_line_h(r, name_size, FontStyle::Ui)) * 0.5f,
                              name_size, tk.text_tertiary, FontStyle::Ui);
                }
            }
            if (!e.output.empty()) {
                ctx.add_hit_clipped(card, view, HitKind::ToggleToolOutput, 0, e.id);
            }
        }
        y += kCardH + kCardGap;

        if (out_expanded) {
            std::string preview = output_preview(e);
            float ph = output_preview_height(r, preview);
            if (y + ph >= view.y && y <= view.y + view.h) {
                Rect box{origin.x, y, col_w, ph};
                r.push_quad(box, tk.code_block_bg, metrics::RADIUS_MD, 1.f, tk.border);
                r.push_clip(box.inset(1.f));
                float line_h = nat_line_h(r, metrics::TEXT_CHAT_SM, FontStyle::Mono) + 2.f;
                float ly = y + 6.f;
                size_t i = 0;
                Color out_col = e.is_error ? Color::mix(tk.destructive, tk.foreground, 0.35f)
                                           : tk.text_secondary;
                while (i <= preview.size()) {
                    size_t j = preview.find('\n', i);
                    if (j == std::string::npos) j = preview.size();
                    if (ly + line_h >= view.y && ly <= view.y + view.h) {
                        std::string_view line(preview.data() + i, j - i);
                        draw_text(r, line, box.x + 8.f, ly, metrics::TEXT_CHAT_SM, out_col, FontStyle::Mono);
                    }
                    ly += line_h;
                    if (j >= preview.size()) break;
                    i = j + 1;
                }
                r.pop_clip();
            }
            y += ph + kCardGap;
        }
    }
}

}  // namespace greencode::ui::chat
