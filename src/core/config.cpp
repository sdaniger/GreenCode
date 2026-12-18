#include "greencode/core/config.hpp"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

#ifdef __APPLE__
#include <malloc/malloc.h>
#include <pwd.h>
#include <unistd.h>
#else
#ifdef __GLIBC__
#include <malloc.h>
#endif
#endif

#include <chrono>

#include "greencode/core/toml.hpp"

namespace greencode {

// ---------------------------------------------------------------------------
// Path helpers
// ---------------------------------------------------------------------------

namespace {
std::optional<std::filesystem::path> g_test_home_override;
}

std::filesystem::path user_home_dir() {
    if (g_test_home_override) return *g_test_home_override;
    const char* home = std::getenv("HOME");
    if (home && *home) return std::filesystem::path(home);
#ifdef __APPLE__
    // Fallback on macOS: use NSHomeDirectory via getpwuid
    struct passwd* pw = getpwuid(getuid());
    if (pw && pw->pw_dir) return std::filesystem::path(pw->pw_dir);
#endif
    return std::filesystem::path("/tmp");
}

std::filesystem::path home_dir() {
    if (g_test_home_override) return *g_test_home_override;
    const char* gc_home = std::getenv("GREENCODE_HOME");
    if (gc_home && *gc_home) return std::filesystem::path(gc_home);
    return user_home_dir() / ".greencode";
}

void set_test_home_override(std::optional<std::filesystem::path> dir) {
    g_test_home_override = std::move(dir);
}

void release_unused_memory() {
#ifdef __APPLE__
    malloc_zone_pressure_relief(nullptr, 0);
#elif defined(__GLIBC__)
    malloc_trim(0);
#endif
}

uint64_t unix_time_ms() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

uint64_t unix_time_s() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------

namespace {

WireKind wire_kind_from_str(const std::string& s) {
    if (s == "anthropic") return WireKind::Anthropic;
    if (s == "openai") return WireKind::OpenAI;
    if (s == "responses") return WireKind::Responses;
    if (s == "mistral") return WireKind::Mistral;
    if (s == "gemini") return WireKind::Gemini;
    if (s == "bedrock") return WireKind::Bedrock;
    return WireKind::OpenAI;
}

const char* wire_kind_to_str(WireKind k) {
    switch (k) {
        case WireKind::Anthropic: return "anthropic";
        case WireKind::OpenAI: return "openai";
        case WireKind::Responses: return "responses";
        case WireKind::Mistral: return "mistral";
        case WireKind::Gemini: return "gemini";
        case WireKind::Bedrock: return "bedrock";
    }
    return "openai";
}

ExternalProtocol protocol_from_str(const std::string& s) {
    if (s == "native") return ExternalProtocol::Native;
    if (s == "acp") return ExternalProtocol::Acp;
    if (s == "pi") return ExternalProtocol::Pi;
    if (s == "cli-stream" || s == "clistream") return ExternalProtocol::CliStream;
    return ExternalProtocol::Acp;
}

const char* protocol_to_str(ExternalProtocol p) {
    switch (p) {
        case ExternalProtocol::Native: return "native";
        case ExternalProtocol::Acp: return "acp";
        case ExternalProtocol::Pi: return "pi";
        case ExternalProtocol::CliStream: return "cli-stream";
    }
    return "acp";
}

void add_provider_preset(Config& cfg, const std::string& name, WireKind wire,
                         const std::string& base_url, const std::string& api_key_env,
                         std::vector<std::string> models) {
    ProviderCfg p;
    p.name = name;
    p.wire = wire;
    p.base_url = base_url;
    p.api_key_env = api_key_env;
    p.models = std::move(models);
    p.enabled = true;
    cfg.providers[name] = std::move(p);
}

}  // namespace

Config Config::defaults() {
    Config cfg;

    // Built-in provider presets
    add_provider_preset(cfg, "anthropic", WireKind::Anthropic,
                        "https://api.anthropic.com/v1", "ANTHROPIC_API_KEY",
                        {"claude-sonnet-5-5", "claude-opus-5-5", "claude-haiku-5-5"});
    add_provider_preset(cfg, "openai", WireKind::OpenAI,
                        "https://api.openai.com/v1", "OPENAI_API_KEY",
                        {"gpt-6-luna", "gpt-5.6-luna"});
    add_provider_preset(cfg, "mistral", WireKind::Mistral,
                        "https://api.mistral.ai/v1", "MISTRAL_API_KEY",
                        {"mistral-5-0-flash", "mistral-large-4-0"});
    add_provider_preset(cfg, "google", WireKind::Gemini,
                        "https://generativelanguage.googleapis.com/v1beta", "GEMINI_API_KEY",
                        {"gemini-4-neon", "gemini-4-carbon"});
    add_provider_preset(cfg, "openrouter", WireKind::OpenAI,
                        "https://openrouter.ai/api/v1", "OPENROUTER_API_KEY",
                        {});
    add_provider_preset(cfg, "ollama", WireKind::OpenAI,
                        "http://127.0.0.1:11434/v1", "",
                        {});

    // Default tools
    cfg.tools = {"bash", "read_file", "write_file", "edit", "search", "web_search", "web_fetch"};

    return cfg;
}

std::filesystem::path Config::config_path() {
    return home_dir() / "config.toml";
}

Result<Config> Config::load() {
    return load_from(config_path());
}

Result<Config> Config::load_from(const std::filesystem::path& path) {
    Config cfg = defaults();

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return Result<Config>::success(std::move(cfg));
    }

