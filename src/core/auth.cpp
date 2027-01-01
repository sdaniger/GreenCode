#include "greencode/core/auth.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <vector>

#ifdef __APPLE__
#include <Security/Security.h>
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sqlite3.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "greencode/core/json.hpp"

namespace greencode {

namespace {

constexpr const char* kKeychainService = "dev.greencode.auth";

bool is_loopback_url(std::string_view url) {
    return url.find("://localhost") != std::string_view::npos ||
           url.find("://127.0.0.1") != std::string_view::npos ||
           url.find("://[::1]") != std::string_view::npos;
}

// Resolve ordered environment variable names for a provider.
std::vector<std::string> provider_env_vars(std::string_view provider, const Config& cfg) {
    std::vector<std::string> vars;
    auto push_unique = [&vars](std::string_view v) {
        if (v.empty()) return;
        for (const auto& existing : vars)
            if (existing == v) return;
        vars.emplace_back(v);
    };

    const auto it = cfg.providers.find(std::string(provider));
    if (it != cfg.providers.end() && !it->second.api_key_env.empty()) {
        push_unique(it->second.api_key_env);
    }

    if (const ApiProviderDef* def = find_api_provider(provider)) {
        if (def->env && def->env[0] == '\0' && vars.empty()) {
            // Local runtimes require no API key; never invent a synthetic env var.
            return vars;
        }
        if (def->env) push_unique(def->env);
        if (def->alt_env) push_unique(def->alt_env);
        return vars;
    }

    // Custom provider with explicit empty api_key_env pointing at loopback needs no key.
    if (it != cfg.providers.end() && it->second.api_key_env.empty() &&
        is_loopback_url(it->second.base_url)) {
        return vars;
    }

    if (provider == "bedrock") {
        push_unique("AWS_BEARER_TOKEN_BEDROCK");
        push_unique("AWS_ACCESS_KEY_ID");
        return vars;
    }

    if (vars.empty()) {
        // Generic fallback: PROVIDER_API_KEY
        std::string upper(provider);
        for (char& c : upper) {
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
            else if (c == '-' || c == '.') c = '_';
        }
        push_unique(upper + "_API_KEY");
    }
    return vars;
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

bool is_isolated_home() {
    return home_dir().lexically_normal() != (user_home_dir() / ".greencode").lexically_normal();
}

std::string trim_ws(std::string_view s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return std::string(s.substr(a, b - a));
}

std::string unquote_value(std::string_view s) {
    std::string v = trim_ws(s);
    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\''))) {
        return trim_ws(v.substr(1, v.size() - 2));
    }
    // Strip unquoted trailing '#' comment.
    const size_t hash = v.find('#');
    if (hash != std::string::npos) v = trim_ws(v.substr(0, hash));
    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\''))) {
        v = trim_ws(v.substr(1, v.size() - 2));
    }
    return v;
}

bool has_nonempty_env(std::initializer_list<const char*> vars) {
    for (const char* v : vars) {
        const char* val = std::getenv(v);
        if (val && *val) return true;
    }
    return false;
}

std::filesystem::path xdg_data_home() {
    if (!is_isolated_home()) {
        if (const char* v = std::getenv("XDG_DATA_HOME"); v && *v) {
            return std::filesystem::path(v);
        }
    }
    return user_home_dir() / ".local" / "share";
}

std::filesystem::path xdg_config_home() {
    if (!is_isolated_home()) {
        if (const char* v = std::getenv("XDG_CONFIG_HOME"); v && *v) {
            return std::filesystem::path(v);
        }
    }
    return user_home_dir() / ".config";
}

std::filesystem::path env_or_home_subdir(const char* env_var, std::string_view subdir) {
    if (!is_isolated_home()) {
        if (const char* v = std::getenv(env_var); v && *v) {
            return std::filesystem::path(v);
        }
    }
    return user_home_dir() / subdir;
}

std::optional<Json> read_json_file(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return std::nullopt;
    std::ifstream file(path);
    if (!file) return std::nullopt;
    std::stringstream ss;
    ss << file.rdbuf();
    return Json::parse(ss.str());
}

bool json_has_nonempty_object(const std::filesystem::path& path) {
    auto j = read_json_file(path);
    return j && j->is_object() && !j->as_object().empty();
}

