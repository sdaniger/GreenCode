#pragma once

// Pure parsing / validation helpers for the Settings page inline editors.
// Header-only and UI-free so tests can include it directly.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace greencode::ui::settings {

// Field ranges shared by the UI and the tests.
inline constexpr uint64_t kMaxTokensMin = 1024;
inline constexpr uint64_t kMaxTokensMax = 200000;
inline constexpr uint64_t kCompactAtMin = 10000;
inline constexpr uint64_t kCompactAtMax = 2000000;
inline constexpr uint64_t kMaxToolCallsMax = 1000000;  // 0 = unlimited

// Parses a non-negative integer from digits-only text.
// Returns nullopt for empty text, any non-digit character, or overflow.
inline std::optional<uint64_t> parse_digits(std::string_view text) {
    if (text.empty()) return std::nullopt;
    uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return std::nullopt;
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (value > (UINT64_MAX - digit) / 10) return std::nullopt;
        value = value * 10 + digit;
    }
    return value;
}

inline uint64_t clamp_u64(uint64_t v, uint64_t lo, uint64_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

// Max output tokens: digits, clamped into [1024, 200000].
inline std::optional<uint32_t> parse_max_tokens(std::string_view text) {
    const auto v = parse_digits(text);
    if (!v) return std::nullopt;
    return static_cast<uint32_t>(clamp_u64(*v, kMaxTokensMin, kMaxTokensMax));
}

// Compact threshold: digits, clamped into [10000, 2000000].
inline std::optional<uint64_t> parse_compact_at(std::string_view text) {
    const auto v = parse_digits(text);
    if (!v) return std::nullopt;
    return clamp_u64(*v, kCompactAtMin, kCompactAtMax);
}

// Max tool calls per turn: digits, clamped into [0, 1000000]; 0 = unlimited.
inline std::optional<uint32_t> parse_max_tool_calls(std::string_view text) {
    const auto v = parse_digits(text);
    if (!v) return std::nullopt;
    return static_cast<uint32_t>(clamp_u64(*v, 0, kMaxToolCallsMax));
}

// Update repository spec: "owner/repo", or empty (disables self-update).
inline bool valid_repo_spec(std::string_view text) {
    if (text.empty()) return true;
    const size_t slash = text.find('/');
    if (slash == std::string_view::npos) return false;
    if (text.find('/', slash + 1) != std::string_view::npos) return false;
    if (slash == 0 || slash + 1 >= text.size()) return false;
    for (char c : text) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') return false;
    }
    return true;
}

// Custom provider / harness identifier: starts with alnum, [a-z0-9._-], non-reserved.
inline bool valid_provider_id(std::string_view id) {
    if (id.empty() || id.size() > 48) return false;
    if (id == "native" || id == "__favorites__") return false;
    const auto is_alnum_lo = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    if (!is_alnum_lo(id.front())) return false;
    for (char c : id) {
        if (!is_alnum_lo(c) && c != '-' && c != '_' && c != '.') return false;
    }
    return true;
}

// Base URL override: empty (use built-in default) or http(s)://... with no whitespace.
inline bool valid_base_url(std::string_view url) {
    if (url.empty()) return true;
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) return false;
    const size_t host_start = url.find("://") + 3;
    if (host_start >= url.size()) return false;
    for (char c : url) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') return false;
    }
    return true;
}

// Keeps only the characters allowed while typing into a given editor.
// Numeric editors take digits only; repo specs take owner/repo characters.
inline std::string filter_input(std::string_view editor_key, std::string_view text) {
    std::string out;
    out.reserve(text.size());
    const bool numeric = (editor_key == "max_tokens" || editor_key == "compact_at" ||
                          editor_key == "max_tool_calls");
    const bool slug_id = (editor_key == "cp:id" || editor_key == "ch:id");
    const bool free_text = (editor_key == "prov_search" || editor_key == "ch:cmd");
    for (char c : text) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (numeric) {
            if (c >= '0' && c <= '9') out.push_back(c);
        } else if (editor_key == "update_repo") {
            if ((uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9') ||
                c == '/' || c == '-' || c == '_' || c == '.') {
                out.push_back(c);
            }
        } else if (slug_id) {
            if (uc >= 'A' && uc <= 'Z') {
                out.push_back(static_cast<char>(uc - 'A' + 'a'));
            } else if ((uc >= 'a' && uc <= 'z') || (uc >= '0' && uc <= '9') ||
                       c == '-' || c == '_' || c == '.') {
                out.push_back(c);
            }
        } else if (free_text) {
            if (uc >= 0x20 && c != '\x7f') out.push_back(c);
        } else {
            // API keys, URLs, model lists: any non-whitespace character.
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') out.push_back(c);
        }
    }
    return out;
}

// "high" -> "High" (first ASCII letter uppercased); empty stays empty.
inline std::string effort_display_name(std::string_view effort) {
    if (effort == "xhigh") return "XHigh";
    std::string out(effort);
    if (!out.empty() && out[0] >= 'a' && out[0] <= 'z') {
        out[0] = static_cast<char>(out[0] - 'a' + 'A');
    }
    return out;
}

// Label for the "Default" reasoning-effort segment. Makes the inheritance
// explicit by showing the level "Default" falls back to, e.g. "Default (High)",
// so the control never contradicts the effective value shown in the window
// footer. Plain "Default" when there is no effective value to show.
inline std::string default_effort_label(const std::optional<std::string>& inherited_effort) {
    if (!inherited_effort.has_value() || inherited_effort->empty()) return "Default";
    return "Default (" + effort_display_name(*inherited_effort) + ")";
}

}  // namespace greencode::ui::settings
