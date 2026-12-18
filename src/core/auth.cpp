#include "greencode/core/auth.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

#ifdef __APPLE__
#include <Security/Security.h>
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <sys/stat.h>

#include "greencode/core/json.hpp"

namespace greencode {

namespace {

constexpr const char* kKeychainService = "dev.greencode.auth";

// Map provider name to its environment variable
std::string provider_env_var(std::string_view provider) {
    if (provider == "anthropic") return "ANTHROPIC_API_KEY";
    if (provider == "openai") return "OPENAI_API_KEY";
    if (provider == "mistral") return "MISTRAL_API_KEY";
    if (provider == "google") return "GEMINI_API_KEY";
    if (provider == "gemini") return "GEMINI_API_KEY";
    if (provider == "openrouter") return "OPENROUTER_API_KEY";
    if (provider == "ollama") return "";  // No key needed
    if (provider == "bedrock") return "AWS_ACCESS_KEY_ID";
    // Generic fallback: PROVIDER_API_KEY
    std::string upper(provider);
    for (char& c : upper) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        else if (c == '-') c = '_';
    }
    return upper + "_API_KEY";
}

std::filesystem::path auth_json_path() {
    return home_dir() / "auth.json";
}

// Read auth.json into a Json object
std::optional<Json> read_auth_json() {
    auto path = auth_json_path();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return std::nullopt;

    std::ifstream file(path);
    if (!file) return std::nullopt;
    std::stringstream ss;
    ss << file.rdbuf();
    return Json::parse(ss.str());
}

// Write auth.json with 0600 permissions
bool write_auth_json(const Json& j) {
    auto path = auth_json_path();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    std::ofstream file(path, std::ios::trunc);
    if (!file) return false;
    file << j.dump(2);
    file.close();

    // Set 0600 permissions
    ::chmod(path.c_str(), S_IRUSR | S_IWUSR);
    return true;
}

#ifdef __APPLE__
// Keychain helpers (wrapped gracefully for headless/CI)
std::optional<std::string> keychain_get(std::string_view provider) {
    std::string account(provider);

    CFStringRef service = CFStringCreateWithCString(nullptr, kKeychainService, kCFStringEncodingUTF8);
    CFStringRef account_cf = CFStringCreateWithCString(nullptr, account.c_str(), kCFStringEncodingUTF8);

    const void* keys[] = {kSecClass, kSecAttrService, kSecAttrAccount, kSecReturnData, kSecMatchLimit};
    const void* values[] = {kSecClassGenericPassword, service, account_cf, kCFBooleanTrue, kSecMatchLimitOne};
    CFDictionaryRef query = CFDictionaryCreate(nullptr, keys, values, 5,
                                                &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);

    CFTypeRef result = nullptr;
    OSStatus status = SecItemCopyMatching(query, &result);

    std::optional<std::string> out;
    if (status == errSecSuccess && result) {
        if (CFGetTypeID(result) == CFDataGetTypeID()) {
            CFDataRef data = static_cast<CFDataRef>(result);
            const UInt8* bytes = CFDataGetBytePtr(data);
            CFIndex len = CFDataGetLength(data);
            out = std::string(reinterpret_cast<const char*>(bytes), static_cast<size_t>(len));
        }
        CFRelease(result);
    }
    CFRelease(query);
    CFRelease(service);
    CFRelease(account_cf);
    return out;
}

bool keychain_set(std::string_view provider, std::string_view secret) {
    std::string account(provider);
    std::string secret_str(secret);

    CFStringRef service = CFStringCreateWithCString(nullptr, kKeychainService, kCFStringEncodingUTF8);
    CFStringRef account_cf = CFStringCreateWithCString(nullptr, account.c_str(), kCFStringEncodingUTF8);
    CFDataRef data = CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(secret_str.data()),
                                   static_cast<CFIndex>(secret_str.size()));

