#include "greencode/core/side_chat.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "greencode/core/agent.hpp"
#include "greencode/core/crypto.hpp"

namespace greencode {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr size_t kMaxParentLinks = 128;
constexpr uint64_t kDefaultStaleAfterMs = 30000;
constexpr const char* kTitleMarker = " [side-chat:";

std::mutex g_registry_mutex;
std::atomic<uint64_t> g_temp_counter{0};

uint64_t non_negative_timestamp(int64_t value) {
    return value > 0 ? static_cast<uint64_t>(value) : 0;
}

bool valid_id(std::string_view value) {
    if (value.empty() || value == "." || value == "..") return false;
    for (const unsigned char c : value) {
        if (c <= 0x20 || c == 0x7f || c == '/' || c == '\\') return false;
    }
    return true;
}

std::string first_string(const Json& j, std::initializer_list<const char*> keys) {
    for (const char* key : keys) {
        const Json& value = j[key];
        if (value.is_string() && !value.as_string().empty()) return value.as_string();
    }
    return {};
}

std::string message_text(const Message& message) {
    std::string out;
    for (const Block& block : message.content) {
        if (block.kind != Block::Kind::Text || block.text.empty()) continue;
        if (!out.empty()) out.push_back('\n');
        out += block.text;
    }
    return out;
}

std::string fingerprint_messages(const std::vector<Message>& messages, size_t count) {
    std::string input;
    const size_t bounded = std::min(count, messages.size());
    for (size_t i = 0; i < bounded; ++i) {
        const std::string encoded = messages[i].to_json().dump();
        input += std::to_string(encoded.size());
        input.push_back(':');
        input += encoded;
    }
    return crypto::sha256_hex(input);
}

std::string fingerprint_message(const Message& message) {
    return crypto::sha256_hex(message.to_json().dump());
}

struct AnswerCandidate {
    size_t index = 0;
    std::string text;
    std::string fingerprint;
};

std::optional<AnswerCandidate> latest_answer(const std::vector<Message>& messages,
                                              uint64_t baseline) {
    if (baseline >= messages.size()) return std::nullopt;
    const size_t first = static_cast<size_t>(baseline);
    for (size_t i = messages.size(); i > first; --i) {
        const size_t index = i - 1;
        const Message& message = messages[index];
        if (message.role != Role::Assistant || !message.error.empty()) continue;
        std::string text = message_text(message);
        if (text.empty()) continue;
        return AnswerCandidate{index, std::move(text), fingerprint_message(message)};
    }
    return std::nullopt;
}

bool baseline_valid(const SideChatRecord& record, const std::vector<Message>& messages) {
    if (!record.base_message_count.has_value() || record.base_fingerprint.empty() ||
        *record.base_message_count > messages.size()) {
        return false;
    }
    const size_t count = static_cast<size_t>(*record.base_message_count);
    return fingerprint_messages(messages, count) == record.base_fingerprint;
}

std::string make_side_chat_title(const std::string& parent_title, const std::string& token) {
    const std::string base = parent_title.empty() ? "Side chat" : "Side chat: " + parent_title;
    return base + kTitleMarker + token + "]";
}

std::optional<std::string> side_chat_token_from_title(const std::string& title) {
    const size_t begin = title.rfind(kTitleMarker);
    if (begin == std::string::npos || title.size() < 2 || title.back() != ']') {
        return std::nullopt;
    }
    const size_t token_begin = begin + std::strlen(kTitleMarker);
    if (token_begin >= title.size() - 1) return std::nullopt;
    const std::string token = title.substr(token_begin, title.size() - 1 - token_begin);
    if (!valid_id(token) || token.size() < 8) return std::nullopt;
    return token;
}

bool process_alive(int64_t pid) {
    if (pid <= 0) return false;
    if (::kill(static_cast<pid_t>(pid), 0) == 0) return true;
    return errno == EPERM;
}

// The mutex orders threads in this process; flock orders all cooperating
// processes.  The lock is acquired before reading registry state and released
// only after the corresponding commit (or abort) is complete.
//
// Side-chat lock order is registry -> SessionStore::MutationGuard.  Registration
// narrows that to registry -> parent mutation -> side mutation; bring-back uses
// registry -> side mutation.  Never acquire the registry while holding
// AgentSession::state_mu_ or a MutationGuard.  AgentSession is constructed only
// after the registration guards have been released.  Heartbeat/finalization are
// deliberately registry-only so they never wait on a worker's state/mutation
// locks and never introduce the inverse order.
class RegistryLock {
public:
    RegistryLock() : mutex_lock_(g_registry_mutex) {
        std::error_code ec;
        fs::create_directories(side_chats_dir(), ec);
        if (ec) {
            error_ = "cannot create side-chat registry directory: " + ec.message();
            return;
        }
        fd_ = ::open(side_chat_registry_lock_path().c_str(), O_RDWR | O_CREAT, 0600);
        if (fd_ < 0) {
            error_ = "cannot open side-chat registry lock: " + std::string(std::strerror(errno));
            return;
        }
        for (;;) {
            if (::flock(fd_, LOCK_EX) == 0) {
                locked_ = true;
                break;
            }
            if (errno != EINTR) {
                error_ = "cannot lock side-chat registry: " + std::string(std::strerror(errno));
                break;
            }
        }
    }

    ~RegistryLock() {
        if (fd_ >= 0) {
            if (locked_) (void)::flock(fd_, LOCK_UN);
            (void)::close(fd_);
        }
    }

    RegistryLock(const RegistryLock&) = delete;
    RegistryLock& operator=(const RegistryLock&) = delete;

