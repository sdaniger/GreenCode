#include "internal.hpp"

#include <ctime>
#include <utility>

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

// Related rows sit on one faint tone without an outline; nothing nests in it.
constexpr float kGroupRadius = 10.f;
Color group_surface(const Theme& tk) {
    return tk.foreground.with_alpha(tk.variant == ThemeVariant::Dark ? 0.035f : 0.028f);
}

// kColumnMax, kTurnGap, kContentPadTop, kUserPadX/Y and kErrorPad
// live in internal.hpp: selection.cpp hit-testing shares them.
constexpr float kContentPadBottom = 28.f;
constexpr float kUserMaxWidthRatio = 0.8f;
constexpr float kUserBubbleRadius = 16.f;
constexpr float kUserLineH = 21.f;
constexpr float kUserCollapsedH = 12.f * kUserLineH;  // longer messages fold
constexpr float kUserFadeH = 2.f * kUserLineH;
constexpr float kUserMoreH = 4.f + kUserLineH;
constexpr float kUserImageChipH = 24.f;
constexpr float kUserThumbSize = 68.f;
constexpr float kUserThumbGap = 6.f;
constexpr float kUserThumbRadius = 8.f;

struct UserThumbGrid {
    int cols = 0;
    int rows = 0;
    float width = 0.f;
    float height = 0.f;
};

UserThumbGrid compute_user_thumb_grid(size_t count, float max_w) {
    if (count == 0) return {};
    const int max_cols = std::max(
        1, static_cast<int>((max_w + kUserThumbGap) / (kUserThumbSize + kUserThumbGap)));
    const int cols = std::min(static_cast<int>(count), max_cols);
    const int rows = (static_cast<int>(count) + cols - 1) / cols;
    return {
        cols,
        rows,
        static_cast<float>(cols) * kUserThumbSize + static_cast<float>(cols - 1) * kUserThumbGap,
        static_cast<float>(rows) * kUserThumbSize + static_cast<float>(rows - 1) * kUserThumbGap,
    };
}
constexpr float kActionH = 22.f;
constexpr float kEditedHeaderH = 44.f;
constexpr float kEditedRowH = 34.f;
constexpr float kEditedPadX = 14.f;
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
// 24px buttons with an 8px bottom inset (the gap above them is kErrorPad).
constexpr float kErrorBtnH = 24.f;
constexpr float kErrorBtnPadX = 8.f;
constexpr float kErrorBtnGap = 6.f;

struct ErrorAction {
    HitKind kind;
    int slot;  // index within hovered_error_action's five per turn
    const char* label;
};

// Left to right, most useful first.
std::vector<ErrorAction> error_actions(const AppState& st, bool can_recall) {
    std::vector<ErrorAction> out;
    if (can_recall) out.push_back({HitKind::ErrorRetry, 2, tr(st, "Retry", "再試行")});
    out.push_back({HitKind::ErrorContinue, 3, tr(st, "Continue task", "作業を続ける")});
    if (can_recall) out.push_back({HitKind::ErrorRecall, 0, tr(st, "Edit & resend", "編集して再送")});
    out.push_back({HitKind::ErrorChangeModel, 4, tr(st, "Change model", "モデルを変更")});
    out.push_back({HitKind::ErrorCopy, 1, tr(st, "Copy error", "エラーをコピー")});
    return out;
}

