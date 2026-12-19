#include "greencode/core/hubs.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "greencode/core/config.hpp"
#include "greencode/core/crypto.hpp"
#include "greencode/core/workflow.hpp"

namespace greencode {
namespace {

namespace fs = std::filesystem;

std::mutex g_hub_mutex;

std::string trim_copy(std::string_view input) {
    size_t begin = 0;
    while (begin < input.size() &&
           (input[begin] == ' ' || input[begin] == '\t' || input[begin] == '\n' || input[begin] == '\r')) {
        ++begin;
    }
    size_t end = input.size();
    while (end > begin &&
           (input[end - 1] == ' ' || input[end - 1] == '\t' || input[end - 1] == '\n' || input[end - 1] == '\r')) {
        --end;
    }
    return std::string(input.substr(begin, end - begin));
}

bool has_control_character(std::string_view input) {
    for (const unsigned char c : input) {
        if (c < 0x20 || c == 0x7F) return true;
    }
    return false;
}

std::string path_key(const fs::path& path) {
    // canonical() removes a trailing slash while weakly_canonical() may keep
    // it. Normalize both existing and deleted paths identically before any
    // comparison, but never strip a filesystem root such as "/" or "C:/".
    fs::path normalized = path.lexically_normal();
    while (normalized != normalized.root_path() && normalized.filename().empty()) {
        normalized = normalized.parent_path();
    }
    return normalized.generic_string();
}

bool path_within(const fs::path& path, const fs::path& base) {
    const fs::path p = path.lexically_normal();
    const fs::path b = base.lexically_normal();
    if (p.empty() || b.empty()) return false;
    auto pit = p.begin();
    for (auto bit = b.begin(); bit != b.end(); ++bit, ++pit) {
        if (pit == p.end() || *pit != *bit) return false;
    }
    return true;
}

std::string default_coordinator_name(const fs::path& project) {
    std::string name = project.filename().string();
    if (name.empty()) name = project.parent_path().filename().string();
    return name.empty() ? "Hub" : name;
}

Result<fs::path> normalize_project_path(const fs::path& project_path, bool require_exists) {
    if (project_path.empty()) return Result<fs::path>::failure("empty project path");

    std::error_code ec;
    const fs::path absolute = fs::absolute(project_path, ec);
    if (ec) {
        return Result<fs::path>::failure("cannot resolve project path '" + project_path.string() +
                                         "': " + ec.message());
    }

    const bool exists = fs::exists(absolute, ec);
    if (ec) {
        return Result<fs::path>::failure("cannot inspect project path '" + absolute.string() +
                                         "': " + ec.message());
    }
    if (exists) {
        const bool directory = fs::is_directory(absolute, ec);
        if (ec) {
            return Result<fs::path>::failure("cannot inspect project path '" + absolute.string() +
                                             "': " + ec.message());
        }
        if (!directory) {
            return Result<fs::path>::failure("project path is not a directory: " + absolute.string());
        }
    } else if (require_exists) {
        return Result<fs::path>::failure("project directory does not exist: " + absolute.string());
    }

    const fs::path normalized = exists ? fs::canonical(absolute, ec) : fs::weakly_canonical(absolute, ec);
    if (ec) {
        return Result<fs::path>::failure("cannot canonicalize project path '" + absolute.string() +
                                         "': " + ec.message());
    }
    return Result<fs::path>::success(normalized.lexically_normal());
}

std::string join_keys(const std::vector<std::string>& keys) {
    std::ostringstream out;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (i != 0) out << ", ";
        out << keys[i];
    }
    return out.str();
}

std::string truncate_utf8_bytes(std::string value, size_t max_bytes) {
    if (value.size() <= max_bytes) return value;
    size_t cut = max_bytes;
    // Do not leave a partial UTF-8 codepoint at the truncation boundary.
    while (cut > 0 && (static_cast<unsigned char>(value[cut]) & 0xC0) == 0x80) --cut;
    value.resize(cut);
    return value;
}

Result<HubAppearance> normalize_appearance(const HubAppearance& input,
                                           const std::string& default_name,
                                           bool enforce_supported_keys) {
    HubAppearance out;
    out.coordinator_name = trim_copy(input.coordinator_name);
    const bool use_default_name = out.coordinator_name.empty();
    if (use_default_name) out.coordinator_name = trim_copy(default_name);
    if (out.coordinator_name.empty() && use_default_name) out.coordinator_name = "Hub";
    out.coordinator_icon = trim_copy(input.coordinator_icon);
    if (out.coordinator_icon.empty()) out.coordinator_icon = "hub";
    out.coordinator_color = trim_copy(input.coordinator_color);
    if (out.coordinator_color.empty()) out.coordinator_color = "default";

    if (out.coordinator_name.empty()) {
        return Result<HubAppearance>::failure("coordinator name is empty");
    }
    if (out.coordinator_name.size() > HUB_COORDINATOR_NAME_MAX_BYTES) {
        if (!use_default_name) {
            return Result<HubAppearance>::failure("coordinator name exceeds " +
                                                  std::to_string(HUB_COORDINATOR_NAME_MAX_BYTES) + " bytes");
        }
        out.coordinator_name = truncate_utf8_bytes(std::move(out.coordinator_name),
                                                   HUB_COORDINATOR_NAME_MAX_BYTES);
    }
    if (out.coordinator_icon.size() > HUB_COORDINATOR_ICON_MAX_BYTES) {
        return Result<HubAppearance>::failure("coordinator icon exceeds " +
                                              std::to_string(HUB_COORDINATOR_ICON_MAX_BYTES) + " bytes");
    }
    if (out.coordinator_color.size() > HUB_COORDINATOR_COLOR_MAX_BYTES) {
        return Result<HubAppearance>::failure("coordinator color exceeds " +
                                              std::to_string(HUB_COORDINATOR_COLOR_MAX_BYTES) + " bytes");
    }
    if (has_control_character(out.coordinator_name) || has_control_character(out.coordinator_icon) ||
        has_control_character(out.coordinator_color)) {
        return Result<HubAppearance>::failure("coordinator appearance cannot contain control characters");
    }
    if (enforce_supported_keys && !hub_coordinator_icon_supported(out.coordinator_icon)) {
        return Result<HubAppearance>::failure("unknown coordinator icon '" + out.coordinator_icon +
                                              "' (expected one of: " + join_keys(hub_coordinator_icon_keys()) + ")");
    }
    if (enforce_supported_keys && !hub_coordinator_color_supported(out.coordinator_color)) {
        return Result<HubAppearance>::failure("unknown coordinator color '" + out.coordinator_color +
                                              "' (expected one of: " + join_keys(hub_coordinator_color_keys()) + ")");
    }
    return Result<HubAppearance>::success(std::move(out));
}

class HubLock {
public:
    HubLock() : guard_(g_hub_mutex) {
        std::error_code ec;
        fs::create_directories(hubs_dir(), ec);
        if (ec) {
            error_ = "cannot create " + hubs_dir().string() + ": " + ec.message();
            return;
        }

        int flags = O_RDWR | O_CREAT;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        const fs::path lock_path = hubs_dir() / ".lock";
        fd_ = ::open(lock_path.c_str(), flags, 0600);
        if (fd_ < 0) {
            error_ = "cannot open " + lock_path.string() + ": " + std::string(std::strerror(errno));
            return;
        }
        // The mode is 0600 from birth; fchmod also repairs any pre-existing
        // lock file and, importantly, is checked rather than best-effort.
        if (::fchmod(fd_, 0600) != 0) {
            error_ = "cannot chmod " + lock_path.string() + ": " + std::string(std::strerror(errno));
            ::close(fd_);
            fd_ = -1;
            return;
        }
        int rc = 0;
        do {
            rc = ::flock(fd_, LOCK_EX);
        } while (rc != 0 && errno == EINTR);
        if (rc != 0) {
            error_ = "cannot lock " + lock_path.string() + ": " + std::string(std::strerror(errno));
            ::close(fd_);
            fd_ = -1;
        }
    }