    std::ifstream file(path);
    if (!file) {
        return Result<Config>::failure("failed to open config file: " + path.string());
    }
    std::stringstream ss;
    ss << file.rdbuf();
    std::string content = ss.str();

    std::string parse_err;
    auto parsed = toml::parse(content, &parse_err);
    if (!parsed) {
        return Result<Config>::failure("TOML parse error: " + parse_err);
    }

    const Json& root = *parsed;
    if (!root.is_object()) {
        return Result<Config>::failure("config root is not a table");
    }

    // General settings
    cfg.model = root.get_str("model", cfg.model);
    if (root.contains("subagent_model")) {
        cfg.subagent_model = root.get_str("subagent_model");
    }
    if (root.contains("effort")) {
        cfg.effort = root.get_str("effort");
    }
    if (root.contains("advisor_model")) {
        cfg.advisor_model = root.get_str("advisor_model");
    }
    if (root.contains("system_prompt")) {
        cfg.system_prompt = root.get_str("system_prompt");
    }
    if (root.contains("append_system_prompt")) {
        cfg.append_system_prompt = root.get_str("append_system_prompt");
    }
    if (root.contains("update_repo")) {
        cfg.update_repo = root.get_str("update_repo");
    }
    cfg.theme = root.get_str("theme", cfg.theme);
    cfg.mode = permission_mode_from_str(root.get_str("mode", "ask"));
    cfg.max_tokens = static_cast<uint32_t>(root.get_int("max_tokens", cfg.max_tokens));
    cfg.max_tool_calls = static_cast<uint32_t>(root.get_int("max_tool_calls", cfg.max_tool_calls));
    cfg.compact_at = static_cast<uint64_t>(root.get_int("compact_at", static_cast<int64_t>(cfg.compact_at)));
    cfg.compaction_enabled = root.get_bool("compaction_enabled", cfg.compaction_enabled);
    cfg.compaction_mid_turn = root.get_bool("compaction_mid_turn", cfg.compaction_mid_turn);
    cfg.compaction_method = root.get_str("compaction_method", cfg.compaction_method);
    cfg.old_read_previews = root.get_bool("old_read_previews", cfg.old_read_previews);
    cfg.no_tools = root.get_bool("no_tools", cfg.no_tools);
    cfg.context_files = root.get_bool("context_files", cfg.context_files);
    cfg.skills_enabled = root.get_bool("skills_enabled", cfg.skills_enabled);
    cfg.rules_enabled = root.get_bool("rules_enabled", cfg.rules_enabled);
    cfg.sandbox = root.get_bool("sandbox", cfg.sandbox);
    cfg.computer_use = root.get_bool("computer_use", cfg.computer_use);