    // Try update first
    const void* qkeys[] = {kSecClass, kSecAttrService, kSecAttrAccount};
    const void* qvalues[] = {kSecClassGenericPassword, service, account_cf};
    CFDictionaryRef query = CFDictionaryCreate(nullptr, qkeys, qvalues, 3,
                                                &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);

    const void* ukeys[] = {kSecValueData};
    const void* uvalues[] = {data};
    CFDictionaryRef updates = CFDictionaryCreate(nullptr, ukeys, uvalues, 1,
                                                  &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);

    OSStatus status = SecItemUpdate(query, updates);

    if (status == errSecItemNotFound) {
        // Add new item
        const void* akeys[] = {kSecClass, kSecAttrService, kSecAttrAccount, kSecValueData};
        const void* avalues[] = {kSecClassGenericPassword, service, account_cf, data};
        CFDictionaryRef add_query = CFDictionaryCreate(nullptr, akeys, avalues, 4,
                                                        &kCFTypeDictionaryKeyCallBacks,
                                                        &kCFTypeDictionaryValueCallBacks);
        status = SecItemAdd(add_query, nullptr);
        CFRelease(add_query);
    }

    CFRelease(updates);
    CFRelease(query);
    CFRelease(data);
    CFRelease(service);
    CFRelease(account_cf);
    return status == errSecSuccess;
}

bool keychain_delete(std::string_view provider) {
    std::string account(provider);

    CFStringRef service = CFStringCreateWithCString(nullptr, kKeychainService, kCFStringEncodingUTF8);
    CFStringRef account_cf = CFStringCreateWithCString(nullptr, account.c_str(), kCFStringEncodingUTF8);

    const void* keys[] = {kSecClass, kSecAttrService, kSecAttrAccount};
    const void* values[] = {kSecClassGenericPassword, service, account_cf};
    CFDictionaryRef query = CFDictionaryCreate(nullptr, keys, values, 3,
                                                &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);

    OSStatus status = SecItemDelete(query);
    CFRelease(query);
    CFRelease(service);
    CFRelease(account_cf);
    return status == errSecSuccess || status == errSecItemNotFound;
}
#endif  // __APPLE__

#ifdef __APPLE__
// Claude Code keeps its live login in the Keychain; read it through `security`, which the
// item's ACL trusts, so no access prompt appears.
std::optional<Json> claude_keychain_credentials() {
    // Isolated homes (tests, GREENCODE_HOME) must not pick up the real login.
    if (home_dir().lexically_normal() != (user_home_dir() / ".greencode").lexically_normal())
        return std::nullopt;
    FILE* p = popen("/usr/bin/security find-generic-password -s 'Claude Code-credentials' -w 2>/dev/null", "r");
    if (!p) return std::nullopt;
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), p)) > 0) out.append(buf, n);
    pclose(p);
    return Json::parse(out);
}
#endif

// Read-only: Claude Code's login from the Keychain or ~/.claude/.credentials.json,
// whichever expires later (the file copy is often a stale, revoked token).
std::optional<std::string> try_claude_cli_credentials() {
    std::optional<Json> j;
    {
        std::ifstream file(user_home_dir() / ".claude" / ".credentials.json");
        if (file) {
            std::stringstream ss;
            ss << file.rdbuf();
            j = Json::parse(ss.str());
        }
    }
#ifdef __APPLE__
    if (auto kc = claude_keychain_credentials()) {
        auto expires = [](const Json& c) { return c["claudeAiOauth"].get_int("expiresAt", 0); };
        if (!j || expires(*kc) >= expires(*j)) j = std::move(kc);
    }
#endif
    if (!j) return std::nullopt;

    // Try claudeAiOauth.accessToken
    const Json& oauth = (*j)["claudeAiOauth"];
    if (oauth.is_object()) {
        std::string token = oauth.get_str("accessToken");
        if (!token.empty()) return token;
    }
    // Try oauth_token
    std::string token = j->get_str("oauth_token");
    if (!token.empty()) return token;
    // Try apiKey
    token = j->get_str("apiKey");
    if (!token.empty()) return token;
    return std::nullopt;
}

