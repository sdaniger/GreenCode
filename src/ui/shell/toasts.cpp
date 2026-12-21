// Toast stack: bottom-right floating notes with the thread's state mark,
// close buttons, and 4s auto-expiry (pruned by
// AppState::poll_agent_events; expired toasts are also skipped here).

#include "internal.hpp"

#include <algorithm>

namespace greencode::ui {

void ShellView::Impl::render_toasts(IRenderer& r) {
    AppState& st = state;
    shell::ShellHits& H = hits;
    if (st.toasts.empty()) return;
    const Theme& tk = r.theme();
    const Size vp = layout.viewport;
    const Point mp = mouse;
    const uint64_t now = unix_time_ms();

    float y = vp.h - shell::kToastMargin;
    size_t shown = 0;
    for (auto it = st.toasts.rbegin();
         it != st.toasts.rend() && shown < shell::kToastMaxVisible; ++it) {
        const ToastItem& toast = *it;
        if (toast.expires_at_ms != 0 && now >= toast.expires_at_ms) continue;
        ++shown;

        const float card_w = std::min(shell::kToastWidth, vp.w - 2.f * shell::kToastMargin);
        const float card_h = toast.detail.empty() ? 38.f : 58.f;
        y -= card_h;
        const Rect card{vp.w - shell::kToastMargin - card_w, y, card_w, card_h};
        y -= shell::kToastGap;

        // Slide in from the right edge + fade on first appearance (keyed per
        // toast id, so stacked toasts animate independently).
        const uint64_t appear_key =
            0x7057000000000000ull ^ (toast.id * 0x9e3779b97f4a7c15ull);
        const float appear = r.animate_value_from(appear_key, 1.f, 0.f, 26.f);
        const FadeSlide layer(r, appear, 16.f, 0.f);

        r.push_quad(card, tk.popover_bg, metrics::RADIUS_LG, 1.f, tk.popover_border, 10.f);
        float text_x = card.x + 14.f;
        const std::optional<ThreadState> mark =
            toast.is_error ? std::optional(ThreadState::Failed) : toast.state;
        if (mark) {
            draw_thread_state(r, *mark, {text_x, card.y + 11.f, 14.f, 14.f});
            text_x += 22.f;
        }

        // L15: optional action button (snooze-toast Undo), rendered as a text
        // pill immediately left of the close button. Toasts without a
        // registered action keep the exact previous geometry.
        const std::optional<ToastAction> action = toast_get_action(st, toast.id);
        Rect action_rc{};
        float action_reserve = 0.f;
        if (action) {
            const float label_w =
                r.measure_text(action->label, metrics::TEXT_UI_SM, FontStyle::UiMedium).w;
            const float pill_w = label_w + 16.f;
            action_rc = {card.right() - 30.f - 6.f - pill_w, card.y + 8.f, pill_w, 20.f};
            action_reserve = pill_w + 6.f;
        }
        const float title_w = std::max(0.f, card.right() - 40.f - action_reserve - text_x);

        r.push_clipped_text(
            shell::ellipsize(r, toast.title, title_w, metrics::TEXT_UI,
                             FontStyle::UiMedium),
            {text_x, card.y + 8.f, title_w, 20.f}, metrics::TEXT_UI,
            tk.foreground, FontStyle::UiMedium, true);
        if (!toast.detail.empty()) {
            r.push_clipped_text(
                shell::ellipsize(r, toast.detail, card.right() - 16.f - text_x, metrics::TEXT_UI_SM,
                                 FontStyle::Ui),
                {text_x, card.y + 28.f, card.right() - 16.f - text_x, card.h - 34.f},
                metrics::TEXT_UI_SM, tk.text_secondary, FontStyle::Ui, false);
        }

        if (action) {
            const bool over = action_rc.contains(mp);
            if (over) r.push_quad(action_rc, tk.list_hover, metrics::RADIUS_SM);
            r.push_clipped_text(action->label,
                                {action_rc.x + 8.f, action_rc.y, action_rc.w - 16.f, action_rc.h},
                                metrics::TEXT_UI_SM, over ? tk.foreground : tk.text_secondary,
                                FontStyle::UiMedium, true);
        }

        const Rect close_rc{card.right() - 30.f, card.y + 8.f, 20.f, 20.f};
        const bool hovered = close_rc.contains(mp);
        if (hovered) r.push_quad(close_rc, tk.list_hover, metrics::RADIUS_SM);
        r.draw_icon(IconId::Close, close_rc.inset(4.f),
                    hovered ? tk.foreground : tk.text_tertiary);
        H.toasts.push_back({card, close_rc, toast.id, action_rc});
    }
}

bool ShellView::Impl::event_toasts(const InputEvent& ev) {
    if (ev.type != InputEvent::Type::MouseDown || ev.button != 0) return false;
    for (const auto& t : hits.toasts) {
        if (t.close.contains(ev.pos)) {
            auto& toasts = state.toasts;
            toasts.erase(std::remove_if(toasts.begin(), toasts.end(),
                                        [&](const ToastItem& x) { return x.id == t.id; }),
                         toasts.end());
            toast_clear_action(state, t.id);  // L15: drop any registered action too
            return true;
        }
        if (!t.action.empty() && t.action.contains(ev.pos)) {
            // L15: toast action button (snooze Undo). Dismiss the toast, then
            // run the action; the action's own toast (e.g. "Thread awake"
            // from unsnooze_thread) confirms the result.
            const std::optional<ToastAction> action = toast_get_action(state, t.id);
            auto& toasts = state.toasts;
            toasts.erase(std::remove_if(toasts.begin(), toasts.end(),
                                        [&](const ToastItem& x) { return x.id == t.id; }),
                         toasts.end());
            toast_clear_action(state, t.id);
            if (action) {
                switch (action->kind) {
                    case ToastActionKind::UnsnoozeThread:
                        (void)unsnooze_thread(state, action->target_id);
                        break;
                    case ToastActionKind::OpenThread:
                        state.open_thread(action->target_id);
                        break;
                }
            }
            return true;
        }
        if (t.card.contains(ev.pos)) return true;  // swallow clicks on the card body
    }
    return false;
}

}  // namespace greencode::ui