    ~HubLock() {
        if (fd_ < 0) return;
        ::flock(fd_, LOCK_UN);
        ::close(fd_);
    }

    HubLock(const HubLock&) = delete;
    HubLock& operator=(const HubLock&) = delete;

    bool ok() const noexcept { return fd_ >= 0; }
    const std::string& error() const noexcept { return error_; }

private:
    std::lock_guard<std::mutex> guard_;
    int fd_ = -1;
    std::string error_;
};

std::string errno_text(int error) {
    return std::error_code(error, std::generic_category()).message();
}

Result<void> fsync_directory(const fs::path& directory) {
    int flags = O_RDONLY;
#ifdef O_DIRECTORY
    flags |= O_DIRECTORY;
#endif
    int fd = -1;
    do {
        fd = ::open(directory.c_str(), flags);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return Result<void>::failure("cannot open directory " + directory.string() +
                                     " for fsync: " + errno_text(errno));
    }
    int rc = 0;
    do {
        rc = ::fsync(fd);
    } while (rc != 0 && errno == EINTR);
    const int fsync_error = errno;
    const int close_rc = ::close(fd);
    const int close_error = errno;
    if (rc != 0) {
        return Result<void>::failure("cannot fsync directory " + directory.string() +
                                     ": " + errno_text(fsync_error));
    }
    if (close_rc != 0) {
        return Result<void>::failure("cannot close directory " + directory.string() +
                                     " after fsync: " + errno_text(close_error));
    }
    return Result<void>::success();
}

std::string unique_token() {
    static std::atomic<uint64_t> sequence{1};
    return std::to_string(static_cast<long long>(::getpid())) + "-" +
           std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
}

// Writes a JSON file without exposing partial contents or permissive modes:
// O_EXCL creates a 0600 temp from birth, fchmod is checked, file contents are
// fsynced before rename, and the containing directory is fsynced afterwards.
Result<void> write_json_atomic_durable(const fs::path& path, const Json& json,
                                       bool* renamed_out = nullptr) {
    if (renamed_out != nullptr) *renamed_out = false;
    const fs::path parent = path.parent_path().empty() ? fs::path(".") : path.parent_path();
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec) return Result<void>::failure("cannot create " + parent.string() + ": " + ec.message());

