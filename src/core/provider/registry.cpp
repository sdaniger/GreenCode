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
        if (provider_name == "anthropic") {
            pcfg.wire = WireKind::Anthropic;
            pcfg.base_url = "https://api.anthropic.com";
            pcfg.api_key_env = "ANTHROPIC_API_KEY";
        } else if (provider_name == "openai") {
            pcfg.wire = WireKind::OpenAI;
            pcfg.base_url = "https://api.openai.com/v1";
            pcfg.api_key_env = "OPENAI_API_KEY";
        } else if (provider_name == "mistral") {
            pcfg.wire = WireKind::Mistral;
            pcfg.base_url = "https://api.mistral.ai/v1";
            pcfg.api_key_env = "MISTRAL_API_KEY";
        } else if (provider_name == "google" || provider_name == "gemini") {
            pcfg.wire = WireKind::Gemini;
            pcfg.base_url = "https://generativelanguage.googleapis.com/v1beta";
            pcfg.api_key_env = "GEMINI_API_KEY";
        } else if (provider_name == "openrouter") {
            pcfg.wire = WireKind::OpenAI;
            pcfg.base_url = "https://openrouter.ai/api/v1";
            pcfg.api_key_env = "OPENROUTER_API_KEY";
        } else if (provider_name == "groq") {
            pcfg.wire = WireKind::OpenAI;
            pcfg.base_url = "https://api.groq.com/openai/v1";
            pcfg.api_key_env = "GROQ_API_KEY";
        } else if (provider_name == "deepseek") {
            pcfg.wire = WireKind::OpenAI;
            pcfg.base_url = "https://api.deepseek.com/v1";
            pcfg.api_key_env = "DEEPSEEK_API_KEY";
        } else if (provider_name == "ollama") {
            pcfg.wire = WireKind::OpenAI;
            pcfg.base_url = "http://localhost:11434/v1";
            pcfg.api_key = "ollama";
        } else {
            return Result<std::unique_ptr<IProvider>>::failure(
                "unknown provider: " + provider_name);
        }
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

        if (backend_name == "vibe") {
            effective.protocol = ExternalProtocol::CliStream;
            effective.command = {"vibe"};
        } else if (backend_name == "claude") {
            effective.protocol = ExternalProtocol::CliStream;
            effective.command = {"claude"};
        } else if (backend_name == "codex") {
            effective.protocol = ExternalProtocol::CliStream;
            effective.command = {"codex"};
        } else if (backend_name == "pi") {
            effective.protocol = ExternalProtocol::Pi;
            effective.command = {"pi"};
        } else if (backend_name == "opencode") {
            effective.protocol = ExternalProtocol::CliStream;
            effective.command = {"opencode"};
        } else if (backend_name == "hermes") {
            effective.protocol = ExternalProtocol::CliStream;
            effective.command = {"hermes"};
        } else {
            return Result<std::unique_ptr<IBackend>>::failure(
                "unknown backend: " + std::string(backend_name));
        }
    }

    if (!effective.enabled) {
        return Result<std::unique_ptr<IBackend>>::failure(
            "backend '" + std::string(backend_name) + "' is disabled");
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
