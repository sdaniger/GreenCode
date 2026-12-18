#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "greencode/core/json.hpp"
#include "greencode/core/types.hpp"

namespace greencode {

enum class WireKind : uint8_t {
    Anthropic,
    OpenAI,
    Responses,
    Mistral,
    Gemini,
    Bedrock,
};

struct ProviderCfg {
    std::string name;
    WireKind wire = WireKind::OpenAI;
    std::string base_url;
    std::string api_key_env;
    std::string api_key;
    std::map<std::string, std::string> headers;
    std::vector<std::string> models;
    bool enabled = true;
};

enum class ExternalProtocol : uint8_t {
    Native,
    Acp,
    Pi,
    CliStream,
};

struct BackendCfg {
    std::string name;
    std::vector<std::string> command;
    std::map<std::string, std::string> env;
    ExternalProtocol protocol = ExternalProtocol::Acp;
    std::vector<std::string> extra_models;
    bool available = false;
    bool enabled = true;
};

struct WorktreeCfg {
    std::string on_start = "off";  // off, create, ask
    std::string on_exit = "keep";  // keep, remove, ask
    std::string base_dir;
};

struct Config {
    std::string model = "anthropic/claude-sonnet-5-5";
    std::optional<std::string> subagent_model;
    std::map<std::string, std::string> model_roles;
    std::vector<std::string> models;

    PermissionMode mode = PermissionMode::Ask;
    std::optional<std::string> effort;  // low, medium, high, max
    uint32_t max_tokens = 16384;
    uint32_t max_tool_calls = 0;  // 0 = unlimited
    uint64_t compact_at = 250000;
    bool compaction_enabled = true;
    bool compaction_mid_turn = true;
    std::string compaction_method = "summary";  // summary | snap
    bool old_read_previews = true;

    std::vector<std::string> tools;
    bool no_tools = false;
    bool context_files = true;
    bool skills_enabled = true;
    bool rules_enabled = true;
    bool sandbox = false;
    bool computer_use = false;  // enables the `computer` tool (macOS only)

    std::optional<std::string> system_prompt;
    std::optional<std::string> append_system_prompt;
    std::optional<std::string> advisor_model;
    std::optional<std::string> update_repo = "sdaniger/GreenCode";
    std::string theme = "dark";  // dark | light | system

    std::map<std::string, ProviderCfg> providers;
    std::vector<BackendCfg> backends;
    WorktreeCfg worktree;
    std::vector<std::filesystem::path> projects;
    Json raw_extra = Json::object();

    static Config defaults();
    static Result<Config> load();
    static Result<Config> load_from(const std::filesystem::path& path);
    Result<void> save() const;
    Result<void> save_to(const std::filesystem::path& path) const;

    static std::filesystem::path config_path();
    static std::optional<std::filesystem::path> find_executable(std::string_view name);
    std::vector<std::string> all_picker_models() const;
    // "<backend>" or "<backend>/<model>" naming a configured backend -> {backend, model};
    // nullopt for native "provider/model" specs (a provider of the same name wins).
    std::optional<std::pair<std::string, std::string>> backend_spec(std::string_view spec) const;
    void detect_installed_backends();
};

// Coding-agent CLIs GreenCode can drive (Synara/t3code set plus vibe and hermes).
struct HarnessDef {
    const char* name;
    const char* label;
    const char* executable;
    ExternalProtocol protocol;
    std::vector<std::string> command;
    const char* login;     // shell command run in Terminal to sign in
    const char* docs_url;  // install instructions
};
const std::vector<HarnessDef>& harness_defs();
const HarnessDef* find_harness(std::string_view name);

// Direct API-key providers.
struct ApiProviderDef {
    const char* name;
    const char* label;
    WireKind wire;
    const char* base_url;
    const char* env;      // "" when no key is needed (local servers)
    const char* key_url;  // where to create a key
};
const std::vector<ApiProviderDef>& api_provider_defs();

// Model ids each external backend advertised, cached in ~/.greencode/backend-models.json.
std::map<std::string, std::vector<std::string>> load_backend_models();
void save_backend_models(const std::string& backend, const std::vector<std::string>& models);
const ApiProviderDef* find_api_provider(std::string_view name);

}  // namespace greencode
