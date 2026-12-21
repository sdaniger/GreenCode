#pragma once

#include <cstdint>
#include <string_view>

#include "greencode/core/config.hpp"

namespace greencode::ui {

class AppState;

enum class UiLang : uint8_t {
    En,
    Ja,
};

inline UiLang ui_lang(const Config& cfg) noexcept {
    return cfg.ui_language == "ja" ? UiLang::Ja : UiLang::En;
}

inline bool is_ja(const Config& cfg) noexcept {
    return cfg.ui_language == "ja";
}

inline const char* tr(bool ja, const char* en, const char* ja_s) noexcept {
    return ja ? ja_s : en;
}

inline const char* tr(const Config& cfg, const char* en, const char* ja_s) noexcept {
    return is_ja(cfg) ? ja_s : en;
}

// Overloads taking AppState are declared after AppState in app.hpp, or defined
// via inline template helper to avoid circular includes.
template <typename StateT>
inline bool state_is_ja(const StateT& st) noexcept {
    return is_ja(st.cfg);
}

template <typename StateT>
inline const char* tr_state(const StateT& st, const char* en, const char* ja_s) noexcept {
    return tr(st.cfg, en, ja_s);
}

}  // namespace greencode::ui
