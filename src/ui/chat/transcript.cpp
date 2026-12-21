#include "internal.hpp"

#include <ctime>

namespace greencode::ui::chat {
namespace {

std::string format_turn_timestamp(const AppState& st, uint64_t ms) {
    if (ms == 0) return {};
    const std::time_t tt = static_cast<std::time_t>(ms / 1000);
    std::tm tmv{};
    localtime_r(&tt, &tmv);
    char buf[64] = {};
    if (is_ja(st)) {
        static const char* kWdJa[] = {"日曜", "月曜", "火曜", "水曜", "木曜", "金曜", "土曜"};
        const int wd = std::clamp(tmv.tm_wday, 0, 6);
        std::snprintf(buf, sizeof(buf), "%s %02d:%02d", kWdJa[wd], tmv.tm_hour, tmv.tm_min);
    } else {
        std::strftime(buf, sizeof(buf), "%A %-I:%M %p", &tmv);
    }
    return buf;
}

std::string first_error_summary(const std::string& raw) {
    const size_t nl = raw.find('\n');
    std::string line = nl == std::string::npos ? raw : raw.substr(0, nl);
    if (line.size() > 140) line = line.substr(0, 137) + "...";
    return line;
}

// kColumnMax, kTurnGap, kContentPadTop, kUserPadX/Y, kThinkingStripH and
// kErrorPad live in internal.hpp: selection.cpp hit-testing shares them.
constexpr float kContentPadBottom = 28.f;
constexpr float kUserMaxWidthRatio = 0.78f;
constexpr float kUserMaxWidthCap = 520.f;
constexpr float kUserBubbleRadius = 18.f;
constexpr float kUserImageChipH = 24.f;
constexpr float kActionH = 22.f;
constexpr float kEditedCardRadius = 12.f;
constexpr float kEditedHeaderH = 56.f;
constexpr float kEditedRowH = 42.f;
constexpr float kEditedPadX = 16.f;
constexpr size_t kInlineDiffMaxLines = 24;

std::string edited_diff_key(size_t turn_idx, const std::string& path) {
    return std::to_string(turn_idx) + ":" + path;
}

Color diff_add_fg(const Theme& tk) {
    return (tk.variant == ThemeVariant::Dark)
               ? Color::mix(tk.success, Color::hex(0x4ade80), 0.78f)
               : Color::hex(0x16a34a);
}

Color diff_del_fg(const Theme& tk) {
    return (tk.variant == ThemeVariant::Dark)
               ? Color::mix(tk.destructive, Color::hex(0xf87171), 0.75f)
               : Color::hex(0xdc2626);
}

const std::string& resolve_inline_diff(ChatCtx& ctx, size_t turn_idx, const TurnFileEdit& f) {
    const std::string key = edited_diff_key(turn_idx, f.path);
    auto it = ctx.file_diff_cache.find(key);
    if (it != ctx.file_diff_cache.end()) return it->second;
    std::string text = f.diff;
    if (text.empty() && !ctx.state.active_cwd.empty() && git::is_repo(ctx.state.active_cwd)) {
        auto res = git::diff(ctx.state.active_cwd, f.path, false);
        if (res) text = std::move(res.value());
    }
    auto [ins, _] = ctx.file_diff_cache.emplace(key, std::move(text));
    return ins->second;
}

std::vector<std::string_view> split_lines_view(std::string_view s) {
    std::vector<std::string_view> lines;
    if (s.empty()) return lines;
    size_t pos = 0;
    while (pos < s.size()) {
        const size_t nl = s.find('\n', pos);
        if (nl == std::string_view::npos) {
            lines.push_back(s.substr(pos));
            break;
        }
        lines.push_back(s.substr(pos, nl - pos));
        pos = nl + 1;
    }
    return lines;
}

std::string ellipsize_text(IRenderer& r, std::string_view text, float max_w, float size, FontStyle style) {
    if (max_w <= 8.f) return {};
    if (text_width(r, text, size, style) <= max_w) return std::string(text);
    static constexpr std::string_view kEll = "...";
    const float ell_w = text_width(r, kEll, size, style);
    if (ell_w >= max_w) return std::string(kEll);
    size_t len = text.size();
    while (len > 0) {
        size_t prev = len - 1;
        while (prev > 0 && (static_cast<unsigned char>(text[prev]) & 0xC0) == 0x80) --prev;
        len = prev;
        if (text_width(r, text.substr(0, len), size, style) + ell_w <= max_w) {
            return std::string(text.substr(0, len)) + "...";
        }
    }
    return std::string(kEll);
}

float measure_inline_diff_height(IRenderer& r, ChatCtx& ctx, size_t turn_idx, const TurnFileEdit& f) {
    const float mono_lh = nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Mono) + 3.f;
    const std::string& diff = resolve_inline_diff(ctx, turn_idx, f);
    if (diff.empty()) return mono_lh + 14.f;
    const auto lines = split_lines_view(diff);
    const size_t shown = std::min(lines.size(), kInlineDiffMaxLines);
    const bool truncated = lines.size() > kInlineDiffMaxLines;
    return static_cast<float>(shown) * mono_lh + 14.f + (truncated ? 20.f : 0.f);
}

float measure_edited_files_card(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, size_t idx) {
    if (t.edited_files.empty()) return 0.f;
    float h = kEditedHeaderH;
    if (t.edited_files_expanded) {
        for (const auto& f : t.edited_files) {
            h += kEditedRowH;
            if (ctx.expanded_file_diffs.count(edited_diff_key(idx, f.path)) != 0) {
                h += measure_inline_diff_height(r, ctx, idx, f);
            }
        }
    }
    return h;
}
// Recovery-button strip reserved at the bottom of the LAST error annotation:
// 20px buttons with an 8px bottom inset (the gap above them is kErrorPad).
constexpr float kErrorBtnH = 20.f;
constexpr float kErrorBtnPadX = 8.f;
constexpr float kErrorBtnGap = 6.f;

float error_actions_height(IRenderer& r, float inner_w, bool can_recall) {
    const char* labels_with_recall[] = {"Copy error", "Edit & resend", "Retry",
                                        "Change model", "Continue task"};
    const char* labels_no_recall[] = {"Copy error", "Change model", "Continue task"};
    const char** labels = can_recall ? labels_with_recall : labels_no_recall;
    const size_t count = can_recall ? 5 : 3;
    float x = 0.f;
    int rows = 1;
    for (size_t i = 0; i < count; ++i) {
        const float w = text_width(r, labels[i], metrics::TEXT_UI_XS, FontStyle::UiMedium) +
                        2.f * kErrorBtnPadX;
        if (x > 0.f && x + w > inner_w) {
            ++rows;
            x = 0.f;
        }
        x += w + kErrorBtnGap;
    }
    return static_cast<float>(rows) * kErrorBtnH +
           static_cast<float>(std::max(0, rows - 1)) * 4.f + 8.f;
}

// Label + width of the "N images" chip shown on user turns with attachments.
std::string image_chip_label(uint32_t count) {
    return count == 1 ? std::string("1 image") : std::to_string(count) + " images";
}

float image_chip_width(IRenderer& r, uint32_t count) {
    return 8.f + 12.f + 6.f +
           text_width(r, image_chip_label(count), metrics::TEXT_UI_SM, FontStyle::UiMedium) + 10.f;
}

// Hash of everything that affects a turn's layout, so cached layouts are
// rebuilt only when the underlying content actually changed.
uint64_t turn_content_hash(ChatCtx& ctx, const TranscriptTurn& t, size_t idx, bool running, bool last,
                           bool is_last_error, bool can_recall) {
    uint64_t h = fnv1a(t.text);
    fnv1a_mix(h, t.thinking);
    fnv1a_mix(h, t.error);
    h ^= static_cast<uint64_t>(t.kind) * 0x9E3779B97F4A7C15ull;
    h ^= t.duration_ms * 0x100000001B3ull;
    h ^= static_cast<uint64_t>(t.work_logs_expanded) << 8;
    h ^= static_cast<uint64_t>(t.edited_files_expanded) << 15;
    h ^= static_cast<uint64_t>(running && last) << 9;
    h ^= static_cast<uint64_t>(ctx.expanded_thinking.count(idx) != 0) << 10;
    h ^= static_cast<uint64_t>(ctx.expanded_error_details.count(idx) != 0) << 14;
    h ^= static_cast<uint64_t>(running && last && t.text.empty()) << 11;
    h ^= static_cast<uint64_t>(is_last_error) << 12;  // recovery strip reserved
    h ^= static_cast<uint64_t>(can_recall) << 13;
    h ^= static_cast<uint64_t>(t.image_count) * 0x9E3779B97F4A7C15ull;
    if (turn_any_running(t)) h ^= unix_time_ms() / 1000;  // live duration ticks once a second
    for (const WorkLogEntry& e : t.work_logs) {
        fnv1a_mix(h, e.id);
        fnv1a_mix(h, e.tool_name);
        fnv1a_mix(h, e.summary);
        fnv1a_mix(h, e.output);
        h ^= static_cast<uint64_t>(e.running) << 16;
        h ^= static_cast<uint64_t>(e.is_error) << 17;
        h ^= static_cast<uint64_t>(e.is_subagent) << 18;
        if (e.is_subagent) {
            fnv1a_mix(h, e.subagent_role);
            fnv1a_mix(h, e.subagent_backend);
            fnv1a_mix(h, e.subagent_session_id);
            fnv1a_mix(h, e.subagent_branch);
            fnv1a_mix(h, e.subagent_status_line);
            h ^= static_cast<uint64_t>(e.subagent_steps) * 0x9E3779B97F4A7C15ull;
        }
        // Mixed (not XOR'd into one bit) so two toggled rows can't cancel out.
        fnv1a_mix(h, ctx.expanded_outputs.count(e.id) != 0 ? "o1" : "o0");
        fnv1a_mix(h, ctx.expanded_outputs.count("grp:" + e.id) != 0 ? "g1" : "g0");  // work_log group rows
        h ^= e.started_ms;
        h ^= e.finished_ms * 0x100000001B3ull;
    }
    for (const TurnFileEdit& f : t.edited_files) {
        fnv1a_mix(h, f.path);
        h ^= static_cast<uint64_t>(f.additions) * 0x9E3779B97F4A7C15ull;
        h ^= static_cast<uint64_t>(f.deletions) * 0xBF58476D1CE4E5B9ull;
        fnv1a_mix(h, ctx.expanded_file_diffs.count(edited_diff_key(idx, f.path)) != 0 ? "d1" : "d0");
    }
    return h;
}

float measure_subagent_cards(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, float col_w);
void render_subagent_cards(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, size_t idx,
                           Point origin, float col_w, Rect view, float card_h);

void ensure_turn_layout(IRenderer& r, ChatCtx& ctx, size_t idx, float col_w,
                        bool is_last_error, bool can_recall) {
    auto rt = ctx.state.active_runtime();
    if (!rt || idx >= rt->turns.size()) return;
    if (ctx.turn_layouts.size() <= idx) ctx.turn_layouts.resize(idx + 1);
    TurnLayout& L = ctx.turn_layouts[idx];
    const TranscriptTurn& t = rt->turns[idx];
    const bool running = rt->running;
    const bool last = (idx + 1 == rt->turns.size());
    uint64_t h = turn_content_hash(ctx, t, idx, running, last, is_last_error, can_recall);
    if (L.valid && L.hash == h && L.width == col_w) return;

    L = TurnLayout{};
    L.hash = h;
    L.width = col_w;
    L.valid = true;

    if (t.kind == TranscriptTurn::Kind::User) {
        L.user_plain = t.text;
        L.user_line_h = nat_line_h(r, metrics::TEXT_CHAT, FontStyle::Ui) + 3.f;
        float card_max = std::min(col_w * kUserMaxWidthRatio, kUserMaxWidthCap);
        float text_w = card_max - 2.f * kUserPadX;
        if (text_w < 60.f) text_w = 60.f;
        wrap_text_block(r, L.user_plain, text_w, metrics::TEXT_CHAT, FontStyle::Ui, L.user_line_h, 0.f,
                        L.user_lines);
        // Bubble hugs its content up to the cap.
        float max_line_w = 0.f;
        for (const LineGeom& ln : L.user_lines) {
            std::string_view piece(L.user_plain.data() + ln.start, ln.end - ln.start);
            max_line_w = std::max(max_line_w, text_width(r, piece, metrics::TEXT_CHAT, FontStyle::Ui));
        }
        // Attached-image chip row rides at the top of the bubble.
        float chip_w = 0.f;
        if (t.image_count > 0) {
            chip_w = image_chip_width(r, t.image_count);
            L.user_images_h = kUserImageChipH + (t.text.empty() ? 0.f : 6.f);
        }
        L.user_card_w = std::min(card_max, std::max(max_line_w, chip_w) + 2.f * kUserPadX);
        if (L.user_card_w < 40.f) L.user_card_w = 40.f;
        float lines_h = 0.f;
        if (!t.text.empty()) {
            lines_h = L.user_lines.empty() ? L.user_line_h
                                           : L.user_lines.back().y + L.user_line_h;
        }
        L.height = L.user_images_h + lines_h + 2.f * kUserPadY;
        return;
    }

    // Assistant turn: thinking strip -> work log -> markdown blocks.
    float y = 0.f;
    if (!t.thinking.empty()) {
        L.thinking_y = y;
        L.thinking_h = kThinkingStripH;
        if (ctx.expanded_thinking.count(idx) != 0) {
            L.thinking_plain = t.thinking;
            L.thinking_line_h = nat_line_h(r, metrics::TEXT_CHAT_SM, FontStyle::Ui) + 3.f;
            float w = col_w - 22.f;
            if (w < 60.f) w = 60.f;
            wrap_text_block(r, L.thinking_plain, w, metrics::TEXT_CHAT_SM, FontStyle::Ui,
                            L.thinking_line_h, 0.f, L.thinking_lines);
            float lines_h = L.thinking_lines.empty()
                                ? L.thinking_line_h
                                : L.thinking_lines.back().y + L.thinking_line_h;
            L.thinking_h += 4.f + lines_h + 6.f;
        }
        y += L.thinking_h + 8.f;
    }

    L.worklog_y = y;
    L.worklog_live = running && last;
    L.worklog_h = measure_work_log(r, ctx, t, col_w, L);
    if (L.worklog_h > 0.f) y += L.worklog_h + 8.f;

    const float sub_h = measure_subagent_cards(r, ctx, t, col_w);
    if (sub_h > 0.f) {
        L.subagents_y = y;
        L.subagents_h = sub_h;
        y += sub_h + 12.f;
    }

    const std::vector<MdBlock>& blocks = parse_markdown_cached(L.text_cache, t.text);
    L.geoms.clear();
    L.geoms.reserve(blocks.size());
    if (running && last && t.thinking.empty() && t.work_logs.empty() && t.text.empty()) {
        L.live_waiting = true;
        y += 26.f;
    }
    for (size_t bi = 0; bi < blocks.size(); ++bi) {
        const MdBlock& b = blocks[bi];
        if (bi > 0 && b.kind == MdBlockKind::Heading) y += 12.f;
        BlockGeom g = layout_block(r, b, col_w);
        g.y = y;
        y += g.h + block_gap_after(b.kind);
        L.geoms.push_back(std::move(g));
    }
    if (!blocks.empty()) y -= block_gap_after(blocks.back().kind);  // no trailing gap
    if (running && last && !blocks.empty() && !L.geoms.empty()) {
        const MdBlock& last_b = blocks.back();
        const BlockGeom& last_g = L.geoms.back();
        if (last_b.kind == MdBlockKind::CodeBlock || last_b.kind == MdBlockKind::Table ||
            last_b.kind == MdBlockKind::HorizontalRule) {
            L.streaming_tip = Point{0.f, y + 8.f};
        } else if (!last_g.lines.empty()) {
            const LineGeom& ln = last_g.lines.back();
            const std::string_view piece(last_g.plain.data() + ln.start, ln.end - ln.start);
            const float end_x = last_g.text_x +
                                text_width(r, piece, last_g.font_size,
                                           last_b.kind == MdBlockKind::Heading ? FontStyle::UiBold
                                                                               : FontStyle::Ui) +
                                5.f;
            L.streaming_tip = Point{std::min(col_w - 6.f, end_x),
                                    last_g.y + ln.y + (ln.h - 6.5f) * 0.5f};
        }
    }
    if (!L.worklog_live && !t.edited_files.empty()) {
        if (y > 0.f) y += 14.f;
        L.edited_files_y = y;
        L.edited_files_h = measure_edited_files_card(r, ctx, t, idx);
        y += L.edited_files_h;
    }
    if (!t.error.empty()) {
        if (!blocks.empty() || L.edited_files_y >= 0.f) y += 10.f;
        const float line_h = nat_line_h(r, metrics::TEXT_CHAT_SM, FontStyle::Ui) + 3.f;
        const float mono_lh = nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Mono) + 2.f;
        const float heading_h = 20.f;
        const std::string summary = first_error_summary(t.error);
        const bool show_details = ctx.expanded_error_details.count(idx) != 0;
        L.error_y = y;
        float eh = kErrorPad + heading_h + 4.f;
        std::vector<LineGeom> sum_lines;
        wrap_text_block(r, summary, std::max(60.f, col_w - 2.f * kErrorPad), metrics::TEXT_CHAT_SM,
                        FontStyle::Ui, line_h, 0.f, sum_lines);
        eh += (sum_lines.empty() ? line_h : sum_lines.back().y + line_h) + 6.f;
        eh += 18.f;  // "Show details" / "Hide details" toggle row
        if (show_details) {
            wrap_text_block(r, t.error, std::max(60.f, col_w - 2.f * kErrorPad - 12.f), metrics::TEXT_UI_XS,
                            FontStyle::Mono, mono_lh, 0.f, L.error_lines);
            eh += 6.f + (L.error_lines.empty() ? mono_lh : L.error_lines.back().y + mono_lh) + 12.f;
        } else {
            L.error_lines.clear();
        }
        eh += kErrorPad;
        if (is_last_error) {
            const float inner_w = std::max(60.f, col_w - 2.f * kErrorPad);
            eh += error_actions_height(r, inner_w, can_recall);
        }
        L.error_h = eh;
        y += L.error_h;
    }
    if (!L.worklog_live && (!t.text.empty() || !t.edited_files.empty())) {
        L.actions_y = y + 6.f;
        y = L.actions_y + kActionH;
    }
    L.height = y;
}

