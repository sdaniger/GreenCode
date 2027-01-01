#include "internal.hpp"

namespace greencode::ui::chat {
namespace {

// Synara's vertical rhythm: 24px rows on a 14px step, header closed by a hairline.
constexpr float kWorkHeaderH = 28.f;
constexpr float kWorkHeaderGap = 9.f;  // hairline + space under it
constexpr float kWorkRowH = 24.f;
constexpr float kWorkRowGap = 14.f;
constexpr float kChildIndent = 20.f;
constexpr float kSettledProseAlpha = 0.45f;  // a finished turn's notes read as tertiary text
constexpr size_t kOutputMaxChars = 1600;
constexpr size_t kOutputMaxLines = 12;

uint64_t turn_duration_ms(ChatCtx& ctx, const TranscriptTurn& t, bool live) {
    if (!live && t.duration_ms > 0) return t.duration_ms;
    uint64_t started = live ? turn_started_ms(ctx.state, ctx.state.active_session_id) : 0;
    uint64_t finished = live ? unix_time_ms() : 0;
    if (started == 0) {
        for (const WorkLogEntry& e : t.work_logs) {
            if (e.started_ms > 0 && (started == 0 || e.started_ms < started)) started = e.started_ms;
            if (!live && e.finished_ms > finished) finished = e.finished_ms;
        }
    }
    return started > 0 && finished > started ? finished - started : 0;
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

constexpr float kPlanMaxW = 448.f;
constexpr float kPlanPadX = 12.f;
constexpr float kPlanHeadH = 28.f;  // top padding + "N of M tasks"
constexpr float kPlanLineH = 20.f;
constexpr float kPlanStepPad = 5.f;  // above and below a step
constexpr float kPlanTextX = 20.f;   // icon + gap, before the number
constexpr float kPlanPadBottom = 8.f;

struct Row {
    enum class Kind : uint8_t { Note, Plan, Entry, Group };
    Kind kind;
    std::vector<size_t> logs;  // indexes into work_logs; one unless a Group
    std::string key;           // expansion key of a Group
    bool child = false;        // row shown inside an expanded group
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

bool is_tool_row(const TranscriptTurn& t, const WorkLogEntry& e) {
    return !is_hidden_subagent_log(t, e) && !e.note && plan_steps(e).empty();
}

// Synara (ProviderRuntimeIngestion.ts): only Claude streams reasoning previews live;
// Antigravity, Codex, OpenCode, Cursor, etc. keep reasoning hidden while working and
// fold it into the settled "Worked for ..." work log as muted prose.
bool hides_live_thinking(std::string_view backend) {
    return !backend.empty() && backend != "native" && backend != "claude";
}

bool folds_thinking_into_tools(std::string_view backend) {
    return backend == "codex" || hides_live_thinking(backend);
}

// Codex/non-Claude reasoning folds into the surrounding calls; elsewhere it stands alone (Synara).
bool in_tool_run(const TranscriptTurn& t, const WorkLogEntry& e, bool fold_thinking) {
    return is_tool_row(t, e) || (fold_thinking && e.thinking);
}

// The call the live tail line wears instead of "Thinking" (Synara): the newest
// running call of the trailing run, else its newest call when that one failed.
size_t find_live_call(const TranscriptTurn& t, bool fold_thinking) {
    const auto& logs = t.work_logs;
    if (!t.text.empty()) return std::string::npos;
    size_t newest = std::string::npos;
    for (size_t k = logs.size(); k-- > 0 && in_tool_run(t, logs[k], fold_thinking);) {
        if (logs[k].thinking) continue;
        if (logs[k].running) return k;
        if (newest == std::string::npos) newest = k;
    }
    return newest != std::string::npos && logs[newest].is_error ? newest : std::string::npos;
}

// Notes and plans stand alone; consecutive tool calls collapse into one
// "Ran 3 commands, used 1 tool" row (Synara), expandable to the single rows.
// `live_call` is left out: the tail line shows it.
std::vector<Row> build_rows(const TranscriptTurn& t, const ChatCtx& ctx, size_t live_call,
                            bool live = false) {
    std::vector<Row> rows;
    const auto& logs = t.work_logs;
    const std::string backend = current_backend(ctx);
    const bool hide_thinking = live && hides_live_thinking(backend);
    const bool fold_thinking = folds_thinking_into_tools(backend);
    auto single = [&](size_t k, bool child) {
        rows.push_back({logs[k].note ? Row::Kind::Note : Row::Kind::Entry, {k}, {}, child});
    };
    for (size_t i = 0; i < logs.size();) {
        if (!in_tool_run(t, logs[i], fold_thinking)) {
            if (!is_hidden_subagent_log(t, logs[i]) && !(hide_thinking && logs[i].thinking))
                rows.push_back({logs[i].note ? Row::Kind::Note : Row::Kind::Plan, {i}, {}});
            ++i;
            continue;
        }
        Row run{Row::Kind::Group, {}, {}};  // counts the calls only, not the reasoning
        std::vector<size_t> all;
        for (; i < logs.size() && in_tool_run(t, logs[i], fold_thinking); ++i) {
            if (hide_thinking && logs[i].thinking) continue;
            if (!logs[i].thinking && run.key.empty()) run.key = group_key(logs[i]);
            if (i == live_call) continue;
            all.push_back(i);
            if (!logs[i].thinking) run.logs.push_back(i);
        }
        const bool group = run.logs.size() > 1;
        if (group) rows.push_back(run);
        if (!group || ctx.expanded_outputs.count(run.key) != 0)
            for (size_t k : all) single(k, group);
    }
    return rows;
}

bool is_command(const WorkLogEntry& e) {
    const std::string& n = e.tool_name;
    if (n == "bash" || n == "run_command" || n.rfind("`", 0) == 0) return true;
    if (n.rfind("Run ", 0) == 0) {
        return n != "Run update_steps" && n != "Run exit_plan_mode" && n != "Run call_mcp_tool" &&
               n != "Run invoke_subagent" && n.rfind("Run mcp_", 0) != 0;
    }
    return false;
}

bool should_show_context_warning(const ChatCtx& ctx) {
    auto rt = ctx.state.active_runtime();
    if (!rt) return false;
    std::string harness = current_backend(ctx);
    if (!harness.empty() && harness != "native") return false;  // compacts by itself
    harness = model_provider(current_model_spec(ctx));
    const uint64_t threshold = ctx.state.cfg.effective_compact_at(harness, current_model_spec(ctx));
    const uint64_t used = rt->usage.context();
    return threshold > 0 && used > static_cast<uint64_t>(threshold * 0.8);
}

enum class ToolKind : uint8_t { Command, Read, Edit, Search, WebSearch, List, Fetch, Computer, Tool };

ToolKind tool_kind(const WorkLogEntry& e) {
    if (is_command(e)) return ToolKind::Command;
    const std::string& n = e.tool_name;
    if (n == "read" || n == "read_file" || n == "view_file" || n.rfind("Read", 0) == 0)
        return ToolKind::Read;
    if (n == "write" || n == "write_file" || n == "create_file" || n == "edit" ||
        n == "edit_file" || n == "multi_edit" || n == "replace_file_content" ||
        n == "multi_replace_file_content" || n.rfind("Edit", 0) == 0 || n.rfind("Write", 0) == 0)
        return ToolKind::Edit;
    if (n == "web_search" || n == "search_web") return ToolKind::WebSearch;
    if (n == "grep" || n == "glob" || n == "grep_search" || n == "find_by_name" || n == "search" ||
        n.rfind("Search", 0) == 0 || n.rfind("Find", 0) == 0)
        return ToolKind::Search;
    if (n == "ls" || n == "list_dir") return ToolKind::List;
    if (n == "web_fetch" || n == "read_url_content") return ToolKind::Fetch;
    if (n == "computer" || n.rfind("computer_", 0) == 0 ||
        n.find("greencode-computer") != std::string::npos ||
        n.find("mcp__synara__computer_") != std::string::npos)
        return ToolKind::Computer;
    return ToolKind::Tool;
}

const char* tool_verb(ToolKind kind, bool running, bool ja) {
    switch (kind) {
        case ToolKind::Command: return running ? (ja ? "実行中" : "Running") : (ja ? "実行" : "Ran");
        case ToolKind::Read: return running ? (ja ? "読込中" : "Reading") : (ja ? "読込" : "Read");
        case ToolKind::Edit: return running ? (ja ? "編集中" : "Editing") : (ja ? "編集" : "Edited");
        case ToolKind::Search: return running ? (ja ? "検索中" : "Searching") : (ja ? "検索" : "Searched");
        case ToolKind::WebSearch:
            return running ? (ja ? "Web検索中" : "Searching the web") : (ja ? "Web検索" : "Searched the web");
        case ToolKind::List: return running ? (ja ? "一覧取得中" : "Listing") : (ja ? "一覧" : "Listed");
        case ToolKind::Fetch: return running ? (ja ? "取得中" : "Fetching") : (ja ? "取得" : "Fetched");
        case ToolKind::Computer: return ja ? "画面操作" : "Computer";
        case ToolKind::Tool: break;
    }
    return "";
}

std::string format_mcp_tool_name(std::string_view name) {
    if (name.rfind("mcp__", 0) != 0) return {};
    const std::string_view rest = name.substr(5);
    const size_t sep = rest.find("__");
    if (sep == std::string_view::npos || sep == 0 || sep + 2 >= rest.size()) return {};
    std::string server(rest.substr(0, sep));
    std::string tool(rest.substr(sep + 2));
    std::replace(tool.begin(), tool.end(), '_', ' ');
    return server + ": " + tool;
}

// One plain sentence per call: "Read calc.py", "Ran ls".
std::string entry_sentence(const WorkLogEntry& e, bool ja) {
    const std::string& name = e.tool_name;
    const ToolKind kind = tool_kind(e);
    if (name.size() > 2 && name.front() == '`' && name.back() == '`')
        return std::string(tool_verb(kind, e.running, ja)) + " " + name.substr(1, name.size() - 2);
    if (const std::string mcp = format_mcp_tool_name(name); !mcp.empty()) {
        if (e.summary.empty() || mcp.find(e.summary) != std::string::npos) return mcp;
        return mcp + " " + e.summary;
    }
    if (e.summary.empty() || name.find(e.summary) != std::string::npos) {
        if (e.summary.empty()) {
            const std::string verb = tool_verb(kind, e.running, ja);
            if (!verb.empty() && !name.empty() && std::islower(static_cast<unsigned char>(name[0])) != 0)
                return verb;
        }
        return name;
    }
    // Lowercase names are native/normalized tool ids; ACP titles already read as a sentence.
    const bool native = !name.empty() && std::islower(static_cast<unsigned char>(name[0])) != 0;
    const std::string verb = native ? tool_verb(kind, e.running, ja) : "";
    return (verb.empty() ? name : verb) + " " + e.summary;
}

std::string kind_phrase(ToolKind kind, size_t n, bool ja) {
    const std::string c = std::to_string(n);
    const char* s = n == 1 ? "" : "s";
    switch (kind) {
        case ToolKind::Command: return ja ? c + " 件のコマンドを実行" : "ran " + c + " command" + s;
        case ToolKind::Read: return ja ? c + " 件のファイルを読込" : "read " + c + " file" + s;
        case ToolKind::Edit: return ja ? c + " 件のファイルを編集" : "edited " + c + " file" + s;
        case ToolKind::Search:
            if (ja) return c + " 回検索";
            return n == 1 ? "searched once" : n == 2 ? "searched twice" : "searched " + c + " times";
        case ToolKind::WebSearch:
            if (ja) return c + " 回Web検索";
            return n == 1 ? "searched the web once"
                 : n == 2 ? "searched the web twice"
                          : "searched the web " + c + " times";
        case ToolKind::Fetch: return ja ? c + " 件のページを取得" : "fetched " + c + " page" + s;
        default: return ja ? c + " 個のツールを使用" : "used " + c + " tool" + s;
    }
}

// Kinds in the order the work happened; reads and edits count distinct files.
std::string group_sentence(const TranscriptTurn& t, const Row& row, bool ja) {
    std::vector<std::pair<ToolKind, std::set<std::string>>> parts;
    for (size_t k : row.logs) {
        const WorkLogEntry& e = t.work_logs[k];
        ToolKind kind = tool_kind(e);
        if (kind == ToolKind::List || kind == ToolKind::Computer) kind = ToolKind::Tool;
        auto it = std::find_if(parts.begin(), parts.end(), [&](const auto& p) { return p.first == kind; });
        if (it == parts.end()) it = parts.insert(parts.end(), {kind, {}});
        const bool file = (kind == ToolKind::Read || kind == ToolKind::Edit) && !e.summary.empty();
        it->second.insert(file ? e.summary : "#" + std::to_string(k));
    }
    std::string out;
    for (const auto& [kind, seen] : parts)
        out += (out.empty() ? "" : ja ? "、" : ", ") + kind_phrase(kind, seen.size(), ja);
    if (!out.empty()) out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

IconId entry_icon(const WorkLogEntry& e) {
    switch (tool_kind(e)) {
        case ToolKind::Command: return IconId::Terminal;
        case ToolKind::Read: return IconId::File;
        case ToolKind::Edit: return IconId::Code;
        case ToolKind::Search: return IconId::Search;
        case ToolKind::WebSearch:
        case ToolKind::Fetch: return IconId::Globe;
        case ToolKind::Computer: return IconId::Eye;
        default: return IconId::BookOpen;
    }
}

// One glyph when every call is the same kind, the layers when mixed.
IconId group_icon(const TranscriptTurn& t, const Row& row) {
    const IconId first = entry_icon(t.work_logs[row.logs[0]]);
    for (size_t k : row.logs)
        if (entry_icon(t.work_logs[k]) != first) return IconId::Stack;
    return first;
}

// Synara's "shimmer": every 2s a dip in opacity crosses [x0, x0 + w].
float shimmer_alpha(float anim_t, float x, float x0, float w, float size) {
    const float spread = size * 1.65f + 40.f;
    const float center = x0 - spread + (w + 2.f * spread) * (std::fmod(anim_t, 2.f) * 0.5f);
    return 1.f - 0.8f * std::max(0.f, 1.f - std::abs(x - center) / spread);
}

float plan_num_w(IRenderer& r, size_t steps) {
    return text_width(r, std::to_string(steps) + ".", metrics::TEXT_UI) + 8.f;
}

std::vector<LineGeom> plan_step_lines(IRenderer& r, const PlanStep& s, size_t steps, float card_w) {
    std::vector<LineGeom> lines;
    wrap_text_block(r, s.text, std::max(40.f, card_w - 2.f * kPlanPadX - kPlanTextX - plan_num_w(r, steps)),
                    metrics::TEXT_UI, FontStyle::Ui, kPlanLineH, 0.f, lines);
    return lines;
}

float plan_card_h(IRenderer& r, const std::vector<PlanStep>& steps, float card_w) {
    float h = kPlanHeadH + kPlanPadBottom;
    for (const PlanStep& s : steps)
        h += static_cast<float>(plan_step_lines(r, s, steps.size(), card_w).size()) * kPlanLineH +
             2.f * kPlanStepPad;
    return h;
}

// A group's guide line down from `top`, curving into the row centered on `cy`.
// Returns where the line to the next row continues.
float draw_branch(IRenderer& r, float x, float top, float cy, Color c) {
    const float bend = cy - 7.f;
    r.push_quad(Rect{x, top, 1.f, bend - top}, c);
    // The lower left quarter of a circle's outline.
    r.push_clip(Rect{x, bend, 8.f, 8.f});
    r.push_quad(Rect{x, bend - 8.f, 16.f, 16.f}, Color{}, 8.f, 1.f, c);
    r.pop_clip();
    r.push_quad(Rect{x + 8.f, cy, 1.f, 1.f}, c);
    return bend;
}

}  // namespace

float measure_work_log(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, float col_w, TurnLayout& L) {
    L.notes.clear();
    L.live_call = L.worklog_live && !waiting_on_user(ctx.state)
                      ? find_live_call(t, folds_thinking_into_tools(current_backend(ctx)))
                      : std::string::npos;
    const std::vector<Row> rows = build_rows(t, ctx, L.live_call, L.worklog_live);
    if (rows.empty() && !L.worklog_live) return 0.f;
    float h = kWorkHeaderH + (L.worklog_live ? kWorkHeaderGap : 0.f);
    if (L.worklog_live || t.work_logs_expanded) {
        for (const Row& row : rows) {
            const WorkLogEntry& e = t.work_logs[row.logs[0]];
            switch (row.kind) {
                case Row::Kind::Note: {
                    TurnLayout::Note& n = L.notes.emplace_back();
                    n.h = layout_blocks(r, ctx, parse_markdown_cached(n.cache, e.summary),
                                        col_w - (row.child ? kChildIndent : 0.f), 0.f, n.geoms);
                    h += n.h;
                    break;
                }
                case Row::Kind::Plan:
                    h += plan_card_h(r, plan_steps(e), std::min(col_w, kPlanMaxW));
                    break;
                case Row::Kind::Group:
                    h += kWorkRowH;
                    break;
                case Row::Kind::Entry:
                    h += kWorkRowH;
                    if (ctx.expanded_outputs.count(e.id) != 0 && !e.output.empty())
                        h += output_preview_height(r, output_preview(e));
                    break;
            }
            h += kWorkRowGap;
        }
        if (should_show_context_warning(ctx)) h += 26.f;
    }
    if (!L.worklog_live) h += 1.f + 12.f;  // closing hairline
    return h;
}

static void render_plan_card(IRenderer& r, ChatCtx& ctx, const std::vector<PlanStep>& steps, Rect card) {
    const Theme& tk = r.theme();
    r.push_quad(card, tk.card_bg, 12.f, 1.f, tk.border_light);
    size_t done = 0;
    for (const PlanStep& s : steps) done += s.state == PlanStep::State::Done ? 1 : 0;
    const std::string head = is_ja(ctx.state)
        ? std::to_string(steps.size()) + " 件中 " + std::to_string(done) + " 件完了"
        : std::to_string(done) + " of " + std::to_string(steps.size()) + " tasks";
    const float x = card.x + kPlanPadX;
    draw_text(r, head, x, card.y + 17.f - nat_line_h(r, metrics::TEXT_UI_SM) * 0.5f,
              metrics::TEXT_UI_SM, tk.text_tertiary);
    const float sz = metrics::TEXT_UI;
    const float num_w = plan_num_w(r, steps.size());
    const float nat = nat_line_h(r, sz);
    float y = card.y + kPlanHeadH;
    for (size_t i = 0; i < steps.size(); ++i) {
        const PlanStep& s = steps[i];
        const bool is_done = s.state == PlanStep::State::Done;
        const bool active = s.state == PlanStep::State::Active;
        const float cy = y + kPlanStepPad + kPlanLineH * 0.5f;  // first line
        const Rect icon{x, cy - 7.f, 14.f, 14.f};
        const Color mark = active ? tk.text_secondary : tk.text_tertiary;
        r.draw_icon(active ? IconId::Spinner : is_done ? IconId::CircleCheck : IconId::CircleDashed, icon,
                    mark, active ? ctx.anim_t * 1.15f : 0.f);
        draw_text(r, std::to_string(i + 1) + ".", x + kPlanTextX, cy - nat * 0.5f, sz, mark);
        const float tx = x + kPlanTextX + num_w;
        const std::vector<LineGeom> lines = plan_step_lines(r, s, steps.size(), card.w);
        for (const LineGeom& ln : lines) {
            const std::string_view text = std::string_view(s.text).substr(ln.start, ln.end - ln.start);
            draw_text(r, text, tx, cy + ln.y - nat * 0.5f, sz, is_done ? tk.text_tertiary : tk.foreground);
            if (is_done) r.push_quad(Rect{tx, cy + ln.y, text_width(r, text, sz), 1.f}, tk.text_tertiary);
        }
        y += static_cast<float>(lines.size()) * kPlanLineH + 2.f * kPlanStepPad;
    }
}

void render_work_log(IRenderer& r, ChatCtx& ctx, TranscriptTurn& t, const TurnLayout& L, size_t turn_idx,
                     Point origin, float col_w, Rect view) {
    const Theme& tk = r.theme();
    const bool live = L.worklog_live;
    const bool open = t.work_logs_expanded || live;
    const bool ja = is_ja(ctx.state);
    const float sz = metrics::TEXT_CHAT;
    const float nat = nat_line_h(r, sz);

    // --- Header: "Working for 6s", or "Worked for 2m 51s ›" once done ---------
    if (origin.y + kWorkHeaderH >= view.y && origin.y <= view.bottom()) {
        const uint64_t ms = turn_duration_ms(ctx, t, live);
        std::string label = live ? (ja ? "作業中" : "Working") : (ja ? "作業時間" : "Worked");
        if (live || ms >= 1000) label += (ja ? " " : " for ") + format_duration_ms(ms);
        const float label_w = text_width(r, label, sz);
        Color fg = tk.text_tertiary;
        const float cy = origin.y + 10.f;
        if (!live) {
            const Rect hit{origin.x - 4.f, origin.y - 3.f, label_w + 24.f, 26.f};
            const bool hov = hit.intersect(view).contains(ctx.mouse);
            fg = Color::mix(fg, tk.foreground,
                            r.animate_value(0x50910000ull ^ (turn_idx * 131u), hov ? 1.f : 0.f, 20.f));
            r.draw_icon(open ? IconId::ChevronDown : IconId::ChevronRightSm,
                        Rect{origin.x + label_w + 5.f, cy - 5.f, 10.f, 10.f}, tk.text_tertiary);
            ctx.add_hit_clipped(hit, view, HitKind::ToggleWorkLog, static_cast<uint32_t>(turn_idx));
        }
        draw_text(r, label, origin.x, cy - nat * 0.5f, sz, fg);
    }
    // The hairline sits under the live header, but closes a finished log.
    r.push_quad(Rect{origin.x, origin.y + (live ? kWorkHeaderH : L.worklog_h - 13.f), col_w, 1.f}, tk.border);
    if (!open) return;

    float y = origin.y + kWorkHeaderH + (live ? kWorkHeaderGap : 0.f);
    size_t note_i = 0;
    float guide_y = 0.f;  // where the open group's guide line continues from
    for (const Row& row : build_rows(t, ctx, L.live_call, live)) {
        const WorkLogEntry& e = t.work_logs[row.logs[0]];
        if (row.kind == Row::Kind::Note) {
            if (note_i >= L.notes.size()) break;  // layout predates this entry
            const TurnLayout::Note& n = L.notes[note_i++];
            const float nx = origin.x + (row.child ? kChildIndent : 0.f);
            if (row.child) guide_y = draw_branch(r, origin.x + 7.5f, guide_y, y + 11.5f, tk.border);
            if (y + n.h >= view.y && y <= view.bottom()) {
                if (!live) r.push_alpha(kSettledProseAlpha);
                const size_t count = std::min(n.cache.blocks.size(), n.geoms.size());
                for (size_t bi = 0; bi < count; ++bi)
                    render_block(r, ctx, n.cache.blocks[bi], n.geoms[bi], Point{nx, y + n.geoms[bi].y}, view);
                if (!live) r.pop_alpha();
            }
            y += n.h + kWorkRowGap;
            continue;
        }
        if (row.kind == Row::Kind::Plan) {
            const std::vector<PlanStep> steps = plan_steps(e);
            const float card_w = std::min(col_w, kPlanMaxW);
            const float ch = plan_card_h(r, steps, card_w);
            if (y + ch >= view.y && y <= view.bottom())
                render_plan_card(r, ctx, steps, Rect{origin.x, y, card_w, ch});
            y += ch + kWorkRowGap;
            continue;
        }

        const bool group = row.kind == Row::Kind::Group;
        const bool expandable = group || !e.output.empty();
        const std::string& key = group ? row.key : e.id;
        const bool expanded = expandable && ctx.expanded_outputs.count(key) != 0;
        const float x0 = origin.x + (row.child ? kChildIndent : 0.f);
        const float cy = y + kWorkRowH * 0.5f;
        if (group) guide_y = y + kWorkRowH + 4.f;
        if (row.child) {
            guide_y = draw_branch(r, origin.x + 7.5f, guide_y, cy, tk.border);
        }
        if (y + kWorkRowH >= view.y && y <= view.bottom()) {
            const Rect row_rect{origin.x, y, col_w, kWorkRowH};
            const bool row_hov = row_rect.intersect(view).contains(ctx.mouse);
            const ToolKind kind = group ? ToolKind::Tool : tool_kind(e);
            const bool can_open_file = !group && (kind == ToolKind::Read || kind == ToolKind::Edit) && !e.summary.empty();
            const bool interactive = expandable || can_open_file;
            const bool hov = interactive && row_hov;
            const uint64_t row_key = 0x5091F000ull ^ fnv1a(key) ^ (turn_idx * 97u);
            const Color fg = Color::mix(tk.text_tertiary, tk.foreground,
                                        interactive ? r.animate_value(row_key, hov ? 1.f : 0.f, 22.f) : 0.f);
            r.draw_icon(group ? group_icon(t, row) : entry_icon(e), Rect{x0 + 1.f, cy - 7.f, 14.f, 14.f}, fg);

            std::string failed, running;
            if (group) {
                size_t nf = 0, nr = 0;
                for (size_t k : row.logs) {
                    nf += t.work_logs[k].is_error ? 1 : 0;
                    nr += t.work_logs[k].running ? 1 : 0;
                }
                const char* sep = ja ? "、" : ", ";
                if (nf > 0) failed = sep + std::to_string(nf) + (ja ? " 件失敗" : " failed");
                if (nr > 0) running = sep + std::to_string(nr) + (ja ? " 件実行中" : " running");
            } else if (e.is_error) {
                failed = ja ? " · 失敗" : " · Failed";
            }
            const float ty = cy - nat * 0.5f;
            float x = x0 + 22.f;
            const float extra_btn_w = (expandable && can_open_file) ? 22.f : 0.f;
            const float tail_w = text_width(r, failed, sz) + text_width(r, running, sz) + 16.f + extra_btn_w;
            const std::string full = group ? group_sentence(t, row, ja) : entry_sentence(e, ja);
            const std::string shown =
                truncate_to_width(r, full, sz, FontStyle::Ui,
                                  std::max(30.f, origin.x + col_w - tail_w - x));
            draw_text(r, shown, x, ty, sz, fg);
            x += text_width(r, shown, sz);
            draw_text(r, failed, x, ty, sz, tk.destructive);
            x += text_width(r, failed, sz);
            draw_text(r, running, x, ty, sz, fg);
            x += text_width(r, running, sz);
            if (expandable) {
                r.draw_icon(expanded ? IconId::ChevronDown : IconId::ChevronRightSm,
                            Rect{x + 6.f, cy - 5.f, 10.f, 10.f}, tk.text_tertiary);
                if (can_open_file && row_hov) {
                    const Rect open_btn{x + 20.f, cy - 9.f, 18.f, 18.f};
                    const bool ohov = open_btn.intersect(view).contains(ctx.mouse);
                    r.draw_icon(IconId::ExternalOpen, open_btn.inset(3.f),
                                ohov ? tk.foreground : tk.text_tertiary);
                    ctx.add_hit_clipped(open_btn, view, HitKind::WorkLogOpenFile, 0, e.summary);
                }
                ctx.add_hit_clipped(row_rect, view, HitKind::ToggleToolOutput, 0, key);
            } else if (can_open_file) {
                ctx.add_hit_clipped(row_rect, view, HitKind::WorkLogOpenFile, 0, e.summary);
            }
            if (!group && row_hov && (shown != full || kind == ToolKind::Command)) {
                ctx.hovered_work_rect = row_rect;
                if (full.size() > 260) {
                    size_t cap = 257;
                    while (cap > 0 && (static_cast<unsigned char>(full[cap]) & 0xC0) == 0x80) --cap;
                    ctx.hovered_work_tooltip = full.substr(0, cap) + "...";
                } else {
                    ctx.hovered_work_tooltip = full;
                }
            }
        }
        y += kWorkRowH;

        if (!group && expanded) {
            std::string preview = output_preview(e);
            float ph = output_preview_height(r, preview);
            if (y + ph >= view.y && y <= view.y + view.h) {
                const float bx = x0 + 22.f;
                const float bw = std::max(80.f, origin.x + col_w - bx);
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
            y += ph;
        }
        y += kWorkRowGap;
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

void render_live_tail(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, const TurnLayout& L, Point origin,
                      float col_w, Rect view) {
    if (origin.y + kLiveTailH < view.y || origin.y > view.bottom()) return;
    const Theme& tk = r.theme();
    const bool ja = is_ja(ctx.state);
    const float sz = metrics::TEXT_CHAT;
    const float cy = origin.y + kLiveTailH * 0.5f;
    const float ty = cy - nat_line_h(r, sz) * 0.5f;
    const auto rt = ctx.state.active_runtime();
    const WorkLogEntry* call = L.live_call < t.work_logs.size() ? &t.work_logs[L.live_call] : nullptr;
    const bool failed = call && call->is_error && !call->running;
    const std::string meta = failed ? (ja ? " · 失敗" : " · Failed") : "";
    std::string label = tr(ctx.state, "Thinking", "思考中");
    if (rt && rt->pending_permission) label = tr(ctx.state, "Waiting for approval", "承認待ち");
    else if (rt && rt->pending_question) label = tr(ctx.state, "Waiting for your answer", "回答待ち");
    else if (call) label = entry_sentence(*call, ja);

    const float text_x = origin.x + (call ? 22.f : 0.f);
    label = truncate_to_width(r, label, sz, FontStyle::Ui,
                              std::max(30.f, origin.x + col_w - text_x - text_width(r, meta, sz)));
    const float w = text_x - origin.x + text_width(r, label, sz);
    const bool still = failed || waiting_on_user(ctx.state);  // a stopped state does not shimmer
    auto tone = [&](float x) {
        return still ? tk.text_tertiary
                     : tk.text_tertiary.mul_alpha(shimmer_alpha(ctx.anim_t, x, origin.x, w, sz));
    };
    if (call) r.draw_icon(entry_icon(*call), Rect{origin.x + 1.f, cy - 7.f, 14.f, 14.f}, tone(origin.x + 8.f));
    if (still) {
        draw_text(r, label, text_x, ty, sz, tk.text_tertiary);
        draw_text(r, meta, origin.x + w, ty, sz, tk.destructive);
        return;
    }
    r.request_animation_tick();
    // shortcut: one draw per code point, so joined emoji come apart while they
    // shimmer; use a gradient text fill if the renderer gains one.
    float x = text_x;
    for (size_t i = 0; i < label.size();) {
        const size_t next = utf8_next(label, i);
        const float end = text_x + text_width(r, std::string_view(label).substr(0, next), sz);
        draw_text(r, std::string_view(label).substr(i, next - i), x, ty, sz, tone((x + end) * 0.5f));
        x = end;
        i = next;
    }
}

}  // namespace greencode::ui::chat
