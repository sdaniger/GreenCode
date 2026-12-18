#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/config.hpp"
#include "greencode/core/types.hpp"

namespace greencode {

struct AuthStatus {
    std::string provider;
    bool signed_in = false;
    std::string source;  // "env", "keychain", "auth.json", "claude-cli", "codex-cli", "vibe", "none"
    std::string label;
};

class AuthStore {
public:
    static AuthStatus status(std::string_view provider, const Config& cfg);
    static std::vector<AuthStatus> list_all(const Config& cfg);

    // Resolves API key / bearer token for a provider (never mutating external CLI credentials).
    static std::optional<std::string> resolve_secret(std::string_view provider, const Config& cfg);

    // Saves an API key into Keychain (macOS) or ~/.greencode/auth.json (encrypted/mode 0600 fallback).
    static Result<void> set_secret(std::string_view provider, std::string_view secret);
    static Result<void> clear_secret(std::string_view provider);

    // Read-only import from ~/.claude/.credentials.json, ~/.codex/auth.json, and ~/.vibe/
    struct ImportSummary {
        bool claude_imported = false;
        bool codex_imported = false;
        bool vibe_detected = false;
    };
    static Result<ImportSummary> import_cli_logins();
};

}  // namespace greencode