void render_thinking(IRenderer& r, ChatCtx& ctx, TranscriptTurn& t, size_t idx, Point origin,
                     float col_w, Rect view, const TurnLayout& L) {
    const Theme& tk = r.theme();
    const bool expanded = ctx.expanded_thinking.count(idx) != 0;
    auto rt = ctx.state.active_runtime();
    const bool live = rt && rt->running && idx + 1 == rt->turns.size() && t.text.empty();
    (void)col_w;

    const bool strip_visible = !(origin.y + kThinkingStripH < view.y || origin.y > view.y + view.h);
    if (strip_visible) {
        float cy = origin.y + kThinkingStripH * 0.5f;
        float x = origin.x + 2.f;
        const std::string label = live ? tr(ctx.state, "Thinking", "思考中")
                                       : tr(ctx.state, "Thought", "思考プロセス");
        const float label_w = text_width(r, label, metrics::TEXT_CHAT_SM, FontStyle::UiMedium);
        const Rect hit_rc{origin.x - 4.f, origin.y, (live ? 18.5f : 0.f) + label_w + 26.f, kThinkingStripH};
        const bool hov = hit_rc.intersect(view).contains(ctx.mouse);
        const float ht = r.animate_value(0x7414C000ull ^ (idx * 131u), hov ? 1.f : 0.f, 20.f);
        const float ty = cy - nat_line_h(r, metrics::TEXT_CHAT_SM, FontStyle::UiMedium) * 0.5f;
        if (live) {
            const float icon = 12.5f;
            r.draw_icon(IconId::Spinner, Rect{x, cy - icon * 0.5f, icon, icon},
                        tk.text_tertiary, ctx.anim_t * 1.15f);
            x += icon + 6.f;
            draw_shimmer_label(r, label, x, ty, metrics::TEXT_CHAT_SM, FontStyle::UiMedium,
                               tk.text_tertiary, tk.foreground.with_alpha(0.92f), ctx.anim_t);
        } else {
            draw_text(r, label, x, ty, metrics::TEXT_CHAT_SM,
                      Color::mix(tk.text_tertiary, tk.foreground, ht * 0.85f), FontStyle::UiMedium);
        }
        x += label_w + 5.f;
        const float chev = 10.5f;
        r.draw_icon(expanded ? IconId::ChevronDown : IconId::ChevronRightSm,
                    Rect{x, cy - chev * 0.5f, chev, chev},
                    Color::mix(tk.text_tertiary, tk.foreground, ht * 0.75f));
        x += chev + 2.f;
        ctx.add_hit_clipped(Rect{origin.x - 4.f, origin.y, x - origin.x + 8.f, kThinkingStripH}, view,
                            HitKind::ToggleThinking, static_cast<uint32_t>(idx));
    }

    if (!expanded) return;
    const float nat = nat_line_h(r, metrics::TEXT_CHAT_SM, FontStyle::Ui);
    const float base_y = origin.y + kThinkingStripH + 4.f;
    const float rail_h = std::max(0.f, L.thinking_h - kThinkingStripH - 12.f);
    if (rail_h > 4.f) {
        r.push_quad(Rect{origin.x + 6.f, base_y + 2.f, 1.5f, rail_h}, tk.border, 0.75f);
    }
    for (const LineGeom& ln : L.thinking_lines) {
        float sy = base_y + ln.y;
        if (sy + ln.h < view.y || sy > view.y + view.h) continue;
        std::string_view piece(L.thinking_plain.data() + ln.start, ln.end - ln.start);
        size_t hs, he;
        if (sel_subrange(ctx, idx, SelSection::Thinking, 0, ln.start, ln.end, hs, he)) {
            const float x0 = origin.x + 20.f +
                text_width(r, piece.substr(0, hs - ln.start), metrics::TEXT_CHAT_SM, FontStyle::Ui);
            const float x1 = origin.x + 20.f +
                text_width(r, piece.substr(0, he - ln.start), metrics::TEXT_CHAT_SM, FontStyle::Ui);
            r.push_quad(Rect{x0, sy + 1.f, x1 - x0, ln.h - 2.f}, tk.accent.with_alpha(0.25f), 3.f);
        }
        draw_text(r, piece, origin.x + 20.f, sy + (ln.h - nat) * 0.5f, metrics::TEXT_CHAT_SM,
                  tk.text_tertiary, FontStyle::Ui);
    }
}

