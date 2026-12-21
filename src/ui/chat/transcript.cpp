#include "internal.hpp"

namespace greencode::ui::chat {
namespace {

constexpr float kColumnMax = 760.f;
constexpr float kTurnGap = 22.f;
constexpr float kContentPadTop = 20.f;
constexpr float kContentPadBottom = 28.f;
constexpr float kUserPadX = 14.f;
constexpr float kUserPadY = 10.f;
constexpr float kUserMaxWidthRatio = 0.78f;
constexpr float kUserMaxWidthCap = 520.f;
constexpr float kUserBubbleRadius = 16.f;
constexpr float kUserImageChipH = 24.f;
constexpr float kThinkingStripH = 24.f;
constexpr float kActionH = 22.f;
constexpr float kErrorPad = 10.f;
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
    h ^= static_cast<uint64_t>(running && last) << 9;
    h ^= static_cast<uint64_t>(ctx.expanded_thinking.count(idx) != 0) << 10;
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
        // Mixed (not XOR'd into one bit) so two toggled rows can't cancel out.
        fnv1a_mix(h, ctx.expanded_outputs.count(e.id) != 0 ? "o1" : "o0");
        fnv1a_mix(h, ctx.expanded_outputs.count("grp:" + e.id) != 0 ? "g1" : "g0");  // work_log group rows
        h ^= e.started_ms;
        h ^= e.finished_ms * 0x100000001B3ull;
    }
    return h;
}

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

    const std::vector<MdBlock>& blocks = parse_markdown_cached(L.text_cache, t.text);
    L.geoms.clear();
    L.geoms.reserve(blocks.size());
    for (const MdBlock& b : blocks) {
        BlockGeom g = layout_block(r, b, col_w);
        g.y = y;
        y += g.h + block_gap_after(b.kind);
        L.geoms.push_back(std::move(g));
    }
    if (!blocks.empty()) y -= block_gap_after(blocks.back().kind);  // no trailing gap
    if (!t.error.empty()) {
        if (!blocks.empty()) y += 10.f;
        const float line_h = nat_line_h(r, metrics::TEXT_CHAT_SM, FontStyle::Ui) + 3.f;
        wrap_text_block(r, t.error, std::max(60.f, col_w - 2.f * kErrorPad - 18.f), metrics::TEXT_CHAT_SM,
                        FontStyle::Ui, line_h, 0.f, L.error_lines);
        L.error_y = y;
        L.error_h = (L.error_lines.empty() ? line_h : L.error_lines.back().y + line_h) + 2.f * kErrorPad;
        // The LAST error annotation reserves a recovery-button strip at the
        // bottom (hover-revealed "Edit & resend" / "Copy error"); older error
        // annotations keep their exact current geometry.
        if (is_last_error) {
            const float inner_w = std::max(60.f, col_w - 2.f * kErrorPad);
            L.error_h += error_actions_height(r, inner_w, can_recall);
        }
        y += L.error_h;
    }
    if (!L.worklog_live && !t.text.empty()) {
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
        const float icon = 13.f;
        if (live) {
            r.draw_icon(IconId::Spinner, Rect{x, cy - icon * 0.5f, icon, icon}, tk.purple, ctx.anim_t * 1.6f);
        } else {
            r.draw_icon(IconId::Sparkles, Rect{x, cy - icon * 0.5f, icon, icon}, tk.purple);
        }
        x += icon + 6.f;
        std::string label = live ? "Thinking..." : "Thinking";
        draw_text(r, label, x, cy - nat_line_h(r, metrics::TEXT_CHAT_SM, FontStyle::UiMedium) * 0.5f,
                  metrics::TEXT_CHAT_SM, tk.text_secondary, FontStyle::UiMedium);
        x += text_width(r, label, metrics::TEXT_CHAT_SM, FontStyle::UiMedium) + 5.f;
        const float chev = 11.f;
        r.draw_icon(expanded ? IconId::ChevronDown : IconId::ChevronRightSm,
                    Rect{x, cy - chev * 0.5f, chev, chev}, tk.text_tertiary);
        x += chev + 2.f;
        ctx.add_hit_clipped(Rect{origin.x - 4.f, origin.y, x - origin.x + 8.f, kThinkingStripH}, view,
                            HitKind::ToggleThinking, static_cast<uint32_t>(idx));
    }

    if (!expanded) return;
    const float nat = nat_line_h(r, metrics::TEXT_CHAT_SM, FontStyle::Ui);
    const float base_y = origin.y + kThinkingStripH + 4.f;
    for (const LineGeom& ln : L.thinking_lines) {
        float sy = base_y + ln.y;
        if (sy + ln.h < view.y || sy > view.y + view.h) continue;
        std::string_view piece(L.thinking_plain.data() + ln.start, ln.end - ln.start);
        draw_text(r, piece, origin.x + 20.f, sy + (ln.h - nat) * 0.5f, metrics::TEXT_CHAT_SM,
                  tk.text_tertiary, FontStyle::Ui);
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
        r.push_quad(card, tk.user_msg_bg, kUserBubbleRadius, 1.f, tk.border_light);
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
            draw_text(r, piece, card.x + kUserPadX, sy + (ln.h - nat) * 0.5f, metrics::TEXT_CHAT,
                      tk.foreground, FontStyle::Ui);
        }
        return;
    }

    if (!t.thinking.empty() && L.thinking_h > 0.f) {
        render_thinking(r, ctx, t, idx, Point{origin.x, origin.y + L.thinking_y}, col_w, view, L);
    }
    if (L.worklog_h > 0.f) {
        render_work_log(r, ctx, t, L, idx, Point{origin.x, origin.y + L.worklog_y}, col_w, view);
    }
    const std::vector<MdBlock>& blocks = L.text_cache.blocks;
    const size_t count = std::min(blocks.size(), L.geoms.size());
    for (size_t bi = 0; bi < count; ++bi) {
        render_block(r, ctx, blocks[bi], L.geoms[bi], Point{origin.x, origin.y + L.geoms[bi].y}, view);
    }
    if (L.error_y >= 0.f) {
        const Rect box{origin.x, origin.y + L.error_y, col_w, L.error_h};
        r.push_quad(box, tk.destructive.with_alpha(0.08f), metrics::RADIUS_MD, 1.f, tk.destructive.with_alpha(0.35f));
        r.draw_icon(IconId::Close, Rect{box.x + kErrorPad, box.y + kErrorPad + 2.f, 12.f, 12.f}, tk.destructive);
        const float nat = nat_line_h(r, metrics::TEXT_CHAT_SM, FontStyle::Ui);
        for (const LineGeom& ln : L.error_lines) {
            const float sy = box.y + kErrorPad + ln.y;
            if (sy + ln.h < view.y || sy > view.y + view.h) continue;
            draw_text(r, std::string_view(t.error).substr(ln.start, ln.end - ln.start), box.x + kErrorPad + 18.f,
                      sy + (ln.h - nat) * 0.5f, metrics::TEXT_CHAT_SM, tk.foreground, FontStyle::Ui);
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
                if (eb.primary) {
                    r.push_quad(btn,
                                hot ? tk.blue.with_alpha(0.24f) : tk.blue.with_alpha(0.14f),
                                metrics::RADIUS_SM, 0.5f, tk.blue.with_alpha(0.5f));
                } else if (hot) {
                    r.push_quad(btn, tk.list_hover, metrics::RADIUS_SM, 0.5f, tk.border);
                } else {
                    r.push_quad(btn, tk.foreground.with_alpha(0.04f), metrics::RADIUS_SM);
                }
                draw_text(r, eb.label, btn.x + (btn.w - tw) * 0.5f,
                          btn.y + (btn.h - nat_line_h(r, btn_size, FontStyle::UiMedium)) * 0.5f,
                          btn_size,
                          eb.primary ? tk.blue : (hot ? tk.foreground : tk.text_secondary),
                          FontStyle::UiMedium);
                ctx.add_hit_clipped(btn, view, eb.kind, static_cast<uint32_t>(idx), eb.payload);
            }
        }
    }
    if (L.actions_y >= 0.f) {
        // Message actions under a finished reply (Synara): copy the whole answer.
        const Rect btn{origin.x - 4.f, origin.y + L.actions_y, kActionH, kActionH};
        r.draw_icon(IconId::Copy, btn.inset(5.f), tk.text_tertiary);
        ctx.add_hit_clipped(btn, view, HitKind::CopyCode, 0, t.text);
    }
}