// Read-only: try to get secret from ~/.codex/auth.json
std::optional<std::string> try_codex_cli_credentials() {
    auto path = user_home_dir() / ".codex" / "auth.json";
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return std::nullopt;

    std::ifstream file(path);
    if (!file) return std::nullopt;
    std::stringstream ss;
    ss << file.rdbuf();
    auto j = Json::parse(ss.str());
    if (!j) return std::nullopt;

    // Try OPENAI_API_KEY
    std::string key = j->get_str("OPENAI_API_KEY");
    if (!key.empty()) return key;
    // Try tokens.access_token
    const Json& tokens = (*j)["tokens"];
    if (tokens.is_object()) {
        key = tokens.get_str("access_token");
        if (!key.empty()) return key;
    }
    return std::nullopt;
}

// Read-only: check ~/.vibe/ for credentials
std::optional<std::string> try_vibe_credentials() {
    auto vibe_dir = user_home_dir() / ".vibe";
    std::error_code ec;
    if (!std::filesystem::exists(vibe_dir, ec)) return std::nullopt;

    // Check config.toml for api_key entries
    auto config_path = vibe_dir / "config.toml";
    if (std::filesystem::exists(config_path, ec)) {
        std::ifstream file(config_path);
        if (file) {
            std::stringstream ss;
            ss << file.rdbuf();
            std::string content = ss.str();
            // Simple grep for api_key = "..."
            size_t pos = content.find("api_key");
            if (pos != std::string::npos) {
                size_t eq = content.find('=', pos);
                if (eq != std::string::npos) {
                    size_t quote1 = content.find('"', eq);
                    if (quote1 != std::string::npos) {
                        size_t quote2 = content.find('"', quote1 + 1);
                        if (quote2 != std::string::npos) {
                            return content.substr(quote1 + 1, quote2 - quote1 - 1);
                        }
                    }
                }
            }
        }
    }
    return std::nullopt;
}

}  // namespace

AuthStatus AuthStore::status(std::string_view provider, const Config& cfg) {
    AuthStatus st;
    st.provider = std::string(provider);

    // 1. Check environment variable
    std::string env_var = provider_env_var(provider);
    if (!env_var.empty()) {
        const char* env_val = std::getenv(env_var.c_str());
        if (env_val && *env_val) {
            st.signed_in = true;
            st.source = "env";
            st.label = env_var;
            return st;
        }
    }

    // 2. Check provider config for inline api_key
    auto it = cfg.providers.find(std::string(provider));
    if (it != cfg.providers.end() && !it->second.api_key.empty()) {
        st.signed_in = true;
        st.source = "config";
        st.label = "config";
        return st;
    }

    // 3. Check macOS Keychain
#ifdef __APPLE__
    if (auto kc = keychain_get(provider)) {
        st.signed_in = true;
        st.source = "keychain";
        st.label = "Keychain";
        return st;
    }
#endif

    // 4. Check ~/.greencode/auth.json
    if (auto auth = read_auth_json()) {
        std::string key = auth->get_str(std::string(provider));
        if (key.empty()) {
            // Try nested: providers.<name>.api_key
            const Json& providers = (*auth)["providers"];
            if (providers.is_object()) {
                const Json& p = providers[std::string(provider)];
                if (p.is_object()) key = p.get_str("api_key");
                else if (p.is_string()) key = p.as_string();
            }
        }
        if (!key.empty()) {
            st.signed_in = true;
            st.source = "auth.json";
            st.label = "auth.json";
            return st;
        }
    }

    // 5. Check external CLI credentials (read-only)
    if (provider == "anthropic") {
        if (auto token = try_claude_cli_credentials()) {
            st.signed_in = true;
            st.source = "claude-cli";
            st.label = "Claude CLI";
            return st;
        }
    }
    if (provider == "openai") {
        if (auto token = try_codex_cli_credentials()) {
            st.signed_in = true;
            st.source = "codex-cli";
            st.label = "Codex CLI";
            return st;
        }
    }
    if (provider == "mistral") {
        if (auto token = try_vibe_credentials()) {
            st.signed_in = true;
            st.source = "vibe";
            st.label = "Vibe";
            return st;
        }
    }

    st.signed_in = false;
    st.source = "none";
    st.label = "Not signed in";
    return st;
}