void render_edited_files_card(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, size_t idx,
                              Point origin, float col_w, Rect view, float card_h) {
    if (t.edited_files.empty() || card_h <= 0.f) return;
    const Theme& tk = r.theme();
    const bool dark = tk.variant == ThemeVariant::Dark;
    const Rect card{origin.x, origin.y, col_w, card_h};
    if (card.bottom() < view.y || card.y > view.y + view.h) return;

    const Color card_bg = Color::mix(tk.content_bg, tk.foreground, dark ? 0.025f : 0.018f);
    const Color add_fg = diff_add_fg(tk);
    const Color del_fg = diff_del_fg(tk);
    r.push_quad(card, card_bg, kEditedCardRadius, 1.f, tk.border);

    int total_add = 0;
    int total_del = 0;
    for (const auto& f : t.edited_files) {
        total_add += f.additions;
        total_del += f.deletions;
    }

    // Header row.
    const float hy = card.y;
    const bool header_vis = !(hy + kEditedHeaderH < view.y || hy > view.y + view.h);
    if (header_vis) {
        const float hcy = hy + kEditedHeaderH * 0.5f;
        // Right controls packed right-to-left.
        float rx = card.right() - kEditedPadX + 4.f;
        const Rect chev_btn{rx - 24.f, hcy - 12.f, 24.f, 24.f};
        const bool chev_hov = chev_btn.intersect(view).contains(ctx.mouse);
        r.draw_icon(t.edited_files_expanded ? IconId::ChevronDown : IconId::ChevronRightSm,
                    Rect{chev_btn.x + 6.f, chev_btn.y + 6.f, 12.f, 12.f},
                    chev_hov ? tk.foreground : tk.text_tertiary);
        ctx.add_hit_clipped(chev_btn, view, HitKind::EditedFilesToggle, static_cast<uint32_t>(idx));
        rx = chev_btn.x - 10.f;

        const char* review_lbl = tr(ctx.state, "Review", "レビュー");
        const float rev_tw = text_width(r, review_lbl, 13.f, FontStyle::UiMedium);
        const float rev_w = rev_tw + 28.f;
        const Rect rev_btn{rx - rev_w, hcy - 15.f, rev_w, 30.f};
        const bool rev_hov = rev_btn.intersect(view).contains(ctx.mouse);
        const float rht = r.animate_value(0xED17F100ull ^ (idx * 31u), rev_hov ? 1.f : 0.f, 22.f);
        r.push_quad(rev_btn, tk.foreground.with_alpha((dark ? 0.045f : 0.04f) + rht * 0.05f),
                    8.f, 1.f, tk.border_heavy);
        draw_text(r, review_lbl, rev_btn.x + (rev_btn.w - rev_tw) * 0.5f,
                  rev_btn.y + (rev_btn.h - nat_line_h(r, 13.f, FontStyle::UiMedium)) * 0.5f,
                  13.f, tk.foreground, FontStyle::UiMedium);
        ctx.add_hit_clipped(rev_btn, view, HitKind::EditedFilesReview, static_cast<uint32_t>(idx));
        rx = rev_btn.x - 14.f;

        const char* undo_lbl = tr(ctx.state, "Undo", "元に戻す");
        const float undo_tw = text_width(r, undo_lbl, 13.f, FontStyle::Ui);
        const float undo_w = undo_tw + 5.f + 13.f + 10.f;
        const Rect undo_btn{rx - undo_w, hcy - 14.f, undo_w, 28.f};
        const bool undo_hov = undo_btn.intersect(view).contains(ctx.mouse);
        const Color undo_col = undo_hov ? tk.foreground : tk.text_secondary;
        draw_text(r, undo_lbl, undo_btn.x + 5.f,
                  undo_btn.y + (undo_btn.h - nat_line_h(r, 13.f, FontStyle::Ui)) * 0.5f,
                  13.f, undo_col, FontStyle::Ui);
        r.draw_icon(IconId::Undo,
                    Rect{undo_btn.x + 5.f + undo_tw + 5.f, hcy - 6.5f, 13.f, 13.f},
                    undo_col);
        ctx.add_hit_clipped(undo_btn, view, HitKind::EditedFilesUndo, static_cast<uint32_t>(idx));
        rx = undo_btn.x - 8.f;

        // Left: diff badge + stacked title and +A -D totals.
        r.draw_icon(IconId::DiffBadge, Rect{card.x + kEditedPadX, hcy - 8.f, 16.f, 16.f},
                    tk.text_tertiary);
        const float tx = card.x + kEditedPadX + 16.f + 12.f;
        const std::string title = is_ja(ctx.state)
            ? std::to_string(t.edited_files.size()) + " 個のファイルを編集"
            : (t.edited_files.size() == 1
                   ? std::string("Edited 1 file")
                   : "Edited " + std::to_string(t.edited_files.size()) + " files");
        const float title_lh = nat_line_h(r, 13.5f, FontStyle::UiMedium);
        const float stat_lh = nat_line_h(r, 12.5f, FontStyle::UiMedium);
        const float stack_y = hcy - (title_lh + 2.f + stat_lh) * 0.5f;
        draw_text(r, title, tx, stack_y, 13.5f, tk.foreground, FontStyle::UiMedium);
        const std::string add_s = "+" + std::to_string(total_add);
        const std::string del_s = "-" + std::to_string(total_del);
        draw_text(r, add_s, tx, stack_y + title_lh + 2.f, 12.5f, add_fg, FontStyle::UiMedium);
        const float add_w = text_width(r, add_s, 12.5f, FontStyle::UiMedium);
        draw_text(r, del_s, tx + add_w + 8.f, stack_y + title_lh + 2.f, 12.5f, del_fg, FontStyle::UiMedium);

        const Rect header_toggle{card.x, hy, std::max(0.f, rx - card.x), kEditedHeaderH};
        ctx.add_hit_clipped(header_toggle, view, HitKind::EditedFilesToggle, static_cast<uint32_t>(idx));
    }

    if (!t.edited_files_expanded) return;

    float ry = hy + kEditedHeaderH;
    for (size_t fi = 0; fi < t.edited_files.size(); ++fi) {
        const TurnFileEdit& f = t.edited_files[fi];
        const bool diff_open = ctx.expanded_file_diffs.count(edited_diff_key(idx, f.path)) != 0;
        const bool is_last_row = (fi + 1 == t.edited_files.size());
        const bool row_vis = !(ry + kEditedRowH < view.y || ry > view.y + view.h);
        if (row_vis) {
            r.push_line(Point{card.x + 1.f, ry}, Point{card.right() - 1.f, ry}, 1.f,
                        fi == 0 ? tk.border : tk.border_light);
            const float rcy = ry + kEditedRowH * 0.5f;

            // Right controls packed right-to-left.
            float rx = card.right() - kEditedPadX + 4.f;
            const Rect fchev{rx - 22.f, rcy - 11.f, 22.f, 22.f};
            const bool fchev_hov = fchev.intersect(view).contains(ctx.mouse);
            r.draw_icon(diff_open ? IconId::ChevronDown : IconId::ChevronRightSm,
                        Rect{fchev.x + 5.5f, fchev.y + 5.5f, 11.f, 11.f},
                        fchev_hov ? tk.foreground : tk.text_tertiary);
            ctx.add_hit_clipped(fchev, view, HitKind::EditedFileToggleDiff,
                                static_cast<uint32_t>(idx), f.path);
            rx = fchev.x - 6.f;

            const Rect fbtn{rx - 24.f, rcy - 12.f, 24.f, 24.f};
            const bool fbtn_hov = fbtn.intersect(view).contains(ctx.mouse);
            r.draw_icon(IconId::Folder, Rect{fbtn.x + 5.f, fbtn.y + 5.f, 14.f, 14.f},
                        fbtn_hov ? tk.foreground : tk.text_tertiary);
            ctx.add_hit_clipped(fbtn, view, HitKind::EditedFileReveal,
                                static_cast<uint32_t>(idx), f.path);
            rx = fbtn.x - 10.f;

            const std::string add_s = "+" + std::to_string(f.additions);
            const std::string del_s = "-" + std::to_string(f.deletions);
            const float del_w = text_width(r, del_s, 13.f, FontStyle::Ui);
            const float add_w = text_width(r, add_s, 13.f, FontStyle::Ui);
            const float stat_y = rcy - nat_line_h(r, 13.f, FontStyle::Ui) * 0.5f;
            draw_text(r, del_s, rx - del_w, stat_y, 13.f, del_fg, FontStyle::Ui);
            rx -= del_w + 6.f;
            draw_text(r, add_s, rx - add_w, stat_y, 13.f, add_fg, FontStyle::Ui);
            rx -= add_w + 14.f;

            // Left: </> icon + relative path (underline on hover only).
            r.draw_icon(IconId::Code, Rect{card.x + kEditedPadX, rcy - 7.f, 14.f, 14.f},
                        tk.text_tertiary);
            const float px = card.x + kEditedPadX + 14.f + 10.f;
            const float avail_w = std::max(40.f, rx - px);
            const std::string shown_path = ellipsize_text(r, f.path, avail_w, 13.5f, FontStyle::Ui);
            const float path_w = text_width(r, shown_path, 13.5f, FontStyle::Ui);
            const float path_lh = nat_line_h(r, 13.5f, FontStyle::Ui);
            const float path_y = rcy - path_lh * 0.5f;
            const Rect path_hit{px, ry + 6.f, path_w, kEditedRowH - 12.f};
            const bool path_hov = path_hit.intersect(view).contains(ctx.mouse);
            draw_text(r, shown_path, px, path_y, 13.5f, tk.foreground, FontStyle::Ui);
            if (path_hov) {
                const float uy = path_y + path_lh - 1.5f;
                r.push_line(Point{px, uy}, Point{px + path_w, uy}, 1.f,
                            tk.foreground.with_alpha(0.90f));
            }
            ctx.add_hit_clipped(path_hit, view, HitKind::EditedFileOpen,
                                static_cast<uint32_t>(idx), f.path);
        }
        ry += kEditedRowH;

        if (diff_open) {
            const float dh = measure_inline_diff_height(r, ctx, idx, f);
            const Rect dbox{card.x + 1.f, ry, card.w - 2.f, dh};
            if (dbox.bottom() >= view.y && dbox.y <= view.y + view.h) {
                if (is_last_row) {
                    r.push_quad_radii(dbox, tk.code_block_bg,
                                      Radii{0.f, 0.f, kEditedCardRadius - 1.f, kEditedCardRadius - 1.f});
                } else {
                    r.push_quad(dbox, tk.code_block_bg, 0.f);
                }
                r.push_line(Point{dbox.x, dbox.y}, Point{dbox.right(), dbox.y}, 1.f, tk.border_light);
                const float mono_lh = nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Mono) + 3.f;
                const std::string& diff = resolve_inline_diff(ctx, idx, f);
                float ly = dbox.y + 7.f;
                if (diff.empty()) {
                    draw_text(r, tr(ctx.state, "No diff preview available", "差分プレビューはありません"),
                              dbox.x + kEditedPadX, ly, metrics::TEXT_UI_XS,
                              tk.text_tertiary, FontStyle::Ui);
                } else {
                    const auto lines = split_lines_view(diff);
                    const size_t shown = std::min(lines.size(), kInlineDiffMaxLines);
                    r.push_clip(dbox.intersect(view));
                    for (size_t li = 0; li < shown; ++li) {
                        const std::string_view line = lines[li];
                        if (ly + mono_lh >= view.y && ly <= view.y + view.h) {
                            Color fg = tk.text_secondary;
                            if (!line.empty() && line[0] == '+' && (line.size() < 3 || line[1] != '+' || line[2] != '+')) {
                                r.push_quad(Rect{dbox.x, ly, dbox.w, mono_lh}, tk.diff_added_bg, 0.f);
                                fg = add_fg;
                            } else if (!line.empty() && line[0] == '-' && (line.size() < 3 || line[1] != '-' || line[2] != '-')) {
                                r.push_quad(Rect{dbox.x, ly, dbox.w, mono_lh}, tk.diff_deleted_bg, 0.f);
                                fg = del_fg;
                            } else if (line.rfind("@@", 0) == 0) {
                                fg = tk.text_tertiary;
                            }
                            draw_text(r, line, dbox.x + kEditedPadX, ly + 1.f,
                                      metrics::TEXT_UI_XS, fg, FontStyle::Mono);
                        }
                        ly += mono_lh;
                    }
                    r.pop_clip();
                    if (lines.size() > kInlineDiffMaxLines) {
                        const size_t rem = lines.size() - kInlineDiffMaxLines;
                        const std::string more = is_ja(ctx.state)
                            ? "残り " + std::to_string(rem) + " 行 — レビューで開く"
                            : "+" + std::to_string(rem) + " more lines — Open in Review";
                        const float mw = text_width(r, more, metrics::TEXT_UI_XS, FontStyle::UiMedium);
                        const Rect mrc{dbox.x + kEditedPadX, ly + 2.f, mw, 18.f};
                        const bool mhov = mrc.intersect(view).contains(ctx.mouse);
                        draw_text(r, more, mrc.x, mrc.y + 1.f, metrics::TEXT_UI_XS,
                                  mhov ? tk.foreground : tk.text_secondary, FontStyle::UiMedium);
                        ctx.add_hit_clipped(mrc, view, HitKind::EditedFilesReview,
                                            static_cast<uint32_t>(idx), f.path);
                    }
                }
            }
            ry += dh;
        }
    }
}

