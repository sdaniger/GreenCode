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
        case HitKind::ProjectButton:
            // a=0: centered hero pill (below); a=1: composer context chip (above).
            open_project_picker_at(st, hit.rect, hit.a == 1, hit.a != 1);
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
            st.plus_menu_open = !st.plus_menu_open || !ctx.composer.branch_menu.empty();
            ctx.composer.branch_menu.clear();
            if (st.plus_menu_open) {
                st.model_picker_open = false;
                st.access_picker_open = false;
            }
            return true;
        }
        case HitKind::BranchMenuToggle: {
            if (st.plus_menu_open) {
                st.plus_menu_open = false;
                return true;
            }
            auto list = git::branches(st.active_cwd);
            if (!list || list.value().empty()) {
                st.push_toast("No branches to switch to", list ? "Commit something first." : list.err, true);
                return true;
            }
            // Current branch first, GreenCode's own worktree branches last. shortcut: 15 rows, add search when that is not enough.
            const std::string current = current_branch_chip_text(st);
            auto& names = ctx.composer.branch_menu;
            names = std::move(list.value());
            auto rank = [&](const std::string& n) { return n == current ? 0 : n.rfind("gc/", 0) == 0 ? 2 : 1; };
            std::stable_sort(names.begin(), names.end(),
                             [&](const auto& x, const auto& y) { return rank(x) < rank(y); });
            if (names.size() > 15) names.resize(15);
            st.plus_menu_open = true;
            st.model_picker_open = false;
            st.access_picker_open = false;
            return true;
        }
        case HitKind::BranchSelect: {
            st.plus_menu_open = false;
            if (hit.payload == current_branch_chip_text(st)) return true;
            if (st.any_running()) {
                st.push_toast("Branch not switched", "Wait for the running thread to finish first.", true);
                return true;
            }
            if (auto res = git::checkout(st.active_cwd, hit.payload); !res) {
                st.push_toast("Branch not switched", res.err, true);
            } else {
                branch_chip_refresh(st);
                st.push_toast("Switched branch", hit.payload);
            }
            return true;
        }
        case HitKind::PlusMenuFiles: {
            st.plus_menu_open = false;
            ctx.composer.focused = true;
            if (st.window) {
                std::optional<std::string> picked = st.window->open_file_dialog();
                if (picked && !picked->empty()) {
                    chat::composer_attach_file(ctx, *picked);
                }
            }
            return true;
        }
        case HitKind::PlusMenuGoal: {
            st.plus_menu_open = false;
            ctx.composer.pending_goal_mode = !ctx.composer.pending_goal_mode;
            ctx.composer.focused = true;
            return true;
        }
        case HitKind::PlusMenuPlan: {
            st.plus_menu_open = false;
            const PermissionMode cur = chat::current_mode(ctx);
            st.set_active_mode(cur == PermissionMode::Plan ? PermissionMode::Ask
                                                           : PermissionMode::Plan);
            return true;
        }
        case HitKind::PlusMenuFullAccess: {
            st.plus_menu_open = false;
            const PermissionMode cur = chat::current_mode(ctx);
            st.set_active_mode(cur == PermissionMode::Full ? PermissionMode::Ask
                                                           : PermissionMode::Full);
            return true;
        }
        case HitKind::PlusMenuSideChat: {
            st.plus_menu_open = false;
            ctx.composer.focused = true;
            chat::composer_insert_text(ctx, "/side ");
            return true;
        }
        case HitKind::PlusMenuWorktree: {
            st.plus_menu_open = false;
            (void)st.create_worktree_thread(st.active_cwd);
            return true;
        }
        case HitKind::GoalPause:
            (void)st.control_active_goal("pause");
            return true;
        case HitKind::GoalResume:
            (void)st.control_active_goal("resume");
            return true;
        case HitKind::GoalClear:
            if (ctx.composer.pending_goal_mode) {
                ctx.composer.pending_goal_mode = false;
                return true;
            }
            (void)st.control_active_goal("clear");
            return true;
        case HitKind::DraftWorktreeToggle:
            ctx.composer.draft_use_worktree = !ctx.composer.draft_use_worktree;
            return true;
        case HitKind::QuestionOption:
            st.answer_question(hit.payload);
            return true;
        case HitKind::QuestionDismiss:
            st.answer_question("");
            return true;
        case HitKind::ComposerImageRemove:
            chat::composer_remove_image(ctx, hit.a);
            return true;
        case HitKind::ComposerPanels:  // Synara: the button next to + toggles the Plan panel
        case HitKind::ComposerTasks:
            if (st.right_dock_open && st.right_tab == RightTab::Plan && hit.kind == HitKind::ComposerPanels) {
                st.right_dock_open = false;
            } else {
                st.right_tab = RightTab::Plan;
                st.right_dock_open = true;
            }
            return true;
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
            if (st.access_picker_open) {
                st.model_picker_open = false;
                st.plus_menu_open = false;
            }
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
            ctx.model_picker.handoff_on_select = false;
            if (st.model_picker_open) {
                st.access_picker_open = false;
                st.plus_menu_open = false;
                chat::model_picker_select_tab(ctx, "");  // reopen on the active model's tab
                ctx.model_picker.sync->dirty = true;     // pick up models cached by recent runs
            }
            return true;
        case HitKind::ModelSelect:
            if (!st.model_picker_open) return false;
            chat::model_picker_choose(ctx, hit.payload);
            return true;
        case HitKind::PickerTab:
            if (!st.model_picker_open) return false;
            chat::model_picker_select_tab(ctx, hit.payload);
            return true;
        case HitKind::EffortSelect: {
            if (!st.model_picker_open) return false;
            st.set_active_effort(hit.payload);
            (void)st.cfg.save();
            return true;
        }
        case HitKind::EffortBarClick: {
            // Direct click on the effort meter in the control bar.
            if (hit.a < kEffortLevelCount) {
                st.set_active_effort(kEffortLevels[hit.a]);
                (void)st.cfg.save();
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
        case HitKind::QueuedSteer:
        case HitKind::QueuedEdit:
        case HitKind::QueuedDelete: {
            // Guard against stale frames: the queue may have changed since
            // these hit regions were recorded (e.g. the running turn drained
            // it), which would shift the item indices.
            auto qrt = st.active_runtime();
            if (!qrt || !qrt->agent) return true;
            const auto queued = qrt->agent->queued_turns();
            if (static_cast<size_t>(hit.a) >= queued.size() || queued[hit.a] != hit.payload) {
                return true;
            }
            if (hit.kind == HitKind::QueuedSteer) {
                steer_queued(st, hit.a);
            } else if (hit.kind == HitKind::QueuedEdit) {
                if (auto text = edit_queued(st, hit.a)) {
                    chat::composer_apply_queued_edit(ctx, *text);
                    st.push_toast("Recalled queued message", "Edit and press Enter to resend",
                                  false);
                }
            } else {
                delete_queued(st, hit.a);
            }
            return true;
        }
        case HitKind::QueuedResume: {
            // Strip-header "Resume" (paused queue): send the oldest queued
            // message now — the same action as the Ctrl+Enter shortcut.
            // Stale-frame guard: the queue may have drained or changed since
            // this frame was rendered.
            auto qrt = st.active_runtime();
            if (!qrt || !qrt->agent) return true;
            const auto queued = qrt->agent->queued_turns();
            if (queued.empty() || queued.front() != hit.payload) return true;
            send_oldest_queued(st);
            return true;
        }
        case HitKind::ErrorBoxHover:
            // Hover probe for the last error annotation's recovery buttons:
            // never consumes clicks, so the error box body keeps its existing
            // click-through behavior (unfocus composer, dismiss popovers).
            return false;
        case HitKind::ErrorRecall: {
            // Stale-frame guard: re-resolve the live recovery target and
            // require the same error turn + prompt text this frame rendered.
            const chat::ErrorRecoveryTarget target = chat::find_last_error_recovery(st);
            if (!rt || target.error_turn != hit.a || target.error_turn >= rt->turns.size()) return true;
            if (target.user_turn != std::string::npos && !target.anchor_valid) {
                st.push_toast("Edit & resend unavailable",
                              "The failed turn is anchored to a synthetic conversation summary; "
                              "draft and transcript unchanged",
                              true);
                return true;
            }
            if (target.user_turn == std::string::npos || target.user_turn >= rt->turns.size()) return true;
            const std::string& prompt = rt->turns[target.user_turn].text;
            if (prompt != hit.payload) return true;
            // Mirror the Alt+Up recall: never clobber an in-progress draft.
            chat::ComposerState& c = ctx.composer;
            if (!chat::trim_copy(c.text).empty() || !c.images.empty() ||
                c.has_live_draft_recall()) {
                st.push_toast("Draft in progress",
                              "Clear the draft before recalling the failed prompt", true);
                return true;
            }
            c.text = prompt;
            c.cursor = c.text.size();
            c.clear_selection();
            c.clear_history_recall();
            c.focused = true;
            st.push_toast("Draft recalled", "Edit and press Enter to resend", false);
            return true;
        }
        case HitKind::ErrorCopy: {
            // Stale-frame guard, same shape as ErrorRecall.
            const chat::ErrorRecoveryTarget target = chat::find_last_error_recovery(st);
            if (!rt || target.error_turn != hit.a || target.error_turn >= rt->turns.size()) return true;
            const std::string& err = rt->turns[target.error_turn].error;
            if (err != hit.payload) return true;
            if (st.window) st.window->clipboard_set(err);
            st.push_toast("Error copied");
            return true;
        }
        case HitKind::ErrorRetry: {
            // Stale-frame guard, same shape as ErrorRecall: re-resolve the
            // live recovery target and require the same error turn + prompt
            // text this frame rendered.
            const chat::ErrorRecoveryTarget target = chat::find_last_error_recovery(st);
            if (!rt || target.error_turn != hit.a || target.error_turn >= rt->turns.size()) return true;
            if (target.user_turn != std::string::npos && !target.anchor_valid) {
                st.push_toast("Retry unavailable",
                              "The failed turn is anchored to a synthetic conversation summary; "
                              "no messages were changed",
                              true);
                return true;
            }
            if (target.user_turn == std::string::npos || target.user_turn >= rt->turns.size()) return true;
            if (rt->turns[target.user_turn].text != hit.payload) return true;
            // True retry: rewind + resend through the existing send path.
            // Unlike ErrorRecall this never touches the composer draft.
            if (retry_failed_turn(st, st.active_session_id)) {
                // The transcript was truncated and a fresh turn started:
                // drop the hover state so buttons reappear only under the
                // pointer on a later MouseMove, never from stale state.
                ctx.hovered_error_turn = -1;
                ctx.hovered_error_action = -1;
            }
            return true;
        }
        case HitKind::ErrorContinue: {
            if (rt && rt->running) return true;
            bool has_goal = false;
            if (st.route == RouteKind::Thread && !st.active_session_id.empty() &&
                !st.is_ephemeral_draft(st.active_session_id)) {
                for (const auto& m : st.sessions) {
                    if (m.id == st.active_session_id && m.goal.has_value()) {
                        has_goal = true;
                        break;
                    }
                }
            }
            if (has_goal) {
                (void)st.control_active_goal("resume");
            } else {
                (void)st.send_user_prompt("Continue from where you left off.");
            }
            return true;
        }
        case HitKind::ErrorChangeModel:
            st.model_picker_open = true;
            st.access_picker_open = false;
            st.plus_menu_open = false;
            ctx.model_picker.handoff_on_select = true;
            chat::model_picker_select_tab(ctx, "");
            ctx.model_picker.sync->dirty = true;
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

ChatView::AccessibilitySnapshot ChatView::accessibility_snapshot() const {
    const chat::ChatCtx& ctx = impl_->ctx;
    AccessibilitySnapshot snapshot;
    snapshot.state = &ctx.state;
    snapshot.tray_rect = ctx.tray_rect;
    snapshot.composer_rect = ctx.composer_rect;
    snapshot.composer_block_top = ctx.composer_block_top;
    snapshot.composer.text = ctx.composer.text;
    snapshot.composer.focused = ctx.composer.focused;
    snapshot.composer.has_images = !ctx.composer.images.empty();
    snapshot.composer.chips_h = ctx.composer.chips_h;
    snapshot.composer.ime_active = ctx.composer.ime_active;
    snapshot.composer.has_marked_text = !ctx.composer.marked.empty();
    snapshot.composer.at_open = ctx.composer.at_open;
    snapshot.composer.slash_open = ctx.composer.slash_open;
    snapshot.composer.line_h = ctx.composer.line_h;
    snapshot.composer.text_x = ctx.composer.text_x;
    snapshot.composer.text_y = ctx.composer.text_y;
    snapshot.composer.text_w = ctx.composer.text_w;
    snapshot.composer.view_h = ctx.composer.view_h;
    snapshot.composer.content_h = ctx.composer.content_h;
    snapshot.composer.scroll = ctx.composer.scroll;
    snapshot.composer_text_frame = Rect{
        ctx.composer.text_x - 2.f,
        ctx.composer.text_y,
        ctx.composer.text_w + 4.f,
        ctx.composer.view_h};
    snapshot.composer_text_hit_current = std::any_of(
        ctx.hits.begin(), ctx.hits.end(), [&](const chat::HitRegion& hit) {
            return hit.kind == chat::HitKind::ComposerArea &&
                   hit.rect == snapshot.composer_text_frame;
        });

    const auto last_hit = [&](chat::HitKind kind) -> std::optional<Rect> {
        for (auto it = ctx.hits.rbegin(); it != ctx.hits.rend(); ++it) {
            if (it->kind == kind) return it->rect;
        }
        return std::nullopt;
    };
    snapshot.attach_hit = last_hit(chat::HitKind::ComposerAttach);
    snapshot.send_hit = last_hit(chat::HitKind::ComposerSend);
    snapshot.stop_hit = last_hit(chat::HitKind::ComposerStop);
    snapshot.queued_preview_empty = ctx.queued_preview.empty();
    return snapshot;
}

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
        ctx.hovered_queue_action = -1;
        ctx.hovered_error_turn = -1;
        ctx.hovered_error_action = -1;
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
                int hovered_q = -1;
                int hovered_err_turn = -1;
                int hovered_err_action = -1;
                for (auto it = ctx.hits.rbegin(); it != ctx.hits.rend(); ++it) {
                    if (it->rect.contains(ev.pos)) {
                        if (it->kind == chat::HitKind::ComposerArea) {
                            cur = CursorStyle::IBeam;
                        } else if (it->kind == chat::HitKind::ErrorBoxHover) {
                            // Probe only: the error box body is not clickable.
                            cur = CursorStyle::Arrow;
                        } else {
                            cur = CursorStyle::PointingHand;
                        }
                        if (it->kind == chat::HitKind::EffortBarClick) {
                            hovered_bar = static_cast<int>(it->a);
                        }
                        if (it->kind == chat::HitKind::QueuedSteer) {
                            hovered_q = static_cast<int>(it->a) * 3;
                        } else if (it->kind == chat::HitKind::QueuedEdit) {
                            hovered_q = static_cast<int>(it->a) * 3 + 1;
                        } else if (it->kind == chat::HitKind::QueuedDelete) {
                            hovered_q = static_cast<int>(it->a) * 3 + 2;
                        } else if (it->kind == chat::HitKind::QueuedResume) {
                            hovered_q = chat::kQueueHoverResume;
                        }
                        if (it->kind == chat::HitKind::ModelSelect &&
                            ctx.model_picker.active != it->a) {
                            ctx.model_picker.active = it->a;
                            ctx.state.window->request_redraw();
                        }
                        if (it->kind == chat::HitKind::ErrorBoxHover) {
                            hovered_err_turn = static_cast<int>(it->a);
                        } else if (it->kind == chat::HitKind::ErrorRecall) {
                            hovered_err_turn = static_cast<int>(it->a);
                            hovered_err_action = static_cast<int>(it->a) * 5;
                        } else if (it->kind == chat::HitKind::ErrorCopy) {
                            hovered_err_turn = static_cast<int>(it->a);
                            hovered_err_action = static_cast<int>(it->a) * 5 + 1;
                        } else if (it->kind == chat::HitKind::ErrorRetry) {
                            hovered_err_turn = static_cast<int>(it->a);
                            hovered_err_action = static_cast<int>(it->a) * 5 + 2;
                        } else if (it->kind == chat::HitKind::ErrorContinue) {
                            hovered_err_turn = static_cast<int>(it->a);
                            hovered_err_action = static_cast<int>(it->a) * 5 + 3;
                        } else if (it->kind == chat::HitKind::ErrorChangeModel) {
                            hovered_err_turn = static_cast<int>(it->a);
                            hovered_err_action = static_cast<int>(it->a) * 5 + 4;
                        }
                        break;
                    }
                }
                if (hovered_bar != ctx.hovered_effort_bar) {
                    ctx.hovered_effort_bar = hovered_bar;
                    if (ctx.state.window) ctx.state.window->request_redraw();
                }
                if (hovered_q != ctx.hovered_queue_action) {
                    ctx.hovered_queue_action = hovered_q;
                    if (ctx.state.window) ctx.state.window->request_redraw();
                }
                if (hovered_err_turn != ctx.hovered_error_turn ||
                    hovered_err_action != ctx.hovered_error_action) {
                    ctx.hovered_error_turn = hovered_err_turn;
                    ctx.hovered_error_action = hovered_err_action;
                    if (ctx.state.window) ctx.state.window->request_redraw();
                }
                ctx.state.window->set_cursor(cur);
            }
            return false;
        }
        case InputEvent::Type::MouseDown: {
            if (ev.button != 0) return false;
            // A click outside an open popover dismisses it and still reaches what is under it, so
            // typing never lands in a popover left open. Toggle buttons close their own.
            bool dismissed = false;
            auto dismiss = [&](bool& open, const Rect& popover, const Rect& toggle) {
                if (!open || popover.contains(ev.pos) || toggle.contains(ev.pos)) return false;
                open = false;
                dismissed = true;
                return true;
            };
            if (dismiss(ctx.state.model_picker_open, ctx.model_picker_rect, ctx.model_button_rect))
                ctx.model_picker.handoff_on_select = false;
            dismiss(ctx.state.access_picker_open, ctx.mode_menu_rect, ctx.mode_button_rect);
            dismiss(ctx.state.plus_menu_open, ctx.plus_menu_rect,
                    ctx.composer.branch_menu.empty() ? ctx.plus_button_rect : ctx.project_context_rect);
            for (auto it = ctx.hits.rbegin(); it != ctx.hits.rend(); ++it) {
                if (!it->rect.contains(ev.pos)) continue;
                if (dispatch_hit(ctx, *it, ev)) return true;
            }
            if (dismissed) return true;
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
            if (ctx.state.model_picker_open) return chat::model_picker_handle_key(ctx, ev);
            if (ev.key == KeyCode::Escape) {
                if (ctx.state.plus_menu_open) {
                    ctx.state.plus_menu_open = false;
                    return true;
                }
                if (ctx.state.access_picker_open) {
                    ctx.state.access_picker_open = false;
                    return true;
                }
            }
            // Ctrl+Enter: "send oldest queued message now" from anywhere in
            // the chat view, even when the composer is NOT focused (while it
            // IS focused the same binding lives in composer_handle_key, so
            // popup/IME handling keeps priority there). Binding choice: t3code's
            // macOS Cmd+Shift+Enter is already "steer the draft" in GreenCode,
            // so this uses t3code's primary Ctrl+Enter binding.
            if (!ctx.composer.focused && ev.key == KeyCode::Enter && ev.mods.ctrl &&
                !ev.mods.cmd && !ev.mods.alt && !ev.mods.shift) {
                (void)send_oldest_queued(ctx.state);
                return true;
            }
            if (!ctx.composer.focused) return false;
            return chat::composer_handle_key(ctx, ev);
        }
        case InputEvent::Type::TextInput:
        case InputEvent::Type::ImeMarkedText:
        case InputEvent::Type::ImeUnmark:
            if (ctx.state.model_picker_open) {
                chat::model_picker_handle_text(ctx, ev);
                return true;
            }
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

void ChatView::append_text_to_composer(std::string_view text) {
    // Existing append helper: nonempty drafts gain a new line rather than
    // having their text or selection replaced.
    chat::composer_apply_queued_edit(impl_->ctx, std::string(text));
}

SideChatDeliveryResult side_chat_deliver_composer_request(AppState& st, ChatView& chat) {
    auto request = side_chat_take_composer_request(st);
    if (!request) return SideChatDeliveryResult::None;
    if (!side_chat_composer_request_valid(st, *request)) {
        st.push_toast("Bring back refused",
                      "The side chat or parent changed before composer delivery", true);
        return SideChatDeliveryResult::Refused;
    }
    // Mark before appending so even a repeated/stale delivery path cannot add
    // the same operation's quote twice. Refusals before this point stay retryable.
    if (!side_chat_mark_composer_delivered(st, *request)) {
        st.push_toast("Bring back refused",
                      "This side-chat answer was already delivered or changed", true);
        return SideChatDeliveryResult::Refused;
    }
    chat.append_text_to_composer(request->composer_text);
    chat.focus_composer();
    return SideChatDeliveryResult::Delivered;
}

}  // namespace greencode::ui
