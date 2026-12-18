#include "internal.hpp"

#include <filesystem>

namespace greencode::ui {
namespace {

// Dispatches one hit region. Returns true when the click was consumed.
// Regions belonging to closed popovers are ignored (stale-frame safety).
bool dispatch_hit(chat::ChatCtx& ctx, const chat::HitRegion& hit, const InputEvent& ev) {
    using chat::HitKind;
    AppState& st = ctx.state;
    auto rt = st.active_runtime();

    switch (hit.kind) {
        case HitKind::ToggleWorkLog: {
            if (!rt || static_cast<size_t>(hit.a) >= rt->turns.size()) return false;
            TranscriptTurn& t = rt->turns[hit.a];
            t.work_logs_expanded = !t.work_logs_expanded;
            return true;
        }
        case HitKind::ToggleThinking: {
            if (ctx.expanded_thinking.count(hit.a) != 0)
                ctx.expanded_thinking.erase(hit.a);
            else
                ctx.expanded_thinking.insert(hit.a);
            return true;
        }
        case HitKind::ToggleToolOutput: {
            if (ctx.expanded_outputs.count(hit.payload) != 0)
                ctx.expanded_outputs.erase(hit.payload);
            else
                ctx.expanded_outputs.insert(hit.payload);
            return true;
        }
        case HitKind::CopyCode: {
            if (st.window) st.window->clipboard_set(hit.payload);
            st.push_toast("Copied to clipboard");
            return true;
        }
        case HitKind::OpenLink:
            st.open_link(hit.payload);
            return true;
        case HitKind::ScrollToBottom:
            ctx.stick_bottom = true;
            return true;
        case HitKind::HeroChip:
            ctx.composer.focused = true;
            chat::composer_insert_text(ctx, hit.payload);
            return true;
        case HitKind::ComposerArea:
            chat::composer_focus_click(ctx, ev.pos);
            return true;
        case HitKind::ComposerSend:
            chat::composer_send(ctx);
            return true;
        case HitKind::ComposerStop:
            st.cancel_active_turn();
            return true;
        case HitKind::ComposerAttach: {
            ctx.composer.focused = true;
            if (st.window) {
                std::optional<std::string> picked = st.window->open_file_dialog();
                if (picked && !picked->empty()) {
                    chat::composer_attach_file(ctx, *picked);
                }
            }
            return true;
        }
        case HitKind::ComposerImageRemove: {
            auto& images = ctx.composer.images;
            if (hit.a < images.size()) {
                images.erase(images.begin() + static_cast<std::ptrdiff_t>(hit.a));
            }
            return true;
        }
        case HitKind::ComposerMic:
            st.push_toast("Microphone", "Voice input is not wired up in this build");
            return true;
        case HitKind::PermAllow:
            st.answer_permission(Decision::Allow);
            return true;
        case HitKind::PermAlways:
            st.answer_permission(Decision::Always);
            return true;
        case HitKind::PermDeny:
            st.answer_permission(Decision::Deny);
            return true;
        case HitKind::ModeButton:
            st.access_picker_open = !st.access_picker_open;
            if (st.access_picker_open) st.model_picker_open = false;
            return true;
        case HitKind::ModeSelect: {
            if (!st.access_picker_open) return false;
            static const PermissionMode kModes[] = {
                PermissionMode::Full,
                PermissionMode::Ask,
                PermissionMode::Plan,
                PermissionMode::ReadOnly,
            };
            if (hit.a < 4) st.set_active_mode(kModes[hit.a]);
            st.access_picker_open = false;
            return true;
        }
        case HitKind::ModelButton:
            st.model_picker_open = !st.model_picker_open;
            if (st.model_picker_open) {
                st.access_picker_open = false;
                ctx.model_picker.search_query.clear();
                ctx.model_picker.search_focused = false;
                ctx.model_picker.compact_drawer_open = false;
                ctx.model_picker.scroll = 0.f;
            }
            return true;
        case HitKind::ModelSelect:
            if (!st.model_picker_open) return false;
            st.set_active_model(hit.payload);
            return true;
        case HitKind::BackendSelect:
            if (!st.model_picker_open) return false;
            st.set_active_model(hit.payload);
            return true;
        case HitKind::EffortSelect: {
            if (!st.model_picker_open) return false;
            std::string harness = "native";
            std::string level = hit.payload;
            auto colon = hit.payload.find(':');
            if (colon != std::string::npos) {
                harness = hit.payload.substr(0, colon);
                level = hit.payload.substr(colon + 1);
            }
            HarnessSettings& hs = st.cfg.harness_settings[harness];
            if (hs.context_window == 0) hs = Config::default_harness_settings(harness);
            hs.effort = level;
            st.set_active_effort(level);
            (void)st.cfg.save();
            return true;
        }
        case HitKind::PickerTabSelect:
            if (!st.model_picker_open) return false;
            ctx.model_picker.active_tab = hit.payload;
            ctx.model_picker.scroll = 0.f;
            ctx.model_picker.compact_drawer_open = false;
            return true;
        case HitKind::PickerAddHarness:
            if (!st.model_picker_open) return false;
            st.model_picker_open = false;
            st.navigate(RouteKind::Settings);
            return true;
        case HitKind::PickerSearchFocus:
            if (!st.model_picker_open) return false;
            ctx.model_picker.search_focused = true;
            ctx.composer.focused = false;
            return true;
        case HitKind::PickerFavoriteToggle: {
            if (!st.model_picker_open) return false;
            auto& favs = st.cfg.favorite_models;
            auto it = std::find(favs.begin(), favs.end(), hit.payload);
            if (it != favs.end()) favs.erase(it);
            else favs.push_back(hit.payload);
            (void)st.cfg.save();
            return true;
        }
        case HitKind::PickerEffortReset: {
            if (!st.model_picker_open) return false;
            const std::string& h = hit.payload;
            HarnessSettings def = Config::default_harness_settings(h);
            HarnessSettings& hs = st.cfg.harness_settings[h];
            hs.effort = def.effort;
            st.set_active_effort(def.effort);
            (void)st.cfg.save();
            return true;
        }
        case HitKind::PickerCompactRow:
            if (!st.model_picker_open) return false;
            ctx.model_picker.compact_drawer_open = !ctx.model_picker.compact_drawer_open;
            return true;
        case HitKind::PickerCompactPreset: {
            if (!st.model_picker_open) return false;
            const std::string& h = hit.payload;
            HarnessSettings& hs = st.cfg.harness_settings[h];
            if (hs.context_window == 0) hs = Config::default_harness_settings(h);
            static const uint64_t kThresholds[] = {0, 200000, 400000, 1000000, 0};
            if (hit.a == 0) {
                hs.compaction_enabled = true;
                hs.auto_compact_mode = true;
                hs.compact_at = 0;
            } else if (hit.a == 4) {
                hs.compaction_enabled = false;
                hs.auto_compact_mode = false;
            } else if (hit.a < 4) {
                hs.compaction_enabled = true;
                hs.auto_compact_mode = false;
                hs.compact_at = kThresholds[hit.a];
            }
            (void)st.cfg.save();
            ctx.model_picker.compact_drawer_open = false;
            return true;
        }
        case HitKind::EffortBarClick: {
            // Direct click on the 4-bar meter in the control bar.
            static const char* kEffortValues[] = {"low", "medium", "high", "max"};
            if (hit.a < 4) {
                st.set_active_effort(kEffortValues[hit.a]);
            }
            return true;
        }
        case HitKind::AtSelect:
            if (!ctx.composer.at_open) return false;
            chat::composer_accept_at(ctx, hit.payload);
            return true;
        case HitKind::SlashSelect:
            if (!ctx.composer.slash_open) return false;
            chat::composer_accept_slash(ctx, hit.a);
            return true;
        case HitKind::None:
            return false;
    }
    return false;
}

}  // namespace

struct ChatView::Impl {
    explicit Impl(AppState& s) : ctx(s) {}
    chat::ChatCtx ctx;
};

ChatView::ChatView(AppState& state) : impl_(std::make_unique<Impl>(state)) {}
ChatView::~ChatView() = default;

void ChatView::render(IRenderer& r, Rect bounds) {
    chat::ChatCtx& ctx = impl_->ctx;
    ctx.hits.clear();
    ctx.anim_t = r.animation_time();

    // Session switch: drop transient view state tied to the previous thread.
    if (ctx.layout_session != ctx.state.active_session_id) {
        ctx.layout_session = ctx.state.active_session_id;
        ctx.turn_layouts.clear();
        ctx.scroll_y = 0.f;
        ctx.stick_bottom = true;
        ctx.expanded_outputs.clear();
        ctx.expanded_thinking.clear();
        ctx.model_picker.scroll = 0.f;
    }

    // Bottom block first: the transcript viewport is whatever remains above it.
    chat::layout_composer(r, ctx, bounds);
    Rect area{bounds.x, bounds.y, bounds.w,
              std::max(0.f, ctx.composer_block_top - bounds.y - 8.f)};
    chat::render_transcript(r, ctx, area);
    chat::render_composer(r, ctx, bounds);
}

void ChatView::render_overlays(IRenderer& r, Rect bounds) {
    chat::ChatCtx& ctx = impl_->ctx;
    ctx.anim_t = r.animation_time();
    chat::render_composer_overlays(r, ctx, bounds);
    if (ctx.state.model_picker_open) chat::render_model_picker(r, ctx, bounds);
    if (ctx.state.access_picker_open) chat::render_mode_menu(r, ctx, bounds);
}

bool ChatView::handle_event(const InputEvent& ev, Rect bounds) {
    chat::ChatCtx& ctx = impl_->ctx;

    switch (ev.type) {
        case InputEvent::Type::MouseMove: {
            if (ctx.state.window && bounds.contains(ev.pos)) {
                CursorStyle cur = CursorStyle::Arrow;
                int hovered_bar = -1;
                for (auto it = ctx.hits.rbegin(); it != ctx.hits.rend(); ++it) {
                    if (it->rect.contains(ev.pos)) {
                        cur = (it->kind == chat::HitKind::ComposerArea) ? CursorStyle::IBeam
                                                                       : CursorStyle::PointingHand;
                        if (it->kind == chat::HitKind::EffortBarClick) {
                            hovered_bar = static_cast<int>(it->a);
                        }
                        break;
                    }
                }
                if (hovered_bar != ctx.hovered_effort_bar) {
                    ctx.hovered_effort_bar = hovered_bar;
                    if (ctx.state.window) ctx.state.window->request_redraw();
                }
                ctx.state.window->set_cursor(cur);
            }
            return false;
        }
        case InputEvent::Type::MouseDown: {
            if (ev.button != 0) return false;
            for (auto it = ctx.hits.rbegin(); it != ctx.hits.rend(); ++it) {
                if (!it->rect.contains(ev.pos)) continue;
                if (dispatch_hit(ctx, *it, ev)) return true;
            }
            // Clicking outside an open popover dismisses it.
            if (ctx.state.model_picker_open && !ctx.model_picker_rect.contains(ev.pos)) {
                ctx.state.model_picker_open = false;
                return true;
            }
            if (ctx.state.access_picker_open && !ctx.mode_menu_rect.contains(ev.pos)) {
                ctx.state.access_picker_open = false;
                return true;
            }
            if (ctx.composer.at_open || ctx.composer.slash_open) {
                ctx.composer.at_open = false;
                ctx.composer.slash_open = false;
                return true;
            }
            if (ctx.transcript_rect.contains(ev.pos)) ctx.composer.focused = false;
            return false;
        }
        case InputEvent::Type::Scroll: {
            // Convention: delta.y > 0 scrolls toward the top (macOS natural).
            if (ctx.state.model_picker_open && ctx.model_picker_rect.contains(ev.pos)) {
                ctx.model_picker.scroll -= ev.delta.y;
                return true;
            }
            if (ctx.transcript_rect.contains(ev.pos)) {
                const float max_scroll = std::max(0.f, ctx.content_h - ctx.transcript_rect.h);
                ctx.scroll_y = chat::clampf(ctx.scroll_y - ev.delta.y, 0.f, max_scroll);
                ctx.stick_bottom = ctx.scroll_y >= max_scroll - 2.f;
                return true;
            }
            if (ctx.composer_rect.contains(ev.pos)) {
                chat::ComposerState& c = ctx.composer;
                const float max_scroll = std::max(0.f, c.content_h - c.view_h);
                if (max_scroll > 0.f) {
                    c.scroll = chat::clampf(c.scroll - ev.delta.y, 0.f, max_scroll);
                    return true;
                }
            }
            return false;
        }
        case InputEvent::Type::KeyDown: {
            if (ctx.state.model_picker_open) {
                if (ev.key == KeyCode::Escape) {
                    if (!ctx.model_picker.search_query.empty()) {
                        ctx.model_picker.search_query.clear();
                    } else {
                        ctx.state.model_picker_open = false;
                    }
                    return true;
                }
                if (ev.mods.cmd && ev.key == KeyCode::Char && ev.text.size() == 1 &&
                    ev.text[0] >= '1' && ev.text[0] <= '9') {
                    size_t idx = static_cast<size_t>(ev.text[0] - '1');
                    if (idx < ctx.model_picker.visible_models.size()) {
                        ctx.state.set_active_model(ctx.model_picker.visible_models[idx]);
                        return true;
                    }
                }
                if (ev.key == KeyCode::Backspace && ctx.model_picker.search_focused &&
                    !ctx.model_picker.search_query.empty()) {
                    size_t prev = chat::utf8_prev(ctx.model_picker.search_query,
                                                  ctx.model_picker.search_query.size());
                    ctx.model_picker.search_query.erase(prev);
                    ctx.model_picker.scroll = 0.f;
                    return true;
                }
                if (ev.key == KeyCode::Enter && !ctx.model_picker.visible_models.empty()) {
                    ctx.state.set_active_model(ctx.model_picker.visible_models.front());
                    return true;
                }
            }
            if (ev.key == KeyCode::Escape) {
                if (ctx.state.access_picker_open) {
                    ctx.state.access_picker_open = false;
                    return true;
                }
            }
            if (!ctx.composer.focused) return false;
            return chat::composer_handle_key(ctx, ev);
        }
        case InputEvent::Type::TextInput:
            if (ctx.state.model_picker_open && ctx.model_picker.search_focused && !ev.text.empty()) {
                ctx.model_picker.search_query += ev.text;
                ctx.model_picker.scroll = 0.f;
                return true;
            }
            return chat::composer_handle_text(ctx, ev);
        case InputEvent::Type::ImeMarkedText:
        case InputEvent::Type::ImeUnmark:
            return chat::composer_handle_text(ctx, ev);
        default:
            return false;
    }
}

void ChatView::focus_composer() {
    impl_->ctx.composer.focused = true;
}

void ChatView::insert_text_into_composer(std::string_view text) {
    chat::ChatCtx& ctx = impl_->ctx;
    ctx.composer.focused = true;
    chat::composer_insert_text(ctx, text);
}

}  // namespace greencode::ui
