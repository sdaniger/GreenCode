#pragma once

// Persistent Synara-style project hubs and their designated coordinator thread.
//
// This is deliberately the small CORE slice: one hub per canonical project
// directory and one coordinator SessionMeta per hub. It does not run an agent,
// install automations, or render UI. Hub records live in
// home_dir()/hubs/hubs.json (therefore under GREENCODE_HOME when set), while
// coordinator transcripts remain in the existing SessionStore. All lookups
// resolve home_dir() at call time so isolated homes and process restarts work.
//
// Removal is non-destructive: it removes the hub designation, never the
// coordinator thread or its transcript. Binding an existing thread also does
// not rewrite that thread; create_hub() initializes the new thread's title,
// pinned state, sidebar project, color, model, backend, and permission mode.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/json.hpp"
#include "greencode/core/session.hpp"
#include "greencode/core/types.hpp"

namespace greencode {

constexpr size_t HUB_COORDINATOR_NAME_MAX_BYTES = 160;
constexpr size_t HUB_COORDINATOR_ICON_MAX_BYTES = 64;
constexpr size_t HUB_COORDINATOR_COLOR_MAX_BYTES = 32;

// Durable hub configuration. Timestamps are Unix epoch milliseconds.
struct HubRecord {
    std::string id;
    std::filesystem::path project_path;  // canonical on create/bind
    std::string coordinator_thread_id;
    std::string coordinator_name;
    std::string coordinator_icon = "hub";
    std::string coordinator_color = "default";
    uint64_t created_at_ms = 0;
    uint64_t updated_at_ms = 0;

    Json to_json() const;
    static Result<HubRecord> from_json(const Json& j);
};

// A hub joined to current SessionStore/workflow state. The approval count is
// computed, never persisted, so answering a workflow cannot leave a stale badge.
struct HubSummary {
    HubRecord hub;
    std::optional<SessionMeta> coordinator;
    std::string coordinator_error;  // non-empty when the designated thread cannot be loaded
    bool project_exists = false;
    size_t pending_approval_count = 0;

    Json to_json() const;
};

struct HubAppearance {
    // Empty name selects the project directory's basename, truncated to the
    // byte limit on a UTF-8 boundary when necessary. Empty icon/color select
    // "hub"/"default". New writes accept the Synara keys exposed below.
    std::string coordinator_name;
    std::string coordinator_icon = "hub";
    std::string coordinator_color = "default";
};

struct HubCreateOptions {
    HubAppearance appearance;
    // Empty model selects Config::defaults().model; empty backend selects native.
    std::string model;
    std::string backend = "native";
    PermissionMode mode = PermissionMode::Ask;
};

// Storage locations. The records file is atomically replaced with fsynced
// 0600 temporary files and a fsynced parent directory; the sibling .lock file
// serializes cooperating processes as well as threads in this one. Invalid
// records are preserved with reasons under quarantine rather than discarded.
std::filesystem::path hubs_dir();
std::filesystem::path hubs_records_path();
std::filesystem::path hubs_quarantine_dir();

// Requires an existing directory and returns its canonical, normalized path.
Result<std::filesystem::path> validate_hub_project_path(const std::filesystem::path& project_path);

// Suggested/fixed appearance keys for new writes, matching Synara's coordinator
// picker. Reads tolerate unknown non-empty keys so a newer record remains
// listable; UIs should fall back to hub/default for keys they do not know.
const std::vector<std::string>& hub_coordinator_icon_keys();
const std::vector<std::string>& hub_coordinator_color_keys();
bool hub_coordinator_icon_supported(std::string_view key);
bool hub_coordinator_color_supported(std::string_view key);
// Packed 0xRRGGBB for the existing SessionMeta::sidebar_color field.
// "default" and unknown keys return nullopt.
std::optional<uint32_t> hub_coordinator_color_rgb(std::string_view key);

// Creates both the persistent coordinator SessionMeta and its hub record.
// Fails without creating a hub when the project is invalid or already has one.
Result<HubSummary> create_hub(const std::filesystem::path& project_path,
                              const HubCreateOptions& options = {});

// Designates an existing thread as the project's coordinator. id_or_prefix is
// resolved through SessionStore::resolve_id. The thread cwd must be the project
// directory or a descendant; a thread already coordinating any hub is rejected.
Result<HubSummary> bind_hub(const std::filesystem::path& project_path,
                            std::string_view id_or_prefix,
                            const HubAppearance& appearance = {});

// Oldest-created first, with id as a stable tie-breaker. Semantically invalid
// or duplicate rows are preserved under hubs_quarantine_dir() and omitted;
// an unreadable store is moved aside with a reason sidecar so new writes can
// recover. Quarantine I/O failure is returned rather than silently losing data.
Result<std::vector<HubSummary>> list_hubs();

// Project lookup accepts an existing or already-removed directory so stale
// records can be inspected/removed. Trailing slashes and "/." are normalized
// identically for existing and deleted paths. An existing non-directory is
// rejected and its row can be quarantined/removed by id instead.
Result<std::optional<HubSummary>> find_hub_by_project(const std::filesystem::path& project_path);
// Exact hub id wins; otherwise an unambiguous id prefix is accepted.
Result<std::optional<HubSummary>> find_hub_by_id(std::string_view id_or_prefix);

// success(false) means no matching hub. Neither function deletes a SessionMeta.
// remove_hub_by_id compares raw ids without project normalization, so it can
// remove a semantically broken row even when normal project lookup cannot.
Result<bool> remove_hub(const std::filesystem::path& project_path);
Result<bool> remove_hub_by_id(std::string_view exact_hub_id);

Result<SessionMeta> load_hub_coordinator(const HubRecord& hub);

// Counts durable workflow runs waiting for approval whose absolute
// workflow_file lies inside hub.project_path (path-component aware, so
// /work/a does not match /work/ab). Records with no absolute workflow file are
// unassigned and are not charged to an arbitrary project. Live tool-permission
// prompts are process-local in the current core and are not included.
Result<size_t> count_hub_pending_approvals(const HubRecord& hub);

}  // namespace greencode
