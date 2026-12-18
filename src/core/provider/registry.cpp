#include <algorithm>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "greencode/core/auth.hpp"
#include "greencode/core/config.hpp"
#include "greencode/core/provider.hpp"
#include "internal.hpp"

namespace greencode {

namespace provider::detail {

std::string effective_base_url(const ProviderCfg& cfg) {
    if (!cfg.base_url.empty()) return cfg.base_url;
    switch (cfg.wire) {
        case WireKind::Anthropic:
            return "https://api.anthropic.com";
        case WireKind::OpenAI:
        case WireKind::Responses:
            return "https://api.openai.com/v1";
        case WireKind::Mistral:
            return "https://api.mistral.ai/v1";
        case WireKind::Gemini:
            return "https://generativelanguage.googleapis.com/v1beta";
        case WireKind::Bedrock:
            return "";
    }
    return "";
}

std::string resolve_api_key(const ProviderCfg& cfg) {
    if (!cfg.api_key.empty()) return cfg.api_key;

    if (!cfg.api_key_env.empty()) {
        if (const char* val = std::getenv(cfg.api_key_env.c_str())) {
            if (val[0] != '\0') return std::string(val);
        }
    }

    const std::string& name = cfg.name;
    const char* env_vars[] = {nullptr, nullptr, nullptr};
    if (name == "anthropic" || name == "claude") {
        env_vars[0] = "ANTHROPIC_API_KEY";
        env_vars[1] = "CLAUDE_API_KEY";
    } else if (name == "openai") {
        env_vars[0] = "OPENAI_API_KEY";
    } else if (name == "mistral") {
        env_vars[0] = "MISTRAL_API_KEY";
    } else if (name == "google" || name == "gemini") {
        env_vars[0] = "GEMINI_API_KEY";
        env_vars[1] = "GOOGLE_API_KEY";
    } else if (name == "openrouter") {
        env_vars[0] = "OPENROUTER_API_KEY";
    } else if (name == "groq") {
        env_vars[0] = "GROQ_API_KEY";
    } else if (name == "deepseek") {
        env_vars[0] = "DEEPSEEK_API_KEY";
    }

    for (const char* var : env_vars) {
        if (var && var[0] != '\0') {
            if (const char* val = std::getenv(var)) {
                if (val[0] != '\0') return std::string(val);
            }
        }
    }

    Config tmp_cfg;
    tmp_cfg.providers[name] = cfg;
    auto secret = AuthStore::resolve_secret(name, tmp_cfg);
    if (secret.has_value()) return *secret;

    return "";
}

std::map<std::string, std::string> base_headers(const ProviderCfg& cfg) {
    return cfg.headers;
}

}  // namespace provider::detail

// ---------------------------------------------------------------------------
// ProviderRegistry
// ---------------------------------------------------------------------------

std::pair<std::string, std::string> ProviderRegistry::split_model_spec(std::string_view spec) {
    const auto slash = spec.find('/');
    if (slash != std::string_view::npos) {
        return {std::string(spec.substr(0, slash)), std::string(spec.substr(slash + 1))};
    }

    const std::string model(spec);

    if (model.rfind("claude-", 0) == 0) {
        return {"anthropic", model};
    }
    if (model.rfind("gpt-", 0) == 0 || model.rfind("o1-", 0) == 0 ||
        model.rfind("o3-", 0) == 0 || model.rfind("o4-", 0) == 0 ||
        model.rfind("chatgpt-", 0) == 0) {
        return {"openai", model};
    }
    if (model.rfind("mistral-", 0) == 0 || model.rfind("devstral-", 0) == 0 ||
        model.rfind("codestral-", 0) == 0 || model.rfind("magistral-", 0) == 0 ||
        model.rfind("pixtral-", 0) == 0 || model.rfind("ministral-", 0) == 0) {
        return {"mistral", model};
    }
    if (model.rfind("gemini-", 0) == 0) {
        return {"google", model};
    }
    if (model.rfind("deepseek-", 0) == 0) {
        return {"deepseek", model};
    }
    if (model.rfind("grok-", 0) == 0) return {"xai", model};
    if (model.rfind("kimi-", 0) == 0) return {"moonshot", model};
    if (model.rfind("glm-", 0) == 0) return {"zai", model};
    if (model.rfind("qwen-", 0) == 0 || model.rfind("qwq-", 0) == 0 ||
        model.rfind("qvq-", 0) == 0) {
        return {"openrouter", model};
    }
    if (model.rfind("llama-", 0) == 0 || model.rfind("mixtral-", 0) == 0) {
        return {"groq", model};
    }

    return {"openai", model};
}

Result<std::unique_ptr<IProvider>> ProviderRegistry::create_provider(
    const Config& cfg,
    std::string_view model_spec) {
    auto [provider_name, model] = split_model_spec(model_spec);

    ProviderCfg pcfg;
    auto it = cfg.providers.find(provider_name);
    if (it != cfg.providers.end()) {
        pcfg = it->second;
    } else {
        pcfg.name = provider_name;
        const ApiProviderDef* def = find_api_provider(provider_name);
        if (!def) {
            return Result<std::unique_ptr<IProvider>>::failure(
                "unknown provider: " + provider_name);
        }
        pcfg.wire = def->wire;
        pcfg.base_url = def->base_url;
        pcfg.api_key_env = def->env;
        if (pcfg.api_key_env.empty()) pcfg.api_key = provider_name;  // local servers ignore the key
    }

    if (!pcfg.enabled) {
        return Result<std::unique_ptr<IProvider>>::failure(
            "provider '" + provider_name + "' is disabled");
    }

    std::unique_ptr<IProvider> provider;
    switch (pcfg.wire) {
        case WireKind::Anthropic:
            provider = provider::detail::make_anthropic_provider(pcfg);
            break;
        case WireKind::OpenAI:
        case WireKind::Responses:
            provider = provider::detail::make_openai_provider(pcfg);
            break;
        case WireKind::Mistral:
            provider = provider::detail::make_mistral_provider(pcfg);
            break;
        case WireKind::Gemini:
            provider = provider::detail::make_gemini_provider(pcfg);
            break;
        case WireKind::Bedrock:
            return Result<std::unique_ptr<IProvider>>::failure(
                "Bedrock wire format not yet implemented");
    }

    if (!provider) {
        return Result<std::unique_ptr<IProvider>>::failure(
            "failed to create provider for wire kind");
    }

    return Result<std::unique_ptr<IProvider>>::success(std::move(provider));
}

Result<std::vector<std::string>> ProviderRegistry::list_models(const Config& cfg,
                                                               std::string_view provider_name) {
    using R = Result<std::vector<std::string>>;
    auto it = cfg.providers.find(std::string(provider_name));
    if (it == cfg.providers.end()) return R::failure("unknown provider: " + std::string(provider_name));
    ProviderCfg pcfg = it->second;
    if (pcfg.name.empty()) pcfg.name = it->first;
    const std::string key = provider::detail::resolve_api_key(pcfg);
    if (key.empty() && !pcfg.api_key_env.empty()) return R::failure(pcfg.name + ": not signed in");

    std::map<std::string, std::string> headers = provider::detail::base_headers(pcfg);
    std::string base = provider::detail::effective_base_url(pcfg);
    while (!base.empty() && base.back() == '/') base.pop_back();
    std::string url;
    switch (pcfg.wire) {
        case WireKind::Anthropic:
            url = provider::detail::anthropic_root(pcfg.base_url) + "/v1/models?limit=1000";
            provider::detail::add_anthropic_auth(headers, key);
            break;
        case WireKind::Gemini:
            url = base + "/models?pageSize=1000";
            headers["x-goog-api-key"] = key;
            break;
        default:
            url = base + "/models";
            headers["Authorization"] = "Bearer " + key;
            break;
    }
    const HttpResponse resp = HttpClient::get(url, headers, 10000);
    if (!resp.error.empty()) return R::failure(pcfg.name + ": " + resp.error);
    if (resp.status >= 400) return R::failure(pcfg.name + ": HTTP " + std::to_string(resp.status));
    const auto body = Json::parse(resp.body);
    if (!body) return R::failure(pcfg.name + ": unexpected /models reply");

    // {"data": [...]} (OpenAI, Anthropic, Mistral), {"models": [...]} (Gemini), or a bare array.
    const Json& root = *body;
    const Json& list = root.is_array() ? root : root["data"].is_array() ? root["data"] : root["models"];
    std::vector<std::string> ids;
    for (const Json& m : list.as_array()) {
        // Skip embedding/OCR/etc. entries when the provider says what a model can do.
        const Json& caps = m["capabilities"];
        if (caps.is_object() && caps.contains("completion_chat") && !caps.get_bool("completion_chat"))
            continue;
        const Json& methods = m["supportedGenerationMethods"];
        if (methods.is_array() &&
            std::find(methods.as_array().begin(), methods.as_array().end(), Json("generateContent")) ==
                methods.as_array().end())
            continue;
        std::string id = m.get_str("id");
        if (id.empty()) id = m.get_str("name");
        if (id.rfind("models/", 0) == 0) id.erase(0, 7);
        if (!id.empty()) ids.push_back(std::move(id));
    }
    return R::success(std::move(ids));
}

Result<std::unique_ptr<IBackend>> ProviderRegistry::create_external_backend(
    const Config& cfg,
    std::string_view backend_name) {
    const BackendCfg* bcfg = nullptr;
    for (const auto& b : cfg.backends) {
        if (b.name == backend_name) {
            bcfg = &b;
            break;
        }
    }

    BackendCfg effective;
    if (bcfg) {
        effective = *bcfg;
    } else {
        effective.name = std::string(backend_name);
        effective.enabled = true;

        const HarnessDef* def = find_harness(backend_name);
        if (!def) {
            return Result<std::unique_ptr<IBackend>>::failure(
                "unknown backend: " + std::string(backend_name));
        }
        effective.protocol = def->protocol;
        effective.command = def->command;
    }

    if (!effective.enabled) {
        return Result<std::unique_ptr<IBackend>>::failure(
            "backend '" + std::string(backend_name) + "' is disabled");
    }

    // Upgrade stale single-word ACP commands from older config.toml files
    // (e.g. ["vibe"] -> ["vibe-acp"], ["opencode"] -> ["opencode", "acp"]).
    if (effective.protocol == ExternalProtocol::Acp) {
        if (const HarnessDef* def = find_harness(backend_name)) {
            if (!def->command.empty() && effective.command.size() == 1 &&
                effective.command[0] == std::string(backend_name) &&
                def->command != effective.command) {
                effective.command = def->command;
            }
        }
    }

    // Synara-style Auto-compact delegation:
    // - In Auto mode: leave compaction completely to the harness's own native setting.
    // - In explicit override mode (e.g. 200K / 400K / 1M) or Off: pass override env to Claude Code.
    if (backend_name == "claude") {
        const HarnessSettings hs = cfg.effective_harness("claude");
        if (!hs.compaction_enabled) {
            if (effective.env.find("DISABLE_AUTO_COMPACT") == effective.env.end()) {
                effective.env["DISABLE_AUTO_COMPACT"] = "1";
            }
        } else if (!hs.auto_compact_mode && hs.compact_at > 0 && hs.compact_at < 1000000) {
            if (effective.env.find("CLAUDE_AUTOCOMPACT_PCT_OVERRIDE") == effective.env.end()) {
                uint64_t pct = (hs.compact_at * 100) / 1000000;
                if (pct < 5) pct = 5;
                if (pct > 95) pct = 95;
                effective.env["CLAUDE_AUTOCOMPACT_PCT_OVERRIDE"] = std::to_string(pct);
            }
        }
    }

    std::unique_ptr<IBackend> backend;
    switch (effective.protocol) {
        case ExternalProtocol::Acp:
            backend = provider::detail::make_acp_backend(effective);
            break;
        case ExternalProtocol::Native:
        case ExternalProtocol::Pi:
        case ExternalProtocol::CliStream:
            backend = provider::detail::make_external_cli_backend(effective);
            break;
    }

    if (!backend) {
        return Result<std::unique_ptr<IBackend>>::failure(
            "failed to create backend for protocol");
    }

    return Result<std::unique_ptr<IBackend>>::success(std::move(backend));
}

}  // namespace greencode