    const std::string content = json.dump(2) + "\n";
    fs::path temporary;
    int fd = -1;
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    for (size_t attempt = 0; attempt < 16; ++attempt) {
        temporary = fs::path(path.string() + ".tmp-" + unique_token());
        fd = ::open(temporary.c_str(), flags, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) return Result<void>::failure("cannot create " + temporary.string() +
                                             " with mode 0600: " + errno_text(errno));

    const auto fail = [&](const std::string& message) -> Result<void> {
        if (fd >= 0) ::close(fd);
        std::error_code ignored;
        fs::remove(temporary, ignored);
        return Result<void>::failure(message);
    };
    if (::fchmod(fd, 0600) != 0) {
        return fail("cannot chmod " + temporary.string() + ": " + errno_text(errno));
    }

    size_t offset = 0;
    while (offset < content.size()) {
        const ssize_t written = ::write(fd, content.data() + offset, content.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            return fail("cannot write " + temporary.string() + ": " + errno_text(errno));
        }
        offset += static_cast<size_t>(written);
    }
    int rc = 0;
    do {
        rc = ::fsync(fd);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) return fail("cannot fsync " + temporary.string() + ": " + errno_text(errno));
    if (::close(fd) != 0) {
        const int close_error = errno;
        fd = -1;
        return fail("cannot close " + temporary.string() + " after fsync: " + errno_text(close_error));
    }
    fd = -1;

    if (::rename(temporary.c_str(), path.c_str()) != 0) {
        return fail("cannot rename " + temporary.string() + " to " + path.string() +
                    ": " + errno_text(errno));
    }
    if (renamed_out != nullptr) *renamed_out = true;
    auto synced = fsync_directory(parent);
    if (!synced.ok) {
        return Result<void>::failure("renamed " + temporary.string() + " to " + path.string() +
                                     ", but directory durability failed: " + synced.err);
    }
    return Result<void>::success();
}

fs::path quarantine_path(const std::string& kind, std::string_view suffix) {
    const fs::path base = hubs_quarantine_dir() /
                          (kind + "-" + std::to_string(unix_time_ms()) + "-" + unique_token());
    return fs::path(base.string() + std::string(suffix));
}

Result<void> quarantine_record_unlocked(const Json& entry, const std::string& reason, size_t index) {
    Json preserved = Json::object();
    preserved["version"] = 1;
    preserved["kind"] = "record";
    preserved["reason"] = reason;
    preserved["source"] = hubs_records_path().string();
    preserved["record_index"] = static_cast<uint64_t>(index);
    preserved["quarantined_at_ms"] = static_cast<int64_t>(unix_time_ms());
    preserved["record"] = entry;
    return write_json_atomic_durable(quarantine_path("record", ".json"), preserved);
}

Result<void> quarantine_whole_file_unlocked(const fs::path& source, const std::string& reason) {
    std::error_code ec;
    fs::create_directories(hubs_quarantine_dir(), ec);
    if (ec) {
        return Result<void>::failure("cannot create " + hubs_quarantine_dir().string() +
                                     ": " + ec.message());
    }
    // Preserve the original bytes and restrict their mode before moving them.
    if (::chmod(source.c_str(), 0600) != 0) {
        return Result<void>::failure("cannot chmod " + source.string() + " before quarantine: " +
                                     errno_text(errno));
    }

    const fs::path raw_path = quarantine_path("store", ".json");
    fs::path reason_path = raw_path;
    reason_path += ".reason.json";
    Json metadata = Json::object();
    metadata["version"] = 1;
    metadata["kind"] = "store";
    metadata["reason"] = reason;
    metadata["source"] = source.string();
    metadata["raw_file"] = raw_path.filename().string();
    metadata["quarantined_at_ms"] = static_cast<int64_t>(unix_time_ms());
    const auto reason_written = write_json_atomic_durable(reason_path, metadata);
    if (!reason_written.ok) return reason_written;

    if (::rename(source.c_str(), raw_path.c_str()) != 0) {
        const int rename_error = errno;
        fs::remove(reason_path, ec);
        return Result<void>::failure("cannot move " + source.string() + " to " + raw_path.string() +
                                     ": " + errno_text(rename_error));
    }
    // The rename touched both directories; durably record both sides.
    const auto quarantine_synced = fsync_directory(hubs_quarantine_dir());
    const auto source_synced = fsync_directory(source.parent_path());
    if (!quarantine_synced.ok) return quarantine_synced;
    if (!source_synced.ok) return source_synced;
    return Result<void>::success();
}

Json empty_hub_root() {
    Json root = Json::object();
    root["version"] = 1;
    root["hubs"] = Json::array();
    return root;
}

struct HubDocument {
    Json root;
    std::vector<HubRecord> records;
};

// raw_for_id_removal intentionally performs no per-record validation or
// project normalization. This lets remove_hub_by_id delete a row whose project
// path is stale or malformed without touching any other row.
enum class DocumentReadMode { normalize_and_quarantine, raw_for_id_removal };

Result<HubDocument> read_document_unlocked(DocumentReadMode mode) {
    HubDocument document;
    document.root = empty_hub_root();
    const fs::path path = hubs_records_path();
    const auto recover_whole_file = [&](const std::string& reason) -> Result<HubDocument> {
        const auto quarantined = quarantine_whole_file_unlocked(path, reason);
        if (!quarantined.ok) {
            return Result<HubDocument>::failure("cannot quarantine " + path.string() + ": " +
                                                quarantined.err);
        }
        HubDocument empty;
        empty.root = empty_hub_root();
        return Result<HubDocument>::success(std::move(empty));
    };

    std::error_code ec;
    const bool exists = fs::exists(path, ec);
    if (ec) return recover_whole_file("cannot inspect store: " + ec.message());
    if (!exists) return Result<HubDocument>::success(std::move(document));

    std::ifstream input(path, std::ios::binary);
    if (!input) return recover_whole_file("cannot open store for reading");
    std::ostringstream content;
    content << input.rdbuf();
    if (!input.good() && !input.eof()) return recover_whole_file("cannot read store contents");

    std::string parse_error;
    const auto root = Json::parse(content.str(), &parse_error);
    if (!root.has_value()) return recover_whole_file("cannot parse store JSON: " + parse_error);
    if (!root->is_object()) return recover_whole_file("store root is not an object");
    if (root->contains("version") &&
        (!(*root)["version"].is_int() || (*root)["version"].as_int() != 1)) {
        return recover_whole_file("unsupported store version");
    }
    if (!(*root)["hubs"].is_array()) return recover_whole_file("store 'hubs' is not an array");
    document.root = *root;
    if (mode == DocumentReadMode::raw_for_id_removal) {
        return Result<HubDocument>::success(std::move(document));
    }

    Json valid_entries = Json::array();
    std::set<std::string> ids;
    std::set<std::string> projects;
    std::set<std::string> threads;
    bool quarantined_any = false;
    size_t index = 0;
    for (const Json& entry : document.root["hubs"].as_array()) {
        const auto reject = [&](const std::string& reason) -> Result<void> {
            quarantined_any = true;
            return quarantine_record_unlocked(entry, "record " + std::to_string(index) + ": " + reason,
                                              index);
        };

        auto record = HubRecord::from_json(entry);
        if (!record.ok) {
            const auto preserved = reject(record.err);
            if (!preserved.ok) return Result<HubDocument>::failure(preserved.err);
            ++index;
            continue;
        }
        auto project = normalize_project_path(record.value().project_path, false);
        if (!project.ok) {
            const auto preserved = reject(project.err);
            if (!preserved.ok) return Result<HubDocument>::failure(preserved.err);
            ++index;
            continue;
        }
        record.value().project_path = project.value();
        const std::string project_key = path_key(record.value().project_path);
        std::string duplicate_reason;
        if (ids.find(record.value().id) != ids.end()) {
            duplicate_reason = "duplicate hub id '" + record.value().id + "'";
        } else if (projects.find(project_key) != projects.end()) {
            duplicate_reason = "duplicate hub project '" + project_key + "'";
        } else if (threads.find(record.value().coordinator_thread_id) != threads.end()) {
            duplicate_reason = "duplicate coordinator thread '" + record.value().coordinator_thread_id + "'";
        }
        if (!duplicate_reason.empty()) {
            const auto preserved = reject(duplicate_reason);
            if (!preserved.ok) return Result<HubDocument>::failure(preserved.err);
            ++index;
            continue;
        }

        ids.insert(record.value().id);
        projects.insert(project_key);
        threads.insert(record.value().coordinator_thread_id);
        valid_entries.push_back(record.value().to_json());
        document.records.push_back(std::move(record.value()));
        ++index;
    }

    if (quarantined_any) {
        document.root["hubs"] = std::move(valid_entries);
        const auto rewritten = write_json_atomic_durable(path, document.root);
        if (!rewritten.ok) {
            return Result<HubDocument>::failure("bad records were preserved in quarantine, but store recovery failed: " +
                                                rewritten.err);
        }
    }
    return Result<HubDocument>::success(std::move(document));
}

Result<std::vector<HubRecord>> read_records_unlocked() {
    auto document = read_document_unlocked(DocumentReadMode::normalize_and_quarantine);
    if (!document.ok) return Result<std::vector<HubRecord>>::failure(document.err);
    return Result<std::vector<HubRecord>>::success(std::move(document.value().records));
}

Result<void> write_records_unlocked(const std::vector<HubRecord>& records,
                                    bool* renamed_out = nullptr) {
    Json root = empty_hub_root();
    Json array = Json::array();
    for (const HubRecord& record : records) array.push_back(record.to_json());
    root["hubs"] = std::move(array);
    return write_json_atomic_durable(hubs_records_path(), root, renamed_out);
}

bool approval_belongs_to_hub(const WorkflowRunRecord& run, const fs::path& project) {
    if (run.workflow_file.empty()) return false;
    const fs::path file(run.workflow_file);
    if (!file.is_absolute()) return false;
    std::error_code ec;
    fs::path normalized = fs::weakly_canonical(file, ec);
    if (ec) normalized = file.lexically_normal();
    return path_within(normalized, project);
}

size_t approval_count_from(const HubRecord& hub, const std::vector<WorkflowRunRecord>& pending) {
    return static_cast<size_t>(std::count_if(pending.begin(), pending.end(), [&](const WorkflowRunRecord& run) {
        return approval_belongs_to_hub(run, hub.project_path);
    }));
}

HubSummary make_summary(const HubRecord& hub,
                        SessionStore& store,
                        const std::vector<WorkflowRunRecord>& pending) {
    HubSummary summary;
    summary.hub = hub;
    std::error_code ec;
    summary.project_exists = fs::is_directory(hub.project_path, ec) && !ec;
    auto coordinator = store.load_meta(hub.coordinator_thread_id);
    if (coordinator.ok) {
        summary.coordinator = std::move(coordinator.value());
    } else {
        summary.coordinator_error = coordinator.err;
    }
    summary.pending_approval_count = approval_count_from(hub, pending);
    return summary;
}

bool id_exists(const std::vector<HubRecord>& records, const std::string& id) {
    return std::any_of(records.begin(), records.end(), [&](const HubRecord& record) { return record.id == id; });
}

std::string new_hub_id(const std::vector<HubRecord>& records) {
    std::string id;
    do {
        id = crypto::generate_uuid_v4();
    } while (id_exists(records, id));
    return id;
}

}  // namespace