void render_turn(IRenderer& r, ChatCtx& ctx, size_t idx, Point origin, float col_w, Rect view,
                 const ErrorRecoveryTarget& recovery) {
    auto rt = ctx.state.active_runtime();
    if (!rt || idx >= rt->turns.size() || idx >= ctx.turn_layouts.size()) return;
    TranscriptTurn& t = rt->turns[idx];
    const TurnLayout& L = ctx.turn_layouts[idx];
    const Theme& tk = r.theme();

    if (t.kind == TranscriptTurn::Kind::User) {
        Rect card{origin.x + col_w - L.user_card_w, origin.y, L.user_card_w, L.height};
        const Rect row_hover_rc{origin.x, origin.y, col_w, L.height};
        const bool user_hov = row_hover_rc.intersect(view).contains(ctx.mouse);
        const float uht = r.animate_value(0x05E2C099ull ^ (idx * 131u), user_hov ? 1.f : 0.f, 20.f);
        r.push_quad(card, tk.user_msg_bg, kUserBubbleRadius, 0.5f, tk.border_light);
        if (!t.text.empty() && card.x - 26.f >= origin.x) {
            const Rect copy_btn{card.x - 26.f, card.y + (card.h - kActionH) * 0.5f, kActionH, kActionH};
            const bool copy_hov = copy_btn.intersect(view).contains(ctx.mouse);
            const bool is_copied = ctx.anim_t < ctx.copied_until_t && ctx.copied_hash == fnv1a(t.text);
            if (is_copied) r.request_animation_tick();
            const float show_a = is_copied ? 1.f : uht;
            if (show_a > 0.01f) {
                if (copy_hov) r.push_quad(copy_btn, tk.list_hover.mul_alpha(show_a), 6.f);
                const Color ic = is_copied ? tk.success
                                           : (copy_hov ? tk.foreground : tk.text_tertiary).mul_alpha(show_a);
                r.draw_icon(is_copied ? IconId::Check : IconId::Copy, copy_btn.inset(5.f), ic);
            }
            ctx.add_hit_clipped(copy_btn, view, HitKind::CopyCode, 0, t.text);
        }
        float base_y = origin.y + kUserPadY;
        if (t.image_count > 0 && L.user_images_h > 0.f) {
            // "N images" chip row at the top of the bubble.
            const float size = metrics::TEXT_UI_SM;
            const float chip_w = image_chip_width(r, t.image_count);
            Rect chip{card.x + card.w - kUserPadX - chip_w, base_y, chip_w, kUserImageChipH};
            r.push_quad(chip, Color::mix(tk.user_msg_bg, tk.foreground, 0.06f),
                        kUserImageChipH * 0.5f, 1.f, tk.border_light);
            r.draw_icon(IconId::Image,
                        Rect{chip.x + 8.f, chip.y + (kUserImageChipH - 12.f) * 0.5f, 12.f, 12.f},
                        tk.text_secondary);
            draw_text(r, image_chip_label(t.image_count), chip.x + 8.f + 12.f + 6.f,
                      chip.y + (kUserImageChipH - nat_line_h(r, size, FontStyle::UiMedium)) * 0.5f,
                      size, tk.text_secondary, FontStyle::UiMedium);
            base_y += L.user_images_h;
        }
        const float nat = nat_line_h(r, metrics::TEXT_CHAT, FontStyle::Ui);
        for (const LineGeom& ln : L.user_lines) {
            float sy = base_y + ln.y;
            if (sy + ln.h < view.y || sy > view.y + view.h) continue;
            std::string_view piece(L.user_plain.data() + ln.start, ln.end - ln.start);
            size_t hs, he;
            if (sel_subrange(ctx, idx, SelSection::User, 0, ln.start, ln.end, hs, he)) {
                const float x0 = card.x + kUserPadX +
                    text_width(r, piece.substr(0, hs - ln.start), metrics::TEXT_CHAT, FontStyle::Ui);
                const float x1 = card.x + kUserPadX +
                    text_width(r, piece.substr(0, he - ln.start), metrics::TEXT_CHAT, FontStyle::Ui);
                r.push_quad(Rect{x0, sy + 1.f, x1 - x0, ln.h - 2.f}, tk.accent.with_alpha(0.25f), 3.f);
            }
            draw_text(r, piece, card.x + kUserPadX, sy + (ln.h - nat) * 0.5f, metrics::TEXT_CHAT,
                      tk.foreground, FontStyle::Ui);
        }
        return;
    }

    if (L.live_waiting) {
        const float cy = origin.y + 13.f;
        const float sp = 13.f;
        r.draw_icon(IconId::Spinner, Rect{origin.x + 2.f, cy - sp * 0.5f, sp, sp},
                    tk.text_tertiary, ctx.anim_t * 1.15f);
        std::string wait_lbl = tr(ctx.state, "Working", "処理中");
        if (t.timestamp_ms > 0) {
            const uint64_t now_ms = unix_time_ms();
            if (now_ms > t.timestamp_ms + 1000) {
                wait_lbl += " for " + format_duration_ms(now_ms - t.timestamp_ms);
            }
        }
        const float wy = cy - nat_line_h(r, 13.f, FontStyle::UiMedium) * 0.5f;
        draw_shimmer_label(r, wait_lbl, origin.x + 2.f + sp + 7.f, wy, 13.f, FontStyle::UiMedium,
                           tk.text_tertiary, tk.foreground.with_alpha(0.92f), ctx.anim_t);
    }
    if (!t.thinking.empty() && L.thinking_h > 0.f) {
        render_thinking(r, ctx, t, idx, Point{origin.x, origin.y + L.thinking_y}, col_w, view, L);
    }
    if (L.worklog_h > 0.f) {
        render_work_log(r, ctx, t, L, idx, Point{origin.x, origin.y + L.worklog_y}, col_w, view);
    }
    if (L.subagents_y >= 0.f && L.subagents_h > 0.f) {
        render_subagent_cards(r, ctx, t, idx, Point{origin.x, origin.y + L.subagents_y},
                              col_w, view, L.subagents_h);
    }
    const std::vector<MdBlock>& blocks = L.text_cache.blocks;
    const size_t count = std::min(blocks.size(), L.geoms.size());
    for (size_t bi = 0; bi < count; ++bi) {
        ctx.sel_render_turn = idx;
        ctx.sel_render_block = bi;
        render_block(r, ctx, blocks[bi], L.geoms[bi], Point{origin.x, origin.y + L.geoms[bi].y}, view);
    }
    ctx.sel_render_turn = std::string::npos;
    ctx.sel_render_block = std::string::npos;
    if (L.worklog_live && !t.text.empty() && L.streaming_tip.x >= 0.f) {
        r.request_animation_tick();
        const float pulse = 0.28f + 0.60f * (0.5f + 0.5f * std::sin(ctx.anim_t * 4.8f));
        const float d = 6.5f;
        const float ox = origin.x + L.streaming_tip.x;
        const float oy = origin.y + L.streaming_tip.y;
        if (oy + d >= view.y && oy <= view.y + view.h) {
            r.push_quad(Rect{ox, oy, d, d}, tk.foreground.with_alpha(pulse), d * 0.5f);
        }
    }
    if (L.edited_files_y >= 0.f && !t.edited_files.empty()) {
        render_edited_files_card(r, ctx, t, idx, Point{origin.x, origin.y + L.edited_files_y},
                                 col_w, view, L.edited_files_h);
    }
    if (L.error_y >= 0.f) {
        const Rect box{origin.x, origin.y + L.error_y, col_w, L.error_h};
        r.push_quad(box, tk.destructive.with_alpha(0.06f), metrics::RADIUS_MD, 1.f, tk.destructive.with_alpha(0.28f));
        float ey = box.y + kErrorPad;
        r.draw_icon(IconId::AlertCircle, Rect{box.x + kErrorPad, ey + 2.f, 15.f, 15.f}, tk.destructive);
        draw_text(r, tr(ctx.state, "Task interrupted", "タスクが中断されました"),
                  box.x + kErrorPad + 22.f, ey + 1.f, metrics::TEXT_CHAT_SM, tk.foreground, FontStyle::UiSemiBold);
        ey += 24.f;
        const std::string summary = first_error_summary(t.error);
        const float sum_lh = nat_line_h(r, metrics::TEXT_CHAT_SM, FontStyle::Ui) + 3.f;
        std::vector<LineGeom> sum_lines;
        wrap_text_block(r, summary, std::max(60.f, col_w - 2.f * kErrorPad), metrics::TEXT_CHAT_SM,
                        FontStyle::Ui, sum_lh, 0.f, sum_lines);
        const float nat = nat_line_h(r, metrics::TEXT_CHAT_SM, FontStyle::Ui);
        for (const LineGeom& ln : sum_lines) {
            const float sy = ey + ln.y;
            if (sy + ln.h >= view.y && sy <= view.y + view.h) {
                draw_text(r, std::string_view(summary).substr(ln.start, ln.end - ln.start),
                          box.x + kErrorPad, sy + (ln.h - nat) * 0.5f, metrics::TEXT_CHAT_SM,
                          tk.text_secondary, FontStyle::Ui);
            }
        }
        ey += (sum_lines.empty() ? sum_lh : sum_lines.back().y + sum_lh) + 6.f;

        const bool show_details = ctx.expanded_error_details.count(idx) != 0;
        const char* det_lbl = show_details ? tr(ctx.state, "Hide details", "詳細を隠す")
                                           : tr(ctx.state, "Show details", "詳細を表示");
        const float det_w = text_width(r, det_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium) + 18.f;
        Rect det_btn{box.x + kErrorPad, ey, det_w, 18.f};
        r.draw_icon(show_details ? IconId::ChevronDown : IconId::ChevronRightSm,
                    Rect{det_btn.x, det_btn.y + 4.f, 10.f, 10.f}, tk.text_tertiary);
        draw_text(r, det_lbl, det_btn.x + 14.f,
                  det_btn.y + (18.f - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::UiMedium)) * 0.5f,
                  metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::UiMedium);
        ctx.add_hit_clipped(det_btn, view, HitKind::ErrorToggleDetails, static_cast<uint32_t>(idx));
        ey += 22.f;

        if (show_details) {
            const float mono_lh = nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Mono) + 2.f;
            const float raw_h = (L.error_lines.empty() ? mono_lh : L.error_lines.back().y + mono_lh) + 10.f;
            Rect raw_box{box.x + kErrorPad, ey, box.w - 2.f * kErrorPad, raw_h};
            r.push_quad(raw_box, tk.code_block_bg, 6.f, 1.f, tk.border);
            for (const LineGeom& ln : L.error_lines) {
                const float sy = raw_box.y + 5.f + ln.y;
                if (sy + ln.h < view.y || sy > view.y + view.h) continue;
                const std::string_view piece = std::string_view(t.error).substr(ln.start, ln.end - ln.start);
                size_t hs, he;
                if (sel_subrange(ctx, idx, SelSection::Error, 0, ln.start, ln.end, hs, he)) {
                    const float x0 = raw_box.x + 6.f +
                        text_width(r, piece.substr(0, hs - ln.start), metrics::TEXT_UI_XS, FontStyle::Mono);
                    const float x1 = raw_box.x + 6.f +
                        text_width(r, piece.substr(0, he - ln.start), metrics::TEXT_UI_XS, FontStyle::Mono);
                    r.push_quad(Rect{x0, sy + 1.f, x1 - x0, ln.h - 2.f}, tk.accent.with_alpha(0.25f), 3.f);
                }
                draw_text(r, piece, raw_box.x + 6.f, sy, metrics::TEXT_UI_XS, tk.foreground, FontStyle::Mono);
            }
        }
        // Always show recovery actions on the LAST error annotation so the
        // user can immediately resume, swap models, retry, recall, or copy.
        if (recovery.error_turn == idx) {
            ctx.add_hit_clipped(box, view, HitKind::ErrorBoxHover, static_cast<uint32_t>(idx));
            const bool can_recall = recovery.anchor_valid &&
                                    recovery.user_turn != std::string::npos &&
                                    recovery.user_turn < rt->turns.size();
            const float btn_size = metrics::TEXT_UI_XS;
            struct ErrBtn {
                const char* label;
                HitKind kind;
                std::string payload;
                int slot;
                bool primary;
            };
            std::vector<ErrBtn> btns;
            btns.push_back({"Copy error", HitKind::ErrorCopy, t.error, 1, false});
            if (can_recall) {
                btns.push_back({"Edit & resend", HitKind::ErrorRecall, rt->turns[recovery.user_turn].text, 0, false});
                btns.push_back({"Retry", HitKind::ErrorRetry, rt->turns[recovery.user_turn].text, 2, false});
            }
            btns.push_back({"Change model", HitKind::ErrorChangeModel, "", 4, false});
            btns.push_back({"Continue task", HitKind::ErrorContinue, "", 3, true});

            // Pack right-to-left, wrapping upward if the card is narrow.
            float x = box.x + box.w - kErrorPad;
            float row_y = box.y + box.h - 8.f - kErrorBtnH;
            const float min_x = box.x + kErrorPad;
            for (const ErrBtn& eb : btns) {
                const float tw = text_width(r, eb.label, btn_size, FontStyle::UiMedium);
                const float w = tw + 2.f * kErrorBtnPadX;
                if (x < box.x + box.w - kErrorPad && x - w < min_x) {
                    x = box.x + box.w - kErrorPad;
                    row_y -= (kErrorBtnH + 4.f);
                }
                x -= w;
                const Rect btn{x, row_y, w, kErrorBtnH};
                x -= kErrorBtnGap;
                const bool hot = ctx.hovered_error_action == static_cast<int>(idx) * 5 + eb.slot;
                const bool is_change_model = (eb.kind == HitKind::ErrorChangeModel);
                const uint64_t ekey = 0xE8800000ull ^ (idx * 31u + static_cast<uint64_t>(eb.slot));
                const float eht = r.animate_value(ekey, hot ? 1.f : 0.f, 22.f);
                if (eb.primary) {
                    r.push_quad(btn,
                                Color::mix(tk.destructive.with_alpha(0.16f), tk.destructive.with_alpha(0.26f), eht),
                                metrics::RADIUS_SM, 1.f, tk.destructive.with_alpha(0.38f));
                } else if (is_change_model) {
                    r.push_quad(btn, Color::mix(tk.btn_secondary_bg, tk.list_hover, eht),
                                metrics::RADIUS_SM, 1.f, tk.border);
                } else {
                    r.push_quad(btn, Color::mix(tk.foreground.with_alpha(0.04f), tk.list_hover, eht),
                                metrics::RADIUS_SM, eht > 0.05f ? 0.5f : 0.f, tk.border.mul_alpha(eht));
                }
                draw_text(r, eb.label, btn.x + (btn.w - tw) * 0.5f,
                          btn.y + (btn.h - nat_line_h(r, btn_size, FontStyle::UiMedium)) * 0.5f,
                          btn_size,
                          eb.primary ? tk.destructive
                                     : (is_change_model || hot ? tk.foreground : tk.text_secondary),
                          FontStyle::UiMedium);
                ctx.add_hit_clipped(btn, view, eb.kind, static_cast<uint32_t>(idx), eb.payload);
            }
        }
    }
    if (L.actions_y >= 0.f) {
        // Message actions under a finished reply (Synara): Copy · Fork · Pin · timestamp.
        // Older turns reveal action icons smoothly on hover; the latest turn keeps them visible.
        const float ay = origin.y + L.actions_y;
        const bool is_copied = ctx.anim_t < ctx.copied_until_t && ctx.copied_hash == fnv1a(t.text);
        if (is_copied) r.request_animation_tick();
        const bool is_latest_turn = (idx + 1 == rt->turns.size());
        const Rect turn_rc{origin.x - 8.f, origin.y, col_w + 16.f, L.height};
        const bool turn_hov = turn_rc.intersect(view).contains(ctx.mouse);
        const float act_vis = r.animate_value(0xAC705000ull ^ (idx * 131u),
                                              (is_latest_turn || turn_hov || is_copied) ? 1.f : 0.f,
                                              20.f);
        auto draw_action = [&](Rect rc, IconId ic, uint64_t key, HitKind kind,
                               uint32_t a, const std::string& payload, bool ok_tint = false) {
            const bool hov = rc.intersect(view).contains(ctx.mouse);
            const float ht = r.animate_value(key, hov ? 1.f : 0.f, 22.f);
            if (act_vis > 0.01f) {
                if (ht > 0.01f) r.push_quad(rc, tk.list_hover.mul_alpha(ht * act_vis), 6.f);
                const Color fg = ok_tint
                                     ? tk.success.mul_alpha(act_vis)
                                     : Color::mix(tk.text_tertiary, tk.foreground, ht).mul_alpha(act_vis);
                r.draw_icon(ic, rc.inset(5.f), fg);
            }
            ctx.add_hit_clipped(rc, view, kind, a, payload);
        };
        const Rect copy_btn{origin.x - 4.f, ay, kActionH, kActionH};
        draw_action(copy_btn, is_copied ? IconId::Check : IconId::Copy,
                    0xAC700001ull ^ (idx * 31u), HitKind::CopyCode, 0, t.text, is_copied);

        const Rect fork_btn{copy_btn.right() + 2.f, ay, kActionH, kActionH};
        draw_action(fork_btn, IconId::Fork, 0xAC700002ull ^ (idx * 31u),
                    HitKind::TurnFork, static_cast<uint32_t>(idx), {});

        const Rect pin_btn{fork_btn.right() + 2.f, ay, kActionH, kActionH};
        draw_action(pin_btn, IconId::Pin, 0xAC700003ull ^ (idx * 31u),
                    HitKind::TurnPin, static_cast<uint32_t>(idx), {});

        const std::string ts = format_turn_timestamp(ctx.state, t.timestamp_ms);
        if (!ts.empty()) {
            draw_text(r, ts, pin_btn.right() + 6.f,
                      ay + (kActionH - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Ui)) * 0.5f,
                      metrics::TEXT_UI_XS, tk.text_tertiary.mul_alpha(std::max(0.45f, act_vis)),
                      FontStyle::Ui);
        }
    }
}