float error_actions_height(IRenderer& r, const AppState& st, float inner_w, bool can_recall) {
    float x = 0.f;
    int rows = 1;
    for (const ErrorAction& action : error_actions(st, can_recall)) {
        const float w = text_width(r, action.label, metrics::TEXT_UI_SM, FontStyle::UiMedium) +
                        2.f * kErrorBtnPadX;
        if (x > 0.f && x + w > inner_w) {
            ++rows;
            x = 0.f;
        }
        x += w + kErrorBtnGap;
    }
    return static_cast<float>(rows) * (kErrorBtnH + 4.f) + 4.f;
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
    fnv1a_mix(h, t.error);
    fnv1a_mix(h, current_backend(ctx));
    h ^= static_cast<uint64_t>(t.kind) * 0x9E3779B97F4A7C15ull;
    h ^= t.duration_ms * 0x100000001B3ull;
    h ^= static_cast<uint64_t>(t.work_logs_expanded) << 8;
    h ^= static_cast<uint64_t>(t.edited_files_expanded) << 15;
    h ^= static_cast<uint64_t>(running && last) << 9;
    h ^= static_cast<uint64_t>(waiting_on_user(ctx.state)) << 19;
    h ^= static_cast<uint64_t>(ctx.expanded_error_details.count(idx) != 0) << 14;
    h ^= static_cast<uint64_t>(ctx.expanded_user.count(idx) != 0) << 20;
    h ^= static_cast<uint64_t>(running && last && t.text.empty()) << 11;
    h ^= static_cast<uint64_t>(is_last_error) << 12;  // recovery strip reserved
    h ^= static_cast<uint64_t>(can_recall) << 13;
    h ^= static_cast<uint64_t>(t.image_count) * 0x9E3779B97F4A7C15ull;
    h ^= static_cast<uint64_t>(t.images.size()) * 0xBF58476D1CE4E5B9ull;
    for (const ImageAttachment& img : t.images) {
        h ^= image_content_key(img.data_base64) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    }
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
            fnv1a_mix(h, e.subagent_model);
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

void dehydrate_turn_layout(TurnLayout& L) {
    L.text_cache.blocks.clear();
    L.text_cache.blocks.shrink_to_fit();
    L.text_cache.hash = 0;
    L.geoms.clear();
    L.geoms.shrink_to_fit();
    L.notes.clear();
    L.notes.shrink_to_fit();
    L.error_lines.clear();
    L.error_lines.shrink_to_fit();
    L.dehydrated = true;
}

void ensure_turn_layout(IRenderer& r, ChatCtx& ctx, size_t idx, float col_w,
                        bool is_last_error, bool can_recall, bool need_hydrated = true) {
    auto rt = ctx.state.active_runtime();
    if (!rt || idx >= rt->turns.size()) return;
    if (ctx.turn_layouts.size() <= idx) ctx.turn_layouts.resize(idx + 1);
    TurnLayout& L = ctx.turn_layouts[idx];
    const TranscriptTurn& t = rt->turns[idx];
    const bool running = rt->running;
    const bool last = (idx + 1 == rt->turns.size());
    uint64_t h = turn_content_hash(ctx, t, idx, running, last, is_last_error, can_recall);
    if (L.valid && L.hash == h && L.width == col_w && (!L.dehydrated || !need_hydrated)) return;

    L = TurnLayout{};
    L.hash = h;
    L.width = col_w;
    L.valid = true;

    if (t.kind == TranscriptTurn::Kind::User) {
        const float card_max = col_w * kUserMaxWidthRatio;
        const float text_w = std::max(60.f, card_max - 2.f * kUserPadX);
        const std::vector<MdBlock>& blocks = parse_markdown_cached(L.text_cache, t.text, true);
        const float text_h = layout_blocks(r, ctx, blocks, text_w, 0.f, L.geoms, true);
        // Bubble hugs its content up to the cap.
        float inner = 12.f;
        for (size_t bi = 0; bi < blocks.size(); ++bi)
            inner = std::max(inner, block_drawn_width(r, blocks[bi], L.geoms[bi]));
        // Attached-image thumbnails (or legacy "N images" chip) ride at the top of the bubble.
        if (!t.images.empty()) {
            const UserThumbGrid grid = compute_user_thumb_grid(t.images.size(), text_w);
            inner = std::max(inner, grid.width);
            L.user_images_h = grid.height + (blocks.empty() ? 0.f : 8.f);
        } else if (t.image_count > 0) {
            inner = std::max(inner, image_chip_width(r, t.image_count));
            L.user_images_h = kUserImageChipH + (blocks.empty() ? 0.f : 6.f);
        }
        inner = std::min(inner, text_w);
        for (BlockGeom& g : L.geoms) g.card_w = std::min(g.card_w, inner);
        L.user_card_w = inner + 2.f * kUserPadX;
        L.user_overflows = text_h > kUserCollapsedH + 1.f;
        L.user_text_h = L.user_overflows && ctx.expanded_user.count(idx) == 0 ? kUserCollapsedH : text_h;
        L.user_card_h = L.user_images_h + L.user_text_h + (L.user_overflows ? kUserMoreH : 0.f) + 2.f * kUserPadY;
        L.height = L.user_card_h + kUserFooterH;
        return;
    }

    // Assistant turn: work log -> markdown blocks -> live tail.
    float y = 0.f;
    L.worklog_live = running && last;
    L.worklog_h = measure_work_log(r, ctx, t, col_w, L);
    y += L.worklog_h;

    const float sub_h = measure_subagent_cards(r, ctx, t, col_w);
    if (sub_h > 0.f) {
        L.subagents_y = y;
        L.subagents_h = sub_h;
        y += sub_h + 12.f;
    }

    const std::vector<MdBlock>& blocks = parse_markdown_cached(L.text_cache, t.text);
    y = layout_blocks(r, ctx, blocks, col_w, y, L.geoms);
    if (L.worklog_live) {
        L.live_tail_y = blocks.empty() ? y : y + 14.f;
        y = L.live_tail_y + kLiveTailH;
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
            eh += error_actions_height(r, ctx.state, inner_w, can_recall);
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

void render_edited_files_card(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, size_t idx,
                              Point origin, float col_w, Rect view, float card_h) {
    if (t.edited_files.empty() || card_h <= 0.f) return;
    const Theme& tk = r.theme();
    const bool dark = tk.variant == ThemeVariant::Dark;
    const Rect card{origin.x, origin.y, col_w, card_h};
    if (card.bottom() < view.y || card.y > view.y + view.h) return;

    const Color add_fg = diff_add_fg(tk);
    const Color del_fg = diff_del_fg(tk);
    r.push_quad(card, group_surface(tk), kGroupRadius);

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
        const float rev_w = rev_tw + 22.f;
        const Rect rev_btn{rx - rev_w, hcy - 13.f, rev_w, 26.f};
        const bool rev_hov = rev_btn.intersect(view).contains(ctx.mouse);
        const float rht = r.animate_value(0xED17F100ull ^ (idx * 31u), rev_hov ? 1.f : 0.f, 22.f);
        r.push_quad(rev_btn, tk.foreground.with_alpha((dark ? 0.045f : 0.04f) + rht * 0.05f),
                    6.f, 1.f, tk.border_heavy);
        draw_text(r, review_lbl, rev_btn.x + (rev_btn.w - rev_tw) * 0.5f,
                  rev_btn.y + (rev_btn.h - nat_line_h(r, 13.f, FontStyle::UiMedium)) * 0.5f,
                  13.f, tk.foreground, FontStyle::UiMedium);
        ctx.add_hit_clipped(rev_btn, view, HitKind::EditedFilesReview, static_cast<uint32_t>(idx));
        rx = rev_btn.x - 14.f;

        const std::string title = is_ja(ctx.state)
            ? std::to_string(t.edited_files.size()) + " 個のファイルを編集"
            : (t.edited_files.size() == 1
                   ? std::string("Edited 1 file")
                   : "Edited " + std::to_string(t.edited_files.size()) + " files");
        const std::string add_s = "+" + std::to_string(total_add);
        const std::string del_s = total_del > 0 ? "-" + std::to_string(total_del) : std::string();
        const float left_end = card.x + kEditedPadX + text_width(r, title, 13.5f, FontStyle::UiMedium) +
                               12.f + text_width(r, add_s, 12.5f, FontStyle::Ui) + 6.f +
                               text_width(r, del_s, 12.5f, FontStyle::Ui) + 12.f;

        // A narrow chat (beside a wide review) keeps the icon and drops the word.
        std::string undo_lbl = tr(ctx.state, "Undo", "元に戻す");
        float undo_tw = text_width(r, undo_lbl, 13.f, FontStyle::Ui);
        if (rx - undo_tw - 28.f < left_end) {
            undo_lbl.clear();
            undo_tw = 0.f;
        }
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

        // Left: title, then the totals on the same line.
        float tx = card.x + kEditedPadX;
        draw_text(r, title, tx, hcy - nat_line_h(r, 13.5f, FontStyle::UiMedium) * 0.5f, 13.5f,
                  tk.foreground, FontStyle::UiMedium);
        tx += text_width(r, title, 13.5f, FontStyle::UiMedium) + 12.f;
        const float stat_y = hcy - nat_line_h(r, 12.5f, FontStyle::Ui) * 0.5f;
        draw_text(r, add_s, tx, stat_y, 12.5f, add_fg, FontStyle::Ui);
        if (total_del > 0)
            draw_text(r, del_s,
                      tx + text_width(r, add_s, 12.5f, FontStyle::Ui) + 6.f, stat_y, 12.5f, del_fg,
                      FontStyle::Ui);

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
            r.push_line(Point{card.x + kEditedPadX, ry}, Point{card.right() - kEditedPadX, ry}, 1.f,
                        tk.border_light);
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

            const std::string add_s = "+" + std::to_string(f.additions);
            const std::string del_s = f.deletions > 0 ? "-" + std::to_string(f.deletions) : "";
            const float del_w = text_width(r, del_s, 13.f, FontStyle::Ui);
            const float add_w = text_width(r, add_s, 13.f, FontStyle::Ui);
            const float stat_y = rcy - nat_line_h(r, 13.f, FontStyle::Ui) * 0.5f;
            draw_text(r, del_s, rx - del_w, stat_y, 13.f, del_fg, FontStyle::Ui);
            if (del_w > 0.f) rx -= del_w + 6.f;
            draw_text(r, add_s, rx - add_w, stat_y, 13.f, add_fg, FontStyle::Ui);
            rx -= add_w + 8.f;

            const Rect fbtn{rx - 24.f, rcy - 12.f, 24.f, 24.f};
            const bool fbtn_hov = fbtn.intersect(view).contains(ctx.mouse);
            if (Rect{card.x, ry, card.w, kEditedRowH}.intersect(view).contains(ctx.mouse))
                r.draw_icon(IconId::Folder, Rect{fbtn.x + 5.f, fbtn.y + 5.f, 14.f, 14.f},
                            fbtn_hov ? tk.foreground : tk.text_tertiary);
            ctx.add_hit_clipped(fbtn, view, HitKind::EditedFileReveal,
                                static_cast<uint32_t>(idx), f.path);
            rx = fbtn.x - 8.f;

            // Left: relative path (underline on hover only).
            const float px = card.x + kEditedPadX;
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
                                      Radii::all(6.f));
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

void render_turn_text(IRenderer& r, ChatCtx& ctx, size_t idx, Point origin, Rect view) {
    const TurnLayout& L = ctx.turn_layouts[idx];
    const std::vector<MdBlock>& blocks = L.text_cache.blocks;
    ctx.sel_render_turn = idx;
    for (size_t bi = 0; bi < std::min(blocks.size(), L.geoms.size()); ++bi) {
        ctx.sel_render_block = bi;
        render_block(r, ctx, blocks[bi], L.geoms[bi], Point{origin.x, origin.y + L.geoms[bi].y}, view);
    }
    ctx.sel_render_turn = ctx.sel_render_block = std::string::npos;
}

void render_turn(IRenderer& r, ChatCtx& ctx, size_t idx, Point origin, float col_w, Rect view,
                 const ErrorRecoveryTarget& recovery) {
    auto rt = ctx.state.active_runtime();
    if (!rt || idx >= rt->turns.size() || idx >= ctx.turn_layouts.size()) return;
    TranscriptTurn& t = rt->turns[idx];
    const TurnLayout& L = ctx.turn_layouts[idx];
    const Theme& tk = r.theme();

    if (t.kind == TranscriptTurn::Kind::User) {
        const Rect card{origin.x + col_w - L.user_card_w, origin.y, L.user_card_w, L.user_card_h};
        r.push_quad(card, tk.user_msg_bg, kUserBubbleRadius);
        float base_y = origin.y + kUserPadY;
        if (!t.images.empty() && L.user_images_h > 0.f) {
            const float text_w = std::max(60.f, card.w - 2.f * kUserPadX);
            const UserThumbGrid grid = compute_user_thumb_grid(t.images.size(), text_w);
            const float gx0 = card.x + card.w - kUserPadX - grid.width;
            for (size_t ii = 0; ii < t.images.size(); ++ii) {
                const int col = static_cast<int>(ii) % grid.cols;
                const int row = static_cast<int>(ii) / grid.cols;
                const Rect thumb{
                    gx0 + static_cast<float>(col) * (kUserThumbSize + kUserThumbGap),
                    base_y + static_cast<float>(row) * (kUserThumbSize + kUserThumbGap),
                    kUserThumbSize,
                    kUserThumbSize,
                };
                if (!thumb.intersect(view).empty()) {
                    const ImageAttachment& img = t.images[ii];
                    const bool drawn = r.draw_image(
                        image_content_key(img.data_base64), img.data_base64,
                        thumb, kUserThumbRadius, true, 256);
                    const bool hov = thumb.contains(ctx.mouse);
                    if (drawn) {
                        r.push_quad(thumb, Color{}, kUserThumbRadius, 1.f,
                                    hov ? tk.border_focus : tk.border_light);
                    } else {
                        r.push_quad(thumb, Color::mix(tk.user_msg_bg, tk.foreground, 0.06f),
                                    kUserThumbRadius, 1.f, hov ? tk.border_focus : tk.border_light);
                        r.draw_icon(IconId::Image,
                                    Rect{thumb.x + (thumb.w - 20.f) * 0.5f,
                                         thumb.y + (thumb.h - 20.f) * 0.5f, 20.f, 20.f},
                                    tk.text_secondary);
                    }
                    ctx.add_hit_clipped(thumb, view, HitKind::TranscriptImagePreview,
                                        static_cast<uint32_t>(idx), {}, static_cast<uint32_t>(ii));
                }
            }
            base_y += L.user_images_h;
        } else if (t.image_count > 0 && L.user_images_h > 0.f) {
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
        const Point text_at{card.x + kUserPadX, base_y};
        const Rect text_rc{card.x, base_y, card.w, L.user_text_h};
        ctx.render_in_bubble = true;
        if (L.user_overflows && L.user_text_h <= kUserCollapsedH) {
            // Folded: the last lines fade out, drawn as thin strips of falling opacity.
            constexpr int kStrips = 8;
            constexpr float kStripH = kUserFadeH / kStrips;
            const float solid_h = L.user_text_h - kUserFadeH;
            r.push_clip(Rect{text_rc.x, text_rc.y, text_rc.w, solid_h});
            render_turn_text(r, ctx, idx, text_at, view.intersect(Rect{view.x, text_rc.y, view.w, solid_h}));
            r.pop_clip();
            for (int i = 0; i < kStrips; ++i) {
                const Rect strip{text_rc.x, text_rc.y + solid_h + kStripH * static_cast<float>(i), text_rc.w, kStripH};
                if (strip.intersect(view).empty()) continue;
                r.push_clip(strip);
                r.push_alpha(1.f - (static_cast<float>(i) + 0.5f) / kStrips);
                render_turn_text(r, ctx, idx, text_at, strip.intersect(view));
                r.pop_alpha();
                r.pop_clip();
            }
        } else {
            render_turn_text(r, ctx, idx, text_at, view);
        }
        ctx.render_in_bubble = false;
        if (L.user_overflows) {
            const bool open = L.user_text_h > kUserCollapsedH;
            const char* label = open ? tr(ctx.state, "Show less", "折りたたむ") : tr(ctx.state, "Show more", "もっと見る");
            const Rect btn{text_at.x, text_rc.bottom() + 4.f, text_width(r, label, metrics::TEXT_CHAT), kUserLineH};
            draw_text(r, label, btn.x, btn.y + (btn.h - nat_line_h(r, metrics::TEXT_CHAT)) * 0.5f, metrics::TEXT_CHAT,
                      btn.intersect(view).contains(ctx.mouse) ? tk.text_secondary : tk.text_tertiary);
            ctx.add_hit_clipped(btn, view, HitKind::ToggleUserMessage, static_cast<uint32_t>(idx));
        }

        // Time and copy under the bubble, shown while the pointer is on the message.
        const bool is_copied = ctx.anim_t < ctx.copied_until_t && ctx.copied_hash == fnv1a(t.text);
        if (is_copied) r.request_animation_tick();
        const Rect msg{card.x - 60.f, card.y, card.w + 60.f, L.height};
        const float show = r.animate_value(0x05E2C099ull ^ (idx * 131u),
                                           is_copied || msg.intersect(view).contains(ctx.mouse) ? 1.f : 0.f, 20.f);
        const Rect copy_btn{card.right() - kActionH, card.bottom() + 1.f, kActionH, kActionH};
        float time_right = card.right() - 2.f;
        if (!t.text.empty()) {
            const bool hov = copy_btn.intersect(view).contains(ctx.mouse);
            if (hov) r.push_quad(copy_btn, tk.list_hover.mul_alpha(show), 6.f);
            r.draw_icon(is_copied ? IconId::Check : IconId::Copy, copy_btn.inset(5.f),
                        (hov || is_copied ? tk.foreground : tk.text_tertiary).mul_alpha(show));
            ctx.add_hit_clipped(copy_btn, view, HitKind::CopyCode, 0, t.text);
            time_right = copy_btn.x - 6.f;
        }
        if (!rt->running && !ctx.state.is_ephemeral_draft(ctx.state.active_session_id)) {
            const float edit_x = t.text.empty() ? card.right() - kActionH : copy_btn.x - kActionH - 2.f;
            const Rect edit_btn{edit_x, card.bottom() + 1.f, kActionH, kActionH};
            const bool ehov = edit_btn.intersect(view).contains(ctx.mouse);
            if (ehov) r.push_quad(edit_btn, tk.list_hover.mul_alpha(show), 6.f);
            r.draw_icon(IconId::NewThread, edit_btn.inset(5.f),
                        (ehov ? tk.foreground : tk.text_tertiary).mul_alpha(show));
            ctx.add_hit_clipped(edit_btn, view, HitKind::EditUserMessage, static_cast<uint32_t>(idx));
            time_right = edit_btn.x - 6.f;
        }
        const std::string ts = format_turn_timestamp(ctx.state, t.timestamp_ms);
        if (show > 0.01f)
            draw_text(r, ts, time_right - text_width(r, ts, metrics::TEXT_UI_XS),
                      copy_btn.y + (kActionH - nat_line_h(r, metrics::TEXT_UI_XS)) * 0.5f, metrics::TEXT_UI_XS,
                      tk.text_tertiary.mul_alpha(show));
        return;
    }

    if (L.worklog_h > 0.f) {
        render_work_log(r, ctx, t, L, idx, Point{origin.x, origin.y + L.worklog_y}, col_w, view);
    }
    if (L.subagents_y >= 0.f && L.subagents_h > 0.f) {
        render_subagent_cards(r, ctx, t, idx, Point{origin.x, origin.y + L.subagents_y},
                              col_w, view, L.subagents_h);
    }
    render_turn_text(r, ctx, idx, origin, view);
    if (L.worklog_live)
        render_live_tail(r, ctx, t, L, Point{origin.x, origin.y + L.live_tail_y}, col_w, view);
    if (L.edited_files_y >= 0.f && !t.edited_files.empty()) {
        render_edited_files_card(r, ctx, t, idx, Point{origin.x, origin.y + L.edited_files_y},
                                 col_w, view, L.edited_files_h);
    }
    if (L.error_y >= 0.f) {
        const Rect box{origin.x, origin.y + L.error_y, col_w, L.error_h};
        r.push_quad({box.x, box.y, box.w, 1.f}, tk.border);
        float ey = box.y + kErrorPad;
        draw_thread_state(r, ThreadState::Failed, Rect{box.x + kErrorPad, ey + 2.f, 14.f, 14.f});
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
            const std::vector<ErrorAction> actions = error_actions(ctx.state, can_recall);
            const float left = box.x + kErrorPad;
            const float inner_w = std::max(60.f, col_w - 2.f * kErrorPad);
            float x = left;
            float by = box.bottom() - error_actions_height(r, ctx.state, inner_w, can_recall);
            for (const ErrorAction& action : actions) {
                const float tw = text_width(r, action.label, metrics::TEXT_UI_SM, FontStyle::UiMedium);
                const float w = tw + 2.f * kErrorBtnPadX;
                if (x > left && x + w > left + inner_w) {
                    x = left;
                    by += kErrorBtnH + 4.f;
                }
                const Rect btn{x, by, w, kErrorBtnH};
                x += w + kErrorBtnGap;
                const bool first = &action == &actions.front();
                const bool hot = ctx.hovered_error_action == static_cast<int>(idx) * 5 + action.slot;
                const float eht = r.animate_value(
                    0xE8800000ull ^ (idx * 31u + static_cast<uint64_t>(action.slot)), hot ? 1.f : 0.f, 22.f);
                // Recovering is the next step, unless a new message is being typed.
                const bool next = first && !ctx.state.composer_has_text;
                r.push_quad(btn, next    ? Color::mix(tk.accent, tk.on_accent(), 0.10f * eht)
                                 : first ? Color::mix(tk.btn_secondary_bg, tk.list_hover, eht)
                                         : tk.list_hover.mul_alpha(eht),
                            6.f, first && !next ? 1.f : 0.f, tk.border_heavy);
                draw_text(r, action.label, btn.x + kErrorBtnPadX,
                          btn.y + (btn.h - nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::UiMedium)) * 0.5f,
                          metrics::TEXT_UI_SM,
                          next ? tk.on_accent() : first || hot ? tk.foreground : tk.text_secondary,
                          FontStyle::UiMedium);
                std::string payload;
                if (action.kind == HitKind::ErrorCopy) payload = t.error;
                if (action.kind == HitKind::ErrorRetry || action.kind == HitKind::ErrorRecall)
                    payload = rt->turns[recovery.user_turn].text;
                ctx.add_hit_clipped(btn, view, action.kind, static_cast<uint32_t>(idx), std::move(payload));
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

    const float title_size = 21.f;
    const float pre_w = text_width(r, prefix, title_size, FontStyle::UiMedium);
    const float proj_w = text_width(r, dir, title_size, FontStyle::UiMedium);
    const float suf_w = text_width(r, suffix, title_size, FontStyle::UiMedium);
    const float total_title_w = pre_w + proj_w + suf_w;
    const float title_h = nat_line_h(r, title_size, FontStyle::UiMedium);

    const float total_h = title_h;
    float y = area.y + std::max(24.f, (area.h - total_h) * 0.5f - 48.f);

    const bool dark = tk.variant == ThemeVariant::Dark;
    if (ctx.state.cfg.empty_canvas_pattern) {
        r.push_dot_grid(area, tk.foreground.with_alpha(dark ? 0.065f : 0.075f), 22.f, 1.0f);
    }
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

constexpr float kSubagentHeaderH = 34.f;
constexpr float kSubagentPadX = 14.f;
constexpr size_t kSubagentPreviewMaxLines = 16;

std::string subagent_title(const WorkLogEntry& e) {
    if (!e.subagent_role.empty()) return e.subagent_role;
    return !e.summary.empty() ? e.summary : subagent_backend_label(e.subagent_backend);
}

// Second line of a row: what it is doing now, or what came out of it.
std::string subagent_detail(const WorkLogEntry& e) {
    if (e.running) return e.subagent_status_line;
    const std::string result = first_error_summary(e.output);
    if (!result.empty()) return result;
    return e.summary == subagent_title(e) ? std::string{} : e.summary;
}

float subagent_row_h(const WorkLogEntry& e) { return subagent_detail(e).empty() ? 40.f : 54.f; }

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
        h += subagent_row_h(*e);
        if (ctx.expanded_outputs.count(e->id) != 0) h += measure_subagent_preview_h(r, *e, col_w);
    }
    return h;
}

void render_subagent_cards(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, size_t idx,
                           Point origin, float col_w, Rect view, float card_h) {
    const auto subs = collect_subagents(t);
    if (subs.empty() || card_h <= 0.f) return;
    const Theme& tk = r.theme();
    const Rect card{origin.x, origin.y, col_w, card_h};
    if (card.bottom() < view.y || card.y > view.y + view.h) return;
    r.push_quad(card, group_surface(tk), kGroupRadius);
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
                draw_text(r, rs, card.right() - kSubagentPadX - rw,
                          hcy - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::UiMedium) * 0.5f,
                          metrics::TEXT_UI_XS, tk.text_secondary, FontStyle::UiMedium);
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
        const std::string detail = subagent_detail(e);
        const float row_h = subagent_row_h(e);

        if (ry + row_h >= view.y && ry <= view.y + view.h) {
            if (draw_top_rule) {
                r.push_line(Point{card.x + kSubagentPadX, ry}, Point{card.right() - kSubagentPadX, ry}, 1.f,
                            tk.border_light);
            }
            const float rcy = detail.empty() ? ry + row_h * 0.5f : ry + 19.f;  // first line

            // Right side packed right-to-left: [chevron] [Open ↗] [steps · duration] [agent]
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
                if (ohov) r.push_quad(obtn, tk.list_hover, 6.f);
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
                draw_text(r, meta_txt, rx - mw, my, metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui);
                rx -= mw + 12.f;
            }

            const std::string backend = e.subagent_backend.empty() ? "native" : e.subagent_backend;
            const std::string harness_lbl =
                e.subagent_model.empty() ? subagent_backend_label(backend) : humanize_model(e.subagent_model);
            const float hw = text_width(r, harness_lbl, metrics::TEXT_UI_XS, FontStyle::Ui);
            if (rx - card.x > hw + 200.f) {
                rx -= hw;
                draw_text(r, harness_lbl, rx, rcy - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Ui) * 0.5f,
                          metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui);
                rx -= 6.f;
            }
            rx -= 13.f;
            r.draw_provider_badge(backend, Rect{rx, rcy - 6.5f, 13.f, 13.f},
                                  subagent_backend_color(tk, backend));
            rx -= 12.f;

            // Left side: [state mark] ["Subagent" when alone] [role], detail underneath
            float x = card.x + kSubagentPadX;
            draw_thread_state(r, e.running    ? ThreadState::Running
                                 : e.is_error ? ThreadState::Failed
                                              : ThreadState::Done,
                              Rect{x, rcy - 6.5f, 13.f, 13.f});
            x += 13.f + 10.f;
            const float text_x = x;
            if (subs.size() == 1) {  // several share one "Subagents" heading instead
                const char* tag = tr(ctx.state, "Subagent", "サブエージェント");
                draw_text(r, tag, x, rcy - nat_line_h(r, 13.f, FontStyle::Ui) * 0.5f, 13.f,
                          tk.text_tertiary, FontStyle::Ui);
                x += text_width(r, tag, 13.f, FontStyle::Ui) + 8.f;
            }
            draw_text(r, ellipsize_text(r, subagent_title(e), std::max(28.f, rx - x), 13.f, FontStyle::UiMedium),
                      x, rcy - nat_line_h(r, 13.f, FontStyle::UiMedium) * 0.5f, 13.f, tk.foreground,
                      FontStyle::UiMedium);
            if (!detail.empty()) {
                draw_text(r, ellipsize_text(r, detail, std::max(40.f, card.right() - kSubagentPadX - text_x),
                                            metrics::TEXT_UI_SM, FontStyle::Ui),
                          text_x, ry + 29.f, metrics::TEXT_UI_SM, tk.text_secondary, FontStyle::Ui);
            }

            // Clicking the left row body also toggles preview expansion.
            const Rect row_hit{card.x, ry, std::max(0.f, rx - card.x), row_h};
            ctx.add_hit_clipped(row_hit, view, HitKind::ToggleToolOutput, 0, e.id);
        }
        ry += row_h;

        if (expanded) {
            const float ph = measure_subagent_preview_h(r, e, col_w);
            const Rect pbox{card.x + 1.f, ry, card.w - 2.f, ph};
            if (pbox.bottom() >= view.y && pbox.y <= view.y + view.h) {
                if (is_last) {
                    r.push_quad_radii(pbox, tk.code_block_bg,
                                      Radii::all(6.f));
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

// Y of the active match inside the content, opening a folded message that hides it.
std::optional<float> find_match_y(ChatCtx& ctx) {
    const FindMatch* m = ctx.find.current();
    if (!m || m->turn >= ctx.turn_layouts.size()) return std::nullopt;
    if (ctx.turn_layouts[m->turn].dehydrated) ensure_turn_hydrated(ctx, m->turn);
    TurnLayout& L = ctx.turn_layouts[m->turn];
    if (m->block >= L.geoms.size()) return std::nullopt;
    const BlockGeom& g = L.geoms[m->block];
    const MdBlock& b = L.text_cache.blocks[m->block];
    const BlockGeom* text = &g;
    float y = g.y;
    if (m->cell > 0) {
        const size_t cols = g.cells[0].size();
        text = &g.cells[(m->cell - 1) / cols][(m->cell - 1) % cols];
        y += g.row_y[(m->cell - 1) / cols];
    }
    const std::vector<LineGeom>& lines = b.kind == MdBlockKind::CodeBlock ? g.code_lines : text->lines;
    const LineGeom* at = nullptr;
    for (const LineGeom& ln : lines)
        if (ln.start <= m->start) at = &ln;
    if (at) y += at->y;
    if (at && code_max_scroll(g) > 0.f && ctx.renderer) {
        const float x = text_width(*ctx.renderer, std::string_view(b.code).substr(at->start, m->start - at->start),
                                   g.font_size, FontStyle::Mono);
        const float shown = code_scroll_x(ctx, b.code, code_max_scroll(g));
        if (x < shown || x > shown + g.card_w - 80.f)
            ctx.code_scroll[fnv1a(b.code)] = std::max(0.f, x - g.card_w * 0.5f);
    }
    if (L.user_overflows && y > kUserCollapsedH - kUserFadeH && ctx.expanded_user.insert(m->turn).second) {
        if (ctx.state.window) ctx.state.window->request_redraw();
        ctx.find.jump = true;  // once more with the message laid out in full
        return std::nullopt;
    }
    return ctx.turn_tops[m->turn] + (L.user_card_h > 0.f ? kUserPadY + L.user_images_h : 0.f) + y;
}

// Left-margin rail with one tick per sent message (Synara's message trail): ticks grow
// near the pointer, the one under it shows the message, a click scrolls there.
void render_trail(IRenderer& r, ChatCtx& ctx, Rect area, float col_x) {
    const auto rt = ctx.state.active_runtime();
    std::vector<size_t> users;
    for (size_t i = 0; i < rt->turns.size(); ++i)
        if (rt->turns[i].kind == TranscriptTurn::Kind::User) users.push_back(i);
    const float rail_w = std::min(56.f, col_x - area.x - 16.f);
    if (users.size() < 2 || rail_w < 48.f) return;
    const Theme& tk = r.theme();
    const float n = static_cast<float>(users.size());
    const float gap = std::min(10.f, area.h * 0.8f / n);
    const Rect rail{area.x, area.y + (area.h - gap * n) * 0.5f, rail_w, gap * n};
    const bool inside = rail.contains(ctx.mouse);
    // The message being read: the last one that starts above the middle of the view.
    size_t reading = 0;
    for (size_t k = 0; k < users.size(); ++k)
        if (ctx.turn_tops[users[k]] <= ctx.scroll_y + area.h * 0.5f) reading = k;
    for (size_t k = 0; k < users.size(); ++k) {
        const Rect row{rail.x, rail.y + gap * static_cast<float>(k), rail.w, gap};
        const float cy = row.y + gap * 0.5f;
        const bool focused = inside && ctx.mouse.y >= row.y && ctx.mouse.y < row.bottom();
        const float d = (ctx.mouse.y - cy) / 18.f;
        const float w = r.animate_value(0x7A11000ull ^ (k * 131u), inside ? 6.f + 24.f * std::exp(-0.5f * d * d) : 6.f, 30.f);
        const float a = focused ? 1.f : k == reading ? 0.9f : 0.2f;
        r.push_quad(Rect{row.x + 14.f, cy - 1.f, w, 2.f}, tk.foreground.with_alpha(a), 1.f);
        ctx.add_hit(row, HitKind::TrailJump, static_cast<uint32_t>(users[k]));
        if (!focused) continue;
        auto words = [&](size_t turn) {  // the start of a message without its Markdown marks
            if (ctx.turn_layouts[turn].dehydrated) {
                return trim_copy(std::string_view(rt->turns[turn].text).substr(0, 400));
            }
            std::string out;
            for (const BlockGeom& g : ctx.turn_layouts[turn].geoms) {
                if (!g.plain.empty()) out += g.plain + '\n';
                if (out.size() > 400) break;
            }
            return trim_copy(out);
        };
        constexpr float kTipW = 280.f, kTipPad = 10.f, kTipLineH = 18.f;
        std::vector<std::pair<std::string, bool>> lines;  // text, is the reply
        auto add = [&](const std::string& text, size_t max, bool muted) {
            std::vector<LineGeom> wrapped;
            wrap_text_block(r, text, kTipW - 2.f * kTipPad, metrics::TEXT_UI, muted ? FontStyle::Ui : FontStyle::UiMedium,
                            kTipLineH, 0.f, wrapped);
            for (size_t i = 0; i < std::min(max, wrapped.size()); ++i)
                if (wrapped[i].end > wrapped[i].start)
                    lines.emplace_back(text.substr(wrapped[i].start, wrapped[i].end - wrapped[i].start), muted);
        };
        add(words(users[k]), 2, false);
        if (users[k] + 1 < rt->turns.size()) add(words(users[k] + 1), 3, true);
        const float h = kTipPad * 2.f + kTipLineH * static_cast<float>(lines.size());
        const Rect tip{rail.x + 14.f + 30.f + 8.f, clampf(cy - h * 0.5f, area.y + 8.f, area.bottom() - h - 8.f), kTipW, h};
        r.push_popover(tip, 10.f, 10.f);
        for (size_t i = 0; i < lines.size(); ++i)
            draw_text(r, lines[i].first, tip.x + kTipPad, tip.y + kTipPad + kTipLineH * static_cast<float>(i), metrics::TEXT_UI,
                      lines[i].second ? tk.text_secondary : tk.foreground,
                      lines[i].second ? FontStyle::Ui : FontStyle::UiMedium);
    }
}

}  // namespace

void transcript_glide_to(ChatCtx& ctx, float target) {
    ctx.glide.active = true;
    ctx.glide.from = ctx.scroll_y;
    ctx.glide.to = target;
    ctx.glide.t0 = -1.f;  // starts with the next frame
    ctx.stick_bottom = target < 0.f;
}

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

void ensure_turn_hydrated(ChatCtx& ctx, size_t idx) {
    if (!ctx.renderer || idx >= ctx.turn_layouts.size() || !ctx.turn_layouts[idx].dehydrated) {
        return;
    }
    const Rect area = ctx.transcript_rect;
    if (area.empty()) return;
    auto rt = ctx.state.active_runtime();
    if (!rt || idx >= rt->turns.size()) return;
    float col_w = std::min(kColumnMax, area.w - 48.f);
    if (col_w < 240.f) col_w = std::max(120.f, area.w - 24.f);
    const ErrorRecoveryTarget recovery = find_last_error_recovery(ctx.state);
    const bool recovery_can_recall = recovery.anchor_valid &&
                                     recovery.user_turn != std::string::npos &&
                                     recovery.user_turn < rt->turns.size();
    ensure_turn_layout(*ctx.renderer, ctx, idx, col_w, recovery.error_turn == idx,
                       recovery_can_recall, true);
}

void render_transcript(IRenderer& r, ChatCtx& ctx, Rect area) {
    ctx.transcript_rect = area;
    ctx.sel_menu_rect = Rect{};
    ctx.hovered_work_rect = Rect{};
    ctx.hovered_work_tooltip.clear();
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
    const bool keep_all_hydrated = ctx.find.open || ctx.transcript_has_selection ||
                                   ctx.transcript_selecting;
    for (size_t i = 0; i < n; ++i) {
        ensure_turn_layout(r, ctx, i, col_w, recovery.error_turn == i, recovery_can_recall,
                           keep_all_hydrated);
    }
    if (ctx.turn_layouts.size() > n) ctx.turn_layouts.resize(n);

    float total = kContentPadTop + kContentPadBottom;
    size_t last_user = std::string::npos;
    ctx.turn_tops.resize(n);
    for (size_t i = 0; i < n; ++i) {
        ctx.turn_tops[i] = total - kContentPadBottom;
        total += ctx.turn_layouts[i].height;
        if (i + 1 < n) total += kTurnGap;
        if (rt->turns[i].kind == TranscriptTurn::Kind::User) last_user = i;
    }
    // A message sent from here slides to the top and its reply fills the space below.
    if (last_user != std::string::npos && ctx.last_user_turn != std::string::npos &&
        last_user > ctx.last_user_turn && ctx.stick_bottom) {
        ctx.anchor_turn = last_user;
        transcript_glide_to(ctx, -1.f);
    }
    ctx.last_user_turn = last_user;
    if (ctx.anchor_turn != last_user) ctx.anchor_turn = std::string::npos;
    // Sent, but no reply event yet: the header and "Thinking" show at once.
    TranscriptTurn waiting;
    TurnLayout waiting_l;
    waiting_l.worklog_live = rt->running && rt->turns.back().kind == TranscriptTurn::Kind::User;
    if (waiting_l.worklog_live) {
        waiting_l.worklog_h = measure_work_log(r, ctx, waiting, col_w, waiting_l);
        total += kTurnGap + waiting_l.worklog_h + kLiveTailH;
    }
    if (ctx.anchor_turn != std::string::npos)
        total = std::max(total, ctx.turn_tops[ctx.anchor_turn] - kContentPadTop + area.h);
    ctx.content_h = total;

    if (ctx.find.open) {
        find_update(ctx);
        if (std::exchange(ctx.find.jump, false)) {
            if (const auto y = find_match_y(ctx); y && (*y < ctx.scroll_y + 110.f /* clear of the panel */ || *y > ctx.scroll_y + area.h - 60.f))
                transcript_glide_to(ctx, std::max(0.f, *y - area.h * 0.5f));
        }
    }

    const float max_scroll = std::max(0.f, total - area.h);
    if (ctx.glide.active) {
        if (ctx.glide.t0 < 0.f) ctx.glide.t0 = ctx.anim_t;
        const float t = clampf((ctx.anim_t - ctx.glide.t0) / 0.32f, 0.f, 1.f);
        const float to = ctx.glide.to < 0.f ? max_scroll : std::min(ctx.glide.to, max_scroll);
        ctx.scroll_y = ctx.glide.from + (to - ctx.glide.from) * (1.f - std::pow(1.f - t, 3.f));
        ctx.glide.active = t < 1.f;
        if (ctx.glide.active) r.request_animation_tick();
        else ctx.stick_bottom = to >= max_scroll - 2.f;
    } else if (ctx.stick_bottom) {
        ctx.scroll_y = max_scroll;
    }
    // Dragging a selection past an edge keeps scrolling that way.
    const float past = ctx.mouse.y < area.y ? ctx.mouse.y - area.y : std::max(0.f, ctx.mouse.y - area.bottom());
    if (ctx.transcript_selecting && past != 0.f) {
        const float dt = ctx.select_scroll_t < 0.f ? 0.f : std::min(0.05f, ctx.anim_t - ctx.select_scroll_t);
        ctx.select_scroll_t = ctx.anim_t;
        ctx.stick_bottom = false;
        ctx.scroll_y = clampf(ctx.scroll_y + clampf(past * 10.f, -1400.f, 1400.f) * dt, 0.f, max_scroll);
        const Point at{ctx.mouse.x, clampf(ctx.mouse.y, area.y + 1.f, area.bottom() - 1.f)};
        if (const auto pt = transcript_hit_test(ctx, at, &ctx.transcript_sel_focus_rect)) {
            ctx.transcript_sel_focus = *pt;
            ctx.transcript_has_selection = !(ctx.transcript_sel_anchor == *pt);
        }
        r.request_animation_tick();
    } else {
        ctx.select_scroll_t = -1.f;
    }
    ctx.scroll_y = clampf(ctx.scroll_y, 0.f, max_scroll);

    // Viewport-culled emission: only turns intersecting the visible scroll
    // viewport produce renderer commands (blocks/lines cull further inside).
    // Scrolled text runs on beneath the composer glass to the plate's edge.
    const Rect view{area.x, area.y, area.w,
                    std::max(area.h, ctx.tray_rect.bottom() + 14.f - area.y)};
    r.push_clip(view);
    float y = area.y + kContentPadTop - ctx.scroll_y;
    for (size_t i = 0; i < n; ++i) {
        const TurnLayout& L = ctx.turn_layouts[i];
        if (y + L.height >= view.y && y <= view.bottom()) {
            if (L.dehydrated) {
                ensure_turn_layout(r, ctx, i, col_w, recovery.error_turn == i,
                                   recovery_can_recall, true);
            }
            render_turn(r, ctx, i, Point{col_x, y}, col_w, view, recovery);
        }
        y += ctx.turn_layouts[i].height + kTurnGap;
        if (y > view.bottom() + kTurnGap) break;
    }
    if (waiting_l.worklog_live && y <= view.bottom()) {
        render_work_log(r, ctx, waiting, waiting_l, n, Point{col_x, y}, col_w, view);
        render_live_tail(r, ctx, waiting, waiting_l, Point{col_x, y + waiting_l.worklog_h}, col_w, view);
    }
    r.pop_clip();

    if (!keep_all_hydrated) {
        const float keep_top = ctx.scroll_y - area.h * 2.f;
        const float keep_bot = ctx.scroll_y + area.h * 3.f;
        for (size_t i = 0; i < n; ++i) {
            TurnLayout& L = ctx.turn_layouts[i];
            if (L.valid && !L.dehydrated &&
                (ctx.turn_tops[i] + L.height < keep_top || ctx.turn_tops[i] > keep_bot)) {
                dehydrate_turn_layout(L);
            }
        }
    }

    // Soft scroll edge fade (top & bottom) so scrolled transcript text tapers smoothly.
    // It follows the plate's own shape and strength, or it would show as a band on glass.
    const Color fade_bg = r.theme().chat_surface_bg;
    const float plate_r = 11.f;
    if (ctx.scroll_y > 2.f) {
        r.push_surface({area.x, area.y, area.w, 18.f}, fade_bg, fade_bg.with_alpha(0.f),
                       Radii{plate_r, plate_r, 0.f, 0.f}, 0.f, Color{}, 0.f, 0.f);
    }
    if (ctx.scroll_y < max_scroll - 1.f) {
        r.push_surface({view.x, view.bottom() - 20.f, view.w, 20.f}, fade_bg.with_alpha(0.f),
                       fade_bg, Radii{0.f, 0.f, plate_r, plate_r}, 0.f, Color{}, 0.f, 0.f);
    }

    render_trail(r, ctx, area, col_x);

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
    render_find_bar(r, ctx, area);
}

}  // namespace greencode::ui::chat