bool json_providers_have_api_key(const std::filesystem::path& path) {
    auto j = read_json_file(path);
    if (!j || !j->is_object()) return false;
    auto check_map = [](const Json& map) -> bool {
        if (!map.is_object()) return false;
        for (const auto& [k, v] : map.as_object()) {
            (void)k;
            if (!v.is_object()) continue;
            if (!v.get_str("apiKey").empty() || !v.get_str("api_key").empty()) return true;
            const Json& opts = v["options"];
            if (opts.is_object() &&
                (!opts.get_str("apiKey").empty() || !opts.get_str("api_key").empty())) {
                return true;
            }
        }
        return false;
    };
    return check_map((*j)["providers"]) || check_map((*j)["provider"]);
}

bool ends_with(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

std::optional<std::string> read_dotenv_secret(const std::filesystem::path& path,
                                              std::string_view exact_key = {}) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return std::nullopt;
    std::ifstream file(path);
    if (!file) return std::nullopt;
    std::string line;
    while (std::getline(file, line)) {
        std::string trimmed = trim_ws(line);
        if (trimmed.empty() || trimmed[0] == '#') continue;
        if (trimmed.rfind("export ", 0) == 0 || trimmed.rfind("export\t", 0) == 0) {
            trimmed = trim_ws(trimmed.substr(7));
        }
        const size_t eq = trimmed.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        const std::string key = trim_ws(trimmed.substr(0, eq));
        const std::string val = unquote_value(trimmed.substr(eq + 1));
        if (val.empty()) continue;
        if (!exact_key.empty()) {
            if (key == exact_key) return val;
        } else if (key == "API_KEY" || ends_with(key, "_API_KEY") || ends_with(key, "_TOKEN") ||
                   ends_with(key, "_SECRET") || ends_with(key, "_KEY")) {
            return val;
        }
    }
    return std::nullopt;
}

bool is_placeholder_empty_value(std::string_view val) {
    return val.empty() || val == "null" || val == "Null" || val == "NULL" || val == "~" ||
           val == "\"\"" || val == "''";
}

bool yaml_or_toml_has_nonempty_key(const std::filesystem::path& path,
                                   std::initializer_list<std::string_view> keys) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return false;
    std::ifstream file(path);
    if (!file) return false;
    std::string line;
    while (std::getline(file, line)) {
        std::string trimmed = trim_ws(line);
        if (trimmed.empty() || trimmed[0] == '#' || trimmed.rfind("//", 0) == 0) continue;
        for (std::string_view key : keys) {
            if (trimmed.rfind(key, 0) != 0) continue;
            size_t pos = key.size();
            while (pos < trimmed.size() && (trimmed[pos] == ' ' || trimmed[pos] == '\t')) ++pos;
            if (pos >= trimmed.size() || (trimmed[pos] != ':' && trimmed[pos] != '=')) continue;
            std::string val = unquote_value(trimmed.substr(pos + 1));
            if (!val.empty() && val.back() == ',') val = trim_ws(val.substr(0, val.size() - 1));
            if (!val.empty() && ((val.front() == '"' && val.back() == '"') ||
                                 (val.front() == '\'' && val.back() == '\''))) {
                val = trim_ws(val.substr(1, val.size() - 2));
            }
            if (!is_placeholder_empty_value(val)) return true;
        }
    }
    return false;
}

bool dir_has_entries(const std::filesystem::path& dir) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return false;
    auto it = std::filesystem::directory_iterator(dir, ec);
    return !ec && it != std::filesystem::directory_iterator{};
}

bool sqlite_table_has_row(const std::filesystem::path& db_path,
                          std::initializer_list<const char*> queries) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(db_path, ec)) return false;
    if (std::filesystem::file_size(db_path, ec) == 0 || ec) return false;

    struct DbGuard {
        sqlite3* db = nullptr;
        ~DbGuard() {
            if (db) sqlite3_close(db);
        }
    } guard;

    if (sqlite3_open_v2(db_path.c_str(), &guard.db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK ||
        !guard.db) {
        return false;
    }
    sqlite3_busy_timeout(guard.db, 100);
    for (const char* sql : queries) {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(guard.db, sql, -1, &stmt, nullptr) != SQLITE_OK || !stmt) {
            continue;
        }
        const bool has_row = (sqlite3_step(stmt) == SQLITE_ROW);
        sqlite3_finalize(stmt);
        if (has_row) return true;
    }
    return false;
}