    // models list
    if (root.contains("models")) {
        const Json& models = root["models"];
        if (models.is_array()) {
            cfg.models.clear();
            for (const auto& m : models.as_array()) {
                if (m.is_string()) cfg.models.push_back(m.as_string());
            }
        }
    }

    // tools list
    if (root.contains("tools")) {
        const Json& tools = root["tools"];
        if (tools.is_array()) {
            cfg.tools.clear();
            for (const auto& t : tools.as_array()) {
                if (t.is_string()) cfg.tools.push_back(t.as_string());
            }
        }
    }

    // model_roles
    if (root.contains("model_roles")) {
        const Json& roles = root["model_roles"];
        if (roles.is_object()) {
            for (const auto& [k, v] : roles.as_object()) {
                if (v.is_string()) cfg.model_roles[k] = v.as_string();
            }
        }
    }

    // projects
    if (root.contains("projects")) {
        const Json& projects = root["projects"];
        if (projects.is_array()) {
            for (const auto& p : projects.as_array()) {
                if (p.is_string()) cfg.projects.emplace_back(p.as_string());
            }
        }
    }

    // providers
    if (root.contains("providers")) {
        const Json& providers = root["providers"];
        if (providers.is_object()) {
            for (const auto& [name, pj] : providers.as_object()) {
                if (!pj.is_object()) continue;
                auto it = cfg.providers.find(name);
                ProviderCfg p = (it != cfg.providers.end()) ? it->second : ProviderCfg{};
                p.name = name;
                if (pj.contains("wire")) p.wire = wire_kind_from_str(pj.get_str("wire"));
                if (pj.contains("base_url")) p.base_url = pj.get_str("base_url");
                if (pj.contains("api_key_env")) p.api_key_env = pj.get_str("api_key_env");
                if (pj.contains("api_key")) p.api_key = pj.get_str("api_key");
                if (pj.contains("enabled")) p.enabled = pj.get_bool("enabled", true);
                if (pj.contains("models")) {
                    const Json& models = pj["models"];
                    if (models.is_array()) {
                        p.models.clear();
                        for (const auto& m : models.as_array()) {
                            if (m.is_string()) p.models.push_back(m.as_string());
                        }
                    }
                }
                if (pj.contains("headers")) {
                    const Json& headers = pj["headers"];
                    if (headers.is_object()) {
                        for (const auto& [hk, hv] : headers.as_object()) {
                            if (hv.is_string()) p.headers[hk] = hv.as_string();
                        }
                    }
                }
                cfg.providers[name] = std::move(p);
            }
        }
    }

    // backends
    if (root.contains("backends")) {
        const Json& backends = root["backends"];
        if (backends.is_array()) {
            cfg.backends.clear();
            for (const auto& bj : backends.as_array()) {
                if (!bj.is_object()) continue;
                BackendCfg b;
                b.name = bj.get_str("name");
                if (bj.contains("command")) {
                    const Json& cmd = bj["command"];
                    if (cmd.is_array()) {
                        for (const auto& c : cmd.as_array()) {
                            if (c.is_string()) b.command.push_back(c.as_string());
                        }
                    }
                }
                if (bj.contains("protocol")) b.protocol = protocol_from_str(bj.get_str("protocol"));
                if (bj.contains("available")) b.available = bj.get_bool("available", false);
                if (bj.contains("enabled")) b.enabled = bj.get_bool("enabled", true);
                if (bj.contains("extra_models")) {
                    const Json& em = bj["extra_models"];
                    if (em.is_array()) {
                        for (const auto& m : em.as_array()) {
                            if (m.is_string()) b.extra_models.push_back(m.as_string());
                        }
                    }
                }
                if (bj.contains("env")) {
                    const Json& env = bj["env"];
                    if (env.is_object()) {
                        for (const auto& [ek, ev] : env.as_object()) {
                            if (ev.is_string()) b.env[ek] = ev.as_string();
                        }
                    }
                }
                cfg.backends.push_back(std::move(b));
            }
        }
    }

