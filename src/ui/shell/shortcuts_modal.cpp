// Keyboard shortcuts cheat sheet (⌘/): centered Synara-style modal with a
// search filter, sectioned rows, and kbd chips. Esc clears the query first,
// then closes; backdrop clicks and the × button close it.

#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace greencode::ui {
namespace {

struct ShortcutRow {
    std::string label;
    std::string description;
    std::vector<std::string> keys;
};

using ShortcutSection = std::pair<std::string, std::vector<ShortcutRow>>;

const std::vector<ShortcutSection>& shortcut_sections() {
    static const std::vector<ShortcutSection> kSections = {
        {"Navigation & Shell",
         {{"Command Palette", "Search threads, projects, routes, and actions", {"⌘", "K"}},
          {"Toggle Sidebar", "Show or hide the project and thread sidebar", {"⌘", "B"}},
          {"Navigate Back", "Return to the previous view", {"⌘", "["}},
          {"Navigate Forward", "Move forward in navigation history", {"⌘", "]"}},
          {"Close Active Tab", "Close the currently active thread tab", {"⌘", "W"}},
          {"Switch Thread Tab", "Jump to open thread tab 1-8, or last tab on 9", {"⌘", "1-9"}},
          {"Open Settings", "Configure providers, appearance, and preferences", {"⌘", ","}}}},
        {"Threads & Composer",
         {{"New Thread", "Start a new conversation thread", {"⌘", "N"}},
          {"Send Message", "Submit the composer prompt (while running: follows Follow-up, Steer by default)", {"Enter"}},
          {"Steer Running Turn", "Inject the draft into the running turn instead of queueing", {"Cmd", "Shift", "Enter"}},
          {"Queue Follow-up", "Queue the draft as the next turn instead of steering", {"Cmd", "⌥", "Enter"}},
          {"Send Oldest Queued", "Send the first queued message now without disturbing the draft", {"Ctrl", "Enter"}},
          {"Edit Last Queued", "Recall the last queued follow-up into the draft (empty draft, non-empty queue)", {"⌥", "↑"}},
          {"Recall Sent Prompt", "In an empty composer: navigate older/newer prompts in this thread; editing returns to a normal draft", {"↑", "↓"}},
#ifdef __APPLE__
          {"Stash / Restore Prompt", "Stash a nonempty draft and its attachments; press again when empty to restore the latest stash", {"⌘", "S"}},
#else
          {"Stash / Restore Prompt", "Stash a nonempty draft and its attachments; press again when empty to restore the latest stash", {"Ctrl", "S"}},
#endif
          {"Fan-out Select Model", "In the model picker: add/remove a model from the multi-model fan-out selection (plain click still switches model)", {"Shift", "Click"}},
          {"Launch Fan-out", "In the model picker: launch the fan-out run for the selected models (2+)", {"⌘", "Enter"}},
          {"New Line", "Insert a line break in the composer", {"Shift", "Enter"}},
          {"Copy Selection", "Copy the selected transcript text (drag to select; Esc clears; a Copy/Quote menu also appears)", {"⌘", "C"}},
          {"Quote Selection", "Quote the selected text into the composer as a blockquote with a blank line for a comment (also ⌘L; typing while text is selected quotes it too)", {"⇧", "⌘", "C"}},
          {"Find in Thread", "Search the messages of this thread (Enter / Shift+Enter or ⌘G / ⇧⌘G step through matches)", {"⌘", "F"}},
          {"Cancel / Dismiss", "Close active dialogs, menus, or overlays", {"Esc"}}}},
        {"Panels & Tools",
         {{"Toggle Inspector", "Show or hide the inspector dock", {"⌘", "J"}},
          {"Keyboard Shortcuts", "Open or close this shortcuts reference", {"⌘", "/"}}}},
    };
    return kSections;
}

// Truncate with a trailing "..." so the text fits max_width pixels, cutting at
// a WORD boundary so a description never ends mid-word (e.g. "...the follow_up
// s..."). shell::ellipsize cuts at an arbitrary codepoint; this backs off to
// the last space first. Only when a single word alone exceeds the width do we
// fall back to a hard cut (unavoidable, and not hit by any current row).
std::string ellipsize_at_word(IRenderer& r, std::string_view text, float max_width, float size_px,
                              FontStyle style) {
    if (text.empty() || max_width <= 0.f) return {};
    if (r.measure_text(text, size_px, style).w <= max_width) return std::string(text);
    static const std::string kEllipsis = "...";
    const float ell_w = r.measure_text(kEllipsis, size_px, style).w;
    if (max_width <= ell_w + 2.f) return {};
    // Longest prefix that still fits once the ellipsis is appended.
    std::string cut(text);
    while (!cut.empty()) {
        shell::utf8_pop_back(cut);
        if (r.measure_text(cut, size_px, style).w + ell_w <= max_width) break;
    }
    // Back off to the last word boundary so the cut never splits a word.
    const size_t sp = cut.find_last_of(" \t");
    if (sp != std::string::npos && sp > 0) {
        cut.erase(sp);
        while (!cut.empty() && (cut.back() == ' ' || cut.back() == '\t')) cut.pop_back();
    }
    cut += kEllipsis;
    return cut;
}

}  // namespace