void render_hero(IRenderer& r, ChatCtx& ctx, Rect area) {
    const Theme& tk = r.theme();
    const float cx = area.x + area.w * 0.5f;

    std::string dir = ctx.state.active_cwd.filename().string();
    if (dir.empty()) dir = ctx.state.active_cwd.string();
    if (dir.empty()) dir = "workspace";

    const bool ja = is_ja(ctx.state);
    const std::string prefix = ja ? "" : "What should we do in ";
    const std::string suffix = ja ? " で何をしますか？" : "?";

    const float emblem = 40.f;
    const float title_size = 21.f;
    const float pre_w = text_width(r, prefix, title_size, FontStyle::UiMedium);
    const float proj_w = text_width(r, dir, title_size, FontStyle::UiMedium);
    const float suf_w = text_width(r, suffix, title_size, FontStyle::UiMedium);
    const float total_title_w = pre_w + proj_w + suf_w;
    const float title_h = nat_line_h(r, title_size, FontStyle::UiMedium);

    const float total_h = emblem + 18.f + title_h;
    float y = area.y + std::max(24.f, (area.h - total_h) * 0.5f - 48.f);

    // Quiet monochrome architectural mark (Codex / Synara restraint: no glow,
    // no gradient bevel, no colored shadow), resting on the halftone dot canvas.
    const bool dark = tk.variant == ThemeVariant::Dark;
    if (ctx.state.cfg.empty_canvas_pattern) {
        r.push_dot_grid(area, tk.foreground.with_alpha(dark ? 0.065f : 0.075f), 22.f, 1.0f);
    }
    Rect em{cx - emblem * 0.5f, y, emblem, emblem};
    r.push_quad(em, tk.foreground.with_alpha(dark ? 0.045f : 0.035f), 11.f, 1.f, tk.border);
    r.draw_icon(IconId::Terminal, em.inset(11.f), tk.text_secondary);
    y += emblem + 18.f;

    // Inline prompt heading with clickable project name (hover highlight + underline).
    const float tx0 = cx - total_title_w * 0.5f;
    if (!prefix.empty()) {
        draw_text(r, prefix, tx0, y, title_size, tk.foreground, FontStyle::UiMedium);
    }
    const float px = tx0 + pre_w;
    const Rect proj_hit{px - 4.f, y - 3.f, proj_w + 8.f, title_h + 6.f};
    const float pht = r.animate_value(0x4E801234ull, proj_hit.contains(ctx.mouse) ? 1.f : 0.f, 20.f);
    if (pht > 0.01f) r.push_quad(proj_hit, tk.list_hover.mul_alpha(pht), 6.f);
    draw_text(r, dir, px, y, title_size, tk.foreground, FontStyle::UiMedium);
    r.push_quad({px, y + title_h - 1.f, proj_w, 1.f},
                Color::mix(tk.border_heavy, tk.foreground.with_alpha(0.65f), pht));
    ctx.add_hit(proj_hit, HitKind::ProjectButton, 0);
    draw_text(r, suffix, px + proj_w, y, title_size, tk.foreground, FontStyle::UiMedium);
}