struct CmdOutput {
    int exit_code = -1;
    std::string out;
};

CmdOutput run_probe_cmd(const std::filesystem::path& exe,
                        const std::vector<std::string>& args,
                        int timeout_ms = 3000) {
    CmdOutput res;
    int fds[2];
    if (::pipe(fds) != 0) return res;
    ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);

    std::vector<std::string> argv_store;
    argv_store.reserve(args.size() + 1);
    argv_store.push_back(exe.string());
    for (const auto& a : args) argv_store.push_back(a);
    std::vector<char*> argv;
    argv.reserve(argv_store.size() + 1);
    for (auto& s : argv_store) argv.push_back(s.data());
    argv.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(fds[0]);
        ::close(fds[1]);
        return res;
    }
    if (pid == 0) {
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        ::dup2(fds[1], STDOUT_FILENO);
        ::close(fds[0]);
        ::close(fds[1]);
        ::execv(exe.c_str(), argv.data());
        ::_exit(127);
    }

    ::close(fds[1]);
    ::fcntl(fds[0], F_SETFL, ::fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    constexpr size_t kMaxOut = 64 * 1024;
    char buf[4096];
    bool timed_out = false;
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            timed_out = true;
            break;
        }
        const int wait_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        pollfd pfd{fds[0], POLLIN, 0};
        const int pr = ::poll(&pfd, 1, std::max(1, wait_ms));
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            timed_out = true;
            break;
        }
        bool eof = false;
        while (true) {
            const ssize_t n = ::read(fds[0], buf, sizeof(buf));
            if (n > 0) {
                if (res.out.size() < kMaxOut) {
                    const size_t keep = std::min(static_cast<size_t>(n), kMaxOut - res.out.size());
                    res.out.append(buf, keep);
                }
            } else if (n == 0) {
                eof = true;
                break;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else if (errno == EINTR) {
                continue;
            } else {
                eof = true;
                break;
            }
        }
        if (eof) break;
    }
    ::close(fds[0]);

    int status = 0;
    if (timed_out) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, &status, 0);
        res.exit_code = -1;
        return res;
    }
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return res;
    }
    if (WIFEXITED(status)) res.exit_code = WEXITSTATUS(status);
    return res;
}