    bool ok() const noexcept { return locked_; }
    const std::string& error() const noexcept { return error_; }

private:
    std::unique_lock<std::mutex> mutex_lock_;
    int fd_ = -1;
    bool locked_ = false;
    std::string error_;
};

struct PendingRegistration {
    std::string token;
    std::string parent_id;
    std::string parent_title;
    std::string prompt;
    std::string side_id;
    std::optional<uint64_t> base_message_count;
    std::string base_fingerprint;
    int64_t owner_pid = 0;
    uint64_t created_at = 0;
    uint64_t updated_at = 0;
};

struct RegistryState {
    std::vector<SideChatRecord> records;
    std::vector<PendingRegistration> pending;
};

Json pending_to_json(const PendingRegistration& pending) {
    Json j = Json::object();
    j["token"] = pending.token;
    j["parent_id"] = pending.parent_id;
    j["parent_title"] = pending.parent_title;
    j["prompt"] = pending.prompt;
    j["side_id"] = pending.side_id;
    if (pending.base_message_count.has_value()) {
        j["base_message_count"] = static_cast<int64_t>(*pending.base_message_count);
    }
    j["base_fingerprint"] = pending.base_fingerprint;
    j["owner_pid"] = pending.owner_pid;
    j["created_at"] = static_cast<int64_t>(pending.created_at);
    j["updated_at"] = static_cast<int64_t>(pending.updated_at);
    return j;
}

PendingRegistration pending_from_json(const Json& j) {
    PendingRegistration pending;
    pending.token = first_string(j, {"token", "registration_token"});
    pending.parent_id = first_string(j, {"parent_id", "parent"});
    pending.parent_title = first_string(j, {"parent_title"});
    pending.prompt = first_string(j, {"prompt", "text"});
    pending.side_id = first_string(j, {"side_id", "id"});
    if (j["base_message_count"].is_number() && j["base_message_count"].as_int(-1) >= 0) {
        pending.base_message_count = static_cast<uint64_t>(j["base_message_count"].as_int(0));
    }
    pending.base_fingerprint = first_string(j, {"base_fingerprint"});
    pending.owner_pid = j.get_int("owner_pid", 0);
    pending.created_at = non_negative_timestamp(j.get_int("created_at", 0));
    pending.updated_at = non_negative_timestamp(j.get_int("updated_at", pending.created_at));
    return pending;
}

Result<RegistryState> read_state_locked() {
    const fs::path path = side_chat_registry_path();
    std::error_code ec;
    const bool exists = fs::exists(path, ec);
    if (ec) return Result<RegistryState>::failure("cannot inspect side-chat registry: " + ec.message());
    RegistryState state;
    if (!exists) return Result<RegistryState>::success(std::move(state));

    std::ifstream input(path, std::ios::binary);
    if (!input) return Result<RegistryState>::failure("cannot open side-chat registry: " + path.string());
    const std::string content((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    std::string parse_error;
    auto parsed = Json::parse(content, &parse_error);
    if (!parsed) return Result<RegistryState>::failure("cannot parse side-chat registry: " + parse_error);

    const Json* entries = nullptr;
    if (parsed->is_array()) {
        entries = &*parsed;
    } else if (parsed->is_object()) {
        for (const char* key : {"side_chats", "chats", "entries"}) {
            if (!parsed->contains(key)) continue;
            if (!(*parsed)[key].is_array()) {
                return Result<RegistryState>::failure("invalid side-chat registry field: " + std::string(key));
            }
            entries = &(*parsed)[key];
            break;
        }
    } else {
        return Result<RegistryState>::failure("invalid side-chat registry root");
    }

    if (entries != nullptr) {
        for (const Json& value : entries->as_array()) {
            if (!value.is_object()) {
                return Result<RegistryState>::failure("invalid side-chat registry entry");
            }
            state.records.push_back(SideChatRecord::from_json(value));
        }
    } else if (parsed->is_object()) {
        // Read the original map-shaped registry as a compatibility path.
        for (const auto& [key, value] : parsed->as_object()) {
            if (key == "version" || key == "pending" || key == "registrations" ||
                key == "side_chats" || key == "chats" || key == "entries" || !value.is_object()) {
                continue;
            }
            SideChatRecord record = SideChatRecord::from_json(value);
            if (record.id.empty()) record.id = key;
            state.records.push_back(std::move(record));
        }
    }

    if (parsed->is_object() && parsed->contains("pending")) {
        const Json& pending = (*parsed)["pending"];
        if (!pending.is_array()) return Result<RegistryState>::failure("invalid pending registry field");
        for (const Json& value : pending.as_array()) {
            if (!value.is_object()) return Result<RegistryState>::failure("invalid pending registry entry");
            state.pending.push_back(pending_from_json(value));
        }
    } else if (parsed->is_object() && parsed->contains("registrations")) {
        const Json& pending = (*parsed)["registrations"];
        if (!pending.is_array()) return Result<RegistryState>::failure("invalid registrations registry field");
        for (const Json& value : pending.as_array()) {
            if (!value.is_object()) return Result<RegistryState>::failure("invalid registration entry");
            state.pending.push_back(pending_from_json(value));
        }
    }

    std::unordered_set<std::string> ids;
    for (const SideChatRecord& record : state.records) {
        if (!valid_id(record.id) || !valid_id(record.parent_id)) {
            return Result<RegistryState>::failure("invalid side-chat registry id or parent_id");
        }
        if (!ids.insert(record.id).second) {
            return Result<RegistryState>::failure("duplicate side-chat registry id: " + record.id);
        }
    }
    std::unordered_set<std::string> tokens;
    for (const PendingRegistration& pending : state.pending) {
        if (!valid_id(pending.token) || !valid_id(pending.parent_id) ||
            (!pending.side_id.empty() && !valid_id(pending.side_id))) {
            return Result<RegistryState>::failure("invalid pending side-chat registration");
        }
        if (!tokens.insert(pending.token).second) {
            return Result<RegistryState>::failure("duplicate pending side-chat token: " + pending.token);
        }
    }
    return Result<RegistryState>::success(std::move(state));
}

Result<void> write_state_locked(const RegistryState& state) {
    const fs::path directory = side_chats_dir();
    const fs::path path = side_chat_registry_path();
    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec) return Result<void>::failure("cannot create side-chat registry directory: " + ec.message());

    Json root = Json::object();
    root["version"] = static_cast<int64_t>(2);
    Json records = Json::array();
    for (const SideChatRecord& record : state.records) records.push_back(record.to_json());
    root["side_chats"] = std::move(records);
    Json pending = Json::array();
    for (const PendingRegistration& registration : state.pending) {
        pending.push_back(pending_to_json(registration));
    }
    root["pending"] = std::move(pending);
    const std::string payload = root.dump(2) + "\n";

    fs::path temporary = path;
    temporary += ".tmp." + std::to_string(static_cast<long long>(::getpid())) + "." +
                 std::to_string(++g_temp_counter);
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return Result<void>::failure("cannot write side-chat registry: " + std::string(std::strerror(errno)));

    size_t offset = 0;
    bool okay = true;
    while (offset < payload.size()) {
        const ssize_t written = ::write(fd, payload.data() + offset, payload.size() - offset);
        if (written < 0) {
            if (errno == EINTR) continue;
            okay = false;
            break;
        }
        if (written == 0) {
            okay = false;
            break;
        }
        offset += static_cast<size_t>(written);
    }
    if (okay && ::fsync(fd) != 0) okay = false;
    if (::close(fd) != 0) okay = false;
    if (!okay) {
        const std::string detail = std::strerror(errno);
        std::error_code ignored;
        fs::remove(temporary, ignored);
        return Result<void>::failure("cannot write side-chat registry: " + detail);
    }
    fs::rename(temporary, path, ec);
    if (ec) {
        const std::string detail = ec.message();
        std::error_code ignored;
        fs::remove(temporary, ignored);
        return Result<void>::failure("cannot commit side-chat registry: " + detail);
    }
    (void)::chmod(path.c_str(), 0600);
    return Result<void>::success();
}

SideChatRecord normalized_record(SideChatRecord record) {
    const uint64_t now = unix_time_ms();
    if (record.created_at == 0) record.created_at = now;
    if (record.updated_at == 0) record.updated_at = record.created_at;
    if (record.status.empty()) record.status = "running";
    if (record.quote.empty() && !record.answer.empty()) record.quote = side_chat_quote(record.answer);
    // Do not infer completeness here.  In particular, an explicit
    // answer_complete=false must survive a save/finalize round trip.  Legacy
    // JSON without the field is handled only by SideChatRecord::from_json.
    if (record.status != "completed") record.answer_complete = false;
    return record;
}

bool upsert_record(RegistryState& state, const SideChatRecord& record) {
    for (SideChatRecord& existing : state.records) {
        if (existing.id != record.id) continue;
        existing = record;
        return false;
    }
    state.records.push_back(record);
    return true;
}

Result<std::optional<size_t>> find_record_index(const RegistryState& state, std::string_view id_or_prefix) {
    const std::string needle(id_or_prefix);
    if (!valid_id(needle)) return Result<std::optional<size_t>>::failure("invalid side chat id");
    for (size_t i = 0; i < state.records.size(); ++i) {
        if (state.records[i].id == needle) return Result<std::optional<size_t>>::success(i);
    }
    std::optional<size_t> match;
    for (size_t i = 0; i < state.records.size(); ++i) {
        const std::string& id = state.records[i].id;
        if (id.size() <= needle.size() || id.compare(0, needle.size(), needle) != 0) continue;
        if (match.has_value()) {
            return Result<std::optional<size_t>>::failure(
                "ambiguous side chat prefix '" + needle + "'");
        }
        match = i;
    }
    return Result<std::optional<size_t>>::success(match);
}

Result<bool> reconcile_side_chats_locked(SessionStore& store, RegistryState& state,
                                         uint64_t stale_after_ms,
                                         SideChatReconciliationReport& report);

Result<void> update_record_transaction(const SideChatRecord& record, bool reconcile_first) {
    RegistryLock lock;
    if (!lock.ok()) return Result<void>::failure(lock.error());
    auto loaded = read_state_locked();
    if (!loaded) return Result<void>::failure(loaded.err);
    RegistryState state = std::move(loaded.value());
    if (reconcile_first) {
        SessionStore store;
        SideChatReconciliationReport report;
        auto changed = reconcile_side_chats_locked(store, state, kDefaultStaleAfterMs, report);
        if (!changed) return Result<void>::failure(changed.err);
        if (changed.value()) {
            auto written = write_state_locked(state);
            if (!written) return Result<void>::failure(written.err);
        }
    }
    upsert_record(state, normalized_record(record));
    return write_state_locked(state);
}

bool record_is_stale(const SideChatRecord& record, uint64_t now, uint64_t stale_after_ms) {
    if (record.status != "running") return false;
    if (record.owner_pid > 0 && !process_alive(record.owner_pid)) return true;
    if (stale_after_ms == 0) return false;
    const uint64_t last = record.heartbeat_at != 0 ? record.heartbeat_at
        : record.updated_at != 0 ? record.updated_at : record.created_at;
    return last > 0 && now > last && now - last > stale_after_ms;
}

void quarantine_record(SideChatRecord& record, const std::string& reason, uint64_t now) {
    if (!record.answer.empty() && record.partial_answer.empty()) record.partial_answer = record.answer;
    record.answer.clear();
    record.quote.clear();
    record.answer_message_index.reset();
    record.answer_fingerprint.clear();
    record.answer_complete = false;
    record.answer_source.clear();
    record.status = "stale";
    record.error = reason;
    record.owner_pid = 0;
    record.heartbeat_at = 0;
    record.updated_at = now;
}

std::optional<std::pair<uint64_t, std::string>> verify_baseline(
    SessionStore& store, const SessionMeta& meta,
    std::optional<uint64_t> expected_count = std::nullopt,
    const std::string& expected_fingerprint = {}) {
    auto copy = store.load_full(meta.id);
    if (!copy || !meta.parent.has_value()) return std::nullopt;
    const auto& messages = copy.value().messages;
    if (expected_count.has_value()) {
        if (*expected_count <= messages.size() && !expected_fingerprint.empty() &&
            fingerprint_messages(messages, static_cast<size_t>(*expected_count)) == expected_fingerprint) {
            return std::make_pair(*expected_count, expected_fingerprint);
        }
        // An intent's verified baseline must never be silently replaced with
        // a different parent snapshot during recovery.
        return std::nullopt;
    }
    auto parent = store.load_full(*meta.parent);
    if (!parent || parent.value().messages.size() > messages.size()) return std::nullopt;
    const size_t count = parent.value().messages.size();
    const std::string fingerprint = fingerprint_messages(parent.value().messages, count);
    if (fingerprint_messages(messages, count) != fingerprint) return std::nullopt;
    return std::make_pair(static_cast<uint64_t>(count), fingerprint);
}

SideChatRecord recovered_record(SessionStore& store, const SessionMeta& meta,
                                const std::string& token, const std::string& prompt,
                                std::optional<uint64_t> expected_count = std::nullopt,
                                const std::string& expected_fingerprint = {}) {
    const uint64_t now = unix_time_ms();
    SideChatRecord record;
    record.id = meta.id;
    record.parent_id = meta.parent.value_or("");
    record.prompt = prompt;
    record.registration_token = token;
    record.status = "stale";
    record.error = "recovered side-chat fork; original run status is unknown";
    record.created_at = meta.created != 0 ? meta.created : now;
    record.updated_at = now;
    record.answer_complete = false;
    if (auto baseline = verify_baseline(store, meta, expected_count, expected_fingerprint)) {
        record.base_message_count = baseline->first;
        record.base_fingerprint = baseline->second;
    } else {
        record.error += "; transcript baseline could not be verified";
    }
    return record;
}

Result<bool> reconcile_side_chats_locked(SessionStore& store, RegistryState& state,
                                         uint64_t stale_after_ms,
                                         SideChatReconciliationReport& report) {
    auto loaded_metas = store.list_metas(true);
    if (!loaded_metas) return Result<bool>::failure(loaded_metas.err);
    const std::vector<SessionMeta> metas = loaded_metas.value();
    std::unordered_map<std::string, size_t> by_id;
    std::unordered_map<std::string, size_t> by_token;
    std::unordered_set<std::string> ambiguous_tokens;
    for (size_t i = 0; i < metas.size(); ++i) {
        by_id[metas[i].id] = i;
        if (auto token = side_chat_token_from_title(metas[i].title)) {
            const auto inserted = by_token.emplace(*token, i);
            if (!inserted.second && inserted.first->second != i) ambiguous_tokens.insert(*token);
        }
    }

    bool changed = false;
    const uint64_t now = unix_time_ms();
    // Resolve write-ahead intents first.  A matching fork is registered as
    // stale, never guessed to be complete; an unmatched dead intent is removed.
    for (size_t i = 0; i < state.pending.size();) {
        PendingRegistration& pending = state.pending[i];
        size_t meta_index = metas.size();
        if (!pending.side_id.empty()) {
            auto found = by_id.find(pending.side_id);
            if (found != by_id.end()) meta_index = found->second;
        }
        if (meta_index == metas.size()) {
            if (ambiguous_tokens.find(pending.token) != ambiguous_tokens.end()) {
                return Result<bool>::failure(
                    "ambiguous side-chat token recovery for token " + pending.token);
            }
            auto found = by_token.find(pending.token);
            if (found != by_token.end()) meta_index = found->second;
        }
        if (meta_index == metas.size() && pending.side_id.empty()) {
            // If a process died after fork_session returned but before it
            // could publish side_id/title, recover only a unique fresh fork
            // with the exact default fork title and parent.  Ambiguity is a
            // hard error; never attach an intent to an arbitrary thread.
            const std::string default_title = pending.parent_title.empty()
                ? "Fork" : pending.parent_title + " (fork)";
            size_t candidate = metas.size();
            for (size_t candidate_index = 0; candidate_index < metas.size(); ++candidate_index) {
                const SessionMeta& candidate_meta = metas[candidate_index];
                if (!candidate_meta.parent.has_value() ||
                    *candidate_meta.parent != pending.parent_id ||
                    candidate_meta.title != default_title ||
                    (candidate_meta.created != 0 && pending.created_at != 0 &&
                     candidate_meta.created + 1000 < pending.created_at)) {
                    continue;
                }
                if (candidate != metas.size()) {
                    return Result<bool>::failure(
                        "ambiguous side-chat pending fork recovery for token " + pending.token);
                }
                candidate = candidate_index;
            }
            if (candidate != metas.size()) meta_index = candidate;
        }
        if (meta_index < metas.size()) {
            const SessionMeta& meta = metas[meta_index];
            if (meta.parent.has_value() && *meta.parent == pending.parent_id) {
                const bool exists = std::any_of(state.records.begin(), state.records.end(),
                    [&meta](const SideChatRecord& record) { return record.id == meta.id; });
                if (!exists) {
                    state.records.push_back(recovered_record(
                        store, meta, pending.token, pending.prompt,
                        pending.base_message_count, pending.base_fingerprint));
                    ++report.registered_orphans;
                }
                state.pending.erase(state.pending.begin() + static_cast<std::ptrdiff_t>(i));
                ++report.removed_pending;
                changed = true;
                continue;
            }
        }
        const uint64_t last = pending.updated_at != 0 ? pending.updated_at : pending.created_at;
        const bool dead_owner = pending.owner_pid > 0 && !process_alive(pending.owner_pid);
        const bool expired = stale_after_ms > 0 && last > 0 && now > last && now - last > stale_after_ms;
        if (dead_owner || expired) {
            state.pending.erase(state.pending.begin() + static_cast<std::ptrdiff_t>(i));
            ++report.removed_pending;
            changed = true;
            continue;
        }
        ++i;
    }

    // Registry loss can remove both the actual record and its pending intent.
    // The title token provides a conservative recovery path; missing or
    // unverifiable baselines remain stale and are not bring-back eligible.
    for (const SessionMeta& meta : metas) {
        auto token = side_chat_token_from_title(meta.title);
        if (!token || !meta.parent.has_value() || !valid_id(*meta.parent)) continue;
        const bool exists = std::any_of(state.records.begin(), state.records.end(),
            [&meta](const SideChatRecord& record) { return record.id == meta.id; });
        if (exists) continue;
        if (ambiguous_tokens.find(*token) != ambiguous_tokens.end()) {
            return Result<bool>::failure(
                "ambiguous side-chat orphan recovery for token " + *token);
        }
        const bool pending = std::any_of(state.pending.begin(), state.pending.end(),
            [&token](const PendingRegistration& registration) {
                return registration.token == *token;
            });
        if (pending) continue;
        state.records.push_back(recovered_record(store, meta, *token, ""));
        ++report.registered_orphans;
        changed = true;
    }

    for (SideChatRecord& record : state.records) {
        if (record.status != "running") continue;
        const auto meta = by_id.find(record.id);
        if (meta == by_id.end()) {
            // Metadata-only directory scans do not take each session's mutation
            // guard.  A live, freshly heartbeated owner can briefly be absent
            // from a scan; do not quarantine it solely for that observation.
            const bool live_and_fresh = record.owner_pid > 0 && process_alive(record.owner_pid) &&
                                        !record_is_stale(record, now, stale_after_ms);
            if (live_and_fresh) continue;
            quarantine_record(record, "side-chat session is missing; running record quarantined", now);
            ++report.stale_running;
            changed = true;
        } else if (record_is_stale(record, now, stale_after_ms)) {
            quarantine_record(record, "side-chat owner or heartbeat is stale; partial answer quarantined", now);
            ++report.stale_running;
            changed = true;
        }
    }
    return Result<bool>::success(changed);
}

Result<SessionMeta> resolve_validated_parent_locked(SessionStore& store,
                                                     std::string_view parent_id,
                                                     const RegistryState& state) {
    if (!valid_id(parent_id)) return Result<SessionMeta>::failure("invalid parent session id");
    auto resolved = store.resolve_id(parent_id);
    if (!resolved) return Result<SessionMeta>::failure(resolved.err);
    if (!valid_id(resolved.value())) return Result<SessionMeta>::failure("invalid resolved parent session id");
    auto meta = store.load_meta(resolved.value());
    if (!meta) return Result<SessionMeta>::failure(meta.err);

    SessionMeta current = meta.value();
    std::unordered_set<std::string> visited;
    for (size_t depth = 0; depth < kMaxParentLinks; ++depth) {
        if (!valid_id(current.id)) return Result<SessionMeta>::failure("invalid id in side-chat parent chain");
        if (!visited.insert(current.id).second) {
            return Result<SessionMeta>::failure("cycle in side-chat parent chain at " + current.id);
        }
        const bool registered = std::any_of(state.records.begin(), state.records.end(),
            [&current](const SideChatRecord& record) { return record.id == current.id; });
        if (registered || side_chat_token_from_title(current.title).has_value()) {
            return Result<SessionMeta>::failure(
                "side chat of a side chat is not allowed (side-chat session: " + current.id + ")");
        }
        if (!current.parent.has_value() || current.parent->empty()) {
            return Result<SessionMeta>::success(std::move(meta.value()));
        }
        const std::string ancestor_id = *current.parent;
        if (!valid_id(ancestor_id)) {
            return Result<SessionMeta>::failure("invalid parent link in side-chat parent chain");
        }
        auto ancestor = store.load_meta(ancestor_id);
        if (!ancestor) {
            return Result<SessionMeta>::failure(
                "cannot validate side-chat parent chain at " + ancestor_id + ": " + ancestor.err);
        }
        current = std::move(ancestor.value());
    }
    return Result<SessionMeta>::failure("side-chat parent chain is too deep");
}

PermissionMode effective_permission_mode(SideChatPermissionPolicy policy) {
    return policy == SideChatPermissionPolicy::ReadOnly ? PermissionMode::ReadOnly
                                                        : PermissionMode::Ask;
}

struct RunControl {
    bool done = false;
    bool saw_done = false;
    bool had_error = false;
    bool timed_out = false;
    bool cancelled = false;
    bool tool_activity = false;
    std::string error;
    std::string current_text;
    std::string last_text;
};

void consume_run_event(const Event& event, const SideChatRunOptions& options, RunControl& control) {
    if (event.kind == Event::Kind::PermissionRequest) {
        Decision decision = Decision::Deny;
        // Never infer approval from Config::mode or PermissionMode::Full.
        // Only an explicit Ask callback can approve a mutating request.  The
        // callback is decision-only: the worker may hold state_mu_ and its
        // MutationGuard while awaiting this reply, so calling SessionStore or
        // registry APIs here can invert lock order and deadlock both threads.
        if (options.permission_policy == SideChatPermissionPolicy::Ask && options.permission_handler) {
            try {
                decision = options.permission_handler(event);
            } catch (...) {
                decision = Decision::Deny;
                control.had_error = true;
                control.error = "side-chat permission handler failed";
            }
        }
        if (event.permission_reply) event.permission_reply->set_value(decision);
        return;
    }
    if (event.kind == Event::Kind::TextDelta) {
        control.current_text += event.text;
        return;
    }
    if (event.kind == Event::Kind::ToolStart || event.kind == Event::Kind::ToolEnd) {
        control.tool_activity = true;
        if (event.kind == Event::Kind::ToolStart && !control.current_text.empty()) {
            control.last_text = control.current_text;
            control.current_text.clear();
        }
        return;
    }
    if (event.kind == Event::Kind::UserMessageCommitted) {
        if (!control.current_text.empty()) {
            control.last_text = control.current_text;
            control.current_text.clear();
        }
        return;
    }
    if (event.kind == Event::Kind::Error) {
        control.had_error = true;
        if (!event.text.empty()) control.error = event.text;
        return;
    }
    if (event.kind == Event::Kind::Done) {
        control.done = true;
        control.saw_done = true;
        if (!control.current_text.empty()) {
            control.last_text = control.current_text;
            control.current_text.clear();
        }
        if (event.text == "cancelled") {
            control.cancelled = true;
            if (control.error.empty()) control.error = "side chat cancelled";
        }
    }
}

std::string streamed_answer(const RunControl& control) {
    return !control.current_text.empty() ? control.current_text : control.last_text;
}

Result<void> heartbeat_record(const std::string& side_id, uint64_t heartbeat_at) {
    // Deliberately registry-only.  Taking state_mu_ or the side MutationGuard
    // here could stall liveness behind the worker and could invert the worker's
    // state -> mutation order if a callback ever acquires the registry.
    RegistryLock lock;
    if (!lock.ok()) return Result<void>::failure(lock.error());
    auto loaded = read_state_locked();
    if (!loaded) return Result<void>::failure(loaded.err);
    RegistryState state = std::move(loaded.value());
    bool found = false;
    for (SideChatRecord& record : state.records) {
        if (record.id != side_id) continue;
        found = true;
        if (record.status != "running") {
            return Result<void>::failure("side-chat record is no longer running: " + side_id);
        }
        record.heartbeat_at = heartbeat_at;
        break;
    }
    if (!found) return Result<void>::failure("side-chat record disappeared during heartbeat: " + side_id);
    return write_state_locked(state);
}

Result<void> finalize_record_transaction(SideChatRecord record) {
    // Registry-only, like heartbeat.  The run loop releases its transcript
    // MutationGuard before calling this function; no session/state lock is
    // acquired while the registry lock is held.
    RegistryLock lock;
    if (!lock.ok()) return Result<void>::failure(lock.error());
    auto loaded = read_state_locked();
    if (!loaded) return Result<void>::failure(loaded.err);
    RegistryState state = std::move(loaded.value());
    for (const SideChatRecord& existing : state.records) {
        if (existing.id == record.id && !existing.registration_token.empty() &&
            !record.registration_token.empty() && existing.registration_token != record.registration_token) {
            return Result<void>::failure("side-chat registration token changed during run: " + record.id);
        }
    }
    upsert_record(state, normalized_record(std::move(record)));
    return write_state_locked(state);
}

}  // namespace

const char* side_chat_permission_policy_to_string(SideChatPermissionPolicy policy) noexcept {
    switch (policy) {
        case SideChatPermissionPolicy::Deny: return "deny";
        case SideChatPermissionPolicy::ReadOnly: return "readonly";
        case SideChatPermissionPolicy::Ask: return "ask";
    }
    return "ask";
}

Json SideChatRecord::to_json() const {
    Json j = Json::object();
    j["id"] = id;
    j["parent_id"] = parent_id;
    j["prompt"] = prompt;
    if (base_message_count.has_value()) j["base_message_count"] = static_cast<int64_t>(*base_message_count);
    j["answer"] = answer;
    j["quote"] = quote;
    j["status"] = status;
    j["error"] = error;
    j["created_at"] = static_cast<int64_t>(created_at);
    j["updated_at"] = static_cast<int64_t>(updated_at);
    j["registration_token"] = registration_token;
    j["base_fingerprint"] = base_fingerprint;
    j["owner_pid"] = owner_pid;
    j["heartbeat_at"] = static_cast<int64_t>(heartbeat_at);
    if (answer_message_index.has_value()) {
        j["answer_message_index"] = static_cast<int64_t>(*answer_message_index);
    }
    j["answer_fingerprint"] = answer_fingerprint;
    j["answer_complete"] = answer_complete;
    j["partial_answer"] = partial_answer;
    j["answer_source"] = answer_source;
    return j;
}

SideChatRecord SideChatRecord::from_json(const Json& j) {
    SideChatRecord record;
    record.id = first_string(j, {"id", "side_chat_id", "side_id", "session_id"});
    record.parent_id = first_string(j, {"parent_id", "parent", "parent_session_id"});
    record.prompt = first_string(j, {"prompt", "text"});
    if (j["base_message_count"].is_number() && j["base_message_count"].as_int(-1) >= 0) {
        record.base_message_count = static_cast<uint64_t>(j["base_message_count"].as_int(0));
    }
    record.answer = first_string(j, {"answer", "answer_text"});
    record.quote = first_string(j, {"quote", "markdown_quote"});
    record.status = first_string(j, {"status"});
    if (record.status.empty()) record.status = record.answer.empty() ? "running" : "completed";
    record.error = first_string(j, {"error"});
    record.created_at = non_negative_timestamp(j.get_int("created_at", j.get_int("created", 0)));
    record.updated_at = non_negative_timestamp(j.get_int("updated_at", j.get_int("updated", record.created_at)));
    record.registration_token = first_string(j, {"registration_token", "token"});
    record.base_fingerprint = first_string(j, {"base_fingerprint"});
    record.owner_pid = j.get_int("owner_pid", 0);
    record.heartbeat_at = non_negative_timestamp(j.get_int("heartbeat_at", 0));
    if (j["answer_message_index"].is_number() && j["answer_message_index"].as_int(-1) >= 0) {
        record.answer_message_index = static_cast<uint64_t>(j["answer_message_index"].as_int(0));
    }
    record.answer_fingerprint = first_string(j, {"answer_fingerprint"});
    if (j["answer_complete"].is_bool()) {
        record.answer_complete = j["answer_complete"].as_bool(false);
    } else {
        // Legacy completed records had no explicit flag.  Never apply this
        // inference to running, failed, cancelled, timeout, or stale records.
        record.answer_complete = record.status == "completed" && !record.answer.empty();
    }
    record.partial_answer = first_string(j, {"partial_answer"});
    record.answer_source = first_string(j, {"answer_source"});
    if (record.quote.empty() && !record.answer.empty()) record.quote = side_chat_quote(record.answer);
    return record;
}

Json SideChatResult::to_json() const {
    Json j = Json::object();
    j["parent_id"] = parent_id;
    j["side_chat_id"] = side_chat_id;
    j["answer"] = answer;
    j["quote"] = quote;
    j["effective_mode"] = permission_mode_to_str(effective_mode);
    j["permission_policy"] = side_chat_permission_policy_to_string(permission_policy);
    j["timed_out"] = timed_out;
    j["cancelled"] = cancelled;
    j["record"] = record.to_json();
    j["parent"] = parent_meta.to_json();
    j["side"] = side_meta.to_json();
    return j;
}

Json SideChatBringBack::to_json() const {
    Json j = Json::object();
    j["parent_id"] = parent_id;
    j["side_chat_id"] = side_chat_id;
    j["answer"] = answer;
    j["quote"] = quote;
    j["composer_text"] = composer_text;
    if (answer_message_index.has_value()) {
        j["answer_message_index"] = static_cast<int64_t>(*answer_message_index);
    }
    j["answer_source"] = answer_source;
    return j;
}

fs::path side_chats_dir() {
    return home_dir() / "side-chats";
}

fs::path side_chat_registry_path() {
    return side_chats_dir() / "registry.json";
}

fs::path side_chat_registry_lock_path() {
    return side_chats_dir() / "registry.lock";
}

std::string side_chat_quote(std::string_view answer) {
    if (answer.empty()) return {};
    std::string out;
    out.reserve(answer.size() + 16);
    size_t begin = 0;
    while (begin < answer.size()) {
        const size_t newline = answer.find('\n', begin);
        const size_t end = newline == std::string_view::npos ? answer.size() : newline;
        if (!out.empty()) out.push_back('\n');
        const std::string_view line = answer.substr(begin, end - begin);
        if (!line.empty() && line.back() == '\r') {
            out += "> ";
            out.append(line.data(), line.size() - 1);
        } else if (line.empty()) {
            out += ">";
        } else {
            out += "> ";
            out.append(line.data(), line.size());
        }
        if (newline == std::string_view::npos) break;
        begin = newline + 1;
        if (begin == answer.size()) break;
    }
    return out;
}

Result<SideChatReconciliationReport> reconcile_side_chats(SessionStore& store,
                                                            uint64_t stale_after_ms) {
    RegistryLock lock;
    if (!lock.ok()) return Result<SideChatReconciliationReport>::failure(lock.error());
    auto loaded = read_state_locked();
    if (!loaded) return Result<SideChatReconciliationReport>::failure(loaded.err);
    RegistryState state = std::move(loaded.value());
    SideChatReconciliationReport report;
    auto changed = reconcile_side_chats_locked(store, state, stale_after_ms, report);
    if (!changed) return Result<SideChatReconciliationReport>::failure(changed.err);
    if (changed.value()) {
        auto written = write_state_locked(state);
        if (!written) return Result<SideChatReconciliationReport>::failure(written.err);
    }
    return Result<SideChatReconciliationReport>::success(report);
}

Result<void> save_side_chat(const SideChatRecord& record) {
    if (!valid_id(record.id)) return Result<void>::failure("invalid side chat id");
    if (!valid_id(record.parent_id)) return Result<void>::failure("invalid side chat parent id");
    return update_record_transaction(record, true);
}

Result<std::vector<SideChatRecord>> list_side_chats() {
    RegistryLock lock;
    if (!lock.ok()) return Result<std::vector<SideChatRecord>>::failure(lock.error());
    auto loaded = read_state_locked();
    if (!loaded) return Result<std::vector<SideChatRecord>>::failure(loaded.err);
    RegistryState state = std::move(loaded.value());
    SessionStore store;
    SideChatReconciliationReport report;
    auto changed = reconcile_side_chats_locked(store, state, kDefaultStaleAfterMs, report);
    if (!changed) return Result<std::vector<SideChatRecord>>::failure(changed.err);
    if (changed.value()) {
        auto written = write_state_locked(state);
        if (!written) return Result<std::vector<SideChatRecord>>::failure(written.err);
    }
    std::sort(state.records.begin(), state.records.end(), [](const SideChatRecord& a, const SideChatRecord& b) {
        if (a.updated_at != b.updated_at) return a.updated_at > b.updated_at;
        if (a.created_at != b.created_at) return a.created_at > b.created_at;
        return a.id < b.id;
    });
    return Result<std::vector<SideChatRecord>>::success(std::move(state.records));
}

Result<std::optional<SideChatRecord>> find_side_chat(std::string_view id_or_prefix) {
    RegistryLock lock;
    if (!lock.ok()) return Result<std::optional<SideChatRecord>>::failure(lock.error());
    auto loaded = read_state_locked();
    if (!loaded) return Result<std::optional<SideChatRecord>>::failure(loaded.err);
    RegistryState state = std::move(loaded.value());
    SessionStore store;
    SideChatReconciliationReport report;
    auto changed = reconcile_side_chats_locked(store, state, kDefaultStaleAfterMs, report);
    if (!changed) return Result<std::optional<SideChatRecord>>::failure(changed.err);
    if (changed.value()) {
        auto written = write_state_locked(state);
        if (!written) return Result<std::optional<SideChatRecord>>::failure(written.err);
    }
    auto found = find_record_index(state, id_or_prefix);
    if (!found) return Result<std::optional<SideChatRecord>>::failure(found.err);
    if (!found.value().has_value()) return Result<std::optional<SideChatRecord>>::success(std::nullopt);
    return Result<std::optional<SideChatRecord>>::success(state.records[*found.value()]);
}

Result<SideChatRecord> load_side_chat(std::string_view id_or_prefix) {
    auto found = find_side_chat(id_or_prefix);
    if (!found) return Result<SideChatRecord>::failure(found.err);
    if (!found.value().has_value()) {
        return Result<SideChatRecord>::failure("side chat not found: " + std::string(id_or_prefix));
    }
    return Result<SideChatRecord>::success(std::move(*found.value()));
}

Result<void> validate_side_chat_parent(SessionStore& store, std::string_view parent_id) {
    RegistryLock lock;
    if (!lock.ok()) return Result<void>::failure(lock.error());
    auto loaded = read_state_locked();
    if (!loaded) return Result<void>::failure(loaded.err);
    RegistryState state = std::move(loaded.value());
    SideChatReconciliationReport report;
    auto changed = reconcile_side_chats_locked(store, state, kDefaultStaleAfterMs, report);
    if (!changed) return Result<void>::failure(changed.err);
    if (changed.value()) {
        auto written = write_state_locked(state);
        if (!written) return Result<void>::failure(written.err);
    }
    auto validated = resolve_validated_parent_locked(store, parent_id, state);
    if (!validated) return Result<void>::failure(validated.err);
    return Result<void>::success();
}

Result<SideChatResult> run_side_chat_with_options(
    std::shared_ptr<SessionStore> store,
    const Config& cfg,
    std::string_view parent_id,
    std::string prompt,
    const SideChatRunOptions& options) {
    if (!store) store = std::make_shared<SessionStore>();
    const size_t first_non_space = prompt.find_first_not_of(" \t\r\n");
    if (first_non_space == std::string::npos) {
        return Result<SideChatResult>::failure("side chat prompt is empty");
    }
    // AgentSession interprets core slash commands natively.  Refuse them
    // explicitly rather than accidentally running /fork, /clear, etc. on a copy.
    if (prompt[first_non_space] == '/') {
        return Result<SideChatResult>::failure(
            "slash-prefix prompts are refused for side chats; send a literal non-command prompt");
    }
    if (options.cancel_flag && options.cancel_flag->load(std::memory_order_acquire)) {
        return Result<SideChatResult>::failure("side chat cancelled before start");
    }
    const auto started_clock = Clock::now();
    const auto deadline = options.timeout_ms > 0
        ? started_clock + std::chrono::milliseconds(options.timeout_ms)
        : Clock::time_point::max();
    auto expired = [&deadline]() { return Clock::now() >= deadline; };

    SessionMeta parent_meta;
    SessionMeta side_meta;
    SideChatRecord record;
    std::string resolved_parent_id;
    Config side_cfg = cfg;
    PermissionMode effective_mode = effective_permission_mode(options.permission_policy);

    // This single critical section covers reconciliation, parent validation,
    // write-ahead intent, fork, and final registration.  Cooperating processes
    // therefore cannot pass the nesting check against different registry snapshots.
    // Lock order is registry -> parent mutation -> side mutation.  No
    // AgentSession state lock is held here; side_session is constructed below,
    // after every registry/mutation guard has been released.
    {
        RegistryLock lock;
        if (!lock.ok()) return Result<SideChatResult>::failure(lock.error());
        auto loaded = read_state_locked();
        if (!loaded) return Result<SideChatResult>::failure(loaded.err);
        RegistryState state = std::move(loaded.value());
        SideChatReconciliationReport report;
        auto changed = reconcile_side_chats_locked(*store, state, options.stale_after_ms, report);
        if (!changed) return Result<SideChatResult>::failure(changed.err);
        if (changed.value()) {
            auto written = write_state_locked(state);
            if (!written) return Result<SideChatResult>::failure(written.err);
        }
        if (!valid_id(parent_id)) {
            return Result<SideChatResult>::failure("invalid parent session id");
        }
        auto resolved = store->resolve_id(parent_id);
        if (!resolved) return Result<SideChatResult>::failure(resolved.err);
        if (!valid_id(resolved.value())) {
            return Result<SideChatResult>::failure("invalid resolved parent session id");
        }
        resolved_parent_id = resolved.value();
        auto parent_mutation = SessionStore::lock_mutation(resolved_parent_id);
        if (!parent_mutation.ok()) {
            return Result<SideChatResult>::failure(
                "cannot lock parent session mutation: " + parent_mutation.error());
        }
        // Validate only after the parent guard is held.  The guard is reentrant
        // for resolve/load/fork and keeps the baseline generation stable until
        // the copied prefix has been verified and registration committed.
        auto parent = resolve_validated_parent_locked(*store, resolved_parent_id, state);
        if (!parent) return Result<SideChatResult>::failure(parent.err);
        parent_meta = parent.value();
        auto parent_full = store->load_full(resolved_parent_id);
        if (!parent_full) return Result<SideChatResult>::failure(parent_full.err);

        PendingRegistration pending;
        pending.token = crypto::generate_uuid_v4();
        pending.parent_id = resolved_parent_id;
        pending.parent_title = parent_meta.title;
        pending.prompt = prompt;
        pending.base_message_count = static_cast<uint64_t>(parent_full.value().messages.size());
        pending.base_fingerprint = fingerprint_messages(
            parent_full.value().messages, parent_full.value().messages.size());
        pending.owner_pid = static_cast<int64_t>(::getpid());
        pending.created_at = unix_time_ms();
        pending.updated_at = pending.created_at;
        state.pending.push_back(pending);
        auto intent_written = write_state_locked(state);
        if (!intent_written) return Result<SideChatResult>::failure(intent_written.err);

        auto remove_intent = [&state, &pending]() {
            state.pending.erase(std::remove_if(state.pending.begin(), state.pending.end(),
                [&pending](const PendingRegistration& candidate) {
                    return candidate.token == pending.token;
                }), state.pending.end());
            return write_state_locked(state);
        };

        auto forked = store->fork_session(resolved_parent_id);
        if (!forked) {
            auto cleaned = remove_intent();
            return Result<SideChatResult>::failure(
                forked.err + (cleaned ? "" : "; pending cleanup failed: " + cleaned.err));
        }
        side_meta = forked.value();
        // Publish the fork id before any title/metadata work.  If the process
        // dies here, reconciliation can find the fork by side_id even when its
        // title is still the ordinary fork title.
        for (PendingRegistration& candidate : state.pending) {
            if (candidate.token == pending.token) candidate.side_id = side_meta.id;
        }
        auto intent_updated = write_state_locked(state);
        if (!intent_updated) return Result<SideChatResult>::failure(intent_updated.err);
        auto side_mutation = SessionStore::lock_mutation(side_meta.id);
        if (!side_mutation.ok()) {
            // Keep the published fork ID and intent for conservative recovery;
            // cleanup would require the very mutation guard that failed here.
            return Result<SideChatResult>::failure(
                "cannot lock side-chat session mutation; recovery intent retained: " +
                side_mutation.error());
        }
        side_meta.parent = resolved_parent_id;
        side_meta.queue.clear();
        side_meta.draft.clear();
        // A side chat is a synchronous, single-prompt fork, never an autonomous
        // continuation of the parent's persistent goal.  The parent's goal and
        // metadata remain byte-untouched; only the copy drops this field.
        side_meta.goal.reset();
        side_meta.title = make_side_chat_title(parent_meta.title, pending.token);
        const std::string chosen_model = options.model.has_value() ? *options.model
            : options.inherit_parent_model && !parent_meta.model.empty() ? parent_meta.model
            : !cfg.model.empty() ? cfg.model : parent_meta.model;
        side_meta.model = chosen_model;
        side_meta.backend = options.backend.has_value() ? *options.backend
            : parent_meta.backend.empty() ? "native" : parent_meta.backend;
        side_meta.mode = effective_mode;
        side_cfg.model = chosen_model;
        side_cfg.mode = effective_mode;
        if (options.permission_policy == SideChatPermissionPolicy::Deny) {
            side_cfg.no_tools = true;
            side_cfg.tools.clear();
        }
        if (options.compaction_enabled.has_value()) {
            side_cfg.compaction_enabled = *options.compaction_enabled;
        }
        auto side_saved = store->save_meta(side_meta);
        if (!side_saved) {
            (void)store->delete_session(side_meta.id);
            auto cleaned = remove_intent();
            return Result<SideChatResult>::failure(
                "cannot save side-chat metadata: " + side_saved.err +
                (cleaned ? "" : "; pending cleanup failed: " + cleaned.err));
        }
        auto copied = store->load_full(side_meta.id);
        if (!copied || !pending.base_message_count.has_value() ||
            *pending.base_message_count > copied.value().messages.size() ||
            fingerprint_messages(copied.value().messages,
                                 static_cast<size_t>(*pending.base_message_count)) != pending.base_fingerprint) {
            (void)store->delete_session(side_meta.id);
            auto cleaned = remove_intent();
            return Result<SideChatResult>::failure(
                "side-chat fork baseline changed during registration" +
                (cleaned ? "" : "; pending cleanup failed: " + cleaned.err));
        }

        record.id = side_meta.id;
        record.parent_id = resolved_parent_id;
        record.prompt = prompt;
        record.base_message_count = pending.base_message_count;
        record.base_fingerprint = pending.base_fingerprint;
        record.registration_token = pending.token;
        record.status = "running";
        record.owner_pid = static_cast<int64_t>(::getpid());
        record.created_at = unix_time_ms();
        record.updated_at = record.created_at;
        record.heartbeat_at = record.created_at;
        record.answer_complete = false;
        upsert_record(state, record);
        state.pending.erase(std::remove_if(state.pending.begin(), state.pending.end(),
            [&pending](const PendingRegistration& candidate) {
                return candidate.token == pending.token;
            }), state.pending.end());
        auto registered = write_state_locked(state);
        if (!registered) {
            // Keep the fork and intent for startup reconciliation rather than
            // silently deleting the only recovery evidence.
            return Result<SideChatResult>::failure(
                "cannot commit side-chat registration; recovery intent retained: " + registered.err);
        }
    }

    RunControl control;
    auto cancel_requested = [&options, &control, &expired]() {
        if (options.cancel_flag && options.cancel_flag->load(std::memory_order_acquire)) {
            control.cancelled = true;
        }
        if (expired()) control.timed_out = true;
        return control.cancelled || control.timed_out;
    };

    try {
        AgentSession side_session(side_cfg, side_meta, store);
        if (cancel_requested()) {
            side_session.cancel();
        } else {
            auto started = side_session.send_prompt(prompt);
            if (!started) {
                control.had_error = true;
                control.error = "cannot start side-chat turn: " + started.err;
            }
        }

        const uint64_t heartbeat_interval = options.heartbeat_interval_ms == 0
            ? 1000 : std::max<uint64_t>(20, options.heartbeat_interval_ms);
        auto last_heartbeat = Clock::now();
        auto cancel_started = Clock::now();
        bool cancel_clock_started = false;
        while (!control.done && control.error.empty()) {
            const auto now_clock = Clock::now();
            if (cancel_requested()) {
                side_session.cancel();
                if (!cancel_clock_started) {
                    cancel_started = now_clock;
                    cancel_clock_started = true;
                }
            }
            if (now_clock - last_heartbeat >= std::chrono::milliseconds(heartbeat_interval)) {
                auto heartbeat = heartbeat_record(side_meta.id, unix_time_ms());
                if (!heartbeat) {
                    control.had_error = true;
                    control.error = heartbeat.err;
                    side_session.cancel();
                }
                last_heartbeat = now_clock;
            }
            Event event;
            if (side_session.events().wait_pop(event, 20)) {
                consume_run_event(event, options, control);
                continue;
            }
            if (!side_session.is_running()) {
                side_session.wait_idle();
                for (Event& rest : side_session.events().drain()) consume_run_event(rest, options, control);
                break;
            }
            if ((control.cancelled || control.timed_out) && cancel_clock_started &&
                options.cancel_grace_ms > 0 &&
                now_clock - cancel_started >= std::chrono::milliseconds(options.cancel_grace_ms) &&
                control.error.empty()) {
                // Existing AgentSession cancellation is cooperative.  Record
                // the grace expiry, but still join below so no worker is left
                // accessing destroyed state.
                control.error = control.timed_out ? "side chat cancellation grace expired after timeout"
                                                  : "side chat cancellation grace expired";
                control.had_error = true;
            }
        }
        side_session.wait_idle();
        for (Event& rest : side_session.events().drain()) consume_run_event(rest, options, control);
    } catch (const std::exception& exception) {
        control.had_error = true;
        control.error = std::string("side-chat turn failed: ") + exception.what();
    } catch (...) {
        control.had_error = true;
        control.error = "side-chat turn failed with an unknown error";
    }

    if (control.timed_out) {
        // Done may say "cancelled" because timeout invoked cancel(); retain
        // the actual reason in both the error and the persisted status.
        control.error = "side chat timed out after " + std::to_string(options.timeout_ms) + "ms";
    } else if (control.cancelled && control.error.empty()) {
        control.error = "side chat cancelled";
    }
    if (!control.saw_done && control.error.empty()) control.error = "side chat ended without a Done event";
    if (control.error.empty() && control.had_error) control.error = "side chat turn failed";

    auto full = store->load_full(side_meta.id);
    std::string answer;
    std::optional<uint64_t> answer_index;
    std::string answer_fingerprint;
    std::string answer_source;
    const std::string streamed = streamed_answer(control);
    const bool successful = control.saw_done && !control.had_error && !control.timed_out &&
                            !control.cancelled && control.error.empty();
    if (successful) {
        if (full && baseline_valid(record, full.value().messages)) {
            auto candidate = latest_answer(full.value().messages, *record.base_message_count);
            if (candidate && (streamed.empty() || candidate->text == streamed)) {
                answer = candidate->text;
                answer_index = candidate->index;
                answer_fingerprint = candidate->fingerprint;
                answer_source = "transcript";
            } else if (!streamed.empty()) {
                // Compaction may have rewritten the transcript.  A completed
                // stream is safer than treating a summary as a new answer.
                answer = streamed;
                answer_fingerprint = crypto::sha256_hex(answer);
                answer_source = "stream";
            } else if (candidate) {
                answer = candidate->text;
                answer_index = candidate->index;
                answer_fingerprint = candidate->fingerprint;
                answer_source = "transcript";
            }
        } else if (!streamed.empty()) {
            answer = streamed;
            answer_fingerprint = crypto::sha256_hex(answer);
            answer_source = "stream";
        }
        auto latest_meta = store->load_meta(side_meta.id);
        if (latest_meta) side_meta = std::move(latest_meta.value());
    }

    record.updated_at = unix_time_ms();
    record.owner_pid = 0;
    record.heartbeat_at = 0;
    if (!successful || answer.empty()) {
        if (control.error.empty()) control.error = "side chat completed without a textual answer";
        record.status = control.timed_out ? "timeout" : control.cancelled ? "cancelled" : "failed";
        record.error = control.error;
        record.partial_answer = streamed;
        record.answer.clear();
        record.quote.clear();
        record.answer_message_index.reset();
        record.answer_fingerprint.clear();
        record.answer_complete = false;
        record.answer_source.clear();
        auto finalized = finalize_record_transaction(record);
        return Result<SideChatResult>::failure(
            control.error + " (side chat " + side_meta.id + ")" +
            (finalized ? "" : "; registry finalization failed: " + finalized.err));
    }

    record.status = "completed";
    record.error.clear();
    record.partial_answer.clear();
    record.answer = answer;
    record.quote = side_chat_quote(answer);
    record.answer_message_index = answer_index;
    record.answer_fingerprint = answer_fingerprint;
    record.answer_complete = true;
    record.answer_source = answer_source;
    auto finalized = finalize_record_transaction(record);
    if (!finalized) {
        return Result<SideChatResult>::failure(
            "side chat completed but registry finalization failed: " + finalized.err);
    }

    SideChatResult result;
    result.parent_meta = parent_meta;
    result.side_meta = side_meta;
    result.record = record;
    result.parent_id = resolved_parent_id;
    result.side_chat_id = side_meta.id;
    result.answer = answer;
    result.quote = record.quote;
    result.effective_mode = effective_mode;
    result.permission_policy = options.permission_policy;
    result.timed_out = false;
    result.cancelled = false;
    return Result<SideChatResult>::success(std::move(result));
}

Result<SideChatResult> run_side_chat_with_options(
    const Config& cfg,
    std::string_view parent_id,
    std::string prompt,
    const SideChatRunOptions& options,
    std::shared_ptr<SessionStore> store) {
    return run_side_chat_with_options(std::move(store), cfg, parent_id, std::move(prompt), options);
}

Result<SideChatResult> run_side_chat(
    std::shared_ptr<SessionStore> store,
    const Config& cfg,
    std::string_view parent_id,
    std::string prompt) {
    return run_side_chat_with_options(std::move(store), cfg, parent_id, std::move(prompt),
                                      SideChatRunOptions{});
}

Result<SideChatResult> run_side_chat(
    const Config& cfg,
    std::string_view parent_id,
    std::string prompt,
    std::shared_ptr<SessionStore> store) {
    return run_side_chat(std::move(store), cfg, parent_id, std::move(prompt));
}

Result<SideChatBringBack> bring_back_side_chat(
    std::shared_ptr<SessionStore> store,
    std::string_view side_chat_id) {
    if (!store) store = std::make_shared<SessionStore>();
    RegistryLock lock;
    if (!lock.ok()) return Result<SideChatBringBack>::failure(lock.error());
    auto loaded = read_state_locked();
    if (!loaded) return Result<SideChatBringBack>::failure(loaded.err);
    RegistryState state = std::move(loaded.value());
    SideChatReconciliationReport report;
    auto changed = reconcile_side_chats_locked(*store, state, kDefaultStaleAfterMs, report);
    if (!changed) return Result<SideChatBringBack>::failure(changed.err);
    if (changed.value()) {
        auto written = write_state_locked(state);
        if (!written) return Result<SideChatBringBack>::failure(written.err);
    }
    auto found = find_record_index(state, side_chat_id);
    if (!found) return Result<SideChatBringBack>::failure(found.err);
    if (!found.value().has_value()) {
        return Result<SideChatBringBack>::failure(
            "side chat not found: " + std::string(side_chat_id));
    }
    const size_t record_index = *found.value();
    SideChatRecord record = state.records[record_index];
    if (record.status != "completed" || !record.answer_complete) {
        return Result<SideChatBringBack>::failure(
            "side chat answer is not complete (status: " + record.status + "): " + record.id);
    }

    std::string answer = record.answer;
    std::optional<uint64_t> answer_index = record.answer_message_index;
    std::string answer_fingerprint = record.answer_fingerprint;
    std::string answer_source = record.answer_source.empty() ? "registry" : record.answer_source;
    // Registry -> side mutation is held across transcript inspection and any
    // refresh commit, making the answer/registry pair generation-stable.  The
    // load below reenters this guard.  No AgentSession state lock is held.
    auto side_mutation = SessionStore::lock_mutation(record.id);
    if (!side_mutation.ok()) {
        return Result<SideChatBringBack>::failure(
            "cannot lock side-chat session mutation for bring-back: " + side_mutation.error());
    }
    auto full = store->load_full(record.id);
    if (full) {
        if (!full.value().meta.parent.has_value() ||
            *full.value().meta.parent != record.parent_id) {
            return Result<SideChatBringBack>::failure(
                "side-chat registry parent does not match session metadata: " + record.id);
        }
        // A changed prefix means compaction or another rewrite invalidated the
        // numeric baseline.  Keep the completed registry answer; never scan a
        // compacted transcript as though the old indices still existed.
        if (baseline_valid(record, full.value().messages) && answer_index.has_value() &&
            record.owner_pid == 0 && !full.value().messages.empty()) {
            const Message& tail = full.value().messages.back();
            auto candidate = latest_answer(full.value().messages, *record.base_message_count);
            if (tail.role == Role::Assistant && tail.error.empty() && candidate &&
                candidate->index == full.value().messages.size() - 1 &&
                candidate->index > *answer_index) {
                answer = candidate->text;
                answer_index = candidate->index;
                answer_fingerprint = candidate->fingerprint;
                answer_source = "transcript";
            }
        }
    } else if (answer.empty()) {
        return Result<SideChatBringBack>::failure(
            "cannot load side-chat transcript and no completed saved answer is available: " + full.err);
    }
    if (answer.empty()) {
        return Result<SideChatBringBack>::failure("side chat has no complete textual answer: " + record.id);
    }

    const std::string quote = side_chat_quote(answer);
    if (record.answer != answer || record.quote != quote ||
        record.answer_message_index != answer_index ||
        record.answer_fingerprint != answer_fingerprint || record.answer_source != answer_source) {
        record.answer = answer;
        record.quote = quote;
        record.answer_message_index = answer_index;
        record.answer_fingerprint = answer_fingerprint;
        record.answer_source = answer_source;
        record.updated_at = unix_time_ms();
        state.records[record_index] = record;
        // This write is intentionally in the same flock critical section as
        // the initial read and transcript inspection (H1).
        auto written = write_state_locked(state);
        if (!written) return Result<SideChatBringBack>::failure(written.err);
    }

    SideChatBringBack result;
    result.parent_id = record.parent_id;
    result.side_chat_id = record.id;
    result.answer = answer;
    result.quote = quote;
    result.composer_text = quote;
    result.answer_message_index = answer_index;
    result.answer_source = answer_source;
    return Result<SideChatBringBack>::success(std::move(result));
}

Result<SideChatBringBack> bring_back_side_chat(
    std::string_view side_chat_id,
    std::shared_ptr<SessionStore> store) {
    return bring_back_side_chat(std::move(store), side_chat_id);
}

}  // namespace greencode