    // worktree
    if (root.contains("worktree")) {
        const Json& wt = root["worktree"];
        if (wt.is_object()) {
            cfg.worktree.on_start = wt.get_str("on_start", cfg.worktree.on_start);
            cfg.worktree.on_exit = wt.get_str("on_exit", cfg.worktree.on_exit);
            cfg.worktree.base_dir = wt.get_str("base_dir", cfg.worktree.base_dir);
        }
    }

    // Store any unknown keys in raw_extra
    cfg.raw_extra = root;

    return Result<Config>::success(std::move(cfg));
}

Result<void> Config::save() const {
    return save_to(config_path());
}

Result<void> Config::save_to(const std::filesystem::path& path) const {
    // Build TOML from config
    Json root = Json::object();

    root["model"] = model;
    if (subagent_model) root["subagent_model"] = *subagent_model;
    if (effort) root["effort"] = *effort;
    if (advisor_model) root["advisor_model"] = *advisor_model;
    if (system_prompt) root["system_prompt"] = *system_prompt;
    if (append_system_prompt) root["append_system_prompt"] = *append_system_prompt;
    if (update_repo) root["update_repo"] = *update_repo;
    root["theme"] = theme;
    root["mode"] = permission_mode_to_str(mode);
    root["max_tokens"] = static_cast<int64_t>(max_tokens);
    root["max_tool_calls"] = static_cast<int64_t>(max_tool_calls);
    root["compact_at"] = static_cast<int64_t>(compact_at);
    root["compaction_enabled"] = compaction_enabled;
    root["compaction_mid_turn"] = compaction_mid_turn;
    root["compaction_method"] = compaction_method;
    root["old_read_previews"] = old_read_previews;
    root["no_tools"] = no_tools;
    root["context_files"] = context_files;
    root["skills_enabled"] = skills_enabled;
    root["rules_enabled"] = rules_enabled;
    root["sandbox"] = sandbox;
    root["computer_use"] = computer_use;

    if (!models.empty()) {
        Json arr = Json::array();
        for (const auto& m : models) arr.push_back(m);
        root["models"] = std::move(arr);
    }
    if (!tools.empty()) {
        Json arr = Json::array();
        for (const auto& t : tools) arr.push_back(t);
        root["tools"] = std::move(arr);
    }
    if (!model_roles.empty()) {
        Json obj = Json::object();
        for (const auto& [k, v] : model_roles) obj[k] = v;
        root["model_roles"] = std::move(obj);
    }
    if (!projects.empty()) {
        Json arr = Json::array();
        for (const auto& p : projects) arr.push_back(p.string());
        root["projects"] = std::move(arr);
    }

    // Providers
    if (!providers.empty()) {
        Json prov_obj = Json::object();
        for (const auto& [name, p] : providers) {
            Json pj = Json::object();
            pj["wire"] = wire_kind_to_str(p.wire);
            pj["base_url"] = p.base_url;
            if (!p.api_key_env.empty()) pj["api_key_env"] = p.api_key_env;
            if (!p.api_key.empty()) pj["api_key"] = p.api_key;
            pj["enabled"] = p.enabled;
            if (!p.models.empty()) {
                Json arr = Json::array();
                for (const auto& m : p.models) arr.push_back(m);
                pj["models"] = std::move(arr);
            }
            if (!p.headers.empty()) {
                Json hobj = Json::object();
                for (const auto& [hk, hv] : p.headers) hobj[hk] = hv;
                pj["headers"] = std::move(hobj);
            }
            prov_obj[name] = std::move(pj);
        }
        root["providers"] = std::move(prov_obj);
    }

    // Backends
    if (!backends.empty()) {
        Json arr = Json::array();
        for (const auto& b : backends) {
            Json bj = Json::object();
            bj["name"] = b.name;
            if (!b.command.empty()) {
                Json cmd = Json::array();
                for (const auto& c : b.command) cmd.push_back(c);
                bj["command"] = std::move(cmd);
            }
            bj["protocol"] = protocol_to_str(b.protocol);
            bj["available"] = b.available;
            bj["enabled"] = b.enabled;
            if (!b.extra_models.empty()) {
                Json em = Json::array();
                for (const auto& m : b.extra_models) em.push_back(m);
                bj["extra_models"] = std::move(em);
            }
            if (!b.env.empty()) {
                Json eobj = Json::object();
                for (const auto& [ek, ev] : b.env) eobj[ek] = ev;
                bj["env"] = std::move(eobj);
            }
            arr.push_back(std::move(bj));
        }
        root["backends"] = std::move(arr);
    }

    // Worktree
    {
        Json wt = Json::object();
        wt["on_start"] = worktree.on_start;
        wt["on_exit"] = worktree.on_exit;
        if (!worktree.base_dir.empty()) wt["base_dir"] = worktree.base_dir;
        root["worktree"] = std::move(wt);
    }

    std::string toml_str = toml::dump(root);

    // Ensure parent directory exists
    std::error_code ec;
    auto parent = path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }

    std::ofstream file(path, std::ios::trunc);
    if (!file) {
        return Result<void>::failure("failed to write config file: " + path.string());
    }
    file << toml_str;
    if (!file.good()) {
        return Result<void>::failure("failed to write config file: " + path.string());
    }
    return Result<void>::success();
}

