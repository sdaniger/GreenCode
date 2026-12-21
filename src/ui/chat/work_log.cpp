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

constexpr float kWorkLogRowH = 28.f;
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

// Notes and plans stand alone; consecutive tool calls collapse into one
// "Ran 3 commands, used 1 tool" row (Synara), expandable to the single rows.
std::vector<Row> build_rows(const TranscriptTurn& t, const ChatCtx& ctx) {
    std::vector<Row> rows;
    const auto& logs = t.work_logs;
    auto plain = [&](size_t k) { return !logs[k].note && plan_steps(logs[k]).empty(); };
    for (size_t i = 0; i < logs.size();) {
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

const char* native_verb(const std::string& name) {
    if (name == "bash") return "Ran";
    if (name == "read") return "Read";
    if (name == "write" || name == "edit" || name == "multi_edit") return "Edited";
    if (name == "grep" || name == "glob") return "Searched";
    if (name == "ls") return "Listed";
    if (name == "web_fetch") return "Fetched";
    return nullptr;
}

std::string entry_sentence(const WorkLogEntry& e) {
    if (const char* verb = native_verb(e.tool_name); verb && !e.summary.empty())
        return std::string(verb) + " " + e.summary;
    std::string name = e.tool_name;
    if (name.size() > 2 && name.front() == '`' && name.back() == '`')
        return "Ran " + name.substr(1, name.size() - 2);
    // ACP titles often already name the target ("Read a.txt"); don't repeat it.
    if (e.summary.empty() || name.find(e.summary) != std::string::npos) return name;
    return name + " " + e.summary;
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
    if (n == "write" || n == "edit" || n == "multi_edit" || n.rfind("Edit", 0) == 0) return IconId::Diff;
    if (n == "grep" || n == "glob" || n.rfind("Search", 0) == 0) return IconId::Search;
    return IconId::Check;
}

float plan_card_h(size_t steps) {
    return kPlanPad + kPlanHeadH + static_cast<float>(steps) * kPlanStepH + kPlanPad;
}

}  // namespace

float measure_work_log(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, float col_w, TurnLayout& L) {
    L.notes.clear();
    if (t.work_logs.empty()) return 0.f;
    float h = kStripH;
    if (!t.work_logs_expanded && !L.worklog_live) return h;
    h += kOpenGap;
    for (const Row& row : build_rows(t, ctx)) {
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
    return h;
}

static void render_plan_card(IRenderer& r, ChatCtx& ctx, const std::vector<PlanStep>& steps, Rect card) {
    const Theme& tk = r.theme();
    r.push_quad(card, tk.code_block_bg, metrics::RADIUS_LG);
    size_t done = 0;
    for (const PlanStep& s : steps) done += s.state == PlanStep::State::Done ? 1 : 0;
    const float sz = metrics::TEXT_CHAT_SM;
    const std::string head = std::to_string(done) + " of " + std::to_string(steps.size()) + " tasks";
    draw_text(r, head, card.x + 14.f, card.y + kPlanPad + (kPlanHeadH - nat_line_h(r, sz, FontStyle::Ui)) * 0.5f,
              sz, tk.text_tertiary, FontStyle::Ui);
    float y = card.y + kPlanPad + kPlanHeadH;
    for (size_t i = 0; i < steps.size(); ++i, y += kPlanStepH) {
        const PlanStep& s = steps[i];
        const float isz = 13.f;
        const Rect icon{card.x + 14.f, y + (kPlanStepH - isz) * 0.5f, isz, isz};
        if (s.state == PlanStep::State::Active)
            r.draw_icon(IconId::Spinner, icon, tk.text_secondary, ctx.anim_t * 1.6f);
        else if (s.state == PlanStep::State::Done)
            r.draw_icon(IconId::Check, icon, tk.text_tertiary);
        else
            r.draw_icon(IconId::CircleDashed, icon, tk.text_tertiary);
        const std::string num = std::to_string(i + 1) + ".";
        float tx = icon.right() + 8.f;
        const float ty = y + (kPlanStepH - nat_line_h(r, metrics::TEXT_CHAT, FontStyle::Ui)) * 0.5f;
        draw_text(r, num, tx, ty + 1.f, sz, tk.text_tertiary, FontStyle::Ui);
        tx += 20.f;
        const std::string text = truncate_to_width(r, s.text, metrics::TEXT_CHAT, FontStyle::Ui,
                                                   std::max(20.f, card.right() - 14.f - tx));
        draw_text(r, text, tx, ty, metrics::TEXT_CHAT,
                  s.state == PlanStep::State::Done ? tk.text_tertiary : tk.foreground, FontStyle::Ui);
    }
}

void render_work_log(IRenderer& r, ChatCtx& ctx, TranscriptTurn& t, const TurnLayout& L, size_t turn_idx,
                     Point origin, float col_w, Rect view) {
    if (t.work_logs.empty()) return;
    const Theme& tk = r.theme();
    const bool running = L.worklog_live || turn_any_running(t);
    const float strip_y = origin.y;

    // --- Summary strip: Synara row -----------------------------------------
    // "Working for 6s" while live (no spinner, no chevron), "Worked for 2m 51s ›"
    // once done; an open log gets a full-width hairline under the header.
    const bool open = t.work_logs_expanded || L.worklog_live;
    const bool strip_visible = !(strip_y + kStripH < view.y || strip_y > view.y + view.h);
    if (strip_visible) {
        const float summary_size = 13.f;
        float x = origin.x + 2.f;
        const float cy = strip_y + kStripH * 0.5f;
        const uint64_t ms = turn_duration_ms(t);
        // History without timestamps has no duration; "Worked for 0s" would be wrong.
        std::string label = running ? "Working" : "Worked";
        if (ms >= 1000) label += " for " + format_duration_ms(ms);
        draw_text(r, label, x, cy - nat_line_h(r, summary_size, FontStyle::Ui) * 0.5f,
                  summary_size, tk.text_tertiary, FontStyle::Ui);
        x += text_width(r, label, summary_size, FontStyle::Ui);

        if (!running) {
            const float chev = 11.f;
            x += 5.f;
            r.draw_icon(open ? IconId::ChevronDown : IconId::ChevronRightSm,
                        Rect{x, cy - chev * 0.5f, chev, chev}, tk.text_tertiary);
            x += chev + 2.f;
        }
        if (open) {
            r.push_quad(Rect{origin.x, strip_y + kStripH + 2.f, col_w, 1.f}, tk.border);
        }

        ctx.add_hit_clipped(Rect{origin.x - 4.f, strip_y, x - origin.x + 8.f, kStripH}, view,
                            HitKind::ToggleWorkLog, static_cast<uint32_t>(turn_idx));
    }

    if (!t.work_logs_expanded && !L.worklog_live) return;

    // --- Expanded: narration, plan cards, one-line tool rows -----------------
    float y = strip_y + kStripH + kOpenGap;
    size_t note_i = 0;
    const float sz = metrics::TEXT_CHAT;
    for (const Row& row : build_rows(t, ctx)) {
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
        if (y + kWorkLogRowH >= view.y && y <= view.y + view.h) {
            float x = origin.x + 2.f + (row.child ? 22.f : 0.f);
            const float isz = 13.f;
            const Rect icon{x, y + (kWorkLogRowH - isz) * 0.5f, isz, isz};
            bool group_running = false;
            for (size_t k = row.i; k < row.i + row.n; ++k) group_running |= t.work_logs[k].running;
            if (group ? group_running : e.running)
                r.draw_icon(IconId::Spinner, icon, tk.text_tertiary, ctx.anim_t * 1.6f);
            else if (!group && e.is_error)
                r.draw_icon(IconId::Close, icon, tk.destructive);
            else
                r.draw_icon(group ? IconId::Stack : entry_icon(e), icon, tk.text_tertiary);
            x = icon.right() + 9.f;

            const float chev = 10.f;
            const std::string sentence = group ? group_sentence(t, row) : entry_sentence(e);
            const std::string shown = truncate_to_width(r, sentence, sz, FontStyle::Ui,
                                                        std::max(30.f, origin.x + col_w - x - chev - 10.f));
            const Color fg = (!group && e.is_error) ? Color::mix(tk.destructive, tk.text_tertiary, 0.4f)
                                                    : tk.text_tertiary;
            draw_text(r, shown, x, y + (kWorkLogRowH - nat_line_h(r, sz, FontStyle::Ui)) * 0.5f, sz, fg, FontStyle::Ui);
            x += text_width(r, shown, sz, FontStyle::Ui);
            if (expandable) {
                x += 6.f;
                r.draw_icon(expanded ? IconId::ChevronDown : IconId::ChevronRightSm,
                            Rect{x, y + (kWorkLogRowH - chev) * 0.5f, chev, chev}, tk.text_tertiary);
                x += chev;
                ctx.add_hit_clipped(Rect{origin.x, y, x - origin.x + 6.f, kWorkLogRowH}, view,
                                    HitKind::ToggleToolOutput, 0, key);
            }
        }
        y += kWorkLogRowH;

        if (!group && expanded) {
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
