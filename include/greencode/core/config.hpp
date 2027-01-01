#pragma once

#include <filesystem>
#include <functional>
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

struct HarnessSettings {
    std::optional<std::string> effort;  // harness-scoped effort: off|minimal|low|medium|high|max|xhigh
    uint32_t max_tokens = 16384;        // max output tokens for this harness
    uint64_t context_window = 200000;   // native context window for this harness
    uint64_t compact_at = 0;            // 0 = Auto (harness native default); >0 = custom token threshold
    bool compaction_enabled = true;
    bool auto_compact_mode = true;      // true = "Auto (<Harness>)", false = custom threshold
};

struct WorktreeCfg {
    std::string on_start = "off";  // off, create, ask
    std::string on_exit = "keep";  // keep, remove, ask
    std::string base_dir;
};

// Kinds of work the main model hands over, named as in omp.
struct SubagentRole {
    const char* id;
    const char* label;
    const char* label_ja;
    const char* purpose;  // told to the main model
    const char* brief;    // told to the subagent
};
const std::vector<SubagentRole>& subagent_roles();
const SubagentRole* find_subagent_role(std::string_view id);

struct SubagentChoice {
    std::string model;   // picker spec, "" = same as the main model
    std::string effort;  // one of kEffortLevels, "" = default
};

struct TokenSavingPresetSummary {
    std::string task_spec;
    std::string sonic_spec;
    std::string scout_spec;
    std::string reviewer_spec;
    uint64_t compact_at = 0;
    std::string compaction_method;
    std::string effort;
};

struct Config {
    std::string model = "anthropic/claude-sonnet-5-5";
    // Picked last, when it runs an agent ("codex/gpt-..."); `model` always stays a native one.
    std::optional<std::string> new_thread_model;
    std::optional<std::string> subagent_model;  // from before roles; stands in for an unset "task"
    // Role ("task", "scout", ...) -> "<model>" or "<model>:<effort>", as omp's agentModelOverrides.
    // The model is a picker spec, so any agent or API can do any role.
    std::map<std::string, std::string> subagent_models;
    bool orchestration = false;  // the thread's model plans and reviews, its helpers write the code
    std::map<std::string, std::string> model_roles;
    std::vector<std::string> models;

    PermissionMode mode = PermissionMode::Ask;
    std::optional<std::string> effort;  // one of kEffortLevels; unset = harness default
    uint32_t max_tokens = 16384;
    uint32_t max_tool_calls = 0;  // 0 = unlimited
    uint64_t compact_at = 250000;
    bool compaction_enabled = true;
    bool compaction_mid_turn = true;
    std::string compaction_method = "summary";  // summary | snap
    bool old_read_previews = true;
    std::string follow_up = "steer";  // steer | queue: default action when submitting while a turn runs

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
    std::string color_theme = "greencode-dark";  // one of the curated preset IDs
    std::string accent_color = "theme";  // theme | ember | emerald | ocean | violet | rose | amber | monochrome
    std::string glass_style = "frosted";  // solid | frosted | liquid
    bool ambient_glow = false;  // subtle theme-matched top-canvas radial aurora (opt-in)
    std::string ui_language = "en";  // en | ja (default en)
    bool empty_canvas_pattern = false;  // Synara-style halftone dot-matrix backdrop on empty canvas

    std::map<std::string, ProviderCfg> providers;
    std::vector<BackendCfg> backends;
    std::map<std::string, HarnessSettings> harness_settings;
    std::vector<std::string> favorite_models;
    // Runtime-only cache loaded from ~/.greencode/backend-models.json & backend-options.json (not written to config.toml)
    std::map<std::string, std::vector<std::string>> discovered_backend_models;
    std::map<std::string, std::string> discovered_model_labels;
    std::map<std::string, uint64_t> discovered_model_context_windows;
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
    // What a new thread starts with.
    const std::string& thread_model() const { return new_thread_model ? *new_thread_model : model; }
    // The user's choice for a role, {"", ""} when there is none.
    SubagentChoice subagent_choice(std::string_view role) const;
    // What the role runs on: its own choice, else the one for "task".
    SubagentChoice effective_subagent(std::string_view role) const;
    void set_subagent(const std::string& role, const SubagentChoice& choice);
    // Applies a non-destructive token-saving preset (keeps main model, AGENTS.md, and rules).
    TokenSavingPresetSummary apply_token_saving_preset(
        const std::function<bool(std::string_view provider)>& is_provider_ready);
    // Whether GreenCode can hand `backend` the tool that starts subagents.
    bool can_orchestrate(std::string_view backend) const;
    void detect_installed_backends();
    void load_backend_models(const std::filesystem::path& dir);
    void load_model_context_cache(const std::filesystem::path& cache_file);