void ShellView::Impl::render_shortcuts_modal(IRenderer& r) {
    AppState& st = state;
    const Theme& tk = r.theme();
    shell::ShellHits& H = hits;
    const Size vp = layout.viewport;
    const Point mp = mouse;

    if (!shortcuts_was_open) {
        shortcuts_was_open = true;
        shortcuts_query.clear();
        shortcuts_scroll = 0.f;
    }

    const float appear = appear_progress(r, shortcuts_appear, 0x0A11CE18ull, 24.f);
    // Dim backdrop (fades in place; the card itself settles down from 8px).
    r.push_alpha(appear);
    r.push_quad({0.f, 0.f, vp.w, vp.h}, Color::hex(0x000000, 0.45f));
    r.pop_alpha();
    const FadeSlide layer(r, appear, 0.f, 8.f);

    const std::string q = shell::to_lower(shortcuts_query);
    auto row_matches = [&](const ShortcutRow& row) {
        if (q.empty()) return true;
        if (shell::to_lower(row.label).find(q) != std::string::npos) return true;
        if (shell::to_lower(row.description).find(q) != std::string::npos) return true;
        for (const auto& k : row.keys) {
            if (shell::to_lower(k).find(q) != std::string::npos) return true;
        }
        return false;
    };

    // Pre-pass: filtered sections + content height for scroll clamping.
    struct VisibleSection {
        const ShortcutSection* section;
        std::vector<const ShortcutRow*> rows;
    };
    std::vector<VisibleSection> visible;
    float content_h = 0.f;
    for (const auto& section : shortcut_sections()) {
        VisibleSection vs{&section, {}};
        for (const auto& row : section.second) {
            if (row_matches(row)) vs.rows.push_back(&row);
        }
        if (vs.rows.empty()) continue;
        if (!visible.empty()) content_h += 17.f;  // separator
        content_h += 22.f;                         // section title
        content_h += static_cast<float>(vs.rows.size()) * (shell::kShortcutsRowHeight + 2.f);
        visible.push_back(std::move(vs));
    }

    const float card_w = std::min(shell::kShortcutsWidth, vp.w - 40.f);
    const float card_x = (vp.w - card_w) * 0.5f;
    const float header_h = 104.f;
    const float list_h =
        std::max(0.f, std::min(content_h, shell::kShortcutsMaxHeight - header_h - 12.f));
    shortcuts_list_height = list_h;
    H.shortcuts_content_height = content_h;
    const float card_h = header_h + list_h + 12.f;
    const float card_y = std::max(48.f, (vp.h - card_h) * 0.5f);
    const Rect card{card_x, card_y, card_w, card_h};
    H.shortcuts_card = card;

    r.push_popover(card, metrics::RADIUS_XL, 16.f);

    // Title + subtitle.
    r.push_clipped_text("Keyboard Shortcuts", {card.x + 20.f, card.y + 14.f, card.w - 64.f, 22.f},
                        metrics::TEXT_UI_LG, tk.foreground, FontStyle::UiSemiBold, true);
    r.push_clipped_text("Active keybindings in your current workspace.",
                        {card.x + 20.f, card.y + 36.f, card.w - 64.f, 16.f},
                        metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::Ui, true);

    // Close button.
    const Rect close_rc{card.right() - 42.f, card.y + 14.f, 24.f, 24.f};
    const bool close_hovered = close_rc.contains(mp);
    if (close_hovered) r.push_quad(close_rc, tk.list_hover, metrics::RADIUS_SM);
    r.draw_icon(IconId::Close, close_rc.inset(5.f),
                close_hovered ? tk.foreground : tk.text_tertiary);
    H.shortcuts_close = close_rc;

    // Search input.
    const Rect input{card.x + 20.f, card.y + 60.f, card.w - 40.f, 32.f};
    r.push_quad(input, tk.editor_bg, metrics::RADIUS_SM, 1.f, tk.border);
    r.draw_icon(IconId::Search, {input.x + 9.f, input.y + 9.f, 14.f, 14.f}, tk.text_tertiary);
    const bool query_empty = shortcuts_query.empty();
    r.push_clipped_text(query_empty ? "Search shortcuts..." : shortcuts_query,
                        {input.x + 30.f, input.y, input.w - 38.f, input.h},
                        metrics::TEXT_UI_SM, query_empty ? tk.text_tertiary : tk.foreground,
                        FontStyle::Ui, true);
    {
        const float caret_a = caret_blink(r, r.animation_time());
        const float tw = r.measure_text(shortcuts_query, metrics::TEXT_UI_SM, FontStyle::Ui).w;
        const float caret_x = std::min(input.x + 30.f + tw, input.right() - 8.f);
        r.push_quad({caret_x, input.y + 7.f, 1.5f, input.h - 14.f}, tk.accent.mul_alpha(caret_a));
    }
    H.shortcuts_input = input;
    if (st.window) st.window->set_ime_rect(input);

    // Sections list.
    const Rect list_rect{card.x, card.y + header_h, card.w, list_h};
    shortcuts_scroll =
        std::clamp(shortcuts_scroll, 0.f, std::max(0.f, content_h - list_h));
    r.push_clip(list_rect);
    float ry = list_rect.y + 6.f - shortcuts_scroll;
    bool first = true;
    for (const auto& vs : visible) {
        if (!first) {
            ry += 8.f;
            r.push_quad({card.x + 20.f, ry, card.w - 40.f, 1.f}, tk.border);
            ry += 9.f;
        }
        first = false;
        r.push_clipped_text(vs.section->first, {card.x + 22.f, ry, card.w - 44.f, 18.f},
                            metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::UiSemiBold, true);
        ry += 22.f;
        for (const ShortcutRow* row : vs.rows) {
            const Rect row_rc{card.x + 12.f, ry, card.w - 24.f, shell::kShortcutsRowHeight};
            const bool hovered = row_rc.contains(mp);
            if (hovered) r.push_quad(row_rc, tk.list_hover, metrics::RADIUS_SM);

            // Label + description on the left. Both ellipsize at a word
            // boundary so a long description never ends mid-word.
            const float text_w = row_rc.w - 220.f;
            r.push_clipped_text(ellipsize_at_word(r, row->label, text_w, metrics::TEXT_UI,
                                                  FontStyle::UiMedium),
                                {row_rc.x + 10.f, row_rc.y + 4.f, text_w, 18.f},
                                metrics::TEXT_UI, tk.foreground, FontStyle::UiMedium, true);
            r.push_clipped_text(ellipsize_at_word(r, row->description, text_w,
                                                  metrics::TEXT_UI_XS, FontStyle::Ui),
                                {row_rc.x + 10.f, row_rc.y + 22.f, text_w, 16.f},
                                metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui, true);

            // kbd chips, right-aligned.
            float chip_x = row_rc.right() - 10.f;
            for (auto kit = row->keys.rbegin(); kit != row->keys.rend(); ++kit) {
                const float kw =
                    std::max(22.f, r.measure_text(*kit, 11.f, FontStyle::Mono).w + 12.f);
                chip_x -= kw;
                const Rect chip{chip_x, row_rc.y + (row_rc.h - 22.f) * 0.5f, kw, 22.f};
                r.push_quad(chip, tk.btn_secondary_bg, 5.f, 1.f, tk.border);
                r.push_clipped_text(*kit, chip, 11.f, tk.text_secondary, FontStyle::Mono, true);
                chip_x -= 4.f;
            }
            ry += row_rc.h + 2.f;
        }
    }
    if (visible.empty()) {
        r.push_clipped_text("No shortcuts match your search.",
                            {card.x + 20.f, list_rect.y + 24.f, card.w - 40.f, 24.f},
                            metrics::TEXT_UI, tk.text_tertiary, FontStyle::Ui, true);
    }
    r.pop_clip();
}