std::optional<std::filesystem::path> Config::find_executable(std::string_view name) {
    std::string name_str(name);

    // Build search paths
    std::vector<std::filesystem::path> search_paths;

    // PATH env var
    const char* path_env = std::getenv("PATH");
    if (path_env) {
        std::stringstream ss(path_env);
        std::string dir;
        while (std::getline(ss, dir, ':')) {
            if (!dir.empty()) search_paths.emplace_back(dir);
        }
    }

    // Additional common locations
    auto home = user_home_dir();
    search_paths.push_back(home / ".local" / "bin");
    search_paths.push_back("/opt/homebrew/bin");
    search_paths.push_back("/usr/local/bin");
    search_paths.push_back(home / ".opencode" / "bin");

    for (const auto& dir : search_paths) {
        auto candidate = dir / name_str;
        std::error_code ec;
        if (std::filesystem::exists(candidate, ec) &&
            !std::filesystem::is_directory(candidate, ec)) {
            // Check execute permission
            auto perms = std::filesystem::status(candidate, ec).permissions();
            if ((perms & std::filesystem::perms::owner_exec) != std::filesystem::perms::none) {
                return candidate;
            }
        }
    }
    return std::nullopt;
}

std::vector<std::string> Config::all_picker_models() const {
    std::vector<std::string> result;

    // Add models from all enabled providers
    for (const auto& [name, p] : providers) {
        if (!p.enabled) continue;
        for (const auto& m : p.models) {
            result.push_back(name + "/" + m);
        }
    }

    // Add explicitly configured models
    for (const auto& m : models) {
        result.push_back(m);
    }

    // Add backend extra models
    for (const auto& b : backends) {
        if (!b.enabled) continue;
        for (const auto& m : b.extra_models) {
            result.push_back(b.name + "/" + m);
        }
    }

    // Deduplicate while preserving order
    std::vector<std::string> deduped;
    for (const auto& m : result) {
        bool found = false;
        for (const auto& d : deduped) {
            if (d == m) { found = true; break; }
        }
        if (!found) deduped.push_back(m);
    }
    return deduped;
}