    // Per-harness token limits, effort levels, and model filtering
    static HarnessSettings default_harness_settings(std::string_view harness_id);
    static uint64_t default_context_window_for(std::string_view harness_id, std::string_view model_id = {});
    static uint64_t default_compact_at_for(std::string_view harness_id, std::string_view model_id = {});
    static std::string harness_display_name(std::string_view harness_id);
    HarnessSettings effective_harness(std::string_view harness_id) const;
    uint64_t effective_context_window(std::string_view harness_id, std::string_view model_id = {}) const;
    uint64_t effective_compact_at(std::string_view harness_id, std::string_view model_id = {}) const;
    uint32_t effective_max_tokens(std::string_view harness_id) const;
    std::optional<std::string> effective_effort(std::string_view harness_id) const;
    std::vector<std::string> models_for_harness(std::string_view harness_id) const;
    std::string model_display_name(std::string_view backend_id, std::string_view model_id) const;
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
enum class ProviderCategory { Cloud, AsiaFrontier, Gateway, Local };

struct ApiProviderDef {
    const char* name;
    const char* label;
    WireKind wire;
    const char* base_url;
    const char* env;      // "" when no key is needed (local servers)
    const char* key_url;  // where to create a key
    ProviderCategory category = ProviderCategory::Cloud;
    const char* alt_env = "";  // optional secondary env var (e.g. GOOGLE_API_KEY, HF_TOKEN)
};
const std::vector<ApiProviderDef>& api_provider_defs();

// Effort levels every picker offers, weakest first.
inline constexpr const char* kEffortLevels[] = {"low", "medium", "high", "xhigh", "max"};
inline constexpr int kEffortLevelCount = 5;

// The offered level matching `wanted`, else the closest one below it, else above; "" when none.
std::string nearest_effort(const std::vector<std::string>& offered, std::string_view wanted);

// Model ids each external backend advertised, cached in ~/.greencode/backend-models.json.
std::map<std::string, std::vector<std::string>> load_backend_models();
void save_backend_models(const std::string& backend, const std::vector<std::string>& models);
void save_backend_model_labels(const std::string& backend,
                               const std::map<std::string, std::string>& labels);

// Slash commands advertised by external ACP backends, cached in ~/.greencode/backend-commands.json.
struct BackendCommand {
    std::string name;
    std::string usage;
    std::string description;
};
std::map<std::string, std::vector<BackendCommand>> load_backend_commands();
void save_backend_commands(std::string_view backend, const std::vector<BackendCommand>& commands);

const ApiProviderDef* find_api_provider(std::string_view name);

// ---------------------------------------------------------------------------
// Comment-preserving edits on a TOML config document (used by `greencode-cli
// config`). Unlike a load→save round-trip through the typed Config (which
// rebuilds the file from known fields only), these helpers touch only the
// lines of the addressed key, so comments and unknown keys survive.
// ---------------------------------------------------------------------------

// Looks up a dotted key ("model", "worktree.on_start") in the document at
// `path`. A missing file reads as an empty document. Returns the value as
// display text: strings raw, other scalars as their TOML literal, tables and
// arrays as JSON.
Result<std::string> toml_document_get(const std::filesystem::path& path, const std::string& dotted_key);

// Converts CLI text into a TOML literal: true/false and integers stay bare,
// already-quoted strings keep their quotes, anything else becomes a quoted
// basic string.
std::string toml_literal_from_text(const std::string& text);

// Sets a dotted key, preserving comments: an existing `key = ...` line keeps
// its indentation and trailing comment; a new key is appended to its table
// section (the [table] header is created at EOF when missing). Keys inside
// [[array-of-tables]] are rejected.
Result<void> toml_document_set(const std::filesystem::path& path, const std::string& dotted_key,
                               const std::string& value_toml);

// Removes the `key = ...` line of a dotted key, leaving the rest of the file
// (including comments) untouched. Fails when the key is not present.
Result<void> toml_document_reset(const std::filesystem::path& path, const std::string& dotted_key);

}  // namespace greencode