std::filesystem::path hubs_dir() {
    return home_dir() / "hubs";
}

std::filesystem::path hubs_records_path() {
    return hubs_dir() / "hubs.json";
}

std::filesystem::path hubs_quarantine_dir() {
    return hubs_dir() / "quarantine";
}

Result<std::filesystem::path> validate_hub_project_path(const std::filesystem::path& project_path) {
    return normalize_project_path(project_path, true);
}

const std::vector<std::string>& hub_coordinator_icon_keys() {
    static const std::vector<std::string> keys = {
        "hub", "bot", "brain", "lightbulb", "flask", "target", "agents", "zap", "fast",
        "star", "globe", "puzzle", "blocks", "gift", "book", "bug", "flag",
    };
    return keys;
}

const std::vector<std::string>& hub_coordinator_color_keys() {
    static const std::vector<std::string> keys = {
        "default", "blue", "violet", "green", "amber", "rose", "cyan", "orange",
    };
    return keys;
}

bool hub_coordinator_icon_supported(std::string_view key) {
    const auto& keys = hub_coordinator_icon_keys();
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

bool hub_coordinator_color_supported(std::string_view key) {
    const auto& keys = hub_coordinator_color_keys();
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

std::optional<uint32_t> hub_coordinator_color_rgb(std::string_view key) {
    const std::string normalized = trim_copy(key);
    if (normalized == "blue") return 0x3B82F6;
    if (normalized == "violet") return 0x8B5CF6;
    if (normalized == "green") return 0x10B981;
    if (normalized == "amber") return 0xF59E0B;
    if (normalized == "rose") return 0xF43F5E;
    if (normalized == "cyan") return 0x06B6D4;
    if (normalized == "orange") return 0xF97316;
    return std::nullopt;
}

Json HubRecord::to_json() const {
    Json j = Json::object();
    j["id"] = id;
    j["project_path"] = project_path.string();
    j["coordinator_thread_id"] = coordinator_thread_id;
    j["coordinator_name"] = coordinator_name;
    j["coordinator_icon"] = coordinator_icon;
    j["coordinator_color"] = coordinator_color;
    j["created_at_ms"] = static_cast<int64_t>(created_at_ms);
    j["updated_at_ms"] = static_cast<int64_t>(updated_at_ms);
    return j;
}

Result<HubRecord> HubRecord::from_json(const Json& j) {
    if (!j.is_object()) return Result<HubRecord>::failure("expected an object");
    const auto required_string = [&](const char* key, std::string& out) -> Result<void> {
        if (!j[key].is_string() || j[key].as_string().empty()) {
            return Result<void>::failure(std::string("missing or empty '") + key + "'");
        }
        out = j[key].as_string();
        return Result<void>::success();
    };

    HubRecord record;
    std::string project;
    for (const auto& field : {std::pair<const char*, std::string*>{"id", &record.id},
                              std::pair<const char*, std::string*>{"project_path", &project},
                              std::pair<const char*, std::string*>{
                                  "coordinator_thread_id", &record.coordinator_thread_id},
                              std::pair<const char*, std::string*>{"coordinator_name", &record.coordinator_name}}) {
        const auto read = required_string(field.first, *field.second);
        if (!read.ok) return Result<HubRecord>::failure(read.err);
    }
    if (has_control_character(record.id) || has_control_character(record.coordinator_thread_id)) {
        return Result<HubRecord>::failure("hub id and coordinator thread id cannot contain control characters");
    }
    record.project_path = fs::path(project);
    if (!record.project_path.is_absolute()) {
        return Result<HubRecord>::failure("'project_path' must be absolute");
    }

    HubAppearance appearance;
    appearance.coordinator_name = record.coordinator_name;
    appearance.coordinator_icon = j.get_str("coordinator_icon", "hub");
    appearance.coordinator_color = j.get_str("coordinator_color", "default");
    auto normalized = normalize_appearance(appearance, record.coordinator_name, false);
    if (!normalized.ok) return Result<HubRecord>::failure(normalized.err);
    record.coordinator_name = normalized.value().coordinator_name;
    record.coordinator_icon = normalized.value().coordinator_icon;
    record.coordinator_color = normalized.value().coordinator_color;

    for (const char* key : {"created_at_ms", "updated_at_ms"}) {
        if (j.contains(key) && (!j[key].is_number() || j[key].as_int(-1) < 0)) {
            return Result<HubRecord>::failure(std::string("'") + key + "' must be a non-negative number");
        }
    }
    record.created_at_ms = j["created_at_ms"].as_uint(0);
    record.updated_at_ms = j["updated_at_ms"].as_uint(0);
    return Result<HubRecord>::success(std::move(record));
}

Json HubSummary::to_json() const {
    Json j = hub.to_json();
    if (coordinator.has_value()) {
        j["coordinator"] = coordinator->to_json();
    } else {
        j["coordinator"] = nullptr;
    }
    j["coordinator_error"] = coordinator_error;
    j["project_exists"] = project_exists;
    j["pending_approval_count"] = static_cast<uint64_t>(pending_approval_count);
    return j;
}

Result<HubSummary> create_hub(const std::filesystem::path& project_path, const HubCreateOptions& options) {
    auto project = validate_hub_project_path(project_path);
    if (!project.ok) return Result<HubSummary>::failure(project.err);
    auto appearance = normalize_appearance(options.appearance, default_coordinator_name(project.value()), true);
    if (!appearance.ok) return Result<HubSummary>::failure(appearance.err);

    // Load approvals before the commit so a read failure cannot report a failed
    // create after the hub and thread have actually been persisted.
    const auto pending = list_pending_approvals();
    if (!pending.ok) return Result<HubSummary>::failure(pending.err);

    SessionStore store;
    HubRecord record;
    {
        HubLock lock;
        if (!lock.ok()) return Result<HubSummary>::failure(lock.error());
        auto records = read_records_unlocked();
        if (!records.ok) return Result<HubSummary>::failure(records.err);
        const std::string project_key = path_key(project.value());
        for (const HubRecord& existing : records.value()) {
            if (path_key(existing.project_path) == project_key) {
                return Result<HubSummary>::failure("project already has a hub: " + project_key);
            }
        }

        std::string model = trim_copy(options.model);
        if (model.empty()) model = Config::defaults().model;
        std::string backend = trim_copy(options.backend);
        if (backend.empty()) backend = "native";
        SessionMeta meta = SessionMeta::create_new(project.value(), std::move(model), std::move(backend));
        meta.title = appearance.value().coordinator_name;
        meta.mode = options.mode;
        meta.pinned = true;
        meta.sidebar_project = project.value();
        meta.sidebar_color = hub_coordinator_color_rgb(appearance.value().coordinator_color);
        const auto saved = store.save_meta(meta);
        if (!saved.ok) {
            return Result<HubSummary>::failure("cannot persist coordinator thread: " + saved.err);
        }

        const uint64_t now = unix_time_ms();
        record.id = new_hub_id(records.value());
        record.project_path = project.value();
        record.coordinator_thread_id = meta.id;
        record.coordinator_name = appearance.value().coordinator_name;
        record.coordinator_icon = appearance.value().coordinator_icon;
        record.coordinator_color = appearance.value().coordinator_color;
        record.created_at_ms = now;
        record.updated_at_ms = now;
        records.value().push_back(record);
        bool renamed = false;
        const auto written = write_records_unlocked(records.value(), &renamed);
        if (!written.ok) {
            if (!renamed) {
                store.delete_session(meta.id);  // best-effort rollback before any hub commit
            }
            return Result<HubSummary>::failure(
                "cannot persist hub record: " + written.err +
                (renamed ? "; hub rename completed, so the coordinator session was retained" : ""));
        }
    }
    return Result<HubSummary>::success(make_summary(record, store, pending.value()));
}

Result<HubSummary> bind_hub(const std::filesystem::path& project_path,
                            std::string_view id_or_prefix,
                            const HubAppearance& appearance) {
    auto project = validate_hub_project_path(project_path);
    if (!project.ok) return Result<HubSummary>::failure(project.err);
    if (trim_copy(id_or_prefix).empty()) return Result<HubSummary>::failure("empty coordinator thread id");
    auto normalized_appearance =
        normalize_appearance(appearance, default_coordinator_name(project.value()), true);
    if (!normalized_appearance.ok) return Result<HubSummary>::failure(normalized_appearance.err);

    const auto pending = list_pending_approvals();
    if (!pending.ok) return Result<HubSummary>::failure(pending.err);

    SessionStore store;
    HubRecord record;
    {
        HubLock lock;
        if (!lock.ok()) return Result<HubSummary>::failure(lock.error());
        auto records = read_records_unlocked();
        if (!records.ok) return Result<HubSummary>::failure(records.err);
        const std::string project_key = path_key(project.value());
        for (const HubRecord& existing : records.value()) {
            if (path_key(existing.project_path) == project_key) {
                return Result<HubSummary>::failure("project already has a hub: " + project_key);
            }
        }

        const std::string requested_id = trim_copy(id_or_prefix);
        auto resolved = store.resolve_id(requested_id);
        if (!resolved.ok) {
            return Result<HubSummary>::failure("cannot bind coordinator thread: " + resolved.err);
        }
        auto meta = store.load_meta(resolved.value());
        if (!meta.ok) return Result<HubSummary>::failure("cannot bind coordinator thread: " + meta.err);
        auto thread_cwd = normalize_project_path(meta.value().cwd, true);
        if (!thread_cwd.ok) {
            return Result<HubSummary>::failure("invalid coordinator thread cwd: " + thread_cwd.err);
        }
        if (!path_within(thread_cwd.value(), project.value())) {
            return Result<HubSummary>::failure("coordinator thread cwd '" + thread_cwd.value().string() +
                                               "' is outside project '" + project.value().string() + "'");
        }
        for (const HubRecord& existing : records.value()) {
            if (existing.coordinator_thread_id == meta.value().id) {
                return Result<HubSummary>::failure("thread '" + meta.value().id +
                                                   "' is already a coordinator for hub '" + existing.id + "'");
            }
        }

        const uint64_t now = unix_time_ms();
        record.id = new_hub_id(records.value());
        record.project_path = project.value();
        record.coordinator_thread_id = meta.value().id;
        record.coordinator_name = normalized_appearance.value().coordinator_name;
        record.coordinator_icon = normalized_appearance.value().coordinator_icon;
        record.coordinator_color = normalized_appearance.value().coordinator_color;
        record.created_at_ms = now;
        record.updated_at_ms = now;
        records.value().push_back(record);
        const auto written = write_records_unlocked(records.value());
        if (!written.ok) return Result<HubSummary>::failure("cannot persist hub record: " + written.err);
    }
    return Result<HubSummary>::success(make_summary(record, store, pending.value()));
}

Result<std::vector<HubSummary>> list_hubs() {
    std::vector<HubRecord> records;
    {
        HubLock lock;
        if (!lock.ok()) return Result<std::vector<HubSummary>>::failure(lock.error());
        auto loaded = read_records_unlocked();
        if (!loaded.ok) return Result<std::vector<HubSummary>>::failure(loaded.err);
        records = std::move(loaded.value());
    }
    std::sort(records.begin(), records.end(), [](const HubRecord& a, const HubRecord& b) {
        if (a.created_at_ms != b.created_at_ms) return a.created_at_ms < b.created_at_ms;
        return a.id < b.id;
    });

    const auto pending = list_pending_approvals();
    if (!pending.ok) return Result<std::vector<HubSummary>>::failure(pending.err);
    SessionStore store;
    std::vector<HubSummary> out;
    out.reserve(records.size());
    for (const HubRecord& record : records) out.push_back(make_summary(record, store, pending.value()));
    return Result<std::vector<HubSummary>>::success(std::move(out));
}

Result<std::optional<HubSummary>> find_hub_by_project(const std::filesystem::path& project_path) {
    auto project = normalize_project_path(project_path, false);
    if (!project.ok) return Result<std::optional<HubSummary>>::failure(project.err);
    auto hubs = list_hubs();
    if (!hubs.ok) return Result<std::optional<HubSummary>>::failure(hubs.err);
    const std::string wanted = path_key(project.value());
    for (auto& summary : hubs.value()) {
        if (path_key(summary.hub.project_path) == wanted) {
            return Result<std::optional<HubSummary>>::success(std::move(summary));
        }
    }
    return Result<std::optional<HubSummary>>::success(std::nullopt);
}

Result<std::optional<HubSummary>> find_hub_by_id(std::string_view id_or_prefix) {
    const std::string wanted = trim_copy(id_or_prefix);
    if (wanted.empty()) return Result<std::optional<HubSummary>>::failure("empty hub id");
    auto hubs = list_hubs();
    if (!hubs.ok) return Result<std::optional<HubSummary>>::failure(hubs.err);
    for (auto& summary : hubs.value()) {
        if (summary.hub.id == wanted) {
            return Result<std::optional<HubSummary>>::success(std::move(summary));
        }
    }

    HubSummary* match = nullptr;
    for (auto& summary : hubs.value()) {
        if (summary.hub.id.size() <= wanted.size() || summary.hub.id.compare(0, wanted.size(), wanted) != 0) {
            continue;
        }
        if (match != nullptr) {
            return Result<std::optional<HubSummary>>::failure("ambiguous hub id prefix '" + wanted + "'");
        }
        match = &summary;
    }
    if (match != nullptr) {
        return Result<std::optional<HubSummary>>::success(std::move(*match));
    }
    return Result<std::optional<HubSummary>>::success(std::nullopt);
}

Result<bool> remove_hub(const std::filesystem::path& project_path) {
    auto project = normalize_project_path(project_path, false);
    if (!project.ok) return Result<bool>::failure(project.err);
    HubLock lock;
    if (!lock.ok()) return Result<bool>::failure(lock.error());
    auto records = read_records_unlocked();
    if (!records.ok) return Result<bool>::failure(records.err);
    const std::string wanted = path_key(project.value());
    const auto it = std::find_if(records.value().begin(), records.value().end(), [&](const HubRecord& record) {
        return path_key(record.project_path) == wanted;
    });
    if (it == records.value().end()) return Result<bool>::success(false);
    records.value().erase(it);
    const auto written = write_records_unlocked(records.value());
    if (!written.ok) return Result<bool>::failure(written.err);
    return Result<bool>::success(true);
}

Result<bool> remove_hub_by_id(std::string_view exact_hub_id) {
    const std::string wanted = trim_copy(exact_hub_id);
    if (wanted.empty()) return Result<bool>::failure("empty hub id");
    HubLock lock;
    if (!lock.ok()) return Result<bool>::failure(lock.error());
    auto document = read_document_unlocked(DocumentReadMode::raw_for_id_removal);
    if (!document.ok) return Result<bool>::failure(document.err);

    // Deliberately compare only the raw id. In particular, do not call
    // normalize_project_path for the target or any unrelated row: a broken
    // project path must not make its own record (or this recovery operation)
    // impossible to remove.
    auto& entries = document.value().root["hubs"].as_array_mut();
    const auto old_size = entries.size();
    entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const Json& entry) {
        return entry.is_object() && entry["id"].is_string() && entry["id"].as_string() == wanted;
    }), entries.end());
    if (entries.size() == old_size) return Result<bool>::success(false);
    const auto written = write_json_atomic_durable(hubs_records_path(), document.value().root);
    if (!written.ok) return Result<bool>::failure(written.err);
    return Result<bool>::success(true);
}

Result<SessionMeta> load_hub_coordinator(const HubRecord& hub) {
    if (hub.coordinator_thread_id.empty()) {
        return Result<SessionMeta>::failure("hub '" + hub.id + "' has an empty coordinator thread id");
    }
    SessionStore store;
    return store.load_meta(hub.coordinator_thread_id);
}

Result<size_t> count_hub_pending_approvals(const HubRecord& hub) {
    auto project = normalize_project_path(hub.project_path, false);
    if (!project.ok) return Result<size_t>::failure(project.err);
    HubRecord normalized = hub;
    normalized.project_path = project.value();
    const auto pending = list_pending_approvals();
    if (!pending.ok) return Result<size_t>::failure(pending.err);
    return Result<size_t>::success(approval_count_from(normalized, pending.value()));
}

}  // namespace greencode