std::vector<const WorkLogEntry*> collect_subagents(const TranscriptTurn& t) {
    std::vector<const WorkLogEntry*> out;
    for (const auto& e : t.work_logs) {
        if (e.is_subagent) out.push_back(&e);
    }
    return out;
}

Color subagent_backend_color(const Theme& tk, std::string_view backend) {
    if (backend == "claude" || backend == "anthropic") return tk.claude_accent;
    if (backend == "codex" || backend == "openai") return Color::hex(0x10a37f);
    if (backend == "gemini" || backend == "google") return tk.blue;
    if (backend == "vibe" || backend == "mistral") return Color::hex(0xf2612d);
    if (backend == "native" || backend == "greencode") return tk.success;
    return tk.text_secondary;
}

std::string subagent_backend_label(std::string_view backend) {
    if (backend.empty() || backend == "native") return "Native";
    return Config::harness_display_name(std::string(backend));
}

constexpr float kSubagentCardRadius = 12.f;
constexpr float kSubagentHeaderH = 34.f;
constexpr float kSubagentRowH = 44.f;
constexpr float kSubagentStatusH = 24.f;
constexpr float kSubagentPadX = 14.f;
constexpr size_t kSubagentPreviewMaxLines = 16;

float measure_subagent_preview_h(IRenderer& r, const WorkLogEntry& e, float col_w) {
    const float mono_lh = nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Mono) + 3.f;
    const float ui_lh = nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Ui) + 2.f;
    float h = 14.f;
    if (!e.summary.empty()) h += ui_lh + 6.f;
    if (e.output.empty()) {
        h += ui_lh;
    } else {
        std::vector<LineGeom> lines;
        wrap_text_block(r, e.output, std::max(80.f, col_w - 2.f * kSubagentPadX - 4.f),
                        metrics::TEXT_UI_XS, FontStyle::Mono, mono_lh, 0.f, lines);
        const size_t shown = std::min(lines.size(), kSubagentPreviewMaxLines);
        h += static_cast<float>(shown) * mono_lh;
        if (lines.size() > kSubagentPreviewMaxLines) h += 18.f;
    }
    if (!e.subagent_session_id.empty()) h += 24.f;
    return h;
}

float measure_subagent_cards(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, float col_w) {
    const auto subs = collect_subagents(t);
    if (subs.empty()) return 0.f;
    float h = (subs.size() >= 2) ? kSubagentHeaderH : 0.f;
    for (const WorkLogEntry* e : subs) {
        h += kSubagentRowH;
        if (e->running && !e->subagent_status_line.empty()) h += kSubagentStatusH;
        if (ctx.expanded_outputs.count(e->id) != 0) h += measure_subagent_preview_h(r, *e, col_w);
    }
    return h;
}

