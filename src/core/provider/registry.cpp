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

    if (const ApiProviderDef* def = find_api_provider(cfg.name)) {
        if (def->env && def->env[0] != '\0') {
            if (const char* val = std::getenv(def->env)) {
                if (val[0] != '\0') return std::string(val);
            }
        }
        if (def->alt_env && def->alt_env[0] != '\0') {
            if (const char* val = std::getenv(def->alt_env)) {
                if (val[0] != '\0') return std::string(val);
            }
        }
    }

    Config tmp_cfg;
    tmp_cfg.providers[cfg.name] = cfg;
    auto secret = AuthStore::resolve_secret(cfg.name, tmp_cfg);
    if (secret.has_value()) return *secret;

    return "";
}

std::map<std::string, std::string> base_headers(const ProviderCfg& cfg) {
    return cfg.headers;
}

bool is_local_base_url(std::string_view base_url) {
    return base_url.find("://localhost") != std::string_view::npos ||
           base_url.find("://127.0.0.1") != std::string_view::npos ||
           base_url.find("://[::1]") != std::string_view::npos;
}

bool has_placeholder_base_url(std::string_view base_url) {
    return base_url.find("YOUR-RESOURCE") != std::string_view::npos ||
           base_url.find("/PROJECT/") != std::string_view::npos ||
           base_url.find("/ACCOUNT/") != std::string_view::npos ||
           base_url.find("/GATEWAY/") != std::string_view::npos;
}

std::string apply_openai_compat_request(const ProviderCfg& cfg,
                                        std::string_view endpoint_path,
                                        const std::string& key,
                                        std::map<std::string, std::string>& headers) {
    std::string base = effective_base_url(cfg);
    std::string query;
    if (const size_t q = base.find('?'); q != std::string::npos) {
        query = base.substr(q);
        base.resize(q);
    }
    while (!base.empty() && base.back() == '/') base.pop_back();

    std::string url = base;
    if (!endpoint_path.empty()) {
        if (endpoint_path.front() != '/') url.push_back('/');
        url.append(endpoint_path);
    }
    if (!query.empty()) url.append(query);

    const bool is_azure = (cfg.name == "azure") ||
                          base.find(".openai.azure.com") != std::string::npos ||
                          base.find(".services.ai.azure.com") != std::string::npos;
    const bool is_openrouter = (cfg.name == "openrouter") ||
                               base.find("openrouter.ai") != std::string::npos;

    if (!key.empty()) {
        if (is_azure) {
            headers["api-key"] = key;
        }
        headers["Authorization"] = "Bearer " + key;
    }
    if (is_openrouter) {
        if (!headers.count("HTTP-Referer")) headers["HTTP-Referer"] = "https://greencode.dev";
        if (!headers.count("X-Title")) headers["X-Title"] = "GreenCode";
    }
    return url;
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
    if (model.rfind("command-", 0) == 0) return {"cohere", model};
    if (model.rfind("sonar", 0) == 0) return {"perplexity", model};
    if (model.rfind("minimax-", 0) == 0 || model.rfind("abab", 0) == 0) return {"minimax", model};
    if (model.rfind("doubao-", 0) == 0) return {"volcengine", model};
    if (model.rfind("step-", 0) == 0) return {"stepfun", model};
    if (model.rfind("baichuan", 0) == 0) return {"baichuan", model};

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
    ProviderCfg pcfg;
    auto it = cfg.providers.find(std::string(provider_name));
    if (it != cfg.providers.end()) {
        pcfg = it->second;
        if (pcfg.name.empty()) pcfg.name = it->first;
        if (pcfg.base_url.empty()) {
            if (const ApiProviderDef* def = find_api_provider(provider_name)) {
                pcfg.base_url = def->base_url;
            }
        }
    } else if (const ApiProviderDef* def = find_api_provider(provider_name)) {
        pcfg.name = def->name;
        pcfg.wire = def->wire;
        pcfg.base_url = def->base_url;
        pcfg.api_key_env = def->env;
        pcfg.enabled = true;
    } else {
        return R::failure("unknown provider: " + std::string(provider_name));
    }

    if (!pcfg.enabled) return R::failure(pcfg.name + ": provider is disabled");

    const std::string key = provider::detail::resolve_api_key(pcfg);
    const bool local = provider::detail::is_local_base_url(provider::detail::effective_base_url(pcfg));
    const ApiProviderDef* def = find_api_provider(pcfg.name);
    const bool key_optional = pcfg.api_key_env.empty() && ((def && def->env[0] == '\0') || local);
    if (key.empty() && !key_optional) return R::failure(pcfg.name + ": not signed in");

    std::string base = provider::detail::effective_base_url(pcfg);
    if (provider::detail::has_placeholder_base_url(base)) {
        return R::failure(pcfg.name + ": configure your Base URL in Settings -> Providers");
    }
    while (!base.empty() && base.back() == '/') base.pop_back();

    std::map<std::string, std::string> headers = provider::detail::base_headers(pcfg);
    std::string url;
    switch (pcfg.wire) {
        case WireKind::Anthropic:
            url = provider::detail::anthropic_root(pcfg.base_url) + "/v1/models?limit=1000";
            provider::detail::add_anthropic_auth(headers, key);
            break;
        case WireKind::Gemini:
            url = base + "/models?pageSize=1000";
            if (!key.empty()) headers["x-goog-api-key"] = key;
            break;
        default:
            url = provider::detail::apply_openai_compat_request(pcfg, "/models", key, headers);
            break;
    }
    const int timeout_ms = local ? 1500 : 10000;
    const HttpResponse resp = HttpClient::get(url, headers, timeout_ms);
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
