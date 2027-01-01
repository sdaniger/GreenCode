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
    if (const Json& helpers = root["subagent_models"]; helpers.is_object()) {
        for (const auto& [k, v] : helpers.as_object())
            if (v.is_string() && !v.as_string().empty()) cfg.subagent_models[k] = v.as_string();
        // The first version kept one bare model id per agent.
        for (const char* agent : {"codex", "claude"}) {
            const auto it = cfg.subagent_models.find(agent);
            if (it == cfg.subagent_models.end()) continue;
            cfg.subagent_models.try_emplace("task", std::string(agent) + "/" + it->second);
            cfg.subagent_models.erase(it);
        }
    }
    cfg.orchestration = root.get_bool("orchestration", cfg.orchestration);
    if (root.contains("effort")) {
        cfg.effort = root.get_str("effort");
    }
    if (root.contains("new_thread_model")) {
        cfg.new_thread_model = root.get_str("new_thread_model");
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
    cfg.color_theme = root.get_str("color_theme", cfg.color_theme);
    cfg.accent_color = root.get_str("accent_color", cfg.accent_color);
    if (cfg.accent_color != "theme" && cfg.accent_color != "ember" &&
        cfg.accent_color != "emerald" && cfg.accent_color != "ocean" &&
        cfg.accent_color != "violet" && cfg.accent_color != "rose" &&
        cfg.accent_color != "amber" && cfg.accent_color != "monochrome") {
        cfg.accent_color = "theme";
    }
    cfg.glass_style = root.get_str("glass_style", cfg.glass_style);
    if (cfg.glass_style != "solid" && cfg.glass_style != "frosted" &&
        cfg.glass_style != "liquid") {
        cfg.glass_style = "frosted";
    }
    cfg.ambient_glow = root.get_bool("ambient_glow", cfg.ambient_glow);
    cfg.ui_language = root.get_str("ui_language", cfg.ui_language);
    if (cfg.ui_language != "en" && cfg.ui_language != "ja") cfg.ui_language = "en";
    cfg.mode = permission_mode_from_str(root.get_str("mode", "ask"));
    cfg.max_tokens = static_cast<uint32_t>(root.get_int("max_tokens", cfg.max_tokens));
    cfg.max_tool_calls = static_cast<uint32_t>(root.get_int("max_tool_calls", cfg.max_tool_calls));
    cfg.compact_at = static_cast<uint64_t>(root.get_int("compact_at", static_cast<int64_t>(cfg.compact_at)));
    cfg.compaction_enabled = root.get_bool("compaction_enabled", cfg.compaction_enabled);
    cfg.compaction_mid_turn = root.get_bool("compaction_mid_turn", cfg.compaction_mid_turn);
    cfg.compaction_method = root.get_str("compaction_method", cfg.compaction_method);
    cfg.old_read_previews = root.get_bool("old_read_previews", cfg.old_read_previews);
    // Follow-up defaults changed from queue to steer in schema version 1.
    // Legacy files (no follow_up_version) get migrated once; an explicit
    // `greencode config set follow_up ...` or Settings toggle writes the
    // marker so the user's choice sticks.
    const int64_t follow_up_version = root.get_int("follow_up_version", 0);
    cfg.follow_up = root.get_str("follow_up", cfg.follow_up);
    if (cfg.follow_up != "queue" && cfg.follow_up != "steer") cfg.follow_up = "steer";
    if (follow_up_version < 1 && cfg.follow_up == "queue") cfg.follow_up = "steer";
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

    // favorite_models
    if (root.contains("favorite_models")) {
        const Json& favs = root["favorite_models"];
        if (favs.is_array()) {
            cfg.favorite_models.clear();
            for (const auto& f : favs.as_array()) {
                if (f.is_string() && !f.as_string().empty()) {
                    cfg.favorite_models.push_back(f.as_string());
                }
            }
        }
    }

    // per-harness settings ([harness_settings.<id>])
    if (root.contains("harness_settings")) {
        const Json& hs_obj = root["harness_settings"];
        if (hs_obj.is_object()) {
            for (const auto& [hid, hj] : hs_obj.as_object()) {
                if (!hj.is_object()) continue;
                HarnessSettings hs = Config::default_harness_settings(hid);
                if (hj.contains("effort") && hj["effort"].is_string() && !hj["effort"].as_string().empty()) {
                    hs.effort = hj["effort"].as_string();
                } else if (hj.contains("effort")) {
                    hs.effort = std::nullopt;
                }
                hs.max_tokens = static_cast<uint32_t>(hj.get_int("max_tokens", hs.max_tokens));
                hs.context_window = static_cast<uint64_t>(hj.get_int("context_window", static_cast<int64_t>(hs.context_window)));
                hs.compact_at = static_cast<uint64_t>(hj.get_int("compact_at", static_cast<int64_t>(hs.compact_at)));
                hs.compaction_enabled = hj.get_bool("compaction_enabled", hs.compaction_enabled);
                hs.auto_compact_mode = hj.get_bool("auto_compact_mode", hs.auto_compact_mode);
                cfg.harness_settings[hid] = std::move(hs);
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

    // Load cached per-backend model lists (~/.greencode/backend-models.json)
    cfg.load_backend_models(path.parent_path());

    return Result<Config>::success(std::move(cfg));
}

Result<void> Config::save() const {
    return save_to(config_path());
}

Result<void> Config::save_to(const std::filesystem::path& path) const {
    // Start from the loaded document (raw_extra) so keys the typed model does
    // not manage — unknown/future settings, extra keys inside tables — survive
    // a load->save round-trip. Known keys are overwritten below; conditionally
    // written keys are erased when unset so clearing a value still works.
    // Arrays (models, tools, backends, ...) keep replace semantics; object
    // tables (model_roles, providers, harness_settings, worktree) merge
    // per-entry and prune entries removed from the typed model.
    Json root = raw_extra.is_object() ? raw_extra : Json::object();
    auto erase_key = [&root](const char* key) { root.as_object_mut().erase(std::string(key)); };
    // Const accessors: the non-const operator[] inserts a null entry on read,
    // which would leak into the dumped document.
    auto has_object = [&root](const char* key) {
        const Json& cr = root;
        return cr[key].is_object();
    };
    auto get_object = [&root](const char* key) -> Json {
        const Json& cr = root;
        const Json& v = cr[key];
        return v.is_object() ? v : Json::object();
    };

    root["model"] = model;
    if (new_thread_model) root["new_thread_model"] = *new_thread_model; else erase_key("new_thread_model");
    if (subagent_model) root["subagent_model"] = *subagent_model; else erase_key("subagent_model");
    erase_key("subagent_models");
    if (!subagent_models.empty()) {
        Json helpers = Json::object();
        for (const auto& [k, v] : subagent_models) helpers[k] = v;
        root["subagent_models"] = std::move(helpers);
    }
    root["orchestration"] = orchestration;
    if (effort) root["effort"] = *effort; else erase_key("effort");
    if (advisor_model) root["advisor_model"] = *advisor_model; else erase_key("advisor_model");
    if (system_prompt) root["system_prompt"] = *system_prompt; else erase_key("system_prompt");
    if (append_system_prompt) root["append_system_prompt"] = *append_system_prompt;
    else erase_key("append_system_prompt");
    if (update_repo) root["update_repo"] = *update_repo; else erase_key("update_repo");
    root["theme"] = theme;
    root["color_theme"] = color_theme;
    root["accent_color"] = accent_color;
    root["glass_style"] = glass_style;
    root["ambient_glow"] = ambient_glow;
    root["ui_language"] = ui_language;
    root["mode"] = permission_mode_to_str(mode);
    root["max_tokens"] = static_cast<int64_t>(max_tokens);
    root["max_tool_calls"] = static_cast<int64_t>(max_tool_calls);
    root["compact_at"] = static_cast<int64_t>(compact_at);
    root["compaction_enabled"] = compaction_enabled;
    root["compaction_mid_turn"] = compaction_mid_turn;
    root["compaction_method"] = compaction_method;
    root["old_read_previews"] = old_read_previews;
    root["follow_up"] = follow_up;
    root["follow_up_version"] = static_cast<int64_t>(1);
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
    } else {
        erase_key("models");
    }
    if (!tools.empty()) {
        Json arr = Json::array();
        for (const auto& t : tools) arr.push_back(t);
        root["tools"] = std::move(arr);
    } else {
        erase_key("tools");
    }
    if (!model_roles.empty() || has_object("model_roles")) {
        Json merged = get_object("model_roles");
        for (const auto& [k, v] : model_roles) merged[k] = v;
        std::vector<std::string> stale;
        for (const auto& [k, v] : merged.as_object()) {
            if (model_roles.find(k) == model_roles.end()) stale.push_back(k);
        }
        for (const auto& k : stale) merged.as_object_mut().erase(k);
        if (!merged.as_object().empty()) {
            root["model_roles"] = std::move(merged);
        } else {
            erase_key("model_roles");
        }
    }
    if (!favorite_models.empty()) {
        Json arr = Json::array();
        for (const auto& f : favorite_models) arr.push_back(f);
        root["favorite_models"] = std::move(arr);
    } else {
        erase_key("favorite_models");
    }
    if (!harness_settings.empty() || has_object("harness_settings")) {
        Json hs_obj = get_object("harness_settings");
        for (const auto& [hid, hs] : harness_settings) {
            Json hj = hs_obj[hid].is_object() ? hs_obj[hid] : Json::object();
            if (hs.effort && !hs.effort->empty()) {
                hj["effort"] = *hs.effort;
            } else {
                hj.as_object_mut().erase("effort");
            }
            hj["max_tokens"] = static_cast<int64_t>(hs.max_tokens);
            hj["context_window"] = static_cast<int64_t>(hs.context_window);
            hj["compact_at"] = static_cast<int64_t>(hs.compact_at);
            hj["compaction_enabled"] = hs.compaction_enabled;
            hj["auto_compact_mode"] = hs.auto_compact_mode;
            hs_obj[hid] = std::move(hj);
        }
        std::vector<std::string> stale;
        for (const auto& [k, v] : hs_obj.as_object()) {
            if (harness_settings.find(k) == harness_settings.end()) stale.push_back(k);
        }
        for (const auto& k : stale) hs_obj.as_object_mut().erase(k);
        if (!hs_obj.as_object().empty()) {
            root["harness_settings"] = std::move(hs_obj);
        } else {
            erase_key("harness_settings");
        }
    }
    if (!projects.empty()) {
        Json arr = Json::array();
        for (const auto& p : projects) arr.push_back(p.string());
        root["projects"] = std::move(arr);
    } else {
        erase_key("projects");
    }

    // Providers
    if (!providers.empty() || has_object("providers")) {
        Json prov_obj = get_object("providers");
        for (const auto& [name, p] : providers) {
            Json pj = prov_obj[name].is_object() ? prov_obj[name] : Json::object();
            pj["wire"] = wire_kind_to_str(p.wire);
            pj["base_url"] = p.base_url;
            if (!p.api_key_env.empty()) pj["api_key_env"] = p.api_key_env;
            else pj.as_object_mut().erase("api_key_env");
            if (!p.api_key.empty()) pj["api_key"] = p.api_key;
            else pj.as_object_mut().erase("api_key");
            pj["enabled"] = p.enabled;
            if (!p.models.empty()) {
                Json arr = Json::array();
                for (const auto& m : p.models) arr.push_back(m);
                pj["models"] = std::move(arr);
            } else {
                pj.as_object_mut().erase("models");
            }
            if (!p.headers.empty()) {
                Json hobj = Json::object();
                for (const auto& [hk, hv] : p.headers) hobj[hk] = hv;
                pj["headers"] = std::move(hobj);
            } else {
                pj.as_object_mut().erase("headers");
            }
            prov_obj[name] = std::move(pj);
        }
        std::vector<std::string> stale;
        for (const auto& [k, v] : prov_obj.as_object()) {
            if (providers.find(k) == providers.end()) stale.push_back(k);
        }
        for (const auto& k : stale) prov_obj.as_object_mut().erase(k);
        if (!prov_obj.as_object().empty()) {
            root["providers"] = std::move(prov_obj);
        } else {
            erase_key("providers");
        }
    }

    // Backends (array: replace semantics; unknown keys inside entries are not preserved)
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
    } else {
        erase_key("backends");
    }

    // Worktree (merge so unknown keys inside the table survive)
    {
        Json wt = get_object("worktree");
        wt["on_start"] = worktree.on_start;
        wt["on_exit"] = worktree.on_exit;
        if (!worktree.base_dir.empty()) {
            wt["base_dir"] = worktree.base_dir;
        } else {
            wt.as_object_mut().erase("base_dir");
        }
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
        {"kiro", "Kiro", "kiro-cli", P::Acp, {"kiro-cli", "acp"}, "kiro-cli login",
         "https://kiro.dev/docs/cli/"},
        {"copilot", "GitHub Copilot", "copilot", P::Acp, {"copilot", "--acp"},
         "copilot auth login",
         "https://docs.github.com/en/copilot/how-tos/use-copilot-agents/use-copilot-cli"},
        {"gemini-cli", "Gemini CLI", "gemini", P::Acp, {"gemini", "--experimental-acp"},
         "gemini", "https://github.com/google-gemini/gemini-cli"},
        {"fx", "fx", "fx", P::Acp, {"fx", "acp"}, "fx",
         "https://github.com/pingdotgg/t3code"},
        {"goose", "Goose", "goose", P::Acp, {"goose", "acp"}, "goose configure",
         "https://block.github.io/goose/docs/quickstart/"},
        {"auggie", "Augment (Auggie)", "auggie", P::Acp, {"auggie", "--acp"}, "auggie login",
         "https://docs.augmentcode.com/cli/overview"},
        {"cline", "Cline CLI", "cline", P::Acp, {"cline", "--acp"}, "cline auth",
         "https://docs.cline.bot/cline-cli/overview"},
        {"qwen-code", "Qwen Code", "qwen", P::Acp, {"qwen", "--experimental-acp"}, "qwen",
         "https://github.com/QwenLM/qwen-code"},
        {"amp", "Amp", "amp", P::Acp, {"amp", "acp"}, "amp login",
         "https://ampcode.com/manual"},
        {"dsh", "DeepSeek Harness (DSH)", "dsh", P::Acp, {"dsh", "acp"}, "dsh",
         "https://github.com/deepseek-ai/dsh"},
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
    using C = ProviderCategory;
    static const std::vector<ApiProviderDef> defs = {
        // --- Cloud (12) ---
        {"anthropic", "Anthropic", W::Anthropic, "https://api.anthropic.com", "ANTHROPIC_API_KEY",
         "https://console.anthropic.com/settings/keys", C::Cloud, "CLAUDE_API_KEY"},
        {"openai", "OpenAI", W::OpenAI, "https://api.openai.com/v1", "OPENAI_API_KEY",
         "https://platform.openai.com/api-keys", C::Cloud, ""},
        {"google", "Google Gemini", W::Gemini, "https://generativelanguage.googleapis.com/v1beta",
         "GEMINI_API_KEY", "https://aistudio.google.com/apikey", C::Cloud, "GOOGLE_API_KEY"},
        {"mistral", "Mistral", W::Mistral, "https://api.mistral.ai/v1", "MISTRAL_API_KEY",
         "https://console.mistral.ai/api-keys", C::Cloud, ""},
        {"xai", "xAI", W::OpenAI, "https://api.x.ai/v1", "XAI_API_KEY", "https://console.x.ai",
         C::Cloud, ""},
        {"deepseek", "DeepSeek", W::OpenAI, "https://api.deepseek.com/v1", "DEEPSEEK_API_KEY",
         "https://platform.deepseek.com/api_keys", C::Cloud, ""},
        {"cohere", "Cohere", W::OpenAI, "https://api.cohere.ai/compatibility/v1", "COHERE_API_KEY",
         "https://dashboard.cohere.com/api-keys", C::Cloud, ""},
        {"perplexity", "Perplexity", W::OpenAI, "https://api.perplexity.ai", "PERPLEXITY_API_KEY",
         "https://www.perplexity.ai/settings/api", C::Cloud, ""},
        {"azure", "Azure OpenAI", W::OpenAI, "https://YOUR-RESOURCE.openai.azure.com/openai/v1",
         "AZURE_OPENAI_API_KEY", "https://portal.azure.com", C::Cloud, "AZURE_API_KEY"},
        {"bedrock", "Amazon Bedrock", W::OpenAI,
         "https://bedrock-runtime.us-east-1.amazonaws.com/openai/v1", "AWS_BEARER_TOKEN_BEDROCK",
         "https://docs.aws.amazon.com/bedrock/latest/userguide/api-keys.html", C::Cloud,
         "BEDROCK_API_KEY"},
        {"vertex", "Google Vertex AI", W::OpenAI,
         "https://us-central1-aiplatform.googleapis.com/v1beta1/projects/PROJECT/locations/us-central1/endpoints/openapi",
         "VERTEX_API_KEY",
         "https://cloud.google.com/vertex-ai/generative-ai/docs/multimodal/call-vertex-using-openai-library",
         C::Cloud, "GOOGLE_CLOUD_API_KEY"},
        {"github-models", "GitHub Models", W::OpenAI, "https://models.inference.ai.azure.com",
         "GITHUB_TOKEN", "https://github.com/marketplace/models", C::Cloud, "GITHUB_MODELS_TOKEN"},

        // --- Asia Frontier / DSH pi-ai labs (8) ---
        {"moonshot", "Moonshot (Kimi)", W::OpenAI, "https://api.moonshot.ai/v1", "MOONSHOT_API_KEY",
         "https://platform.moonshot.ai/console/api-keys", C::AsiaFrontier, ""},
        {"zai", "Z.ai (GLM)", W::OpenAI, "https://api.z.ai/api/paas/v4", "ZAI_API_KEY",
         "https://z.ai/manage-apikey/apikey-list", C::AsiaFrontier, "ZHIPU_API_KEY"},
        {"dashscope", "Alibaba DashScope (Qwen)", W::OpenAI,
         "https://dashscope-intl.aliyuncs.com/compatible-mode/v1", "DASHSCOPE_API_KEY",
         "https://dashscope.console.aliyun.com/apiKey", C::AsiaFrontier, "QWEN_API_KEY"},
        {"minimax", "MiniMax", W::OpenAI, "https://api.minimax.io/v1", "MINIMAX_API_KEY",
         "https://platform.minimax.io/user-center/basic-information/interface-key",
         C::AsiaFrontier, ""},
        {"siliconflow", "SiliconFlow", W::OpenAI, "https://api.siliconflow.cn/v1",
         "SILICONFLOW_API_KEY", "https://cloud.siliconflow.cn/account/ak", C::AsiaFrontier, ""},
        {"volcengine", "Volcengine Ark (Doubao)", W::OpenAI,
         "https://ark.cn-beijing.volces.com/api/v3", "ARK_API_KEY",
         "https://console.volcengine.com/ark", C::AsiaFrontier, "VOLCENGINE_API_KEY"},
        {"stepfun", "StepFun", W::OpenAI, "https://api.stepfun.com/v1", "STEPFUN_API_KEY",
         "https://platform.stepfun.com/interface-key", C::AsiaFrontier, ""},
        {"baichuan", "Baichuan", W::OpenAI, "https://api.baichuan-ai.com/v1", "BAICHUAN_API_KEY",
         "https://platform.baichuan-ai.com/console/apikey", C::AsiaFrontier, ""},

        // --- Gateways & Fast Inference (17) ---
        {"openrouter", "OpenRouter", W::OpenAI, "https://openrouter.ai/api/v1",
         "OPENROUTER_API_KEY", "https://openrouter.ai/keys", C::Gateway, ""},
        {"groq", "Groq", W::OpenAI, "https://api.groq.com/openai/v1", "GROQ_API_KEY",
         "https://console.groq.com/keys", C::Gateway, ""},
        {"together", "Together AI", W::OpenAI, "https://api.together.xyz/v1", "TOGETHER_API_KEY",
         "https://api.together.ai/settings/api-keys", C::Gateway, ""},
        {"fireworks", "Fireworks", W::OpenAI, "https://api.fireworks.ai/inference/v1",
         "FIREWORKS_API_KEY", "https://fireworks.ai/account/api-keys", C::Gateway, ""},
        {"cerebras", "Cerebras", W::OpenAI, "https://api.cerebras.ai/v1", "CEREBRAS_API_KEY",
         "https://cloud.cerebras.ai", C::Gateway, ""},
        {"sambanova", "SambaNova", W::OpenAI, "https://api.sambanova.ai/v1", "SAMBANOVA_API_KEY",
         "https://cloud.sambanova.ai/apis", C::Gateway, ""},
        {"nvidia", "NVIDIA NIM", W::OpenAI, "https://integrate.api.nvidia.com/v1", "NVIDIA_API_KEY",
         "https://build.nvidia.com/explore/discover", C::Gateway, ""},
        {"huggingface", "Hugging Face", W::OpenAI, "https://router.huggingface.co/v1", "HF_TOKEN",
         "https://huggingface.co/settings/tokens", C::Gateway, "HUGGINGFACE_API_KEY"},
        {"vercel", "Vercel AI Gateway", W::OpenAI, "https://ai-gateway.vercel.sh/v1",
         "AI_GATEWAY_API_KEY", "https://vercel.com/docs/ai-gateway", C::Gateway,
         "VERCEL_AI_GATEWAY_API_KEY"},
        {"cloudflare", "Cloudflare AI Gateway", W::OpenAI,
         "https://gateway.ai.cloudflare.com/v1/ACCOUNT/GATEWAY/compat", "CLOUDFLARE_API_KEY",
         "https://developers.cloudflare.com/ai-gateway/", C::Gateway, ""},
        {"nebius", "Nebius AI Studio", W::OpenAI, "https://api.studio.nebius.com/v1",
         "NEBIUS_API_KEY", "https://studio.nebius.ai/settings/api-keys", C::Gateway, ""},
        {"novita", "Novita AI", W::OpenAI, "https://api.novita.ai/v3/openai", "NOVITA_API_KEY",
         "https://novita.ai/settings/key-management", C::Gateway, ""},
        {"deepinfra", "DeepInfra", W::OpenAI, "https://api.deepinfra.com/v1/openai",
         "DEEPINFRA_API_KEY", "https://deepinfra.com/dash/api_keys", C::Gateway, ""},
        {"venice", "Venice AI", W::OpenAI, "https://api.venice.ai/api/v1", "VENICE_API_KEY",
         "https://venice.ai/settings/api", C::Gateway, ""},
        {"chutes", "Chutes", W::OpenAI, "https://llm.chutes.ai/v1", "CHUTES_API_KEY",
         "https://chutes.ai", C::Gateway, ""},
        {"baseten", "Baseten", W::OpenAI, "https://inference.baseten.co/v1", "BASETEN_API_KEY",
         "https://app.baseten.co/settings/api_keys", C::Gateway, ""},
        {"litellm", "LiteLLM Proxy", W::OpenAI, "http://127.0.0.1:4000/v1", "LITELLM_API_KEY",
         "https://docs.litellm.ai/docs/simple_proxy", C::Gateway, ""},

        // --- Local Runtimes (5, no key required) ---
        {"ollama", "Ollama (local)", W::OpenAI, "http://localhost:11434/v1", "",
         "https://ollama.com/download", C::Local, ""},
        {"lmstudio", "LM Studio (local)", W::OpenAI, "http://127.0.0.1:1234/v1", "",
         "https://lmstudio.ai/download", C::Local, ""},
        {"llamacpp", "llama.cpp (local)", W::OpenAI, "http://127.0.0.1:8080/v1", "",
         "https://github.com/ggml-org/llama.cpp", C::Local, ""},
        {"vllm", "vLLM (local)", W::OpenAI, "http://127.0.0.1:8000/v1", "",
         "https://docs.vllm.ai/en/latest/serving/openai_compatible_server.html", C::Local, ""},
        {"localai", "LocalAI (local)", W::OpenAI, "http://127.0.0.1:8080/v1", "",
         "https://localai.io/basics/getting_started/", C::Local, ""},
    };
    return defs;
}

const ApiProviderDef* find_api_provider(std::string_view name) {
    if (name == "gemini") name = "google";
    else if (name == "qwen") name = "dashscope";
    else if (name == "zhipu") name = "zai";
    else if (name == "kimi") name = "moonshot";
    else if (name == "ark") name = "volcengine";
    else if (name == "hf") name = "huggingface";
    else if (name == "github") name = "github-models";
    else if (name == "lm-studio") name = "lmstudio";
    else if (name == "llama.cpp") name = "llamacpp";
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

void save_backend_model_labels(const std::string& backend,
                               const std::map<std::string, std::string>& labels) {
    if (backend.empty() || labels.empty()) return;
    const auto path = home_dir() / "backend-options.json";
    Json root = Json::object();
    {
        std::ifstream in(path, std::ios::binary);
        if (in) {
            std::stringstream ss;
            ss << in.rdbuf();
            auto parsed = Json::parse(ss.str());
            if (parsed && parsed->is_object()) root = std::move(*parsed);
        }
    }
    Json model_opts = Json::array();
    for (const auto& [id, label] : labels) {
        if (id.empty() || label.empty()) continue;
        Json o = Json::object();
        o["value"] = id;
        o["name"] = label;
        model_opts.push_back(std::move(o));
    }
    if (model_opts.as_array().empty()) return;
    Json model_group = Json::object();
    model_group["id"] = "model";
    model_group["category"] = "model";
    model_group["options"] = std::move(model_opts);

    Json updated = Json::array();
    bool replaced = false;
    if (root.contains(backend) && root[backend].is_array()) {
        for (const Json& grp : root[backend].as_array()) {
            if (grp.is_object() &&
                (grp.get_str("id") == "model" || grp.get_str("category") == "model")) {
                if (!replaced) {
                    updated.push_back(model_group);
                    replaced = true;
                }
            } else {
                updated.push_back(grp);
            }
        }
    }
    if (!replaced) updated.push_back(std::move(model_group));
    root[backend] = std::move(updated);

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const auto tmp = path.parent_path() / ("backend-options." + std::to_string(getpid()) + ".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        out << root.dump();
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) std::filesystem::remove(tmp, ec);
}

namespace {
std::filesystem::path backend_commands_path() { return home_dir() / "backend-commands.json"; }

Json read_backend_commands_json() {
    std::ifstream in(backend_commands_path(), std::ios::binary);
    if (!in) return Json::object();
    std::stringstream ss;
    ss << in.rdbuf();
    auto parsed = Json::parse(ss.str());
    return parsed && parsed->is_object() ? std::move(*parsed) : Json::object();
}
}  // namespace

std::map<std::string, std::vector<BackendCommand>> load_backend_commands() {
    std::map<std::string, std::vector<BackendCommand>> out;
    const Json root = read_backend_commands_json();
    for (const auto& [backend, list] : root.as_object()) {
        if (!list.is_array()) continue;
        auto& cmds = out[backend];
        for (const Json& entry : list.as_array()) {
            if (!entry.is_object()) continue;
            BackendCommand cmd;
            cmd.name = entry.get_str("name");
            if (cmd.name.empty()) continue;
            cmd.usage = entry.get_str("usage");
            cmd.description = entry.get_str("description");
            cmds.push_back(std::move(cmd));
        }
    }
    return out;
}

void save_backend_commands(std::string_view backend, const std::vector<BackendCommand>& commands) {
    if (backend.empty()) return;
    Json root = read_backend_commands_json();
    Json arr = Json::array();
    for (const BackendCommand& cmd : commands) {
        if (cmd.name.empty()) continue;
        Json obj = Json::object();
        obj["name"] = cmd.name;
        if (!cmd.usage.empty()) obj["usage"] = cmd.usage;
        if (!cmd.description.empty()) obj["description"] = cmd.description;
        arr.push_back(std::move(obj));
    }
    root[std::string(backend)] = std::move(arr);

    const auto path = backend_commands_path();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const auto tmp =
        path.parent_path() / ("backend-commands." + std::to_string(getpid()) + ".tmp");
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

HarnessSettings Config::default_harness_settings(std::string_view harness_id) {
    HarnessSettings hs;
    hs.compaction_enabled = true;
    hs.auto_compact_mode = true;
    hs.compact_at = 0;  // 0 = Auto (delegate to harness native auto-compact)
    hs.effort = "high";

    if (harness_id == "claude" || harness_id == "anthropic") {
        hs.context_window = 1000000;
        hs.max_tokens = 32768;
    } else if (harness_id == "codex" || harness_id == "openai" || harness_id == "azure") {
        hs.context_window = 400000;
        hs.max_tokens = 32768;
    } else if (harness_id == "gemini" || harness_id == "gemini-cli" || harness_id == "google" ||
               harness_id == "vertex" || harness_id == "antigravity") {
        hs.context_window = 1000000;
        hs.max_tokens = 65536;
    } else if (harness_id == "cursor") {
        hs.context_window = 200000;
        hs.max_tokens = 16384;
    } else if (harness_id == "grok" || harness_id == "xai") {
        hs.context_window = 256000;
        hs.max_tokens = 16384;
    } else if (harness_id == "opencode" || harness_id == "pi" || harness_id == "omp" ||
               harness_id == "droid" || harness_id == "devin" || harness_id == "kiro" ||
               harness_id == "copilot" || harness_id == "fx" || harness_id == "goose" ||
               harness_id == "auggie" || harness_id == "cline" || harness_id == "qwen-code" ||
               harness_id == "amp" || harness_id == "dsh") {
        hs.context_window = 256000;
        hs.max_tokens = 16384;
        hs.effort = "medium";
    } else if (harness_id == "vibe" || harness_id == "mistral") {
        hs.context_window = 256000;
        hs.max_tokens = 16384;
        hs.effort = "medium";
    } else if (harness_id == "hermes") {
        hs.context_window = 256000;
        hs.max_tokens = 16384;
        hs.effort = "medium";
    } else if (harness_id == "minimax") {
        hs.context_window = 1000000;
        hs.max_tokens = 16384;
        hs.effort = "medium";
    } else if (harness_id == "dashscope" || harness_id == "moonshot" || harness_id == "zai") {
        hs.context_window = 262144;
        hs.max_tokens = 16384;
        hs.effort = "medium";
    } else if (harness_id == "cohere" || harness_id == "perplexity" || harness_id == "bedrock") {
        hs.context_window = 200000;
        hs.max_tokens = 16384;
        hs.effort = "medium";
    } else if (harness_id == "deepseek") {
        hs.context_window = 128000;
        hs.max_tokens = 8192;
        hs.effort = "medium";
    } else if (harness_id == "ollama" || harness_id == "lmstudio" || harness_id == "llamacpp" ||
               harness_id == "vllm" || harness_id == "localai") {
        hs.context_window = 32768;
        hs.max_tokens = 8192;
        hs.effort = "medium";
    } else {
        // "native" / unknown
        hs.context_window = 200000;
        hs.max_tokens = 16384;
    }
    return hs;
}

uint64_t Config::default_context_window_for(std::string_view harness_id, std::string_view model_id) {
    if (!model_id.empty()) {
        std::string lo(model_id);
        for (char& c : lo) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

        auto has_token = [&](std::string_view tok) {
            size_t pos = 0;
            while ((pos = lo.find(tok, pos)) != std::string::npos) {
                const bool left_ok = (pos == 0) || !std::isalnum(static_cast<unsigned char>(lo[pos - 1]));
                const size_t end = pos + tok.size();
                const bool right_ok = (end == lo.size()) || !std::isalnum(static_cast<unsigned char>(lo[end]));
                if (left_ok && right_ok) return true;
                pos += 1;
            }
            return false;
        };
        if (has_token("1m") || lo.find("1000k") != std::string::npos) return 1000000;
        if (lo.find("900k") != std::string::npos) return 900000;
        if (lo.find("400k") != std::string::npos) return 400000;
        if (lo.find("256k") != std::string::npos) return 256000;
        if (lo.find("200k") != std::string::npos) return 200000;

        if (lo.find("ollama") != std::string::npos || lo.find("llamacpp") != std::string::npos ||
            lo.find("llama.cpp") != std::string::npos || lo.find("lmstudio") != std::string::npos ||
            lo.find("localai") != std::string::npos || lo.find("q4_k") != std::string::npos) {
            return 32768;
        }

        if (lo.find("gemini") != std::string::npos || lo.find("orchestrator") != std::string::npos) {
            return 1000000;
        }

        if (lo.find("claude") != std::string::npos || lo == "opus" || lo == "sonnet" ||
            lo == "fable" || lo == "haiku" || lo == "default") {
            if (lo.find("4-5") != std::string::npos || lo.find("4.5") != std::string::npos ||
                lo.find("20250514") != std::string::npos || lo.find("20250929") != std::string::npos ||
                lo.find("20251001") != std::string::npos || lo.find("20251101") != std::string::npos) {
                return 200000;
            }
            return 1000000;
        }

        if (lo.find("gpt-6") != std::string::npos || lo.find("gpt-5") != std::string::npos) {
            return 400000;
        }
        if (lo.find("gpt-4") != std::string::npos ||
            lo.find("o3") != std::string::npos || lo.find("o4") != std::string::npos) {
            return 200000;
        }

        if (lo.find("grok") != std::string::npos) return 256000;

        if (lo.find("mistral") != std::string::npos || lo.find("devstral") != std::string::npos ||
            lo.find("codestral") != std::string::npos) {
            return 256000;
        }

        if (lo.find("deepseek-v4") != std::string::npos || lo.find("glm-5") != std::string::npos ||
            lo.find("minimax") != std::string::npos) {
            return 1000000;
        }
        if (lo.find("glm-4") != std::string::npos) return 200000;
        if (lo.find("kimi") != std::string::npos || lo.find("qwen") != std::string::npos) {
            return 262144;
        }
        if (lo.find("deepseek") != std::string::npos) {
            return 128000;
        }
        if (lo.find("command-a") != std::string::npos || lo.find("command-r") != std::string::npos) {
            return 256000;
        }
        if (lo.find("sonar") != std::string::npos) {
            return 128000;
        }
        if (lo.find("doubao") != std::string::npos || lo.find("step-") != std::string::npos) {
            return 256000;
        }
    }
    return default_harness_settings(harness_id).context_window;
}

uint64_t Config::default_compact_at_for(std::string_view harness_id, std::string_view model_id) {
    // Synara-style: context capacity and auto-compaction threshold are distinct.
    // External harnesses handle auto-compact natively in Auto mode; for native API
    // fallback, keep the automatic compaction threshold conservative (never 800K/900K).
    const uint64_t win = default_context_window_for(harness_id, model_id);
    if (win <= 32768) return 28000;
    if (win <= 128000) return 110000;
    return 160000;
}

std::string Config::harness_display_name(std::string_view harness_id) {
    if (harness_id.empty() || harness_id == "native") return "GreenCode";
    if (const auto* h = find_harness(harness_id)) return h->label;
    if (const auto* p = find_api_provider(harness_id)) return p->label;
    std::string out(harness_id);
    if (!out.empty()) out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

void Config::load_model_context_cache(const std::filesystem::path& cache_file) {
    std::error_code ec;
    if (cache_file.empty() || !std::filesystem::exists(cache_file, ec) || ec) return;
    std::ifstream ifs(cache_file, std::ios::binary);
    if (!ifs.is_open()) return;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string data = ss.str();
    const size_t n = data.size();

    auto skip_ws = [&](size_t& p) {
        while (p < n && (data[p] == ' ' || data[p] == '\t' || data[p] == '\r' || data[p] == '\n')) ++p;
    };
    auto read_str = [&](size_t& p, std::string& out) -> bool {
        if (p >= n || data[p] != '"') return false;
        ++p;
        out.clear();
        while (p < n) {
            const char ch = data[p++];
            if (ch == '"') return true;
            if (ch == '\\' && p < n) {
                const char esc = data[p++];
                out.push_back(esc);
            } else {
                out.push_back(ch);
            }
        }
        return false;
    };
    auto record_ctx = [&](const std::string& raw_id, uint64_t ctx) {
        if (raw_id.empty() || ctx < 4096 || ctx > 10000000) return;
        std::string lo = raw_id;
        for (char& c : lo) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        auto put = [&](const std::string& key) {
            auto& slot = discovered_model_context_windows[key];
            if (ctx > slot) slot = ctx;
        };
        put(lo);
        const size_t slash = lo.rfind('/');
        if (slash != std::string::npos && slash + 1 < lo.size()) {
            put(lo.substr(slash + 1));
        }
    };

    std::string key;
    std::string val;
    std::string last_id;
    size_t p = 0;
    while (p < n) {
        if (data[p] != '"') {
            ++p;
            continue;
        }
        if (!read_str(p, key)) break;
        skip_ws(p);
        if (p >= n || data[p] != ':') continue;
        ++p;
        skip_ws(p);
        if (key == "models") {
            last_id.clear();
        } else if (key == "id" && p < n && data[p] == '"') {
            if (read_str(p, val)) last_id = val;
        } else if (key == "limit" && p < n && data[p] == '{') {
            ++p;
            int depth = 1;
            std::string lkey;
            while (p < n && depth > 0) {
                if (data[p] == '{') {
                    ++depth;
                    ++p;
                } else if (data[p] == '}') {
                    --depth;
                    ++p;
                } else if (data[p] == '"') {
                    if (!read_str(p, lkey)) break;
                    skip_ws(p);
                    if (depth == 1 && lkey == "context" && p < n && data[p] == ':') {
                        ++p;
                        skip_ws(p);
                        uint64_t num = 0;
                        bool any = false;
                        while (p < n && std::isdigit(static_cast<unsigned char>(data[p]))) {
                            num = num * 10 + static_cast<uint64_t>(data[p] - '0');
                            any = true;
                            ++p;
                        }
                        if (any) record_ctx(last_id, num);
                    }
                } else {
                    ++p;
                }
            }
        }
    }
}

void Config::load_backend_models(const std::filesystem::path& dir) {
    discovered_backend_models.clear();
    discovered_model_labels.clear();
    discovered_model_context_windows.clear();
    if (dir.empty()) return;

    std::error_code home_ec;
    if (const char* home = std::getenv("HOME"); home && *home) {
        const std::filesystem::path real_gc = std::filesystem::path(home) / ".greencode";
        if (dir.lexically_normal() == real_gc.lexically_normal() ||
            std::filesystem::equivalent(dir, real_gc, home_ec)) {
            if (!home_ec) {
                load_model_context_cache(std::filesystem::path(home) / ".cache/opencode/models.json");
                load_model_context_cache(std::filesystem::path(home) / ".local/share/opencode/models.json");
            }
        }
    }

    auto normalize_key = [](std::string_view k) -> std::string {
        if (k == "claude-code" || k == "claude_code") return "claude";
        return std::string(k);
    };

    std::error_code ec;

    // 1. Load official per-model display names from backend-options.json
    std::filesystem::path opt_path = dir / "backend-options.json";
    if (std::filesystem::exists(opt_path, ec) && !ec) {
        std::ifstream ifs(opt_path);
        if (ifs.is_open()) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            std::string err;
            auto parsed = Json::parse(ss.str(), &err);
            if (parsed && parsed->is_object()) {
                for (const auto& [raw_k, arr] : parsed->as_object()) {
                    if (!arr.is_array()) continue;
                    std::string key = normalize_key(raw_k);
                    for (const auto& opt_group : arr.as_array()) {
                        if (!opt_group.is_object()) continue;
                        std::string gid = opt_group.get_str("id");
                        std::string gcat = opt_group.get_str("category");
                        if (gid != "model" && gcat != "model") continue;
                        if (!opt_group.contains("options") || !opt_group["options"].is_array()) continue;
                        for (const auto& opt : opt_group["options"].as_array()) {
                            if (!opt.is_object()) continue;
                            std::string val = opt.get_str("value");
                            std::string nm = opt.get_str("name");
                            std::string desc = opt.get_str("description");
                            if (val.empty() || nm.empty()) continue;
                            if (val == "default" && !desc.empty()) {
                                nm = "Default (" + desc + ")";
                            }
                            discovered_model_labels[key + "/" + val] = nm;
                        }
                    }
                }
            }
        }
    }

    // 2. Load discovered model lists from backend-models.json
    std::filesystem::path bm_path = dir / "backend-models.json";
    if (!std::filesystem::exists(bm_path, ec) || ec) return;

    std::ifstream ifs(bm_path);
    if (!ifs.is_open()) return;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    std::string err;
    auto parsed = Json::parse(ss.str(), &err);
    if (!parsed || !parsed->is_object()) return;

    auto add_list = [&](const std::string& raw_key, const Json& arr) {
        if (!arr.is_array()) return;
        std::string key = normalize_key(raw_key);
        auto& dst = discovered_backend_models[key];
        for (const auto& item : arr.as_array()) {
            if (!item.is_string() || item.as_string().empty()) continue;
            const std::string& m = item.as_string();
            // Skip redundant bare "default" alias when concrete models exist
            if (m == "default" && arr.as_array().size() > 1) continue;
            if (std::find(dst.begin(), dst.end(), m) == dst.end()) {
                dst.push_back(m);
            }
        }
    };

    for (const auto& [k, v] : parsed->as_object()) {
        if (k == "_projects") continue;
        add_list(k, v);
    }
    if (parsed->contains("_projects") && (*parsed)["_projects"].is_object()) {
        for (const auto& [proj, pval] : (*parsed)["_projects"].as_object()) {
            (void)proj;
            if (!pval.is_object()) continue;
            for (const auto& [k, v] : pval.as_object()) {
                std::string nk = normalize_key(k);
                if (discovered_backend_models[nk].empty()) {
                    add_list(k, v);
                }
            }
        }
    }
}

std::string Config::model_display_name(std::string_view backend_id, std::string_view model_id) const {
    if (backend_id.empty() || model_id.empty()) return {};
    std::string key = std::string(backend_id) + "/" + std::string(model_id);
    auto it = discovered_model_labels.find(key);
    if (it != discovered_model_labels.end()) return it->second;
    return {};
}

std::string nearest_effort(const std::vector<std::string>& offered, std::string_view wanted) {
    static constexpr std::string_view kOrder[] = {"minimal", "low", "medium", "high", "xhigh", "max", "ultra"};
    const auto end = std::end(kOrder);
    const auto at = std::find(std::begin(kOrder), end, wanted);
    if (at == end) return {};
    auto offers = [&](std::string_view level) {
        return std::find(offered.begin(), offered.end(), level) != offered.end();
    };
    for (auto it = at;; --it) {
        if (offers(*it)) return std::string(*it);
        if (it == std::begin(kOrder)) break;
    }
    for (auto it = at; it != end; ++it)
        if (offers(*it)) return std::string(*it);
    return {};
}

const std::vector<SubagentRole>& subagent_roles() {
    static const std::vector<SubagentRole> kRoles = {
        {"task", "Implementation", "実装", "implements a change: writes code and tests, runs them",
         "Implement exactly what is asked and check that it works."},
        {"sonic", "Small edits", "軽い修正", "small mechanical edits that need no judgement",
         "Make exactly the edits asked for, nothing else."},
        {"scout", "Research", "調査", "finds and explains things in the code; changes nothing",
         "Look things up and report the facts with file paths. Do not change any file."},
        {"reviewer", "Review", "レビュー", "checks a finished change for mistakes; changes nothing",
         "Review the change and report real problems with file and line. Do not change any file."},
    };
    return kRoles;
}

const SubagentRole* find_subagent_role(std::string_view id) {
    for (const SubagentRole& role : subagent_roles())
        if (id == role.id) return &role;
    return nullptr;
}

bool Config::can_orchestrate(std::string_view backend) const {
    if (backend.empty() || backend == "native" || backend == "claude" || backend == "codex") return true;
    // The other one-shot CLIs take no tools from outside.
    return std::any_of(backends.begin(), backends.end(), [&](const BackendCfg& b) {
        return b.name == backend && b.protocol == ExternalProtocol::Acp;
    });
}

SubagentChoice Config::subagent_choice(std::string_view role) const {
    std::string spec;
    if (const auto it = subagent_models.find(std::string(role)); it != subagent_models.end()) spec = it->second;
    else if (role == "task") spec = subagent_model.value_or("");
    // Model ids may contain ':' themselves ("qwen:7b"), so only a known level counts as one.
    if (const size_t colon = spec.rfind(':'); colon != std::string::npos)
        for (const char* level : kEffortLevels)
            if (spec.compare(colon + 1, std::string::npos, level) == 0) return {spec.substr(0, colon), level};
    return {spec, {}};
}

SubagentChoice Config::effective_subagent(std::string_view role) const {
    SubagentChoice own = subagent_choice(role);
    return own.model.empty() ? subagent_choice("task") : own;
}

void Config::set_subagent(const std::string& role, const SubagentChoice& choice) {
    if (role == "task") subagent_model.reset();
    if (choice.model.empty()) subagent_models.erase(role);
    else subagent_models[role] = choice.model + (choice.effort.empty() ? "" : ":" + choice.effort);
}

TokenSavingPresetSummary Config::apply_token_saving_preset(
    const std::function<bool(std::string_view provider)>& is_provider_ready) {
    auto lower = [](std::string_view s) {
        std::string out(s);
        for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return out;
    };
    auto is_local_prov = [](std::string_view prov) {
        return prov == "ollama" || prov == "lmstudio" || prov == "llamacpp" ||
               prov == "vllm" || prov == "localai";
    };
    auto is_ready = [&](std::string_view spec) -> bool {
        if (spec.empty()) return false;
        if (auto bs = backend_spec(spec)) {
            for (const auto& b : backends) {
                if (b.name == bs->first) return b.available && b.enabled;
            }
            return false;
        }
        const size_t slash = spec.find('/');
        if (slash == std::string_view::npos) return false;
        const std::string_view prov = spec.substr(0, slash);
        if (is_local_prov(prov)) return true;
        return is_provider_ready && is_provider_ready(prov);
    };
    auto is_heavy = [&](std::string_view spec) -> bool {
        const std::string lo = lower(spec);
        for (const char* kw : {"opus", "gpt-6", "o3", "large", "pro", "max", "orchestrator"}) {
            if (lo.find(kw) != std::string::npos) return true;
        }
        return false;
    };

    // Never touch the main model (`model` / `new_thread_model`), context_files, or rules_enabled.
    orchestration = true;
    old_read_previews = true;
    compaction_enabled = true;
    compaction_method = "snap";
    if (compact_at == 0 || compact_at > 100000) compact_at = 100000;
    if (!effort.has_value() || *effort == "high" || *effort == "xhigh" || *effort == "max") {
        effort = "medium";
    }

    std::vector<std::string> ready;
    for (const auto& spec : models_for_harness("all")) {
        if (is_ready(spec)) ready.push_back(spec);
    }

    std::string main_prefix;
    if (const size_t slash = thread_model().find('/'); slash != std::string::npos) {
        main_prefix = thread_model().substr(0, slash + 1);
    }

    auto pick_best = [&](std::initializer_list<const char*> keywords) -> std::string {
        if (!main_prefix.empty()) {
            for (const char* kw : keywords) {
                for (const auto& cand : ready) {
                    if (cand.starts_with(main_prefix) && lower(cand).find(kw) != std::string::npos) {
                        return cand;
                    }
                }
            }
        }
        for (const char* kw : keywords) {
            for (const auto& cand : ready) {
                if (lower(cand).find(kw) != std::string::npos) return cand;
            }
        }
        for (const auto& cand : ready) {
            if (!is_heavy(cand)) return cand;
        }
        return {};
    };

    auto format_spec = [](const SubagentChoice& c) -> std::string {
        if (c.model.empty()) return {};
        return c.effort.empty() ? c.model : (c.model + ":" + c.effort);
    };

    static constexpr std::initializer_list<const char*> kBalancedCoder = {
        "sonnet", "haiku", "mini", "flash", "luna", "neon", "devstral"};
    static constexpr std::initializer_list<const char*> kLightFast = {
        "haiku", "mini", "flash", "luna", "carbon", "neon", "small", "lite"};

    // Keep an existing ready non-heavy implementation model (just cap high/xhigh/max effort to medium).
    SubagentChoice task_choice = subagent_choice("task");
    if (!task_choice.model.empty() && is_ready(task_choice.model) && !is_heavy(task_choice.model)) {
        if (task_choice.effort.empty() || task_choice.effort == "high" ||
            task_choice.effort == "xhigh" || task_choice.effort == "max") {
            task_choice.effort = "medium";
        }
    } else {
        std::string picked = pick_best(kBalancedCoder);
        if (!picked.empty()) task_choice = {picked, "medium"};
    }
    if (!task_choice.model.empty()) set_subagent("task", task_choice);

    const std::string fast = pick_best(kLightFast);
    const std::string review_model = !fast.empty() ? fast : pick_best(kBalancedCoder);
    SubagentChoice sonic_choice = fast.empty() ? subagent_choice("sonic") : SubagentChoice{fast, "low"};
    SubagentChoice scout_choice = fast.empty() ? subagent_choice("scout") : SubagentChoice{fast, "low"};
    SubagentChoice reviewer_choice =
        review_model.empty() ? subagent_choice("reviewer") : SubagentChoice{review_model, "low"};

    if (!fast.empty()) {
        set_subagent("sonic", sonic_choice);
        set_subagent("scout", scout_choice);
    }
    if (!review_model.empty()) {
        set_subagent("reviewer", reviewer_choice);
    }

    TokenSavingPresetSummary summary;
    summary.task_spec = format_spec(subagent_choice("task"));
    summary.sonic_spec = format_spec(subagent_choice("sonic"));
    summary.scout_spec = format_spec(subagent_choice("scout"));
    summary.reviewer_spec = format_spec(subagent_choice("reviewer"));
    summary.compact_at = compact_at;
    summary.compaction_method = compaction_method;
    summary.effort = effort.value_or("");
    return summary;
}

HarnessSettings Config::effective_harness(std::string_view harness_id) const {
    std::string key = harness_id.empty() ? "native" : std::string(harness_id);
    HarnessSettings base = default_harness_settings(key);
    auto it = harness_settings.find(key);
    if (it != harness_settings.end()) {
        const HarnessSettings& ov = it->second;
        if (ov.effort.has_value()) base.effort = ov.effort;
        if (ov.max_tokens > 0) base.max_tokens = ov.max_tokens;
        if (ov.context_window > 0) base.context_window = ov.context_window;
        base.compaction_enabled = ov.compaction_enabled;
        base.auto_compact_mode = ov.auto_compact_mode;
        if (!ov.auto_compact_mode && ov.compact_at > 0) {
            base.compact_at = ov.compact_at;
        }
    }
    return base;
}

uint64_t Config::effective_context_window(std::string_view harness_id, std::string_view model_id) const {
    HarnessSettings hs = effective_harness(harness_id);
    if (hs.compaction_enabled && !hs.auto_compact_mode && hs.compact_at > 0) {
        return hs.compact_at;
    }
    if (!model_id.empty() && !discovered_model_context_windows.empty()) {
        auto to_lo = [](std::string_view s) {
            std::string out(s);
            for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return out;
        };
        const std::string mlo = to_lo(model_id);
        if (auto it = discovered_model_context_windows.find(mlo);
            it != discovered_model_context_windows.end()) {
            return it->second;
        }
        if (!harness_id.empty()) {
            const std::string qualified = to_lo(harness_id) + "/" + mlo;
            if (auto it = discovered_model_context_windows.find(qualified);
                it != discovered_model_context_windows.end()) {
                return it->second;
            }
        }
        const size_t slash = mlo.rfind('/');
        if (slash != std::string::npos && slash + 1 < mlo.size()) {
            if (auto it = discovered_model_context_windows.find(mlo.substr(slash + 1));
                it != discovered_model_context_windows.end()) {
                return it->second;
            }
        }
    }
    return default_context_window_for(harness_id, model_id);
}

uint64_t Config::effective_compact_at(std::string_view harness_id, std::string_view model_id) const {
    HarnessSettings hs = effective_harness(harness_id);
    if (!hs.compaction_enabled) return 0;
    if (hs.auto_compact_mode || hs.compact_at == 0) {
        return default_compact_at_for(harness_id, model_id);
    }
    return hs.compact_at;
}

uint32_t Config::effective_max_tokens(std::string_view harness_id) const {
    HarnessSettings hs = effective_harness(harness_id);
    return hs.max_tokens > 0 ? hs.max_tokens : max_tokens;
}

std::optional<std::string> Config::effective_effort(std::string_view harness_id) const {
    // What the user picked wins; harness settings only fill in for "Default".
    if (effort.has_value()) return effort;
    auto it = harness_settings.find(std::string(harness_id));
    if (it != harness_settings.end() && it->second.effort.has_value()) {
        return it->second.effort;
    }
    return default_harness_settings(harness_id).effort;
}

std::vector<std::string> Config::models_for_harness(std::string_view harness_id) const {
    std::vector<std::string> all = all_picker_models();
    auto append_unique = [](std::vector<std::string>& dst, const std::string& v) {
        if (std::find(dst.begin(), dst.end(), v) == dst.end()) dst.push_back(v);
    };

    auto append_backend_models = [&](std::vector<std::string>& dst, const std::string& bname) {
        size_t before = dst.size();
        auto dit = discovered_backend_models.find(bname);
        if (dit != discovered_backend_models.end()) {
            for (const auto& m : dit->second) {
                append_unique(dst, bname + "/" + m);
            }
        }
        for (const auto& b : backends) {
            if (b.name == bname && b.available && b.enabled) {
                for (const auto& m : b.extra_models) {
                    append_unique(dst, bname + "/" + m);
                }
                if (dst.size() == before) {
                    append_unique(dst, bname);
                }
                break;
            }
        }
    };

    if (harness_id == "favorites") {
        std::vector<std::string> out;
        for (const auto& fav : favorite_models) append_unique(out, fav);
        return out;
    }

    if (harness_id.empty() || harness_id == "all" || harness_id == "native") {
        std::vector<std::string> out = all;
        for (const auto& b : backends) {
            if (b.available && b.enabled) {
                append_backend_models(out, b.name);
            }
        }
        return out;
    }

    auto matches_prefix = [](std::string_view spec, std::string_view prefix) {
        auto slash = spec.find('/');
        if (slash == std::string_view::npos) return spec == prefix;
        return spec.substr(0, slash) == prefix;
    };

    std::vector<std::string> out;
    // Include this backend's own discovered/extra models (or bare backend if none)
    std::string backend_key(harness_id);
    if (backend_key == "google") backend_key = "gemini";
    for (const auto& b : backends) {
        if (b.name == backend_key && b.available && b.enabled) {
            append_backend_models(out, b.name);
            break;
        }
    }

    for (const auto& m : all) {
        bool match = matches_prefix(m, harness_id);
        if (!match && (harness_id == "claude" || harness_id == "anthropic")) {
            match = matches_prefix(m, "anthropic") || matches_prefix(m, "claude");
        } else if (!match && (harness_id == "codex" || harness_id == "openai")) {
            match = matches_prefix(m, "openai") || matches_prefix(m, "codex");
        } else if (!match && (harness_id == "google" || harness_id == "gemini")) {
            match = matches_prefix(m, "google") || matches_prefix(m, "gemini");
        } else if (!match && (harness_id == "vibe" || harness_id == "mistral")) {
            match = matches_prefix(m, "mistral") || matches_prefix(m, "vibe");
        } else if (!match && (harness_id == "grok" || harness_id == "xai")) {
            match = matches_prefix(m, "xai") || matches_prefix(m, "grok");
        }
        // Note: "antigravity" is an independent ACP harness — do NOT hijack "google/*" direct API models.
        if (match) append_unique(out, m);
    }

    return out;
}

}  // namespace greencode