const std::vector<HarnessDef>& harness_defs() {
    using P = ExternalProtocol;
    static const std::vector<HarnessDef> defs = {
        {"claude", "Claude Code", "claude", P::CliStream, {"claude"}, "claude auth login",
         "https://code.claude.com/docs/en/installation"},
        {"codex", "Codex", "codex", P::CliStream, {"codex"}, "codex login",
         "https://github.com/openai/codex"},
        {"cursor", "Cursor Agent", "cursor-agent", P::Acp, {"cursor-agent", "acp"},
         "cursor-agent login", "https://docs.cursor.com/en/cli/installation"},
        {"antigravity", "Antigravity", "agy", P::Acp, {"agy", "acp"}, "agy login",
         "https://antigravity.google/docs/cli-using"},
        {"grok", "Grok", "grok", P::Acp,
         {"grok", "--permission-mode", "default", "agent", "--no-leader", "stdio"}, "grok login",
         "https://trysynara.com/docs/providers/grok"},
        {"droid", "Factory Droid", "droid", P::Acp, {"droid", "exec", "--output-format", "acp"},
         "droid", "https://docs.factory.ai/cli/getting-started/quickstart"},
        {"opencode", "OpenCode", "opencode", P::Acp, {"opencode", "acp"}, "opencode auth login",
         "https://opencode.ai/docs/"},
        {"pi", "Pi", "pi", P::Pi, {"pi"}, "pi auth login",
         "https://www.npmjs.com/package/@earendil-works/pi-coding-agent"},
        {"devin", "Devin", "devin", P::Acp, {"devin", "acp"}, "devin auth login",
         "https://docs.devin.ai/cli"},
        {"omp", "OMP", "omp", P::Acp, {"omp", "acp"}, "omp", "https://omp.sh/docs/quickstart"},
        {"vibe", "Mistral Vibe", "vibe-acp", P::Acp, {"vibe-acp"}, "vibe --setup",
         "https://github.com/mistralai/mistral-vibe"},
        {"hermes", "Hermes", "hermes", P::CliStream, {"hermes"}, "hermes setup",
         "https://github.com/NousResearch/hermes-agent"},
    };
    return defs;
}

const HarnessDef* find_harness(std::string_view name) {
    for (const auto& d : harness_defs())
        if (name == d.name) return &d;
    return nullptr;
}

const std::vector<ApiProviderDef>& api_provider_defs() {
    using W = WireKind;
    static const std::vector<ApiProviderDef> defs = {
        {"anthropic", "Anthropic", W::Anthropic, "https://api.anthropic.com", "ANTHROPIC_API_KEY",
         "https://console.anthropic.com/settings/keys"},
        {"openai", "OpenAI", W::OpenAI, "https://api.openai.com/v1", "OPENAI_API_KEY",
         "https://platform.openai.com/api-keys"},
        {"google", "Google Gemini", W::Gemini, "https://generativelanguage.googleapis.com/v1beta",
         "GEMINI_API_KEY", "https://aistudio.google.com/apikey"},
        {"mistral", "Mistral", W::Mistral, "https://api.mistral.ai/v1", "MISTRAL_API_KEY",
         "https://console.mistral.ai/api-keys"},
        {"xai", "xAI", W::OpenAI, "https://api.x.ai/v1", "XAI_API_KEY", "https://console.x.ai"},
        {"deepseek", "DeepSeek", W::OpenAI, "https://api.deepseek.com/v1", "DEEPSEEK_API_KEY",
         "https://platform.deepseek.com/api_keys"},
        {"groq", "Groq", W::OpenAI, "https://api.groq.com/openai/v1", "GROQ_API_KEY",
         "https://console.groq.com/keys"},
        {"openrouter", "OpenRouter", W::OpenAI, "https://openrouter.ai/api/v1",
         "OPENROUTER_API_KEY", "https://openrouter.ai/keys"},
        {"together", "Together AI", W::OpenAI, "https://api.together.xyz/v1", "TOGETHER_API_KEY",
         "https://api.together.ai/settings/api-keys"},
        {"fireworks", "Fireworks", W::OpenAI, "https://api.fireworks.ai/inference/v1",
         "FIREWORKS_API_KEY", "https://fireworks.ai/account/api-keys"},
        {"cerebras", "Cerebras", W::OpenAI, "https://api.cerebras.ai/v1", "CEREBRAS_API_KEY",
         "https://cloud.cerebras.ai"},
        {"moonshot", "Moonshot (Kimi)", W::OpenAI, "https://api.moonshot.ai/v1", "MOONSHOT_API_KEY",
         "https://platform.moonshot.ai/console/api-keys"},
        {"zai", "Z.ai (GLM)", W::OpenAI, "https://api.z.ai/api/paas/v4", "ZAI_API_KEY",
         "https://z.ai/manage-apikey/apikey-list"},
        {"ollama", "Ollama (local)", W::OpenAI, "http://localhost:11434/v1", "", "https://ollama.com/download"},
    };
    return defs;
}