std::string strip_ansi(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\x1b' && i + 1 < s.size() && s[i + 1] == '[') {
            i += 2;
            while (i < s.size() && !(static_cast<unsigned char>(s[i]) >= 0x40 &&
                                     static_cast<unsigned char>(s[i]) <= 0x7e)) {
                ++i;
            }
            continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

AuthStatus make_signed(std::string_view provider, std::string_view source, std::string_view label) {
    AuthStatus st;
    st.provider = std::string(provider);
    st.signed_in = true;
    st.source = std::string(source);
    st.label = std::string(label);
    return st;
}

#ifdef __APPLE__
// Zero-prompt existence check: requests only attributes (never kSecReturnData),
// so macOS Keychain never pops an authorization dialog.
bool keychain_item_exists(std::string_view service, std::string_view account = {}) {
    if (is_isolated_home()) return false;
    std::string service_s(service);
    CFStringRef service_cf = CFStringCreateWithCString(nullptr, service_s.c_str(), kCFStringEncodingUTF8);
    if (!service_cf) return false;
    CFStringRef account_cf = nullptr;
    const void* keys[5] = {kSecClass, kSecAttrService, kSecReturnAttributes, kSecMatchLimit, nullptr};
    const void* values[5] = {kSecClassGenericPassword, service_cf, kCFBooleanTrue, kSecMatchLimitOne, nullptr};
    CFIndex count = 4;
    if (!account.empty()) {
        std::string account_s(account);
        account_cf = CFStringCreateWithCString(nullptr, account_s.c_str(), kCFStringEncodingUTF8);
        if (account_cf) {
            keys[4] = kSecAttrAccount;
            values[4] = account_cf;
            count = 5;
        }
    }
    CFDictionaryRef query = CFDictionaryCreate(nullptr, keys, values, count,
                                                &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
    CFTypeRef result = nullptr;
    OSStatus status = query ? SecItemCopyMatching(query, &result) : errSecParam;
    if (result) CFRelease(result);
    if (query) CFRelease(query);
    if (account_cf) CFRelease(account_cf);
    CFRelease(service_cf);
    return status == errSecSuccess;
}

// Claude Code keeps its live login in the Keychain; read it through `security`, which the
// item's ACL trusts, so no access prompt appears.
std::optional<Json> claude_keychain_credentials() {
    // Isolated homes (tests, GREENCODE_HOME) must not pick up the real login.
    if (is_isolated_home()) return std::nullopt;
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
    // Try tokens.access_token / refresh_token / id_token
    const Json& tokens = (*j)["tokens"];
    if (tokens.is_object()) {
        key = tokens.get_str("access_token");
        if (!key.empty()) return key;
        key = tokens.get_str("refresh_token");
        if (!key.empty()) return key;
        key = tokens.get_str("id_token");
        if (!key.empty()) return key;
    }
    return std::nullopt;
}

// Read-only: check ~/.vibe/ (or $VIBE_HOME) for credentials
std::optional<std::string> try_vibe_credentials() {
    auto vibe_dir = env_or_home_subdir("VIBE_HOME", ".vibe");
    std::error_code ec;
    if (!std::filesystem::exists(vibe_dir, ec)) return std::nullopt;

    // 1. Check .env for MISTRAL_API_KEY first (Mistral Vibe's standard file store).
    if (auto val = read_dotenv_secret(vibe_dir / ".env", "MISTRAL_API_KEY")) {
        return val;
    }

    // 2. Check config.toml for non-empty api_key entries.
    auto config_path = vibe_dir / "config.toml";
    if (std::filesystem::exists(config_path, ec)) {
        std::ifstream file(config_path);
        if (file) {
            std::string line;
            while (std::getline(file, line)) {
                std::string trimmed = trim_ws(line);
                if (trimmed.empty() || trimmed[0] == '#') continue;
                size_t pos = trimmed.find("api_key");
                if (pos == std::string::npos) continue;
                size_t eq = trimmed.find('=', pos + 7);
                if (eq == std::string::npos) continue;
                std::string val = unquote_value(trimmed.substr(eq + 1));
                if (!val.empty()) return val;
            }
        }
    }
    return std::nullopt;
}

}  // namespace

AuthStatus AuthStore::status(std::string_view provider, const Config& cfg) {
    AuthStatus st;
    st.provider = std::string(provider);

    // 1. Check environment variables (configured + built-in primary/alt)
    for (const auto& env_var : provider_env_vars(provider, cfg)) {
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
    std::vector<std::string> seen;
    for (const auto& [name, p] : cfg.providers) {
        if (!p.enabled) continue;
        result.push_back(status(name, cfg));
        seen.push_back(name);
    }
    for (const ApiProviderDef& def : api_provider_defs()) {
        if (std::find(seen.begin(), seen.end(), def.name) != seen.end()) continue;
        AuthStatus st = status(def.name, cfg);
        if (st.signed_in) result.push_back(std::move(st));
    }
    return result;
}

std::optional<std::string> AuthStore::resolve_secret(std::string_view provider, const Config& cfg) {
    // 1. Environment variables (configured + built-in primary/alt)
    for (const auto& env_var : provider_env_vars(provider, cfg)) {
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

AuthStatus AuthStore::harness_status(std::string_view harness, const Config& /*cfg*/) {
    const auto home = user_home_dir();
    const auto xdg_data = xdg_data_home();
    const auto xdg_cfg = xdg_config_home();
    const bool isolated = is_isolated_home();

    if (harness == "claude") {
        if (try_claude_cli_credentials()) return make_signed(harness, "claude-cli", "Claude Code");
        if (auto j = read_json_file(home / ".claude.json")) {
            const Json& oa = (*j)["oauthAccount"];
            if (oa.is_object() && !oa.as_object().empty()) {
                return make_signed(harness, "claude-cli", "Claude Code");
            }
        }
        if (!isolated && has_nonempty_env({"CLAUDE_CODE_OAUTH_TOKEN", "ANTHROPIC_API_KEY"})) {
            return make_signed(harness, "env", "env");
        }
    } else if (harness == "codex") {
        if (try_codex_cli_credentials()) return make_signed(harness, "codex-cli", "Codex CLI");
#ifdef __APPLE__
        if (keychain_item_exists("Codex Auth")) return make_signed(harness, "codex-cli", "Codex CLI");
#endif
        if (!isolated && has_nonempty_env({"OPENAI_API_KEY", "CODEX_API_KEY"})) {
            return make_signed(harness, "env", "env");
        }
    } else if (harness == "antigravity") {
        if (!isolated && has_nonempty_env({"AGY_ADC_AUTH"})) {
            return make_signed(harness, "env", "ADC");
        }
        if (auto j = read_json_file(home / ".gemini" / "antigravity-cli" / "settings.json")) {
            if ((*j)["enableAdc"].is_bool() && (*j)["enableAdc"].as_bool()) {
                return make_signed(harness, "antigravity-cli", "ADC");
            }
            if (j->get_str("modelProvider") == "gemini" && !isolated &&
                has_nonempty_env({"GEMINI_API_KEY", "GOOGLE_API_KEY"})) {
                return make_signed(harness, "antigravity-cli", "Gemini API");
            }
        }
    } else if (harness == "opencode") {
        if (!isolated && has_nonempty_env({"OPENCODE_API_KEY"})) {
            return make_signed(harness, "env", "env");
        }
        if (json_has_nonempty_object(xdg_data / "opencode" / "auth.json")) {
            return make_signed(harness, "opencode-auth", "OpenCode");
        }
        if (sqlite_table_has_row(xdg_data / "opencode" / "opencode.db",
                                 {"SELECT 1 FROM account LIMIT 1",
                                  "SELECT 1 FROM auth LIMIT 1",
                                  "SELECT 1 FROM credential LIMIT 1",
                                  "SELECT 1 FROM credentials LIMIT 1",
                                  "SELECT 1 FROM provider_auth LIMIT 1"})) {
            return make_signed(harness, "opencode-db", "OpenCode");
        }
        for (const char* fname : {"opencode.json", "opencode.jsonc", "config.json"}) {
            const auto p = xdg_cfg / "opencode" / fname;
            if (json_providers_have_api_key(p) ||
                yaml_or_toml_has_nonempty_key(p, {"\"apiKey\"", "\"api_key\""})) {
                return make_signed(harness, "opencode-config", "OpenCode");
            }
        }
    } else if (harness == "pi") {
        std::vector<std::filesystem::path> dirs;
        if (!isolated) {
            if (const char* v = std::getenv("PI_CODING_AGENT_DIR"); v && *v) dirs.emplace_back(v);
        }
        dirs.push_back(home / ".pi" / "agent");
        dirs.push_back(home / ".pi");
        for (const auto& dir : dirs) {
            if (json_has_nonempty_object(dir / "auth.json")) {
                return make_signed(harness, "pi-auth", "Pi");
            }
            if (sqlite_table_has_row(dir / "agent.db",
                                     {"SELECT 1 FROM auth_credentials WHERE disabled_cause IS NULL LIMIT 1",
                                      "SELECT 1 FROM auth_credentials LIMIT 1"})) {
                return make_signed(harness, "pi-db", "Pi");
            }
            if (json_providers_have_api_key(dir / "models.json")) {
                return make_signed(harness, "pi-models", "Pi");
            }
        }
    } else if (harness == "omp") {
        std::vector<std::filesystem::path> dirs;
        if (!isolated) {
            if (const char* v = std::getenv("OMP_HOME"); v && *v) dirs.emplace_back(v);
            if (const char* v = std::getenv("PI_CODING_AGENT_DIR"); v && *v) dirs.emplace_back(v);
        }
        dirs.push_back(home / ".omp" / "agent");
        dirs.push_back(home / ".omp");
        dirs.push_back(xdg_cfg / "omp");
        for (const auto& dir : dirs) {
            if (sqlite_table_has_row(dir / "agent.db",
                                     {"SELECT 1 FROM auth_credentials WHERE disabled_cause IS NULL LIMIT 1",
                                      "SELECT 1 FROM auth LIMIT 1"})) {
                return make_signed(harness, "omp-db", "OMP");
            }
            if (json_has_nonempty_object(dir / "auth.json")) {
                return make_signed(harness, "omp-auth", "OMP");
            }
            if (yaml_or_toml_has_nonempty_key(dir / "models.yml", {"apiKey", "api_key"}) ||
                yaml_or_toml_has_nonempty_key(dir / "config.yml", {"apiKey", "api_key"})) {
                return make_signed(harness, "omp-config", "OMP");
            }
        }
    } else if (harness == "vibe") {
        if (!isolated && has_nonempty_env({"MISTRAL_API_KEY"})) {
            return make_signed(harness, "env", "env");
        }
        if (try_vibe_credentials()) return make_signed(harness, "vibe", "Vibe");
        const auto vibe_dir = env_or_home_subdir("VIBE_HOME", ".vibe");
        if (read_dotenv_secret(vibe_dir / ".env") ||
            json_has_nonempty_object(vibe_dir / "auth.json") ||
            json_has_nonempty_object(vibe_dir / "credentials.json") ||
            json_has_nonempty_object(vibe_dir / "mcp_oauth_tokens.json")) {
            return make_signed(harness, "vibe", "Vibe");
        }
#ifdef __APPLE__
        if (keychain_item_exists("ai.mistral.vibe")) {
            return make_signed(harness, "vibe-keychain", "Vibe");
        }
#endif
    } else if (harness == "hermes") {
        const auto hermes_dir = env_or_home_subdir("HERMES_HOME", ".hermes");
        if (json_has_nonempty_object(hermes_dir / "auth.json")) {
            return make_signed(harness, "hermes-auth", "Hermes");
        }
        if (read_dotenv_secret(hermes_dir / ".env")) {
            return make_signed(harness, "hermes-env", "Hermes");
        }
        if (yaml_or_toml_has_nonempty_key(hermes_dir / "config.yaml", {"api_key", "base_url"}) ||
            yaml_or_toml_has_nonempty_key(hermes_dir / "config.yml", {"api_key", "base_url"})) {
            return make_signed(harness, "hermes-config", "Hermes");
        }
    } else if (harness == "gemini-cli") {
        if (!isolated && has_nonempty_env({"GEMINI_API_KEY", "GOOGLE_API_KEY"})) {
            return make_signed(harness, "env", "env");
        }
        if (!isolated && has_nonempty_env({"GOOGLE_GENAI_USE_VERTEXAI"}) &&
            has_nonempty_env({"GOOGLE_CLOUD_PROJECT", "GOOGLE_APPLICATION_CREDENTIALS"})) {
            return make_signed(harness, "vertex", "Vertex AI");
        }
        if (auto j = read_json_file(home / ".gemini" / "oauth_creds.json")) {
            if (!j->get_str("access_token").empty() || !j->get_str("refresh_token").empty() ||
                !j->get_str("id_token").empty()) {
                return make_signed(harness, "gemini-oauth", "Gemini CLI");
            }
        }
        if (auto j = read_json_file(home / ".gemini" / "google_accounts.json")) {
            if (!j->get_str("active").empty()) {
                return make_signed(harness, "gemini-oauth", "Gemini CLI");
            }
        }
#ifdef __APPLE__
        if (keychain_item_exists("gemini-cli-oauth")) {
            return make_signed(harness, "gemini-keychain", "Gemini CLI");
        }
#endif
        if (auto j = read_json_file(home / ".gemini" / "settings.json")) {
            std::string selected = j->get_str("selectedAuthType");
            if (selected.empty()) selected = (*j)["security"]["auth"].get_str("selectedType");
            if (!selected.empty()) {
                std::error_code ec;
                const auto gdir = home / ".gemini";
                const bool has_file =
                    std::filesystem::is_regular_file(gdir / "oauth_creds.json", ec) ||
                    std::filesystem::is_regular_file(gdir / "google_accounts.json", ec) ||
                    std::filesystem::is_regular_file(gdir / "gemini-credentials.json", ec);
                if (has_file) return make_signed(harness, "gemini-oauth", "Gemini CLI");
            }
        }
    } else if (harness == "cursor") {
        if (!isolated && has_nonempty_env({"CURSOR_API_KEY"})) return make_signed(harness, "env", "env");
        if (json_has_nonempty_object(home / ".cursor" / "auth.json")) {
            return make_signed(harness, "cursor-auth", "Cursor");
        }
#ifdef __APPLE__
        if (keychain_item_exists("cursor-access-token") || keychain_item_exists("cursor-api-key")) {
            return make_signed(harness, "cursor-keychain", "Cursor");
        }
#endif
    } else if (harness == "grok") {
        if (!isolated && has_nonempty_env({"XAI_API_KEY", "GROK_API_KEY"})) {
            return make_signed(harness, "env", "env");
        }
        if (json_has_nonempty_object(home / ".grok" / "auth.json")) {
            return make_signed(harness, "grok-auth", "Grok");
        }
        if (auto j = read_json_file(home / ".grok" / "user-settings.json");
            j && !j->get_str("apiKey").empty()) {
            return make_signed(harness, "grok-config", "Grok");
        }
        if (yaml_or_toml_has_nonempty_key(home / ".grok" / "config.toml", {"api_key"})) {
            return make_signed(harness, "grok-config", "Grok");
        }
    } else if (harness == "droid") {
        if (!isolated && has_nonempty_env({"FACTORY_API_KEY"})) return make_signed(harness, "env", "env");
        if (json_has_nonempty_object(home / ".factory" / "auth.json") ||
            json_has_nonempty_object(home / ".factory" / "credentials.json")) {
            return make_signed(harness, "droid-auth", "Factory Droid");
        }
    } else if (harness == "devin") {
        if (!isolated && has_nonempty_env({"DEVIN_API_KEY"})) return make_signed(harness, "env", "env");
        if (json_has_nonempty_object(home / ".devin" / "auth.json") ||
            json_has_nonempty_object(xdg_cfg / "devin" / "auth.json")) {
            return make_signed(harness, "devin-auth", "Devin");
        }
    } else if (harness == "kiro") {
        const auto kiro_dir = env_or_home_subdir("KIRO_HOME", ".kiro");
        if (json_has_nonempty_object(kiro_dir / "credentials.json") ||
            json_has_nonempty_object(kiro_dir / "auth.json")) {
            return make_signed(harness, "kiro-auth", "Kiro");
        }
    } else if (harness == "copilot") {
        if (!isolated && has_nonempty_env({"COPILOT_GITHUB_TOKEN", "GH_TOKEN", "GITHUB_TOKEN"})) {
            return make_signed(harness, "env", "env");
        }
        if (yaml_or_toml_has_nonempty_key(xdg_cfg / "gh" / "hosts.yml", {"user", "oauth_token"})) {
            return make_signed(harness, "gh-cli", "GitHub CLI");
        }
        if (auto j = read_json_file(home / ".copilot" / "config.json")) {
            if (!j->get_str("last_logged_in_user").empty() ||
                ((*j)["last_logged_in_user"].is_object() && !(*j)["last_logged_in_user"].as_object().empty()) ||
                ((*j)["logged_in_users"].is_array() && !(*j)["logged_in_users"].as_array().empty())) {
                return make_signed(harness, "copilot-auth", "Copilot");
            }
        }
#ifdef __APPLE__
        if (keychain_item_exists("gh:github.com")) return make_signed(harness, "gh-keychain", "GitHub CLI");
#endif
    } else if (harness == "goose") {
        if (!isolated && has_nonempty_env({"GOOSE_PROVIDER"})) return make_signed(harness, "env", "env");
        std::error_code ec;
        const auto secrets = xdg_cfg / "goose" / "secrets.yaml";
        if (std::filesystem::is_regular_file(secrets, ec) &&
            std::filesystem::file_size(secrets, ec) > 0 && !ec) {
            return make_signed(harness, "goose-secrets", "Goose");
        }
        if (yaml_or_toml_has_nonempty_key(xdg_cfg / "goose" / "config.yaml", {"GOOSE_PROVIDER"})) {
            return make_signed(harness, "goose-config", "Goose");
        }
    } else if (harness == "auggie") {
        if (!isolated && has_nonempty_env({"AUGMENT_SESSION_AUTH", "AUGMENT_API_TOKEN"})) {
            return make_signed(harness, "env", "env");
        }
        if (json_has_nonempty_object(home / ".augment" / "session.json")) {
            return make_signed(harness, "auggie-auth", "Auggie");
        }
    } else if (harness == "cline") {
        if (json_has_nonempty_object(home / ".cline" / "data" / "settings" / "providers.json") ||
            json_has_nonempty_object(home / ".cline" / "data" / "globalState.json")) {
            return make_signed(harness, "cline-auth", "Cline");
        }
    } else if (harness == "qwen-code") {
        if (!isolated && has_nonempty_env({"DASHSCOPE_API_KEY", "QWEN_API_KEY"})) {
            return make_signed(harness, "env", "env");
        }
        if (json_has_nonempty_object(home / ".qwen" / "oauth_creds.json") ||
            json_has_nonempty_object(home / ".qwen" / "credentials.json")) {
            return make_signed(harness, "qwen-auth", "Qwen Code");
        }
    } else if (harness == "amp") {
        if (!isolated && has_nonempty_env({"AMP_API_KEY"})) return make_signed(harness, "env", "env");
        if (json_has_nonempty_object(xdg_data / "amp" / "secrets.json") ||
            dir_has_entries(home / ".amp" / "oauth")) {
            return make_signed(harness, "amp-auth", "Amp");
        }
    } else if (harness == "dsh") {
        if (!isolated && has_nonempty_env({"DEEPSEEK_API_KEY"})) return make_signed(harness, "env", "env");
        if (json_has_nonempty_object(home / ".dsh" / "auth.json") ||
            json_has_nonempty_object(xdg_cfg / "dsh" / "auth.json")) {
            return make_signed(harness, "dsh-auth", "DSH");
        }
    } else if (harness == "fx") {
        if (json_has_nonempty_object(home / ".fx" / "auth.json") ||
            json_has_nonempty_object(xdg_cfg / "fx" / "auth.json")) {
            return make_signed(harness, "fx-auth", "fx");
        }
    }

    AuthStatus st;
    st.provider = std::string(harness);
    st.signed_in = false;
    st.source = "none";
    st.label = "Not signed in";
    return st;
}

bool AuthStore::harness_needs_probe(std::string_view harness) {
    if (is_isolated_home()) return false;
    return harness == "antigravity" || harness == "opencode" ||
           harness == "kiro" || harness == "copilot";
}

AuthStatus AuthStore::probe_harness_status(std::string_view harness, const Config& cfg) {
    AuthStatus st = harness_status(harness, cfg);
    if (st.signed_in || is_isolated_home()) return st;

    if (harness == "antigravity") {
        if (auto exe = Config::find_executable("agy")) {
            auto res = run_probe_cmd(*exe, {"login", "--status"}, 3000);
            if (res.exit_code == 0) return make_signed(harness, "agy-cli", "Antigravity");
        }
    } else if (harness == "opencode") {
        if (auto exe = Config::find_executable("opencode")) {
            auto jres = run_probe_cmd(*exe, {"auth", "list", "--format", "json"}, 3000);
            if (jres.exit_code == 0) {
                if (auto j = Json::parse(strip_ansi(jres.out))) {
                    if (j->is_object()) {
                        const Json& provs = (*j)["providers"];
                        if (provs.is_object() && !provs.as_object().empty()) {
                            return make_signed(harness, "opencode-cli", "OpenCode");
                        }
                        if (!provs.is_object() && !j->as_object().empty()) {
                            return make_signed(harness, "opencode-cli", "OpenCode");
                        }
                    } else if (j->is_array() && !j->as_array().empty()) {
                        return make_signed(harness, "opencode-cli", "OpenCode");
                    }
                }
            }
            auto tres = run_probe_cmd(*exe, {"auth", "list"}, 3000);
            if (tres.exit_code == 0) {
                const std::string clean = strip_ansi(tres.out);
                const std::string lo = to_lower_ascii(clean);
                const bool empty = lo.find("0 credentials") != std::string::npos ||
                                   lo.find("no credentials") != std::string::npos;
                if (!empty && (clean.find("\xe2\x97\x8f") != std::string::npos ||
                               lo.find("oauth") != std::string::npos ||
                               lo.find("api-key") != std::string::npos ||
                               lo.find("api") != std::string::npos ||
                               lo.find("token") != std::string::npos)) {
                    return make_signed(harness, "opencode-cli", "OpenCode");
                }
            }
        }
    } else if (harness == "kiro") {
        if (auto exe = Config::find_executable("kiro-cli")) {
            auto res = run_probe_cmd(*exe, {"whoami"}, 3000);
            if (res.exit_code == 0) return make_signed(harness, "kiro-cli", "Kiro");
        }
    } else if (harness == "copilot") {
        if (auto exe = Config::find_executable("gh")) {
            auto res = run_probe_cmd(*exe, {"auth", "status"}, 3000);
            if (res.exit_code == 0) return make_signed(harness, "gh-cli", "GitHub CLI");
        }
    }
    return st;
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
