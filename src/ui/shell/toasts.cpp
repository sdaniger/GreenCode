// Toast stack: bottom-right floating cards with semantic accent stripes,
// subtle shadow, close buttons, and 4s auto-expiry (pruned by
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
        const float card_h = toast.detail.empty() ? 54.f : 74.f;
        y -= card_h;
        const Rect card{vp.w - shell::kToastMargin - card_w, y, card_w, card_h};
        y -= shell::kToastGap;

        const Color accent = toast.is_error ? tk.destructive : tk.success;
        const Color border =
            toast.is_error ? tk.destructive.with_alpha(0.35f) : tk.popover_border;
        r.push_quad(card, tk.popover_bg, metrics::RADIUS_XL, 1.f, border, 18.f);
        // Semantic accent stripe on the left edge.
        r.push_quad({card.x + 1.f, card.y + 10.f, 3.f, card.h - 20.f}, accent, 1.5f);

        r.push_clipped_text(
            shell::ellipsize(r, toast.title, card.w - 56.f, metrics::TEXT_UI,
                             FontStyle::UiMedium),
            {card.x + 16.f, card.y + 8.f, card.w - 56.f, 20.f}, metrics::TEXT_UI,
            tk.foreground, FontStyle::UiMedium, true);
        if (!toast.detail.empty()) {
            r.push_clipped_text(
                shell::ellipsize(r, toast.detail, card.w - 32.f, metrics::TEXT_UI_SM,
                                 FontStyle::Ui),
                {card.x + 16.f, card.y + 28.f, card.w - 32.f, card.h - 34.f},
                metrics::TEXT_UI_SM, tk.text_secondary, FontStyle::Ui, false);
        }

        const Rect close_rc{card.right() - 30.f, card.y + 8.f, 20.f, 20.f};
        const bool hovered = close_rc.contains(mp);
        if (hovered) r.push_quad(close_rc, tk.list_hover, metrics::RADIUS_SM);
        r.draw_icon(IconId::Close, close_rc.inset(4.f),
                    hovered ? tk.foreground : tk.text_tertiary);
        H.toasts.push_back({card, close_rc, toast.id});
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
            return true;
        }
        if (t.card.contains(ev.pos)) return true;  // swallow clicks on the card body
    }
    return false;
}

}  // namespace greencode::ui