void render_hero(IRenderer& r, ChatCtx& ctx, Rect area) {
    const Theme& tk = r.theme();
    const float cx = area.x + area.w * 0.5f;
    const float col_w = std::min(560.f, area.w - 48.f);

    static const char* kChips[] = {
        "Explain this codebase",
        "What changed in git?",
        "Find and fix a bug",
        "Write tests for this project",
    };

    // Emblem + title + directory pill + suggestion chips, centered as a group.
    const float emblem = 54.f;
    const float title_size = metrics::TEXT_CHAT_DISPLAY;
    const char* kTitle = "What are we building?";
    const float title_w = text_width(r, kTitle, title_size, FontStyle::UiSemiBold);
    const float title_h = nat_line_h(r, title_size, FontStyle::UiSemiBold);

    std::string dir = ctx.state.active_cwd.filename().string();
    if (dir.empty()) dir = ctx.state.active_cwd.string();
    if (dir.empty()) dir = "workspace";
    const float pill_h = 26.f;
    const float dir_w = text_width(r, dir, metrics::TEXT_UI_SM, FontStyle::Ui) + 50.f;

    // Chip rows (greedy wrap, centered).
    struct ChipRow {
        size_t first = 0;
        size_t count = 0;
        float width = 0.f;
    };
    std::vector<float> chip_w;
    for (const char* c : kChips) {
        chip_w.push_back(text_width(r, c, metrics::TEXT_UI_SM, FontStyle::UiMedium) + 28.f);
    }
    std::vector<ChipRow> rows;
    {
        float row_w = 0.f;
        size_t row_first = 0;
        for (size_t i = 0; i < chip_w.size(); ++i) {
            float w = chip_w[i];
            if (row_w > 0.f && row_w + 8.f + w > col_w) {
                rows.push_back(ChipRow{row_first, i - row_first, row_w});
                row_first = i;
                row_w = w;
            } else {
                row_w += (row_w > 0.f ? 8.f : 0.f) + w;
            }
        }
        if (row_w > 0.f) rows.push_back(ChipRow{row_first, chip_w.size() - row_first, row_w});
    }
    const float chip_h = 30.f;
    const float chips_h = rows.empty() ? 0.f
                                       : static_cast<float>(rows.size()) * chip_h +
                                             (static_cast<float>(rows.size()) - 1.f) * 8.f;

    const float total_h = emblem + 20.f + title_h + 14.f + pill_h + 26.f + chips_h;
    float y = area.y + std::max(20.f, (area.h - total_h) * 0.5f - 36.f);

    // Emblem: warm accent rounded square with a sparkles glyph.
    Rect em{cx - emblem * 0.5f, y, emblem, emblem};
    r.push_quad(em, tk.accent, 16.f, 0.f, Color{}, 20.f);
    r.draw_icon(IconId::Sparkles, em.inset(15.f), Color::rgba(1.f, 1.f, 1.f, 0.95f));
    y += emblem + 20.f;

    draw_text(r, kTitle, cx - title_w * 0.5f, y, title_size, tk.foreground, FontStyle::UiSemiBold);
    y += title_h + 14.f;

    Rect pill{cx - dir_w * 0.5f, y, dir_w, pill_h};
    r.push_quad(pill, tk.card_bg, pill_h * 0.5f, 1.f, tk.border);
    r.draw_icon(IconId::Folder, Rect{pill.x + 11.f, y + (pill_h - 12.f) * 0.5f, 12.f, 12.f},
                tk.text_tertiary);
    draw_text(r, dir, pill.x + 28.f, y + (pill_h - nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::Ui)) * 0.5f,
              metrics::TEXT_UI_SM, tk.text_secondary, FontStyle::Ui);
    r.draw_icon(IconId::ChevronDown,
                Rect{pill.right() - 18.f, y + (pill_h - 10.f) * 0.5f, 10.f, 10.f},
                tk.text_tertiary);
    ctx.add_hit(pill, HitKind::ProjectButton);
    y += pill_h + 26.f;

    for (const ChipRow& row : rows) {
        float x = cx - row.width * 0.5f;
        for (size_t i = row.first; i < row.first + row.count; ++i) {
            Rect chip{x, y, chip_w[i], chip_h};
            r.push_quad(chip, tk.card_bg, chip_h * 0.5f, 1.f, tk.border);
            draw_text(r, kChips[i], x + 14.f,
                      y + (chip_h - nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::UiMedium)) * 0.5f,
                      metrics::TEXT_UI_SM, tk.text_secondary, FontStyle::UiMedium);
            ctx.add_hit(chip, HitKind::HeroChip, 0, kChips[i]);
            x += chip_w[i] + 8.f;
        }
        y += chip_h + 8.f;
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

    // Floating scroll-to-bottom pill: 32x32 circle, 12px above the outer tray.
    if (!ctx.stick_bottom && max_scroll > 8.f) {
        const Theme& tk = r.theme();
        const ChatTokens ct = ChatTokens::from(tk);
        const float d = 32.f;
        // Position 12px above the composer block top (tray or banner).
        const float pill_y = ctx.composer_block_top - 12.f - d;
        Rect pill{area.x + area.w * 0.5f - d * 0.5f, pill_y, d, d};
        r.push_quad(pill, ct.composer_tray_bg, d * 0.5f, 1.f, tk.border_heavy, 12.f);
        r.draw_icon(IconId::ArrowDown, pill.inset(8.f), tk.text_secondary);
        ctx.add_hit(pill, HitKind::ScrollToBottom);
    }
}

}  // namespace greencode::ui::chat
