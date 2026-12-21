#include "internal.hpp"

namespace greencode::ui::chat {
namespace {

constexpr float kStripH = 26.f;
constexpr float kOpenGap = 12.f;  // header hairline to first row (Synara spacing)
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

constexpr float kWorkLogRowH = 26.f;
constexpr float kPlanPad = 10.f;
constexpr float kPlanHeadH = 22.f;
constexpr float kPlanStepH = 28.f;

struct Row {
    enum class Kind : uint8_t { Note, Plan, Entry, Group };
    Kind kind;
    size_t i;
    size_t n = 1;
    bool child = false;  // entry shown inside an expanded group
};

std::string group_key(const WorkLogEntry& first) { return "grp:" + first.id; }

// Exclude individual subagents (and batch wrappers once children exist) from
// the generic work log timeline so Codex-style Subagent cards own them directly.
bool is_hidden_subagent_log(const TranscriptTurn& t, const WorkLogEntry& e) {
    if (e.is_subagent) return true;
    if (e.tool_name == "spawn_subagents") {
        for (const auto& other : t.work_logs) {
            if (other.is_subagent) return true;
        }
    }
    return false;
}

// Notes and plans stand alone; consecutive tool calls collapse into one
// "Ran 3 commands, used 1 tool" row (Synara), expandable to the single rows.
std::vector<Row> build_rows(const TranscriptTurn& t, const ChatCtx& ctx) {
    std::vector<Row> rows;
    const auto& logs = t.work_logs;
    auto skip = [&](size_t k) { return is_hidden_subagent_log(t, logs[k]); };
    auto plain = [&](size_t k) { return !skip(k) && !logs[k].note && plan_steps(logs[k]).empty(); };
    for (size_t i = 0; i < logs.size();) {
        if (skip(i)) {
            ++i;
            continue;
        }
        if (logs[i].note) {
            rows.push_back({Row::Kind::Note, i});
            ++i;
            continue;
        }
        if (!plain(i)) {
            rows.push_back({Row::Kind::Plan, i});
            ++i;
            continue;
        }
        size_t j = i;
        while (j < logs.size() && plain(j)) ++j;
        if (j - i == 1) {
            rows.push_back({Row::Kind::Entry, i});
        } else {
            rows.push_back({Row::Kind::Group, i, j - i});
            if (ctx.expanded_outputs.count(group_key(logs[i])) != 0)
                for (size_t k = i; k < j; ++k) rows.push_back({Row::Kind::Entry, k, 1, true});
        }
        i = j;
    }
    return rows;
}

// shortcut: ACP hides the tool kind, so commands are guessed from the title
// ("`ls`", "Run ls"); pass the ACP kind through if this misclassifies.
bool is_command(const WorkLogEntry& e) {
    const std::string& n = e.tool_name;
    return n == "bash" || n.rfind("Run ", 0) == 0 || n.rfind("`", 0) == 0;
}

bool should_show_context_warning(const ChatCtx& ctx) {
    auto rt = ctx.state.active_runtime();
    if (!rt) return false;
    std::string harness = current_backend(ctx);
    if (harness.empty() || harness == "native") harness = model_provider(current_model_spec(ctx));
    const uint64_t threshold = ctx.state.cfg.effective_compact_at(harness, current_model_spec(ctx));
    const uint64_t used = rt->usage.context();
    return threshold > 0 && used > static_cast<uint64_t>(threshold * 0.8);
}

const char* native_verb(const std::string& name, bool ja) {
    if (name == "bash") return ja ? "実行" : "Ran";
    if (name == "read") return ja ? "読込" : "Read";
    if (name == "write" || name == "edit" || name == "multi_edit") return ja ? "編集" : "Edited";
    if (name == "grep" || name == "glob") return ja ? "検索" : "Searched";
    if (name == "ls") return ja ? "一覧" : "Listed";
    if (name == "web_fetch") return ja ? "取得" : "Fetched";
    if (name == "computer" || name.rfind("computer_", 0) == 0 ||
        name.find("greencode-computer") != std::string::npos) {
        return ja ? "画面操作" : "Computer";
    }
    return nullptr;
}

std::pair<std::string, std::string> split_verb_target(const WorkLogEntry& e, bool ja) {
    if (const char* verb = native_verb(e.tool_name, ja); verb && !e.summary.empty()) {
        return {verb, e.summary};
    }
    std::string name = e.tool_name;
    if (name.size() > 2 && name.front() == '`' && name.back() == '`') {
        return {ja ? "実行" : "Ran", name.substr(1, name.size() - 2)};
    }
    if (e.summary.empty() || name.find(e.summary) != std::string::npos) {
        return {{}, name};
    }
    return {name, e.summary};
}

std::string group_sentence(const TranscriptTurn& t, const Row& row) {
    size_t commands = 0;
    for (size_t k = row.i; k < row.i + row.n; ++k) commands += is_command(t.work_logs[k]) ? 1 : 0;
    const size_t tools = row.n - commands;
    auto ran = [&] { return "ran " + std::to_string(commands) + (commands == 1 ? " command" : " commands"); };
    auto used = [&] { return "used " + std::to_string(tools) + (tools == 1 ? " tool" : " tools"); };
    std::string out;
    if (commands == 0) out = used();
    else if (tools == 0) out = ran();
    else if (is_command(t.work_logs[row.i])) out = ran() + ", " + used();
    else out = used() + ", " + ran();
    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

IconId entry_icon(const WorkLogEntry& e) {
    if (is_command(e)) return IconId::Terminal;
    const std::string& n = e.tool_name;
    if (n == "read" || n.rfind("Read", 0) == 0) return IconId::File;
    if (n == "write" || n == "edit" || n == "multi_edit" || n.rfind("Edit", 0) == 0) return IconId::Code;
    if (n == "grep" || n == "glob" || n.rfind("Search", 0) == 0) return IconId::Search;
    if (n == "computer" || n.rfind("computer_", 0) == 0 ||
        n.find("greencode-computer") != std::string::npos) return IconId::Eye;
    return IconId::Check;
}

float plan_card_h(size_t steps) {
    return kPlanPad + kPlanHeadH + static_cast<float>(steps) * kPlanStepH + kPlanPad;
}

}  // namespace

float measure_work_log(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, float col_w, TurnLayout& L) {
    L.notes.clear();
    if (t.work_logs.empty()) return 0.f;
    const std::vector<Row> rows = build_rows(t, ctx);
    if (rows.empty() && !should_show_context_warning(ctx)) return 0.f;
    float h = kStripH;
    if (!t.work_logs_expanded && !L.worklog_live) return h;
    h += kOpenGap;
    for (const Row& row : rows) {
        const WorkLogEntry& e = t.work_logs[row.i];
        switch (row.kind) {
            case Row::Kind::Note: {
                TurnLayout::Note& n = L.notes.emplace_back();
                for (const MdBlock& b : parse_markdown_cached(n.cache, e.summary)) {
                    BlockGeom g = layout_block(r, b, col_w);
                    g.y = n.h;
                    n.h += g.h + block_gap_after(b.kind);
                    n.geoms.push_back(std::move(g));
                }
                if (!n.cache.blocks.empty()) n.h -= block_gap_after(n.cache.blocks.back().kind);
                h += n.h + kNoteGap * 2.f;
                break;
            }
            case Row::Kind::Plan:
                h += plan_card_h(plan_steps(e).size()) + kNoteGap * 2.f;
                break;
            case Row::Kind::Group:
                h += kWorkLogRowH;
                break;
            case Row::Kind::Entry:
                h += kWorkLogRowH;
                if (ctx.expanded_outputs.count(e.id) != 0 && !e.output.empty())
                    h += output_preview_height(r, output_preview(e)) + kCardGap;
                break;
        }
    }
    if (should_show_context_warning(ctx)) {
        h += 26.f;
    }
    return h;
}

static void render_plan_card(IRenderer& r, ChatCtx& ctx, const std::vector<PlanStep>& steps, Rect card) {
    const Theme& tk = r.theme();
    r.push_quad(card, tk.code_block_bg, metrics::RADIUS_LG, 1.f, tk.border);
    size_t done = 0;
    for (const PlanStep& s : steps) done += s.state == PlanStep::State::Done ? 1 : 0;
    const float sz = metrics::TEXT_CHAT_SM;
    const float head_cy = card.y + kPlanPad + kPlanHeadH * 0.5f;
    const std::string head = is_ja(ctx.state)
        ? std::to_string(steps.size()) + " 件中 " + std::to_string(done) + " 件完了"
        : std::to_string(done) + " of " + std::to_string(steps.size()) + " tasks";
    draw_text(r, head, card.x + 14.f, head_cy - nat_line_h(r, sz, FontStyle::UiMedium) * 0.5f,
              sz, tk.text_tertiary, FontStyle::UiMedium);
    if (!steps.empty()) {
        const float bar_w = 64.f;
        const float bar_h = 3.5f;
        const Rect track{card.right() - 14.f - bar_w, head_cy - bar_h * 0.5f, bar_w, bar_h};
        r.push_quad(track, tk.border, bar_h * 0.5f);
        const float ratio = static_cast<float>(done) / static_cast<float>(steps.size());
        if (ratio > 0.f) {
            const Color fill = done == steps.size() ? tk.success : tk.foreground.with_alpha(0.65f);
            r.push_quad({track.x, track.y, std::max(bar_h, track.w * ratio), bar_h}, fill, bar_h * 0.5f);
        }
    }
    float y = card.y + kPlanPad + kPlanHeadH;
    for (size_t i = 0; i < steps.size(); ++i, y += kPlanStepH) {
        const PlanStep& s = steps[i];
        const float isz = 13.f;
        const Rect icon{card.x + 14.f, y + (kPlanStepH - isz) * 0.5f, isz, isz};
        if (s.state == PlanStep::State::Active)
            r.draw_icon(IconId::Spinner, icon, tk.text_secondary, ctx.anim_t * 1.15f);
        else if (s.state == PlanStep::State::Done)
            r.draw_icon(IconId::Check, icon, tk.success.with_alpha(0.85f));
        else
            r.draw_icon(IconId::CircleDashed, icon, tk.text_tertiary);
        const std::string num = std::to_string(i + 1) + ".";
        float tx = icon.right() + 8.f;
        const FontStyle step_style =
            s.state == PlanStep::State::Active ? FontStyle::UiMedium : FontStyle::Ui;
        const float ty = y + (kPlanStepH - nat_line_h(r, metrics::TEXT_CHAT, step_style)) * 0.5f;
        draw_text(r, num, tx, ty + 1.f, sz, tk.text_tertiary, FontStyle::Ui);
        tx += 20.f;
        const std::string text = truncate_to_width(r, s.text, metrics::TEXT_CHAT, step_style,
                                                   std::max(20.f, card.right() - 14.f - tx));
        draw_text(r, text, tx, ty, metrics::TEXT_CHAT,
                  s.state == PlanStep::State::Done ? tk.text_tertiary : tk.foreground, step_style);
    }
}

void render_work_log(IRenderer& r, ChatCtx& ctx, TranscriptTurn& t, const TurnLayout& L, size_t turn_idx,
                     Point origin, float col_w, Rect view) {
    if (t.work_logs.empty()) return;
    const Theme& tk = r.theme();
    const bool running = L.worklog_live || turn_any_running(t);
    const float strip_y = origin.y;

    // --- Summary strip: Synara row -----------------------------------------
    // Shimmering "Working for 6s" with smooth spinner while live; "Worked for
    // 2m 51s ›" once done, paired with an inline hairline across the column.
    const bool open = t.work_logs_expanded || L.worklog_live;
    const bool strip_visible = !(strip_y + kStripH < view.y || strip_y > view.y + view.h);
    if (strip_visible) {
        const Rect strip_hit{origin.x - 4.f, strip_y, col_w + 8.f, kStripH};
        const bool strip_hov = strip_hit.intersect(view).contains(ctx.mouse);
        const float ht = r.animate_value(0x50910000ull ^ (turn_idx * 131u), strip_hov ? 1.f : 0.f, 20.f);
        const float summary_size = 13.f;
        float x = origin.x + 2.f;
        const float cy = strip_y + kStripH * 0.5f;
        const uint64_t ms = turn_duration_ms(t);
        const bool ja = is_ja(ctx.state);
        std::string label = running ? (ja ? "作業中" : "Working") : (ja ? "作業時間" : "Worked");
        if (ms >= 1000) {
            label += (ja ? " " : " for ") + format_duration_ms(ms);
        }
        const float ty = cy - nat_line_h(r, summary_size, FontStyle::UiMedium) * 0.5f;
        if (running) {
            const float sp = 12.5f;
            r.draw_icon(IconId::Spinner, Rect{x, cy - sp * 0.5f, sp, sp},
                        tk.text_tertiary, ctx.anim_t * 1.15f);
            x += sp + 6.f;
            draw_shimmer_label(r, label, x, ty, summary_size, FontStyle::UiMedium,
                               tk.text_tertiary, tk.foreground.with_alpha(0.92f), ctx.anim_t);
        } else {
            const Color fg = Color::mix(tk.text_tertiary, tk.foreground, ht * 0.85f);
            draw_text(r, label, x, ty, summary_size, fg, FontStyle::UiMedium);
        }
        x += text_width(r, label, summary_size, FontStyle::UiMedium);

        if (!running) {
            const float chev = 10.5f;
            x += 5.f;
            const Color chev_col = Color::mix(tk.text_tertiary, tk.foreground, ht * 0.75f);
            r.draw_icon(open ? IconId::ChevronDown : IconId::ChevronRightSm,
                        Rect{x, cy - chev * 0.5f, chev, chev}, chev_col);
            x += chev + 2.f;
        }
        const float rule_x = x + 10.f;
        const float rule_w = origin.x + col_w - rule_x;
        if (rule_w > 16.f) {
            r.push_quad(Rect{rule_x, cy - 0.5f, rule_w, 1.f},
                        tk.border.with_alpha(open ? 0.85f : 0.55f));
        }

        ctx.add_hit_clipped(strip_hit, view, HitKind::ToggleWorkLog, static_cast<uint32_t>(turn_idx));
    }

    if (!t.work_logs_expanded && !L.worklog_live) return;

    // --- Expanded: narration, plan cards, structured two-tone timeline -----
    float y = strip_y + kStripH + kOpenGap;
    size_t note_i = 0;
    const float sz = metrics::TEXT_CHAT_SM;
    const std::vector<Row> rows = build_rows(t, ctx);
    auto is_timeline_row = [](Row::Kind k) {
        return k == Row::Kind::Group || k == Row::Kind::Entry;
    };
    for (size_t ri = 0; ri < rows.size(); ++ri) {
        const Row& row = rows[ri];
        const WorkLogEntry& e = t.work_logs[row.i];
        if (row.kind == Row::Kind::Note) {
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
        if (row.kind == Row::Kind::Plan) {
            const std::vector<PlanStep> steps = plan_steps(e);
            const float ch = plan_card_h(steps.size());
            y += kNoteGap;
            if (y + ch >= view.y && y <= view.y + view.h)
                render_plan_card(r, ctx, steps, Rect{origin.x, y, std::min(col_w, 480.f), ch});
            y += ch + kNoteGap;
            continue;
        }

        const bool group = row.kind == Row::Kind::Group;
        const bool expandable = group || !e.output.empty();
        const std::string key = group ? group_key(e) : e.id;
        const bool expanded = ctx.expanded_outputs.count(key) != 0 && expandable;
        const bool row_visible = (y + kWorkLogRowH >= view.y && y <= view.y + view.h);
        if (row_visible) {
            const Rect row_rect{origin.x, y, col_w, kWorkLogRowH};
            const bool row_hov = expandable && row_rect.intersect(view).contains(ctx.mouse);
            const uint64_t row_key = 0x5091F000ull ^ fnv1a(key) ^ (turn_idx * 97u);
            const float rht = expandable ? r.animate_value(row_key, row_hov ? 1.f : 0.f, 22.f) : 0.f;
            if (rht > 0.01f) {
                r.push_quad(row_rect, tk.list_hover.mul_alpha(rht), 6.f);
            }

            const bool next_is_tl = (ri + 1 < rows.size()) && is_timeline_row(rows[ri + 1].kind);
            if (!row.child && next_is_tl && !(!group && expanded)) {
                r.push_quad(Rect{origin.x + 8.5f, y + 20.f, 1.f, (kWorkLogRowH + 5.f) - 20.f},
                            tk.border.with_alpha(0.75f));
            }

            float x = origin.x + 2.5f + (row.child ? 22.f : 0.f);
            const float isz = 12.5f;
            const Rect icon{x, y + (kWorkLogRowH - isz) * 0.5f, isz, isz};
            bool group_running = false;
            for (size_t k = row.i; k < row.i + row.n; ++k) group_running |= t.work_logs[k].running;
            if (group ? group_running : e.running)
                r.draw_icon(IconId::Spinner, icon, tk.text_tertiary, ctx.anim_t * 1.15f);
            else if (!group && e.is_error)
                r.draw_icon(IconId::Close, icon, tk.destructive);
            else
                r.draw_icon(group ? IconId::Stack : entry_icon(e), icon,
                            Color::mix(tk.text_tertiary, tk.text_secondary, rht));
            x = icon.right() + 9.f;

            const float chev = 10.f;
            const float max_x = origin.x + col_w - chev - 10.f;
            const float ty = y + (kWorkLogRowH - nat_line_h(r, sz, FontStyle::Ui)) * 0.5f;
            if (group) {
                const std::string shown = truncate_to_width(r, group_sentence(t, row), sz, FontStyle::Ui,
                                                            std::max(30.f, max_x - x));
                draw_text(r, shown, x, ty, sz,
                          Color::mix(tk.text_tertiary, tk.foreground, rht * 0.65f), FontStyle::Ui);
                x += text_width(r, shown, sz, FontStyle::Ui);
            } else {
                const auto [verb, target] = split_verb_target(e, is_ja(ctx.state));
                const Color verb_col = e.is_error
                                           ? Color::mix(tk.destructive, tk.text_tertiary, 0.4f)
                                           : tk.text_tertiary;
                const Color target_col = e.is_error
                                             ? Color::mix(tk.destructive, tk.foreground, 0.35f)
                                             : Color::mix(tk.text_secondary, tk.foreground, rht * 0.65f);
                if (!verb.empty()) {
                    const std::string vshown = truncate_to_width(r, verb, sz, FontStyle::Ui,
                                                                 std::max(16.f, max_x - x));
                    draw_text(r, vshown, x, ty, sz, verb_col, FontStyle::Ui);
                    x += text_width(r, vshown, sz, FontStyle::Ui) + 5.f;
                }
                if (!target.empty() && x < max_x - 8.f) {
                    const bool mono_target = is_command(e) ||
                                             target.find('/') != std::string::npos ||
                                             target.find('.') != std::string::npos;
                    const FontStyle tf = mono_target ? FontStyle::Mono : FontStyle::Ui;
                    const float tsz = mono_target ? 11.5f : sz;
                    const std::string tshown = truncate_to_width(r, target, tsz, tf,
                                                                 std::max(20.f, max_x - x));
                    const float tty = y + (kWorkLogRowH - nat_line_h(r, tsz, tf)) * 0.5f;
                    draw_text(r, tshown, x, tty, tsz, target_col, tf);
                    x += text_width(r, tshown, tsz, tf);
                }
            }
            if (expandable) {
                x += 6.f;
                r.draw_icon(expanded ? IconId::ChevronDown : IconId::ChevronRightSm,
                            Rect{x, y + (kWorkLogRowH - chev) * 0.5f, chev, chev},
                            Color::mix(tk.text_tertiary, tk.foreground, rht));
                ctx.add_hit_clipped(row_rect, view, HitKind::ToggleToolOutput, 0, key);
            }
        }
        y += kWorkLogRowH;

        if (!group && expanded) {
            std::string preview = output_preview(e);
            float ph = output_preview_height(r, preview);
            if (y + ph >= view.y && y <= view.y + view.h) {
                const float bx = origin.x + 22.f;
                const float bw = std::max(80.f, col_w - 22.f);
                Rect box{bx, y, bw, ph};
                r.push_quad(box, tk.code_block_bg, 8.f, 1.f, tk.border);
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
                        draw_text(r, line, box.x + 10.f, ly, metrics::TEXT_CHAT_SM, out_col, FontStyle::Mono);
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
    // Context-pressure warning row when usage exceeds 80% of auto-compact threshold.
    if (should_show_context_warning(ctx)) {
        if (y + 24.f >= view.y && y <= view.y + view.h) {
            r.draw_icon(IconId::AlertCircle, Rect{origin.x + 2.f, y + 6.f, 12.f, 12.f}, tk.warning);
            draw_text(r, tr(ctx.state, "Approaching context limit — click the context ring to compact",
                            "コンテキスト上限に近づいています — 右下のリングで圧縮できます"),
                      origin.x + 20.f, y + 5.f, metrics::TEXT_UI_XS, tk.warning, FontStyle::Ui);
        }
    }
}

}  // namespace greencode::ui::chat