void render_subagent_cards(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, size_t idx,
                           Point origin, float col_w, Rect view, float card_h) {
    const auto subs = collect_subagents(t);
    if (subs.empty() || card_h <= 0.f) return;
    const Theme& tk = r.theme();
    const bool dark = tk.variant == ThemeVariant::Dark;
    const Rect card{origin.x, origin.y, col_w, card_h};
    if (card.bottom() < view.y || card.y > view.y + view.h) return;

    const Color card_bg = Color::mix(tk.content_bg, tk.foreground, dark ? 0.025f : 0.018f);
    r.push_quad(card, card_bg, kSubagentCardRadius, 1.f, tk.border);

    float ry = card.y;
    const bool ja = is_ja(ctx.state);
    if (subs.size() >= 2) {
        size_t running_n = 0;
        for (const auto* e : subs) running_n += e->running ? 1 : 0;
        if (ry + kSubagentHeaderH >= view.y && ry <= view.y + view.h) {
            const float hcy = ry + kSubagentHeaderH * 0.5f;
            const std::string title = ja
                ? "サブエージェント (" + std::to_string(subs.size()) + ")"
                : "Subagents (" + std::to_string(subs.size()) + ")";
            draw_text(r, title, card.x + kSubagentPadX,
                      hcy - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::UiSemiBold) * 0.5f,
                      metrics::TEXT_UI_XS, tk.text_secondary, FontStyle::UiSemiBold);
            if (running_n > 0) {
                const std::string rs = ja
                    ? std::to_string(running_n) + " 件実行中"
                    : std::to_string(running_n) + " running";
                const float rw = text_width(r, rs, metrics::TEXT_UI_XS, FontStyle::UiMedium);
                draw_shimmer_label(r, rs, card.right() - kSubagentPadX - rw,
                                   hcy - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::UiMedium) * 0.5f,
                                   metrics::TEXT_UI_XS, FontStyle::UiMedium,
                                   tk.text_tertiary, tk.foreground.with_alpha(0.92f), ctx.anim_t);
            }
        }
        ry += kSubagentHeaderH;
    }

    const uint64_t now_ms = unix_time_ms();
    for (size_t si = 0; si < subs.size(); ++si) {
        const WorkLogEntry& e = *subs[si];
        const bool expanded = ctx.expanded_outputs.count(e.id) != 0;
        const bool is_last = (si + 1 == subs.size());
        const bool draw_top_rule = (si > 0 || subs.size() >= 2);
        const bool has_status = e.running && !e.subagent_status_line.empty();

        if (ry + kSubagentRowH >= view.y && ry <= view.y + view.h) {
            if (draw_top_rule) {
                r.push_line(Point{card.x + 1.f, ry}, Point{card.right() - 1.f, ry}, 1.f,
                            si == 0 ? tk.border : tk.border_light);
            }
            const float rcy = ry + kSubagentRowH * 0.5f;

            // Right side packed right-to-left: [chevron] [Open ↗] [steps · duration]
            float rx = card.right() - kSubagentPadX + 4.f;
            const Rect chev_btn{rx - 22.f, rcy - 11.f, 22.f, 22.f};
            const bool chev_hov = chev_btn.intersect(view).contains(ctx.mouse);
            r.draw_icon(expanded ? IconId::ChevronDown : IconId::ChevronRightSm,
                        Rect{chev_btn.x + 5.5f, chev_btn.y + 5.5f, 11.f, 11.f},
                        chev_hov ? tk.foreground : tk.text_tertiary);
            ctx.add_hit_clipped(chev_btn, view, HitKind::ToggleToolOutput, 0, e.id);
            rx = chev_btn.x - 6.f;

            if (!e.subagent_session_id.empty()) {
                const char* open_lbl = ja ? "開く ↗" : "Open ↗";
                const float ow = text_width(r, open_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium) + 14.f;
                const Rect obtn{rx - ow, rcy - 11.f, ow, 22.f};
                const bool ohov = obtn.intersect(view).contains(ctx.mouse);
                r.push_quad(obtn, tk.foreground.with_alpha(ohov ? 0.10f : 0.045f), 6.f, 1.f,
                            ohov ? tk.border_heavy : tk.border);
                draw_text(r, open_lbl, obtn.x + 7.f,
                          obtn.y + (obtn.h - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::UiMedium)) * 0.5f,
                          metrics::TEXT_UI_XS, ohov ? tk.foreground : tk.text_secondary,
                          FontStyle::UiMedium);
                ctx.add_hit_clipped(obtn, view, HitKind::OpenSubagentThread,
                                    static_cast<uint32_t>(idx), e.subagent_session_id);
                rx = obtn.x - 10.f;
            }

            std::string meta_txt;
            if (e.subagent_steps > 0) {
                meta_txt = ja ? std::to_string(e.subagent_steps) + " ステップ"
                              : std::to_string(e.subagent_steps) + (e.subagent_steps == 1 ? " step" : " steps");
            }
            uint64_t dur_ms = 0;
            if (e.started_ms > 0) {
                dur_ms = e.running ? (now_ms > e.started_ms ? now_ms - e.started_ms : 0)
                                   : (e.finished_ms > e.started_ms ? e.finished_ms - e.started_ms : 0);
            }
            if (dur_ms >= 1000) {
                if (!meta_txt.empty()) meta_txt += " · ";
                meta_txt += format_duration_ms(dur_ms);
            } else if (e.running && meta_txt.empty()) {
                meta_txt = ja ? "実行中" : "Running";
            }
            if (!meta_txt.empty()) {
                const float mw = text_width(r, meta_txt, metrics::TEXT_UI_XS, FontStyle::Ui);
                const float my = rcy - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Ui) * 0.5f;
                if (e.running) {
                    draw_shimmer_label(r, meta_txt, rx - mw, my, metrics::TEXT_UI_XS, FontStyle::Ui,
                                       tk.text_tertiary, tk.foreground.with_alpha(0.90f), ctx.anim_t);
                } else {
                    draw_text(r, meta_txt, rx - mw, my, metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui);
                }
                rx -= mw + 12.f;
            }

            // Left side: [status icon] [badge] [Subagent pill] [role] [harness]
            float x = card.x + kSubagentPadX;
            const Rect sicon{x, rcy - 6.5f, 13.f, 13.f};
            if (e.running) {
                r.draw_icon(IconId::Spinner, sicon, tk.text_secondary, ctx.anim_t * 1.15f);
            } else if (e.is_error) {
                r.draw_icon(IconId::AlertCircle, sicon, tk.destructive);
            } else {
                r.draw_icon(IconId::Check, sicon, diff_add_fg(tk));
            }
            x = sicon.right() + 9.f;

            const std::string backend = e.subagent_backend.empty() ? "native" : e.subagent_backend;
            const Color bcol = subagent_backend_color(tk, backend);
            r.draw_provider_badge(backend, Rect{x, rcy - 7.f, 14.f, 14.f}, bcol);
            x += 14.f + 8.f;

            const char* tag_lbl = "Subagent";
            const float tag_tw = text_width(r, tag_lbl, metrics::TEXT_UI_2XS, FontStyle::UiMedium);
            const Rect tag_rc{x, rcy - 9.f, tag_tw + 12.f, 18.f};
            r.push_quad(tag_rc, tk.foreground.with_alpha(dark ? 0.065f : 0.055f), 9.f, 0.5f,
                        tk.border_light);
            draw_text(r, tag_lbl, tag_rc.x + 6.f,
                      tag_rc.y + (tag_rc.h - nat_line_h(r, metrics::TEXT_UI_2XS, FontStyle::UiMedium)) * 0.5f,
                      metrics::TEXT_UI_2XS, tk.text_secondary, FontStyle::UiMedium);
            x = tag_rc.right() + 8.f;

            const std::string role_lbl = !e.subagent_role.empty()
                ? e.subagent_role
                : (!e.summary.empty() ? e.summary : subagent_backend_label(backend));
            const std::string harness_lbl = subagent_backend_label(backend);
            const float hw = text_width(r, harness_lbl, metrics::TEXT_UI_XS, FontStyle::Ui);
            const bool show_harness = (rx - x > hw + 68.f);
            const float role_max = std::max(28.f, rx - x - (show_harness ? hw + 10.f : 0.f));
            const std::string role_shown = ellipsize_text(r, role_lbl, role_max, 13.f, FontStyle::UiMedium);
            const float rw = text_width(r, role_shown, 13.f, FontStyle::UiMedium);
            draw_text(r, role_shown, x, rcy - nat_line_h(r, 13.f, FontStyle::UiMedium) * 0.5f,
                      13.f, tk.foreground, FontStyle::UiMedium);
            x += rw + 8.f;
            if (show_harness && x + hw <= rx) {
                draw_text(r, harness_lbl, x, rcy - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Ui) * 0.5f,
                          metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui);
            }

            // Clicking the left row body also toggles preview expansion.
            const Rect row_hit{card.x, ry, std::max(0.f, rx - card.x), kSubagentRowH};
            ctx.add_hit_clipped(row_hit, view, HitKind::ToggleToolOutput, 0, e.id);
        }
        ry += kSubagentRowH;

        if (has_status) {
            if (ry + kSubagentStatusH >= view.y && ry <= view.y + view.h) {
                r.push_quad(Rect{card.x + kSubagentPadX + 5.f, ry + 2.f, 2.f, kSubagentStatusH - 6.f},
                            tk.border_heavy, 1.f);
                const std::string snip = ellipsize_text(
                    r, e.subagent_status_line, std::max(40.f, col_w - 2.f * kSubagentPadX - 18.f),
                    metrics::TEXT_UI_XS, FontStyle::Mono);
                draw_text(r, snip, card.x + kSubagentPadX + 16.f,
                          ry + (kSubagentStatusH - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Mono)) * 0.5f - 1.f,
                          metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Mono);
            }
            ry += kSubagentStatusH;
        }

        if (expanded) {
            const float ph = measure_subagent_preview_h(r, e, col_w);
            const Rect pbox{card.x + 1.f, ry, card.w - 2.f, ph};
            if (pbox.bottom() >= view.y && pbox.y <= view.y + view.h) {
                if (is_last) {
                    r.push_quad_radii(pbox, tk.code_block_bg,
                                      Radii{0.f, 0.f, kSubagentCardRadius - 1.f, kSubagentCardRadius - 1.f});
                } else {
                    r.push_quad(pbox, tk.code_block_bg, 0.f);
                }
                r.push_line(Point{pbox.x, pbox.y}, Point{pbox.right(), pbox.y}, 1.f, tk.border_light);
                const float mono_lh = nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Mono) + 3.f;
                const float ui_lh = nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Ui) + 2.f;
                float py = pbox.y + 7.f;
                if (!e.summary.empty()) {
                    const std::string task_s = ellipsize_text(
                        r, (ja ? "指示: " : "Task: ") + e.summary,
                        std::max(40.f, pbox.w - 2.f * kSubagentPadX),
                        metrics::TEXT_UI_XS, FontStyle::Ui);
                    draw_text(r, task_s, pbox.x + kSubagentPadX, py, metrics::TEXT_UI_XS,
                              tk.text_tertiary, FontStyle::Ui);
                    py += ui_lh + 6.f;
                }
                if (e.output.empty()) {
                    draw_text(r, e.running ? (ja ? "応答待ち..." : "Waiting for output...")
                                           : (ja ? "出力はありません" : "No output recorded"),
                              pbox.x + kSubagentPadX, py, metrics::TEXT_UI_XS,
                              tk.text_tertiary, FontStyle::Ui);
                    py += ui_lh;
                } else {
                    std::vector<LineGeom> lines;
                    wrap_text_block(r, e.output, std::max(80.f, col_w - 2.f * kSubagentPadX - 4.f),
                                    metrics::TEXT_UI_XS, FontStyle::Mono, mono_lh, 0.f, lines);
                    const size_t shown = std::min(lines.size(), kSubagentPreviewMaxLines);
                    r.push_clip(pbox.intersect(view));
                    for (size_t li = 0; li < shown; ++li) {
                        const LineGeom& ln = lines[li];
                        if (py + mono_lh >= view.y && py <= view.y + view.h) {
                            const std::string_view piece(e.output.data() + ln.start, ln.end - ln.start);
                            draw_text(r, piece, pbox.x + kSubagentPadX, py + 1.f,
                                      metrics::TEXT_UI_XS,
                                      e.is_error ? diff_del_fg(tk) : tk.text_secondary,
                                      FontStyle::Mono);
                        }
                        py += mono_lh;
                    }
                    r.pop_clip();
                    if (lines.size() > kSubagentPreviewMaxLines) {
                        const size_t rem = lines.size() - kSubagentPreviewMaxLines;
                        const std::string more = ja
                            ? "他 " + std::to_string(rem) + " 行"
                            : "+" + std::to_string(rem) + " more lines";
                        draw_text(r, more, pbox.x + kSubagentPadX, py + 2.f,
                                  metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui);
                        py += 18.f;
                    }
                }
                if (!e.subagent_session_id.empty()) {
                    const char* full_lbl = ja ? "スレッド全体を開く ↗" : "Open full thread ↗";
                    const float fw = text_width(r, full_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium);
                    const Rect frc{pbox.x + kSubagentPadX, py + 4.f, fw, 18.f};
                    const bool fhov = frc.intersect(view).contains(ctx.mouse);
                    draw_text(r, full_lbl, frc.x, frc.y + 1.f, metrics::TEXT_UI_XS,
                              fhov ? tk.foreground : tk.accent, FontStyle::UiMedium);
                    ctx.add_hit_clipped(frc, view, HitKind::OpenSubagentThread,
                                        static_cast<uint32_t>(idx), e.subagent_session_id);
                }
            }
            ry += ph;
        }
    }
}

}  // namespace