std::vector<AuthStatus> AuthStore::list_all(const Config& cfg) {
    std::vector<AuthStatus> result;
    for (const auto& [name, p] : cfg.providers) {
        if (!p.enabled) continue;
        result.push_back(status(name, cfg));
    }
    return result;
}

std::optional<std::string> AuthStore::resolve_secret(std::string_view provider, const Config& cfg) {
    // 1. Environment variable
    std::string env_var = provider_env_var(provider);
    if (!env_var.empty()) {
        const char* env_val = std::getenv(env_var.c_str());
        if (env_val && *env_val) return std::string(env_val);
    }

    // 2. Provider config inline api_key
    auto it = cfg.providers.find(std::string(provider));
    if (it != cfg.providers.end() && !it->second.api_key.empty()) {
        return it->second.api_key;
    }

    // 3. macOS Keychain
#ifdef __APPLE__
    if (auto kc = keychain_get(provider)) return kc;
#endif

    // 4. ~/.greencode/auth.json
    if (auto auth = read_auth_json()) {
        std::string key = auth->get_str(std::string(provider));
        if (key.empty()) {
            const Json& providers = (*auth)["providers"];
            if (providers.is_object()) {
                const Json& p = providers[std::string(provider)];
                if (p.is_object()) key = p.get_str("api_key");
                else if (p.is_string()) key = p.as_string();
            }
        }
        if (!key.empty()) return key;
    }

    // 5. External CLI credentials (read-only)
    if (provider == "anthropic") {
        if (auto token = try_claude_cli_credentials()) return token;
    }
    if (provider == "openai") {
        if (auto token = try_codex_cli_credentials()) return token;
    }
    if (provider == "mistral") {
        if (auto token = try_vibe_credentials()) return token;
    }

    return std::nullopt;
}

Result<void> AuthStore::set_secret(std::string_view provider, std::string_view secret) {
#ifdef __APPLE__
    // Try Keychain first
    if (keychain_set(provider, secret)) {
        return Result<void>::success();
    }
    // Fall through to auth.json on failure (headless/CI)
#endif

    // Fallback: auth.json with 0600 perms
    Json auth = read_auth_json().value_or(Json::object());
    if (!auth.is_object()) auth = Json::object();
    auth[std::string(provider)] = std::string(secret);

    if (!write_auth_json(auth)) {
        return Result<void>::failure("failed to write auth.json");
    }
    return Result<void>::success();
}

Result<void> AuthStore::clear_secret(std::string_view provider) {
#ifdef __APPLE__
    keychain_delete(provider);
#endif

    auto auth = read_auth_json();
    if (auth && auth->is_object()) {
        auto& obj = auth->as_object_mut();
        obj.erase(std::string(provider));
        // Also check nested providers
        auto prov_it = obj.find("providers");
        if (prov_it != obj.end() && prov_it->second.is_object()) {
            prov_it->second.as_object_mut().erase(std::string(provider));
        }
        write_auth_json(*auth);
    }
    return Result<void>::success();
}

Result<AuthStore::ImportSummary> AuthStore::import_cli_logins() {
    ImportSummary summary;

    // Check Claude CLI credentials
    if (try_claude_cli_credentials()) {
        summary.claude_imported = true;
    }

    // Check Codex CLI credentials
    if (try_codex_cli_credentials()) {
        summary.codex_imported = true;
    }

    // Check Vibe credentials
    if (try_vibe_credentials()) {
        summary.vibe_detected = true;
    }

    return Result<ImportSummary>::success(std::move(summary));
}

}  // namespace greencode
