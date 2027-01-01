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

    // Fast, synchronous, zero-subprocess auth status for a coding-agent harness.
    static AuthStatus harness_status(std::string_view harness, const Config& cfg);
    // True when a harness has a non-interactive CLI status command worth probing
    // asynchronously (false when home_dir() is isolated, e.g. in tests).
    static bool harness_needs_probe(std::string_view harness);
    // Checks harness_status() first, then runs the harness CLI status command
    // with a short timeout if not yet signed in and not in an isolated home.
    static AuthStatus probe_harness_status(std::string_view harness, const Config& cfg);

    // Read-only import from ~/.claude/.credentials.json, ~/.codex/auth.json, and ~/.vibe/
    struct ImportSummary {
        bool claude_imported = false;
        bool codex_imported = false;
        bool vibe_detected = false;
    };
    static Result<ImportSummary> import_cli_logins();
};

}  // namespace greencode