ErrorRecoveryTarget find_last_error_recovery(AppState& st) {
    ErrorRecoveryTarget out;
    auto rt = st.active_runtime();
    if (!rt) return out;
    const std::vector<TranscriptTurn>& turns = rt->turns;
    // Last turn with a non-empty error, scanning from the tail.
    for (size_t i = turns.size(); i-- > 0;) {
        if (turns[i].error.empty()) continue;
        out.error_turn = i;
        // The prompt that failed: the nearest User turn at or before it.
        for (size_t j = i + 1; j-- > 0;) {
            if (turns[j].kind == TranscriptTurn::Kind::User) {
                out.user_turn = j;
                // A compacted summary is not a recoverable user prompt. Keep
                // the index for diagnostics/stale-hit checks, but mark the
                // anchor invalid so only Copy error is offered.
                out.anchor_valid = is_retry_anchor_valid(turns[j].text);
                break;
            }
        }
        break;
    }
    return out;
}

void render_transcript(IRenderer& r, ChatCtx& ctx, Rect area) {
    ctx.transcript_rect = area;
    ctx.sel_menu_rect = Rect{};
    transcript_selection_valid(ctx);  // drop selections stale from session/turn changes
    auto rt = ctx.state.active_runtime();
    const size_t n = rt ? rt->turns.size() : 0;
    if (n == 0) {
        ctx.content_h = 0.f;
        ctx.scroll_y = 0.f;
        render_hero(r, ctx, area);
        return;
    }

    float col_w = std::min(kColumnMax, area.w - 48.f);
    if (col_w < 240.f) col_w = std::max(120.f, area.w - 24.f);
    const float col_x = area.x + (area.w - col_w) * 0.5f;

    if (ctx.turn_layouts.size() < n) ctx.turn_layouts.resize(n);
    // Recovery target computed once per frame: only the LAST error annotation
    // reserves the button strip and registers the hover probe / buttons.
    const ErrorRecoveryTarget recovery = find_last_error_recovery(ctx.state);
    const bool recovery_can_recall = recovery.anchor_valid &&
                                     recovery.user_turn != std::string::npos &&
                                     recovery.user_turn < n;
    for (size_t i = 0; i < n; ++i) {
        ensure_turn_layout(r, ctx, i, col_w, recovery.error_turn == i, recovery_can_recall);
    }
    if (ctx.turn_layouts.size() > n) ctx.turn_layouts.resize(n);

    float total = kContentPadTop + kContentPadBottom;
    for (size_t i = 0; i < n; ++i) {
        total += ctx.turn_layouts[i].height;
        if (i + 1 < n) total += kTurnGap;
    }
    ctx.content_h = total;

    const float max_scroll = std::max(0.f, total - area.h);
    if (ctx.stick_bottom) ctx.scroll_y = max_scroll;
    ctx.scroll_y = clampf(ctx.scroll_y, 0.f, max_scroll);

    // Viewport-culled emission: only turns intersecting the visible scroll
    // viewport produce renderer commands (blocks/lines cull further inside).
    r.push_clip(area);
    float y = area.y + kContentPadTop - ctx.scroll_y;
    for (size_t i = 0; i < n; ++i) {
        const TurnLayout& L = ctx.turn_layouts[i];
        if (y + L.height >= area.y && y <= area.y + area.h) {
            render_turn(r, ctx, i, Point{col_x, y}, col_w, area, recovery);
        }
        y += L.height + kTurnGap;
        if (y > area.y + area.h + kTurnGap) break;
    }
    r.pop_clip();

    // Soft scroll edge fade (top & bottom) so scrolled transcript text tapers smoothly.
    const Color fade_bg = r.theme().chat_surface_bg.with_alpha(1.f);
    if (ctx.scroll_y > 2.f) {
        r.push_surface({area.x, area.y, area.w, 16.f}, fade_bg, fade_bg.with_alpha(0.f),
                       Radii{}, 0.f, Color{}, 0.f, 0.f);
    }
    if (ctx.scroll_y < max_scroll - 1.f) {
        r.push_surface({area.x, area.bottom() - 20.f, area.w, 20.f}, fade_bg.with_alpha(0.f),
                       fade_bg, Radii{}, 0.f, Color{}, 0.f, 0.f);
    }

    // Floating scroll-to-bottom pill: 36x36 circle, 12px above the outer tray.
    const bool show_scroll_pill = !ctx.stick_bottom && max_scroll > 8.f;
    ctx.scroll_pill_appear.sync(show_scroll_pill);
    if (show_scroll_pill) {
        const Theme& tk = r.theme();
        const bool dark = tk.variant == ThemeVariant::Dark;
        const float appear = appear_progress(r, ctx.scroll_pill_appear, 0x0A11CE22ull, 30.f);
        const FadeSlide layer(r, appear, 0.f, 4.f);
        const float d = 36.f;
        const float pill_y = ctx.composer_block_top - 12.f - d;
        Rect pill{area.x + area.w * 0.5f - d * 0.5f, pill_y, d, d};
        const bool hov = pill.contains(ctx.mouse);
        const float ht = r.animate_value(0x5C8011B0ull, hov ? 1.f : 0.f, 22.f);
        const Color pill_bg = Color::mix(tk.popover_bg, tk.foreground, dark ? 0.05f : 0.0f);
        r.push_surface(pill, pill_bg, pill_bg, Radii::all(d * 0.5f), 1.f,
                       tk.popover_border, 0.f, 12.f);
        if (ht > 0.01f) r.push_quad(pill.inset(1.f), tk.list_hover.mul_alpha(ht), (d - 2.f) * 0.5f);
        r.draw_icon(IconId::ArrowDown, pill.inset(10.f),
                    Color::mix(tk.foreground.with_alpha(0.88f), tk.foreground, ht));
        ctx.add_hit(pill, HitKind::ScrollToBottom);
    }

    // Floating Copy/Quote menu for a finished selection, anchored to the
    // focus line (hidden while dragging or after scrolling).
    const bool selection_menu_open = ctx.transcript_has_selection && !ctx.transcript_selecting &&
                                     !ctx.transcript_sel_focus_rect.empty();
    ctx.selection_appear.sync(selection_menu_open);
    if (selection_menu_open) {
        render_selection_menu(r, ctx, area);
    }
}

}  // namespace greencode::ui::chat
