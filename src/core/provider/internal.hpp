#pragma once

#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "greencode/core/config.hpp"
#include "greencode/core/provider.hpp"

namespace greencode::provider::detail {

// Factory functions implemented by each provider translation unit.
// registry.cpp dispatches to these based on WireKind / backend name.

std::unique_ptr<IProvider> make_anthropic_provider(const ProviderCfg& cfg);
std::unique_ptr<IProvider> make_openai_provider(const ProviderCfg& cfg);
std::unique_ptr<IProvider> make_mistral_provider(const ProviderCfg& cfg);
std::unique_ptr<IProvider> make_gemini_provider(const ProviderCfg& cfg);

std::unique_ptr<IBackend> make_acp_backend(const BackendCfg& cfg);
std::unique_ptr<IBackend> make_external_cli_backend(const BackendCfg& cfg);

// Resolves the effective base URL for a provider config, applying well-known
// defaults when base_url is empty.
std::string effective_base_url(const ProviderCfg& cfg);

// Resolves the API key / bearer token for a provider config: explicit api_key,
// then api_key_env environment variable, then AuthStore.
std::string resolve_api_key(const ProviderCfg& cfg);

// True for Claude models that take adaptive thinking plus output_config.effort (4.6 and later).
bool anthropic_adaptive_thinking(std::string_view model);

// Maps an effort level to a thinking budget in tokens for models that still take one.
// Returns 0 when effort is empty/unknown or max_tokens leaves no room.
uint32_t anthropic_thinking_budget(std::string_view effort, uint32_t max_tokens);

// Anthropic base URL without a trailing "/v1" (configs store it either way).
std::string anthropic_root(const std::string& base);

// Adds Anthropic auth headers: OAuth tokens (sk-ant-oat…) as a bearer with the OAuth beta,
// API keys as x-api-key.
void add_anthropic_auth(std::map<std::string, std::string>& headers, const std::string& key);

// Builds the common HTTP headers map from a ProviderCfg (custom headers only;
// auth headers are added by each provider).
std::map<std::string, std::string> base_headers(const ProviderCfg& cfg);

}  // namespace greencode::provider::detail