const ApiProviderDef* find_api_provider(std::string_view name) {
    if (name == "gemini") name = "google";
    for (const auto& d : api_provider_defs())
        if (name == d.name) return &d;
    return nullptr;
}

namespace {
std::filesystem::path backend_models_path() { return home_dir() / "backend-models.json"; }

Json read_backend_models_json() {
    std::ifstream in(backend_models_path(), std::ios::binary);
    if (!in) return Json::object();
    std::stringstream ss;
    ss << in.rdbuf();
    auto parsed = Json::parse(ss.str());
    return parsed && parsed->is_object() ? std::move(*parsed) : Json::object();
}
}  // namespace

std::map<std::string, std::vector<std::string>> load_backend_models() {
    std::map<std::string, std::vector<std::string>> out;
    const Json root = read_backend_models_json();
    for (const auto& [name, list] : root.as_object()) {
        if (!list.is_array()) continue;  // e.g. "_projects" written by older builds
        auto& ids = out[name];
        for (const Json& m : list.as_array())
            if (m.is_string() && !m.as_string().empty()) ids.push_back(m.as_string());
    }
    return out;
}

void save_backend_models(const std::string& backend, const std::vector<std::string>& models) {
    // shortcut: read-modify-write without a lock; concurrent writers can drop one backend's
    // list until its next run refreshes it. Add flock if that ever matters.
    Json root = read_backend_models_json();
    Json arr = Json::array();
    for (const auto& m : models) arr.push_back(m);
    root[backend] = std::move(arr);

    const auto path = backend_models_path();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const auto tmp = path.parent_path() / ("backend-models." + std::to_string(getpid()) + ".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        out << root.dump();
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) std::filesystem::remove(tmp, ec);
}

std::optional<std::pair<std::string, std::string>> Config::backend_spec(std::string_view spec) const {
    for (const auto& b : backends) {
        if (spec == b.name) return std::pair{b.name, std::string()};
        if (spec.size() > b.name.size() + 1 && spec.starts_with(b.name) &&
            spec[b.name.size()] == '/' && !providers.count(b.name))
            return std::pair{b.name, std::string(spec.substr(b.name.size() + 1))};
    }
    return std::nullopt;
}

void Config::detect_installed_backends() {
    // Gemini CLI was retired for Antigravity; older builds keep writing its entry back.
    std::erase_if(backends, [](const BackendCfg& b) {
        return b.name == "gemini" && !b.command.empty() && b.command[0] == "gemini";
    });
    for (const auto& def : harness_defs()) {
        // Check if already configured
        bool found = false;
        for (auto& b : backends) {
            if (b.name == def.name) {
                // Older builds saved just the harness name (e.g. `vibe`, not `vibe-acp`); follow the
                // built-in command then, but keep a command the user configured.
                if (b.command.empty() || (b.command.size() == 1 && b.command[0] == def.name)) {
                    b.command = def.command;
                    b.protocol = def.protocol;
                }
                b.available = find_executable(def.executable).has_value();
                found = true;
                break;
            }
        }
        if (!found) {
            auto exe = find_executable(def.executable);
            if (exe) {
                BackendCfg b;
                b.name = def.name;
                b.command = def.command;
                b.protocol = def.protocol;
                b.available = true;
                b.enabled = true;
                backends.push_back(std::move(b));
            }
        }
    }
}

}  // namespace greencode