bool ShellView::Impl::event_shortcuts(const InputEvent& ev) {
    AppState& st = state;

    switch (ev.type) {
        case InputEvent::Type::KeyDown:
            if (ev.key == KeyCode::Escape) {
                if (!shortcuts_query.empty()) {
                    shortcuts_query.clear();
                    shortcuts_scroll = 0.f;
                } else {
                    st.shortcuts_modal_open = false;
                    shortcuts_was_open = false;
                }
                return true;
            }
            if (shell::is_cmd_key(ev, '/')) {
                st.shortcuts_modal_open = false;
                shortcuts_was_open = false;
                return true;
            }
            if (ev.key == KeyCode::Backspace) {
                shell::utf8_pop_back(shortcuts_query);
                shortcuts_scroll = 0.f;
                return true;
            }
            return true;  // modal: swallow everything else (TextInput carries text)
        case InputEvent::Type::TextInput:
            shortcuts_query += ev.text;
            shortcuts_scroll = 0.f;
            return true;
        case InputEvent::Type::MouseDown:
            if (ev.button != 0) return true;
            if (hits.shortcuts_close.contains(ev.pos)) {
                st.shortcuts_modal_open = false;
                shortcuts_was_open = false;
                return true;
            }
            return false;  // backdrop clicks are handled by ShellView::handle_event
        case InputEvent::Type::Scroll: {
            const float max_scroll =
                std::max(0.f, hits.shortcuts_content_height - shortcuts_list_height);
            shortcuts_scroll = std::clamp(shortcuts_scroll - ev.delta.y, 0.f, max_scroll);
            return true;
        }
        default:
            return true;  // modal swallows everything else
    }
}

}  // namespace greencode::ui
