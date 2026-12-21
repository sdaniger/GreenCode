#include "greencode/ui/pr_watch_desktop.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "greencode/core/crypto.hpp"

namespace greencode::ui {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr const char* kWakeMarker = "[greencode-pr-watch-event:";
constexpr size_t kEventIdSize = 64;
constexpr size_t kOperationalLogLimit = 32;
constexpr size_t kPendingNoticeLimit = 32;
constexpr const char* kPending = "pending";
constexpr const char* kDelivered = "delivered";
constexpr const char* kNotificationOnly = "notification_only";
constexpr const char* kRouteError = "route_error";

std::string path_key(const fs::path& path) {
    if (path.empty()) return {};
    std::error_code ec;
    fs::path absolute = fs::absolute(path, ec);
    if (ec) absolute = path;
    return absolute.lexically_normal().generic_string();
}

bool same_path(const fs::path& a, const fs::path& b) {
    const std::string ak = path_key(a);
    return !ak.empty() && ak == path_key(b);
}

uint64_t real_now_ms() {
    return unix_time_ms();
}

struct SweepNotice {
    bool has_result = false;
    PrWatchSweepResult result;
    std::string error;
};

struct InFlightWake {
    std::string thread_id;
    std::string prompt;
};

struct Book {
    Book(std::shared_ptr<SessionStore> store_, fs::path root_, PrWatchDesktopOptions options_)
        : store(std::move(store_)), root(std::move(root_)), options(std::move(options_)) {}

    std::shared_ptr<SessionStore> store;  // thread-safe; never an AppState pointer
    fs::path root;
    PrWatchDesktopOptions options;

    std::mutex mu;
    std::condition_variable cv;
    bool stopping = false;
    std::thread worker;

    EventQueue mirrored_ui_events;
    std::deque<Event> pending_ui_events;
    std::deque<SweepNotice> notices;
    std::set<std::string> known_event_ids;
    std::set<std::string> outstanding_event_ids;
    std::map<std::string, uint64_t> retry_not_before;
    std::map<std::string, uint64_t> last_notice_at;
    std::map<std::string, InFlightWake> in_flight;
    // event id -> thread id for optimistic bubbles added by prepare_wake.
    // Ownership lives here, not in a short-lived WakePreparation, so a later
    // Done-time send failure unwinds the same bubble/book count exactly once.
    std::map<std::string, std::string> optimistic_wake_threads;
    PrWatchDesktopStatus status;
};

std::mutex g_registry_mu;
std::map<const AppState*, std::shared_ptr<Book>> g_registry;

std::shared_ptr<Book> find_book(const AppState* state) {
    std::lock_guard<std::mutex> lock(g_registry_mu);
    const auto it = g_registry.find(state);
    return it == g_registry.end() ? nullptr : it->second;
}

void log_operational(const std::shared_ptr<Book>& book, const std::string& message) {
    std::lock_guard<std::mutex> lock(book->mu);
    book->status.last_error = message;
    book->status.operational_log.push_back(message);
    if (book->status.operational_log.size() > kOperationalLogLimit) {
        book->status.operational_log.erase(book->status.operational_log.begin());
    }
}

void queue_notice(const std::shared_ptr<Book>& book, SweepNotice notice) {
    std::lock_guard<std::mutex> lock(book->mu);
    book->notices.push_back(std::move(notice));
    while (book->notices.size() > kPendingNoticeLimit) book->notices.pop_front();
}

std::string read_text_file(const fs::path& path, std::string& error) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "cannot open " + path.string();
        return {};
    }
    std::ostringstream bytes;
    bytes << input.rdbuf();
    if (!input.good() && !input.eof()) {
        error = "cannot read " + path.string();
        return {};
    }
    return bytes.str();
}

std::atomic<uint64_t> g_temp_counter{0};

bool write_all(int fd, std::string_view bytes) {
    size_t offset = 0;
    while (offset < bytes.size()) {
        const ssize_t written = ::write(fd, bytes.data() + offset, bytes.size() - offset);
        if (written < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (written == 0) return false;
        offset += static_cast<size_t>(written);
    }
    return true;
}

// Atomic same-directory replacement. Delivery serialization is provided by
// DeliveryLock; unique temporary names also make abandoned crash temps harmless.
bool atomic_write(const fs::path& path, std::string_view bytes, std::string& error) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        error = "cannot create " + path.parent_path().string() + ": " + ec.message();
        return false;
    }
    fs::permissions(path.parent_path(), fs::perms::owner_all, fs::perm_options::replace, ec);
    const fs::path temp = path.parent_path() /
        ("." + path.filename().string() + "." + std::to_string(::getpid()) + "." +
         std::to_string(++g_temp_counter) + ".tmp");
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        error = "cannot create " + temp.string() + ": " + std::strerror(errno);
        return false;
    }
    bool ok = write_all(fd, bytes);
    if (ok && ::fsync(fd) != 0) ok = false;
    const int saved_errno = errno;
    if (::close(fd) != 0 && ok) {
        ok = false;
    }
    if (ok) {
        fs::rename(temp, path, ec);
        if (ec) {
            error = "cannot replace " + path.string() + ": " + ec.message();
            ok = false;
        }
    } else {
        error = "cannot write " + temp.string() + ": " + std::strerror(saved_errno);
    }
    if (!ok) {
        std::error_code ignored;
        fs::remove(temp, ignored);
    }
    return ok;
}

class DeliveryLock {
public:
    enum class Acquire { Acquired, Contended, Error };

    DeliveryLock() = default;
    ~DeliveryLock() { release(); }
    DeliveryLock(const DeliveryLock&) = delete;
    DeliveryLock& operator=(const DeliveryLock&) = delete;

    Acquire acquire(const fs::path& root, bool wait, std::string& error) {
        std::error_code ec;
        fs::create_directories(root, ec);
        if (ec) {
            error = "cannot create PR watch desktop directory " + root.string() + ": " + ec.message();
            return Acquire::Error;
        }
        fs::permissions(root, fs::perms::owner_all, fs::perm_options::replace, ec);
        const fs::path path = root / ".delivery.lock";
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ < 0) {
            error = "cannot open " + path.string() + ": " + std::strerror(errno);
            return Acquire::Error;
        }
        int result = 0;
        do {
            result = ::flock(fd_, LOCK_EX | (wait ? 0 : LOCK_NB));
        } while (result != 0 && errno == EINTR);
        if (result == 0) return Acquire::Acquired;
        if (!wait && (errno == EWOULDBLOCK || errno == EAGAIN)) return Acquire::Contended;
        error = "cannot lock " + path.string() + ": " + std::strerror(errno);
        release();
        return Acquire::Error;
    }

    void release() {
        if (fd_ < 0) return;
        while (::flock(fd_, LOCK_UN) != 0 && errno == EINTR) {}
        (void)::close(fd_);  // do not retry close: the descriptor number may be reused
        fd_ = -1;
    }

private:
    int fd_ = -1;
};

struct OutboxRecord {
    std::string id;
    std::string status = kPending;
    std::string error;
    std::string thread_id;
    Event mirror;
    uint64_t updated_at = 0;
};

Json mirror_to_json(const Event& event) {
    Json out = Json::object();
    out["text"] = event.text;
    out["id"] = event.id;
    out["name"] = event.name;
    out["input"] = event.input;
    out["is_error"] = event.is_error;
    return out;
}

bool mirror_from_json(const Json& value, Event& event, std::string& error) {
    if (!value.is_object() || !value["input"].is_object() || !value["text"].is_string() ||
        !value["id"].is_string() || !value["name"].is_string()) {
        error = "invalid mirrored PR watch event payload";
        return false;
    }
    event = Event{};
    event.kind = Event::Kind::Notify;
    event.text = value["text"].as_string();
    event.id = value["id"].as_string();
    event.name = value["name"].as_string();
    event.input = value["input"];
    event.is_error = value["is_error"].as_bool(false);
    return true;
}

fs::path outbox_path(const Book& book, const std::string& id) {
    return book.root / "events" / (id + ".json");
}

bool read_outbox(const fs::path& path, OutboxRecord& record, std::string& error) {
    const std::string bytes = read_text_file(path, error);
    if (!error.empty()) return false;
    auto parsed = Json::parse(bytes, &error);
    if (!parsed || !parsed->is_object()) {
        if (error.empty()) error = "invalid PR watch outbox JSON";
        return false;
    }
    const Json& root = *parsed;
    if (root["version"].as_int(0) != 1 || !root["id"].is_string() ||
        !root["status"].is_string() || !root["mirror"].is_object()) {
        error = "unsupported or invalid PR watch outbox record " + path.string();
        return false;
    }
    record = OutboxRecord{};
    record.id = root["id"].as_string();
    record.status = root["status"].as_string();
    record.error = root["error"].as_string();
    record.thread_id = root["thread_id"].as_string();
    record.updated_at = root["updated_at"].as_uint(0);
    if (!mirror_from_json(root["mirror"], record.mirror, error)) return false;
    const std::string computed = pr_watch_desktop_event_id(record.mirror);
    if (record.id.empty() || record.id != computed || path.stem().string() != record.id) {
        error = "PR watch outbox identity mismatch in " + path.string();
        return false;
    }
    if (record.status != kPending && record.status != kDelivered &&
        record.status != kNotificationOnly && record.status != kRouteError) {
        error = "unknown PR watch outbox status in " + path.string();
        return false;
    }
    return true;
}

bool write_outbox(const Book& book, const OutboxRecord& record, std::string& error) {
    Json root = Json::object();
    root["version"] = 1;
    root["id"] = record.id;
    root["status"] = record.status;
    root["error"] = record.error;
    root["thread_id"] = record.thread_id;
    root["updated_at"] = static_cast<int64_t>(record.updated_at);
    root["mirror"] = mirror_to_json(record.mirror);
    return atomic_write(outbox_path(book, record.id), root.dump(2), error);
}

// Returns Created, ExistingPending, Finished, or Error.
enum class PersistResult { Created, ExistingPending, Finished, Error };

PersistResult persist_mirror(const std::shared_ptr<Book>& book,
                             const Event& event,
                             std::string& error) {
    DeliveryLock lock;
    const auto acquired = lock.acquire(book->root, false, error);
    if (acquired == DeliveryLock::Acquire::Error) return PersistResult::Error;
    if (acquired == DeliveryLock::Acquire::Contended) {
        error = "PR watch delivery lock contended; retrying on the next sweep";
        return PersistResult::Error;
    }
    const std::string id = pr_watch_desktop_event_id(event);
    const fs::path path = outbox_path(*book, id);
    std::error_code ec;
    if (fs::exists(path, ec)) {
        if (ec) {
            error = "cannot inspect " + path.string() + ": " + ec.message();
            return PersistResult::Error;
        }
        OutboxRecord existing;
        if (!read_outbox(path, existing, error)) return PersistResult::Error;
        return existing.status == kPending ? PersistResult::ExistingPending
                                           : PersistResult::Finished;
    }
    if (ec) {
        error = "cannot inspect " + path.string() + ": " + ec.message();
        return PersistResult::Error;
    }
    OutboxRecord created;
    created.id = id;
    created.mirror = event;
    created.updated_at = real_now_ms();
    if (!write_outbox(*book, created, error)) return PersistResult::Error;
    return PersistResult::Created;
}

void register_mirror(const std::shared_ptr<Book>& book,
                     const Event& event,
                     bool pending,
                     bool recovered) {
    const std::string id = pr_watch_desktop_event_id(event);
    std::lock_guard<std::mutex> lock(book->mu);
    if (!book->known_event_ids.insert(id).second) return;
    if (pending) {
        book->outstanding_event_ids.insert(id);
        book->status.outstanding_events = book->outstanding_event_ids.size();
        if (recovered) ++book->status.events_recovered;
        if (!book->stopping) book->mirrored_ui_events.push(event);
    }
}

void process_persisted_mirror(const std::shared_ptr<Book>& book,
                              const Event& event,
                              PersistResult persisted) {
    switch (persisted) {
        case PersistResult::Created:
            {
                std::lock_guard<std::mutex> lock(book->mu);
                ++book->status.events_persisted;
            }
            register_mirror(book, event, true, false);
            break;
        case PersistResult::ExistingPending:
            register_mirror(book, event, true, false);
            break;
        case PersistResult::Finished:
            register_mirror(book, event, false, false);
            break;
        case PersistResult::Error:
            break;
    }
}

std::set<std::string> committed_wake_ids(const std::vector<Message>& messages) {
    std::set<std::string> ids;
    for (const auto& message : messages) {
        if (message.role != Role::User) continue;
        for (const auto& block : message.content) {
            if (block.kind != Block::Kind::Text) continue;
            if (auto id = pr_watch_desktop_wake_event_id(block.text)) ids.insert(*id);
        }
    }
    return ids;
}

struct TranscriptStamp {
    bool exists = false;
    fs::file_time_type modified{};
    uintmax_t size = 0;
};

bool operator==(const TranscriptStamp& a, const TranscriptStamp& b) {
    return a.exists == b.exists && a.modified == b.modified && a.size == b.size;
}

bool read_transcript_stamp(const std::string& thread_id, TranscriptStamp& out) {
    const fs::path path = SessionStore::sessions_dir() / (thread_id + ".jsonl");
    std::error_code ec;
    out = TranscriptStamp{};
    out.exists = fs::exists(path, ec);
    if (ec) return false;
    if (!out.exists) return true;
    out.modified = fs::last_write_time(path, ec);
    if (ec) return false;
    out.size = fs::file_size(path, ec);
    return !ec;
}

// Read a stable transcript generation WITHOUT AgentSession state/mutation
// guards. Appends change size and rewrites change mtime/size; the same stamp is
// revalidated inside mutate_queue before any queue write is committed.
bool read_committed_wake_snapshot(const std::shared_ptr<Book>& book,
                                  const std::string& thread_id,
                                  const std::string& event_id,
                                  bool& committed,
                                  TranscriptStamp& stable,
                                  std::string& error) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        TranscriptStamp before;
        if (!read_transcript_stamp(thread_id, before)) {
            error = "cannot inspect target transcript " + thread_id;
            return false;
        }
        book->store->evict_from_cache(thread_id);
        auto full = book->store->load_full(thread_id);
        if (!full) {
            error = "cannot read target transcript " + thread_id + ": " + full.err;
            return false;
        }
        TranscriptStamp after;
        if (!read_transcript_stamp(thread_id, after)) {
            error = "cannot inspect target transcript " + thread_id;
            return false;
        }
        if (!(before == after)) continue;
        committed = committed_wake_ids(full.value().messages).count(event_id) != 0;
        stable = after;
        return true;
    }
    error = "target transcript " + thread_id + " changed repeatedly during wake preparation";
    return false;
}

// Remove only queue entries whose exact event marker is already present in a
// persisted user message. Latest metadata is loaded and saved while holding the
// session mutation guard; transcript bytes are never rewritten.
void reconcile_committed_queues(const std::shared_ptr<Book>& book) {
    if (!book->store) return;
    auto listed = book->store->list_metas(true);
    if (!listed) {
        log_operational(book, "PR watch desktop queue recovery: " + listed.err);
        return;
    }
    for (const auto& listed_meta : listed.value()) {
        auto guard = SessionStore::lock_mutation(listed_meta.id);
        if (!guard.ok()) {
            log_operational(book, "PR watch desktop queue recovery " + listed_meta.id + ": " + guard.error());
            continue;
        }
        auto latest = book->store->load_meta(listed_meta.id);
        if (!latest) continue;  // deleted during recovery; nothing to resurrect
        bool has_marker = false;
        for (const auto& queued : latest.value().queue) {
            if (pr_watch_desktop_wake_event_id(queued.text)) {
                has_marker = true;
                break;
            }
        }
        if (!has_marker) continue;
        book->store->evict_from_cache(listed_meta.id);
        auto full = book->store->load_full(listed_meta.id);
        if (!full) {
            log_operational(book, "PR watch desktop transcript recovery " + listed_meta.id + ": " + full.err);
            continue;
        }
        const auto committed = committed_wake_ids(full.value().messages);
        auto& queue = latest.value().queue;
        const size_t before = queue.size();
        queue.erase(std::remove_if(queue.begin(), queue.end(), [&](const QueuedTurn& prompt) {
            const auto id = pr_watch_desktop_wake_event_id(prompt.text);
            return id && committed.count(*id) != 0;
        }), queue.end());
        if (queue.size() == before) continue;
        latest.value().updated = real_now_ms();
        auto saved = book->store->save_meta(latest.value());
        if (!saved) log_operational(book, "PR watch desktop queue recovery " + listed_meta.id + ": " + saved.err);
    }
}

void recover_outbox(const std::shared_ptr<Book>& book) {
    std::vector<std::pair<Event, bool>> recovered;
    std::string error;
    DeliveryLock lock;
    const auto acquired = lock.acquire(book->root, false, error);
    if (acquired != DeliveryLock::Acquire::Acquired) {
        log_operational(book, error.empty()
                                     ? "PR watch desktop recovery lock contended; core journal recovery will retry"
                                     : error);
        return;
    }
    const fs::path directory = book->root / "events";
    std::error_code ec;
    if (fs::exists(directory, ec)) {
        if (ec) {
            log_operational(book, "cannot inspect " + directory.string() + ": " + ec.message());
            return;
        }
        fs::directory_iterator it(directory, ec);
        const fs::directory_iterator end;
        if (ec) {
            log_operational(book, "cannot list " + directory.string() + ": " + ec.message());
            return;
        }
        while (it != end) {
            const fs::path path = it->path();
            it.increment(ec);
            if (ec) {
                log_operational(book, "cannot list " + directory.string() + ": " + ec.message());
                break;
            }
            if (path.extension() != ".json") continue;
            OutboxRecord record;
            std::string read_error;
            if (!read_outbox(path, record, read_error)) {
                log_operational(book, "PR watch desktop outbox file error: " + read_error);
                continue;
            }
            recovered.push_back({record.mirror, record.status == kPending});
        }
    } else if (ec) {
        log_operational(book, "cannot inspect " + directory.string() + ": " + ec.message());
        return;
    }
    lock.release();

    // A previous process may have committed the prompt after writing its queue
    // marker but before writing the receipt. Clean that committed queue copy
    // before any recovered event becomes visible to a consumer.
    reconcile_committed_queues(book);
    for (const auto& [event, pending] : recovered) register_mirror(book, event, pending, pending);
}

Event mirror_from_pr_event(const PrWatchEvent& source) {
    Event event;
    event.kind = Event::Kind::Notify;
    event.text = source.message;
    event.id = source.thread_id;
    event.name = std::string("pr_watch.") + pr_watch_event_kind_to_str(source.kind);
    event.input = source.to_json();
    event.is_error = source.kind == PrWatchEventKind::ChecksFailed ||
                     source.kind == PrWatchEventKind::MergeConflict ||
                     source.kind == PrWatchEventKind::PollError;
    return event;
}

// Replay the core's atomically-journaled events into the frontend outbox and
// acknowledge only entries whose frontend receipt is already final. This runs
// after a successful, non-skipped sweep so lock contention never turns into a
// blocking list on the scheduler's status path. All disk waits stay off the UI.
void reconcile_core_pending(const std::shared_ptr<Book>& book,
                            const std::vector<PrWatchRecord>& records) {
    for (const auto& record : records) {
        if (record.desktop_pending_events.empty()) continue;
        std::vector<std::string> acknowledgement;
        for (const auto& pending : record.desktop_pending_events) {
            const Event mirror = mirror_from_pr_event(pending);
            const std::string core_key = pr_watch_event_key(pending);
            if (core_key != pr_watch_desktop_event_id(mirror)) {
                log_operational(book, "PR watch desktop core recovery: event identity mismatch for " +
                                           record.id);
                continue;
            }
            std::string error;
            const auto persisted = persist_mirror(book, mirror, error);
            if (persisted == PersistResult::Error) {
                log_operational(book, "PR watch desktop core recovery outbox: " + error);
                continue;
            }
            process_persisted_mirror(book, mirror, persisted);
            if (persisted == PersistResult::Finished) acknowledgement.push_back(core_key);
        }
        if (acknowledgement.empty()) continue;
        auto acked = ack_pr_watch_desktop_events(record.id, record.revision, acknowledgement, false);
        if (!acked && acked.err.find("no PR watch matches") == std::string::npos &&
            acked.err.find("lock contention") == std::string::npos &&
            acked.err.find("revision conflict") == std::string::npos) {
            // A concurrent poll/ack changes the revision. Never force the write;
            // the next sweep reloads and retries with the new generation.
            log_operational(book, "PR watch desktop core acknowledgement " + record.id + ": " + acked.err);
        }
    }
}

bool stopping(const std::shared_ptr<Book>& book) {
    std::lock_guard<std::mutex> lock(book->mu);
    return book->stopping;
}

uint64_t option_now(const Book& book) {
    return book.options.now_ms ? book.options.now_ms() : real_now_ms();
}

void update_sweep_status(const std::shared_ptr<Book>& book,
                         uint64_t now,
                         const Result<PrWatchSweepResult>& swept) {
    std::lock_guard<std::mutex> lock(book->mu);
    ++book->status.sweeps_completed;
    book->status.last_sweep_at = now;
    if (!swept) {
        book->status.last_sweep_skipped = false;
        book->status.last_skip_reason.clear();
        book->status.last_error = swept.err;
        return;
    }
    const auto& value = swept.value();
    book->status.last_sweep_skipped = value.skipped;
    book->status.last_skip_reason = value.skip_reason;
    if (!value.skipped) book->status.last_error.clear();
    if (value.skipped) ++book->status.skipped_sweeps;
    if (!value.file_errors.empty()) book->status.file_errors = value.file_errors;
    if (!value.outcomes.empty()) book->status.outcomes = value.outcomes;
}

void worker_main(std::shared_ptr<Book> book) {
    recover_outbox(book);
    std::deque<Event> persistence_retry;
    auto next_attempt = Clock::now();

    for (;;) {
        {
            std::unique_lock<std::mutex> lock(book->mu);
            book->cv.wait_until(lock, next_attempt, [&] { return book->stopping; });
            if (book->stopping) break;
            ++book->status.sweeps_started;
            book->status.worker_running = true;
        }

        // Retry prior outbox I/O failures off the UI thread. Successfully
        // persisted entries are deduplicated by register_mirror().
        const size_t retry_count = persistence_retry.size();
        for (size_t i = 0; i < retry_count; ++i) {
            Event event = std::move(persistence_retry.front());
            persistence_retry.pop_front();
            std::string error;
            const auto persisted = persist_mirror(book, event, error);
            if (persisted == PersistResult::Error) {
                persistence_retry.push_back(std::move(event));
                log_operational(book, "PR watch desktop outbox: " + error);
            } else {
                process_persisted_mirror(book, event, persisted);
            }
        }

        const uint64_t now = option_now(*book);
        EventQueue core_mirror;
        auto swept = run_due_pr_watches(now, book->options.runner, &core_mirror, true);
        auto mirrored = core_mirror.drain();
        for (const auto& event : mirrored) {
            std::string error;
            const auto persisted = persist_mirror(book, event, error);
            if (persisted == PersistResult::Error) {
                persistence_retry.push_back(event);
                log_operational(book, "PR watch desktop outbox: " + error);
            } else {
                process_persisted_mirror(book, event, persisted);
            }
        }
        update_sweep_status(book, now, swept);

        SweepNotice notice;
        if (swept) {
            notice.has_result = true;
            notice.result = swept.value();
        } else {
            notice.error = swept.err;
        }
        if (!swept || notice.result.skipped || !notice.result.file_errors.empty() ||
            !notice.result.outcomes.empty()) {
            queue_notice(book, std::move(notice));
        }
        if (swept && !swept.value().skipped && !stopping(book)) {
            reconcile_core_pending(book, swept.value().desktop_records);
        }

        uint64_t delay = book->options.sweep_interval_ms;
        if (swept && swept.value().skipped) delay = book->options.lock_retry_interval_ms;
        next_attempt = Clock::now() + std::chrono::milliseconds(delay);
    }

    std::lock_guard<std::mutex> lock(book->mu);
    book->status.worker_running = false;
    book->status.outstanding_events = book->outstanding_event_ids.size();
    book->cv.notify_all();
}

// ---------------------------------------------------------------------------
// Mirrored event parsing and durable wake format
// ---------------------------------------------------------------------------

bool parse_kind(std::string_view name, const Json& input, PrWatchEventKind& kind) {
    constexpr std::string_view prefix = "pr_watch.";
    if (name.substr(0, prefix.size()) != prefix) return false;
    const std::string value(name.substr(prefix.size()));
    if (input["kind"].as_string() != value) return false;
    if (value == "checks_failed") kind = PrWatchEventKind::ChecksFailed;
    else if (value == "new_comment") kind = PrWatchEventKind::NewComment;
    else if (value == "merge_conflict") kind = PrWatchEventKind::MergeConflict;
    else if (value == "merged") kind = PrWatchEventKind::Merged;
    else if (value == "closed") kind = PrWatchEventKind::Closed;
    else if (value == "poll_error") kind = PrWatchEventKind::PollError;
    else return false;
    return true;
}

bool parse_pr_event(const Event& mirror, PrWatchEvent& event, std::string& error) {
    if (mirror.kind != Event::Kind::Notify || !parse_kind(mirror.name, mirror.input, event.kind)) {
        error = "not a valid pr_watch.* Notify mirror";
        return false;
    }
    const Json& input = mirror.input;
    if (!input["watch_id"].is_string() || !input["repository"].is_string() ||
        !input["project_path"].is_string() || !input["thread_id"].is_string() ||
        !input["message"].is_string() || !input["pr_number"].is_number() ||
        !input["created_at"].is_number() || input["created_at"].as_int(-1) < 0) {
        error = "incomplete PrWatchEvent routing payload";
        return false;
    }
    event.watch_id = input["watch_id"].as_string();
    event.repository = input["repository"].as_string();
    event.pr_number = static_cast<int>(input["pr_number"].as_int(0));
    event.project_path = input["project_path"].as_string();
    event.thread_id = input["thread_id"].as_string();
    event.message = input["message"].as_string();
    event.created_at = input["created_at"].as_uint(0);
    event.auto_stopped = input["auto_stopped"].as_bool(false);
    event.details = input["details"].is_object() ? input["details"] : Json::object();
    if (event.thread_id.empty() || mirror.id != event.thread_id) {
        error = "PrWatchEvent thread_id does not match Event::id";
        return false;
    }
    return true;
}

bool autonomous_kind(PrWatchEventKind kind) {
    return kind == PrWatchEventKind::ChecksFailed || kind == PrWatchEventKind::NewComment ||
           kind == PrWatchEventKind::MergeConflict;
}

std::string kind_title(PrWatchEventKind kind) {
    switch (kind) {
        case PrWatchEventKind::ChecksFailed: return "PR checks failed";
        case PrWatchEventKind::NewComment: return "New PR comment";
        case PrWatchEventKind::MergeConflict: return "PR merge conflict";
        case PrWatchEventKind::Merged: return "PR merged";
        case PrWatchEventKind::Closed: return "PR closed";
        case PrWatchEventKind::PollError: return "PR watch poll error";
    }
    return "PR watch notification";
}

std::string pr_label(const PrWatchEvent& event) {
    return event.repository + "#" + std::to_string(event.pr_number);
}

// ---------------------------------------------------------------------------
// UI delivery and AppState runtime routing
// ---------------------------------------------------------------------------

enum class ConsumeResult { Consumed, Retry };
enum class PrepareResult { Ready, RouteError, Retry };

struct WakePreparation {
    std::shared_ptr<ThreadRuntime> runtime;
    std::string thread_id;
    std::string thread_title;
    std::string prompt;
    bool already_committed = false;
    bool queue_front = false;
};

void forget_outstanding(const std::shared_ptr<Book>& book,
                        const std::string& id,
                        bool consumed) {
    std::lock_guard<std::mutex> lock(book->mu);
    if (book->outstanding_event_ids.erase(id) != 0 && consumed) {
        ++book->status.events_consumed;
    }
    book->status.outstanding_events = book->outstanding_event_ids.size();
}

void defer_retry(const std::shared_ptr<Book>& book, const std::string& id) {
    std::lock_guard<std::mutex> lock(book->mu);
    book->retry_not_before[id] = real_now_ms() + 1000;
}

bool retry_delayed(const std::shared_ptr<Book>& book, const std::string& id) {
    std::lock_guard<std::mutex> lock(book->mu);
    const auto it = book->retry_not_before.find(id);
    if (it == book->retry_not_before.end()) return false;
    if (real_now_ms() >= it->second) {
        book->retry_not_before.erase(it);
        return false;
    }
    return true;
}

void toast_throttled(AppState& state,
                     const std::shared_ptr<Book>& book,
                     const std::string& signature,
                     const std::string& title,
                     const std::string& detail,
                     bool is_error) {
    const uint64_t now = real_now_ms();
    bool allowed = false;
    {
        std::lock_guard<std::mutex> lock(book->mu);
        const auto it = book->last_notice_at.find(signature);
        if (it == book->last_notice_at.end() || book->options.notice_throttle_ms == 0 ||
            now >= it->second + book->options.notice_throttle_ms) {
            book->last_notice_at[signature] = now;
            allowed = true;
        }
    }
    if (allowed) state.push_toast(title, detail, is_error);
}

void surface_notice(AppState& state,
                    const std::shared_ptr<Book>& book,
                    const SweepNotice& notice) {
    if (!notice.has_result) {
        toast_throttled(state, book, "sweep:" + notice.error, "PR watch scheduler error",
                        notice.error, true);
        return;
    }
    const auto& swept = notice.result;
    if (swept.skipped) {
        // Contention is a clean skip, not a poll failure. Status/counters change
        // on every skip; the visible notice is throttled and retries are scheduled.
        toast_throttled(state, book, "skip:" + swept.skip_reason, "PR watch sweep deferred",
                        swept.skip_reason + ". Will retry; no events were emitted by this sweep.", false);
    }
    for (const auto& file : swept.file_errors) {
        const std::string detail = file.path + ": " + file.error +
                                   (file.transient ? " (transient; will retry)" : " (manual repair required)");
        toast_throttled(state, book, "file:" + file.path + ":" + file.error,
                        "PR watch file error", detail, true);
    }
    for (const auto& outcome : swept.outcomes) {
        const std::string label = outcome.record.repository + "#" +
                                  std::to_string(outcome.record.pr_number) + " (" + outcome.watch_id + ")";
        if (!outcome.ok) {
            std::string detail = label + ": " + outcome.error;
            if (!outcome.record.stop_reason.empty()) {
                detail += "\nstop_reason: " + outcome.record.stop_reason;
            }
            toast_throttled(state, book,
                            "outcome:" + outcome.watch_id + ":" +
                                std::to_string(outcome.record.revision) + ":" + outcome.error,
                            "PR watch poll error", detail, true);
        } else if (!outcome.record.stop_reason.empty()) {
            std::string detail = label + "\nstop_reason: " + outcome.record.stop_reason;
            if (!outcome.record.last_error.empty()) detail += "\n" + outcome.record.last_error;
            toast_throttled(state, book,
                            "stop:" + outcome.watch_id + ":" +
                                std::to_string(outcome.record.revision) + ":" + outcome.record.stop_reason,
                            "PR watch stopped", detail, false);
        }
    }
}

bool route_matches(const SessionMeta& meta, const fs::path& project) {
    if (project.empty()) return false;
    if (same_path(meta.cwd, project)) return true;
    if (meta.repo && same_path(*meta.repo, project)) return true;
    if (meta.worktree) {
        if (same_path(meta.worktree->repo_root, project)) return true;
        if (same_path(meta.worktree->worktree_path, project)) return true;
    }
    return false;
}

PrepareResult prepare_wake(AppState& state,
                           const std::shared_ptr<Book>& book,
                           const Event& mirror,
                           const PrWatchEvent& event,
                           WakePreparation& prep,
                           std::string& error) {
    if (!book->store) {
        error = "no SessionStore is available for " + event.thread_id;
        return PrepareResult::RouteError;
    }
    const std::string id = pr_watch_desktop_event_id(mirror);
    const std::string prompt = pr_watch_desktop_wake_prompt(mirror);

    // A crafted/recovered event must never promote an unsaved landing thread or
    // create its metadata/lock sidecars. This check precedes every store call.
    if (state.is_ephemeral_draft(event.thread_id)) {
        error = "target thread " + event.thread_id + " is an unsaved draft";
        return PrepareResult::RouteError;
    }

    // Hydrate only after a preliminary route check. The same validation is
    // repeated inside mutate_queue below, where it is generation-stable.
    auto initial = book->store->load_meta(event.thread_id);
    if (!initial) {
        error = "target thread " + event.thread_id + " is unavailable: " + initial.err;
        return initial.err.find("session not found") != std::string::npos
                   ? PrepareResult::RouteError
                   : PrepareResult::Retry;
    }
    auto validate_route = [&](const SessionMeta& meta) -> Result<void> {
        if (meta.id != event.thread_id) {
            return Result<void>::failure("target thread identity changed from " + event.thread_id +
                                         " to " + meta.id);
        }
        if (meta.archived)
            return Result<void>::failure("target thread " + event.thread_id + " is archived");
        if (!route_matches(meta, event.project_path)) {
            return Result<void>::failure(
                "project_path " + event.project_path.string() +
                " does not match thread cwd/repo/worktree " + meta.cwd.string() +
                ". No prompt was sent to the active thread.");
        }
        return Result<void>::success();
    };
    auto initial_route = validate_route(initial.value());
    if (!initial_route) {
        error = initial_route.err;
        return PrepareResult::RouteError;
    }

    auto runtime = state.ensure_runtime(initial.value().id);
    if (!runtime || !runtime->agent) {
        error = "cannot hydrate target runtime " + initial.value().id;
        return PrepareResult::RouteError;
    }
    if (runtime->agent->is_ephemeral()) {
        error = "target thread " + event.thread_id + " is an unsaved draft";
        return PrepareResult::RouteError;
    }
    const SessionMeta runtime_meta = runtime->agent->meta();
    if (!same_path(runtime_meta.cwd, initial.value().cwd)) {
        error = "target runtime " + initial.value().id +
                " has stale cwd metadata; reopen the thread before waking it";
        return PrepareResult::RouteError;
    }

    bool committed = false;
    TranscriptStamp stable_transcript;
    if (!read_committed_wake_snapshot(book, initial.value().id, id, committed,
                                      stable_transcript, error)) {
        return PrepareResult::Retry;
    }
    bool route_failed = false;
    std::string mutation_error;
    auto mutated = runtime->agent->mutate_queue(
        [&](std::vector<QueuedTurn>& queue, const SessionMeta& latest) -> Result<void> {
            auto route = validate_route(latest);
            if (!route) {
                route_failed = true;
                mutation_error = route.err;
                return route;
            }
            if (!same_path(runtime_meta.cwd, latest.cwd)) {
                route_failed = true;
                mutation_error = "target runtime " + latest.id +
                                 " has stale cwd metadata; reopen the thread before waking it";
                return Result<void>::failure(mutation_error);
            }

            // The full transcript was read without AgentSession guards. Only
            // cheap generation checks run under state -> mutation here; a
            // concurrent append/rewrite defers the wake instead of blocking the
            // worker behind a UI-thread transcript read.
            TranscriptStamp current;
            if (!read_transcript_stamp(latest.id, current)) {
                mutation_error = "cannot inspect target transcript " + latest.id;
                return Result<void>::failure(mutation_error);
            }
            if (!(current == stable_transcript)) {
                mutation_error = "target transcript " + latest.id +
                                 " changed during wake preparation; retrying with a fresh snapshot";
                return Result<void>::failure(mutation_error);
            }
            auto matches = [&](const QueuedTurn& candidate) {
                const auto marker = pr_watch_desktop_wake_event_id(candidate.text);
                return marker && *marker == id;
            };

            if (committed) {
                // Crash window: the user message committed after the durable
                // marker was saved but before the commit hook removed it.
                queue.erase(std::remove_if(queue.begin(), queue.end(), matches), queue.end());
            } else if (std::none_of(queue.begin(), queue.end(), matches)) {
                // mutate_queue returns only after this exact latest generation
                // is saved, so a successful return is also durability proof.
                queue.emplace_back(prompt);
            }
            return Result<void>::success();
        });
    if (!mutated) {
        error = mutation_error.empty() ? mutated.err : mutation_error;
        return route_failed ? PrepareResult::RouteError : PrepareResult::Retry;
    }

    const SessionMeta meta = mutated.value();
    const auto& queue = meta.queue;
    if (!committed) {
        bool has_optimistic_turn = false;
        for (const auto& turn : runtime->turns) {
            if (turn.kind == TranscriptTurn::Kind::User && turn.text == prompt) {
                has_optimistic_turn = true;
                break;
            }
        }
        if (!has_optimistic_turn) {
            TranscriptTurn turn;
            turn.kind = TranscriptTurn::Kind::User;
            turn.text = prompt;
            runtime->turns.push_back(std::move(turn));
            pr_watch_detail::note_optimistic_turn(state, meta.id, true);
            {
                std::lock_guard<std::mutex> lock(book->mu);
                book->optimistic_wake_threads[id] = meta.id;
            }
        }
    }

    prep.runtime = std::move(runtime);
    prep.thread_id = meta.id;
    prep.thread_title = meta.title.empty() ? meta.id : meta.title;
    prep.prompt = prompt;
    prep.already_committed = committed;
    prep.queue_front = !committed && !queue.empty() &&
                       pr_watch_desktop_wake_event_id(queue.front().text).value_or("") == id;
    return PrepareResult::Ready;
}

void unwind_optimistic_wake(AppState& state,
                            const std::shared_ptr<Book>& book,
                            const WakePreparation& prep,
                            const std::string& id) {
    if (!prep.runtime) return;
    {
        std::lock_guard<std::mutex> lock(book->mu);
        const auto owned = book->optimistic_wake_threads.find(id);
        if (owned == book->optimistic_wake_threads.end() || owned->second != prep.thread_id) return;
        book->optimistic_wake_threads.erase(owned);
    }
    auto& turns = prep.runtime->turns;
    for (size_t i = turns.size(); i-- > 0;) {
        if (turns[i].kind != TranscriptTurn::Kind::User || turns[i].text != prep.prompt) continue;
        turns.erase(turns.begin() + static_cast<std::ptrdiff_t>(i));
        pr_watch_detail::note_optimistic_turn(state, prep.thread_id, false);
        return;
    }
}

bool maybe_start_wake(AppState& state,
                      const std::shared_ptr<Book>& book,
                      const WakePreparation& prep,
                      const std::string& id,
                      uint64_t now_ms) {
    if (prep.already_committed || !prep.runtime || !prep.runtime->agent) return false;
    auto runtime = prep.runtime;
    // Even a crafted in-memory marker cannot promote a draft or reach a
    // provider. Normal prepare_wake rejects drafts before any store call too.
    if (state.is_ephemeral_draft(prep.thread_id) || runtime->agent->is_ephemeral()) return false;
    if (runtime->running || runtime->agent->is_running()) return false;
    const auto queue = runtime->agent->queued_turns();
    if (queue.empty() || pr_watch_desktop_wake_event_id(queue.front()).value_or("") != id) {
        return false;  // preserve user queue order; never pop/reorder an earlier prompt
    }

    // Done/manual recovery does not necessarily pass through prepare_wake, and
    // a commit hook may have failed after prepare. Re-check the transcript on
    // every send path so a durable queue marker can never duplicate an already
    // committed user message/provider turn.
    const auto transcript = runtime->agent->messages();
    if (committed_wake_ids(transcript).count(id) != 0) {
        (void)pr_watch_desktop_user_message_committed(state, prep.thread_id, prep.prompt);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(book->mu);
        if (book->stopping || book->in_flight.count(id) != 0) return false;
        book->in_flight[id] = InFlightWake{prep.thread_id, prep.prompt};
    }

    runtime->running = true;
    pr_watch_detail::set_turn_start(state, prep.thread_id, now_ms);
    // Keep the marker in the durable queue until UserMessageCommitted. If the
    // process dies before commit, recovery can retry without losing the wake;
    // if it dies after commit, transcript marker reconciliation suppresses a
    // duplicate and removes the stale queue copy.
    auto sent = book->options.send_wake
                    ? book->options.send_wake(*runtime, prep.prompt)
                    : runtime->agent->send_prompt(prep.prompt);
    if (!sent) {
        runtime->running = false;
        pr_watch_detail::clear_turn_start(state, prep.thread_id);
        {
            std::lock_guard<std::mutex> lock(book->mu);
            book->in_flight.erase(id);
        }
        unwind_optimistic_wake(state, book, prep, id);
        for (auto& tab : state.tabs) {
            if (tab.session_id == prep.thread_id) tab.running = false;
        }
        state.push_toast("PR wake stays queued",
                         prep.thread_title + ": automatic start failed: " + sent.err +
                             ". The durable prompt was not sent to any other thread.",
                         true);
        return false;
    }

    for (auto& tab : state.tabs) {
        if (tab.session_id != prep.thread_id) continue;
        tab.running = true;
        if (prep.thread_id != state.active_session_id) tab.unread = true;
    }
    for (auto& meta : state.sessions) {
        if (meta.id != prep.thread_id) continue;
        meta.updated = runtime->agent->meta().updated;
        if (prep.thread_id != state.active_session_id) meta.unread = true;
    }
    if (state.window) state.window->set_animating(true);
    return true;
}

ConsumeResult consume_one(AppState& state,
                          const std::shared_ptr<Book>& book,
                          const Event& mirror) {
    const std::string id = pr_watch_desktop_event_id(mirror);
    std::string error;
    DeliveryLock lock;
    const auto acquired = lock.acquire(book->root, false, error);
    if (acquired == DeliveryLock::Acquire::Contended) {
        defer_retry(book, id);
        return ConsumeResult::Retry;
    }
    if (acquired == DeliveryLock::Acquire::Error) {
        defer_retry(book, id);
        toast_throttled(state, book, "delivery-lock:" + error, "PR watch delivery error", error, true);
        return ConsumeResult::Retry;
    }

    OutboxRecord record;
    if (!read_outbox(outbox_path(*book, id), record, error)) {
        lock.release();
        defer_retry(book, id);
        toast_throttled(state, book, "outbox:" + id + ":" + error,
                        "PR watch outbox error", error, true);
        return ConsumeResult::Retry;
    }
    if (record.status != kPending) {
        // Another desktop consumer won the durable receipt race. Its toast and
        // wake are the only ones; this queue copy is simply acknowledged.
        lock.release();
        forget_outstanding(book, id, false);
        return ConsumeResult::Consumed;
    }

    PrWatchEvent event;
    if (!parse_pr_event(mirror, event, error)) {
        record.status = kNotificationOnly;
        record.error = error;
        record.updated_at = real_now_ms();
        if (!write_outbox(*book, record, error)) {
            lock.release();
            defer_retry(book, id);
            return ConsumeResult::Retry;
        }
        lock.release();
        state.push_toast("PR watch event error", mirror.text + "\n" + record.error, true);
        forget_outstanding(book, id, true);
        return ConsumeResult::Consumed;
    }

    if (!autonomous_kind(event.kind)) {
        record.status = kNotificationOnly;
        record.thread_id = event.thread_id;
        record.error = "notification-only policy for terminal/operational events";
        record.updated_at = real_now_ms();
        if (!write_outbox(*book, record, error)) {
            lock.release();
            defer_retry(book, id);
            return ConsumeResult::Retry;
        }
        lock.release();
        state.push_toast(kind_title(event.kind),
                         event.message + "\nThread: " + event.thread_id +
                             "\nNotification only by policy; no agent prompt was queued.",
                         mirror.is_error);
        forget_outstanding(book, id, true);
        return ConsumeResult::Consumed;
    }

    WakePreparation prep;
    const PrepareResult prepared = prepare_wake(state, book, mirror, event, prep, error);
    if (prepared == PrepareResult::Retry) {
        record.error = error;
        record.updated_at = real_now_ms();
        (void)write_outbox(*book, record, error);
        lock.release();
        defer_retry(book, id);
        toast_throttled(state, book, "wake:" + id + ":" + record.error,
                        "PR watch wake deferred", record.error, true);
        return ConsumeResult::Retry;
    }
    if (prepared == PrepareResult::RouteError) {
        record.status = kRouteError;
        record.thread_id = event.thread_id;
        record.error = error;
        record.updated_at = real_now_ms();
        if (!write_outbox(*book, record, error)) {
            lock.release();
            defer_retry(book, id);
            return ConsumeResult::Retry;
        }
        lock.release();
        state.push_toast("PR watch wake not delivered",
                         event.message + "\n" + record.error +
                             "\nNotification only; the active thread was not used as a fallback.",
                         true);
        forget_outstanding(book, id, true);
        return ConsumeResult::Consumed;
    }

    record.status = kDelivered;
    record.thread_id = event.thread_id;
    record.error.clear();
    record.updated_at = real_now_ms();
    if (!write_outbox(*book, record, error)) {
        // The queue marker is already durable. Leaving the receipt pending is
        // safe: the next attempt finds that marker and does not append another.
        lock.release();
        defer_retry(book, id);
        toast_throttled(state, book, "receipt:" + id + ":" + error,
                        "PR watch receipt error", error, true);
        return ConsumeResult::Retry;
    }
    lock.release();

    state.push_toast(kind_title(event.kind),
                     event.message + "\nThread: " + prep.thread_title +
                         (prep.already_committed ? "\nWake was already committed; no duplicate sent."
                                                 : "\nDurable wake queued; idle queue-front wakes start automatically."),
                     mirror.is_error);
    forget_outstanding(book, id, true);
    if (!prep.already_committed) {
        (void)maybe_start_wake(state, book, prep, id, real_now_ms());
    }
    for (auto& tab : state.tabs) {
        if (tab.session_id == event.thread_id && event.thread_id != state.active_session_id) {
            tab.unread = true;
        }
    }
    for (auto& meta : state.sessions) {
        if (meta.id == event.thread_id && event.thread_id != state.active_session_id) {
            meta.unread = true;
        }
    }
    return ConsumeResult::Consumed;
}

bool poll_book(AppState& state, const std::shared_ptr<Book>& book) {
    auto incoming = book->mirrored_ui_events.drain();
    std::deque<Event> work;
    std::deque<SweepNotice> notices;
    {
        std::lock_guard<std::mutex> lock(book->mu);
        if (book->stopping) return false;
        for (auto& event : incoming) book->pending_ui_events.push_back(std::move(event));
        work.swap(book->pending_ui_events);
        notices.swap(book->notices);
    }

    bool changed = false;
    for (const auto& notice : notices) {
        surface_notice(state, book, notice);
        changed = true;
    }
    // Each event is attempted at most once per tick. Delayed/retrying entries
    // rotate to the next tick instead of blocking every later event behind a
    // poison outbox record or a contended lock. Durable receipts/journal entries
    // remain untouched, so rotation is not acknowledgement or event loss.
    for (size_t i = 0; i < work.size(); ++i) {
        const std::string id = pr_watch_desktop_event_id(work[i]);
        if (retry_delayed(book, id)) {
            std::lock_guard<std::mutex> lock(book->mu);
            book->pending_ui_events.push_back(std::move(work[i]));
            continue;
        }
        const auto consumed = consume_one(state, book, work[i]);
        if (consumed == ConsumeResult::Retry) {
            std::lock_guard<std::mutex> lock(book->mu);
            book->pending_ui_events.push_back(std::move(work[i]));
        }
        // Retry paths may have added a throttled toast or operational status;
        // request a redraw even when no receipt reached its final state.
        changed = true;
    }
    return changed;
}

}  // namespace

std::string pr_watch_desktop_event_id(const Event& mirrored) {
    const std::string canonical = std::string("greencode-pr-watch-desktop-v1\n") +
                                  mirrored.name + "\n" + mirrored.id + "\n" +
                                  mirrored.text + "\n" + mirrored.input.dump();
    return crypto::sha256_hex(canonical);
}

std::optional<std::string> pr_watch_desktop_wake_event_id(std::string_view prompt) {
    const std::string_view prefix(kWakeMarker);
    if (prompt.size() < prefix.size() + kEventIdSize + 1 ||
        prompt.substr(0, prefix.size()) != prefix) {
        return std::nullopt;
    }
    const size_t begin = prefix.size();
    const size_t close = begin + kEventIdSize;
    if (prompt[close] != ']' ||
        (close + 1 < prompt.size() && prompt[close + 1] != '\n')) {
        return std::nullopt;
    }
    for (size_t i = begin; i < close; ++i) {
        const char c = prompt[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return std::nullopt;
    }
    return std::string(prompt.substr(begin, kEventIdSize));
}

std::string pr_watch_desktop_wake_prompt(const Event& mirrored) {
    const std::string id = pr_watch_desktop_event_id(mirrored);
    PrWatchEvent event;
    std::string error;
    std::string body;
    if (parse_pr_event(mirrored, event, error)) {
        body = "PR watch " + std::string(pr_watch_event_kind_to_str(event.kind)) + " for " +
               pr_label(event) + ": " + event.message;
        body += "\nProject: " + event.project_path.string();
        body += "\nWatch: " + event.watch_id;
        switch (event.kind) {
            case PrWatchEventKind::ChecksFailed:
                body += "\nInspect the failed checks and continue this thread's existing task; report or fix the cause within the current permissions.";
                break;
            case PrWatchEventKind::NewComment:
                body += "\nReview the new comment/review and continue this thread's existing task, addressing actionable feedback.";
                break;
            case PrWatchEventKind::MergeConflict:
                body += "\nInspect the merge conflict and continue this thread's existing task within the current permissions.";
                break;
            default:
                body += "\nReview this PR watch notification in the context of the existing task.";
                break;
        }
    } else {
        body = mirrored.text.empty() ? "PR watch notification" : mirrored.text;
    }
    return std::string(kWakeMarker) + id + "]\n" + body;
}

bool start_pr_watch_desktop(AppState& state, PrWatchDesktopOptions options) {
    // Even an explicit zero cannot turn the worker into a busy loop.
    options.sweep_interval_ms = std::max<uint64_t>(options.sweep_interval_ms, 50);
    options.lock_retry_interval_ms = std::max<uint64_t>(options.lock_retry_interval_ms, 100);
    auto book = std::make_shared<Book>(state.store, home_dir() / "pr-watch-desktop", std::move(options));
    std::unique_lock<std::mutex> registry_lock(g_registry_mu);
    if (g_registry.find(&state) != g_registry.end()) return true;
    {
        std::lock_guard<std::mutex> book_lock(book->mu);
        book->status.worker_running = true;
    }
    g_registry.emplace(&state, book);
    try {
        // Keep the registry locked until the thread object is published so a
        // concurrent stop cannot observe a partially assigned std::thread.
        book->worker = std::thread(worker_main, book);
    } catch (const std::exception& exception) {
        g_registry.erase(&state);
        std::lock_guard<std::mutex> book_lock(book->mu);
        book->status.worker_running = false;
        book->status.last_error = std::string("cannot start PR watch worker: ") + exception.what();
        return false;
    }
    return true;
}

void stop_pr_watch_desktop(AppState& state) noexcept {
    std::shared_ptr<Book> book;
    {
        std::lock_guard<std::mutex> lock(g_registry_mu);
        const auto it = g_registry.find(&state);
        if (it == g_registry.end()) return;
        book = it->second;
        g_registry.erase(it);
    }
    {
        std::lock_guard<std::mutex> lock(book->mu);
        book->stopping = true;
    }
    book->cv.notify_all();
    try {
        if (book->worker.joinable()) {
            if (book->worker.get_id() == std::this_thread::get_id()) {
                // Not used by AppState (workers never own it), but avoid terminate
                // if an integration calls stop from the worker itself.
                book->worker.detach();
            } else {
                book->worker.join();
            }
        }
    } catch (...) {
        if (book->worker.joinable()) book->worker.detach();
    }
}

bool pr_watch_desktop_running(const AppState& state) {
    const auto book = find_book(&state);
    if (!book) return false;
    std::lock_guard<std::mutex> lock(book->mu);
    return book->status.worker_running && !book->stopping;
}

PrWatchDesktopStatus pr_watch_desktop_status(const AppState& state) {
    const auto book = find_book(&state);
    if (!book) return {};
    std::lock_guard<std::mutex> lock(book->mu);
    book->status.outstanding_events = book->outstanding_event_ids.size();
    return book->status;
}

bool poll_pr_watch_desktop(AppState& state) {
    const auto book = find_book(&state);
    return book ? poll_book(state, book) : false;
}

bool pr_watch_desktop_user_message_committed(AppState& state,
                                             const std::string& thread_id,
                                             const std::string& text) {
    const auto id = pr_watch_desktop_wake_event_id(text);
    if (!id) return false;
    const auto book = find_book(&state);
    if (!book) return false;
    const auto runtime_it = state.runtimes.find(thread_id);
    if (runtime_it == state.runtimes.end() || !runtime_it->second || !runtime_it->second->agent) {
        return false;
    }
    auto& agent = runtime_it->second->agent;
    if (state.is_ephemeral_draft(thread_id) || agent->is_ephemeral()) return false;
    bool removed = false;
    auto mutated = agent->mutate_queue(
        [&](std::vector<QueuedTurn>& queue, const SessionMeta& latest) -> Result<void> {
            if (latest.id != thread_id)
                return Result<void>::failure("session identity changed during PR marker cleanup");
            const size_t before = queue.size();
            queue.erase(std::remove_if(queue.begin(), queue.end(), [&](const QueuedTurn& candidate) {
                            return pr_watch_desktop_wake_event_id(candidate.text).value_or("") == *id;
                        }),
                        queue.end());
            removed = queue.size() != before;
            return Result<void>::success();
        });
    if (!mutated) {
        // Keep in_flight on failure. Done will re-check the transcript and retry
        // cleanup, but can never mistake the preserved marker for a new wake.
        return false;
    }

    bool erased = false;
    {
        std::lock_guard<std::mutex> lock(book->mu);
        const auto it = book->in_flight.find(*id);
        if (it != book->in_flight.end() && it->second.thread_id == thread_id) {
            book->in_flight.erase(it);
            erased = true;
        }
        book->optimistic_wake_threads.erase(*id);
    }
    return removed || erased;
}

void pr_watch_desktop_queue_entry_removed(AppState& state,
                                          const std::string& thread_id,
                                          const std::string& event_id) {
    const auto book = find_book(&state);
    if (!book) return;
    std::lock_guard<std::mutex> lock(book->mu);
    const auto it = book->in_flight.find(event_id);
    if (it != book->in_flight.end() && it->second.thread_id == thread_id) {
        book->in_flight.erase(it);
    }
    book->optimistic_wake_threads.erase(event_id);
}

bool pr_watch_desktop_done(AppState& state,
                           const std::string& thread_id,
                           const std::shared_ptr<ThreadRuntime>& runtime,
                           std::string_view done_text,
                           uint64_t now_ms) {
    const auto book = find_book(&state);
    if (!runtime || !runtime->agent) return false;
    const auto queue = runtime->agent->queued_turns();
    const std::string front_id = queue.empty()
                                     ? std::string()
                                     : pr_watch_desktop_wake_event_id(queue.front()).value_or("");
    const bool cancelled = done_text == "cancelled";
    if (!book) {
        // Scheduler startup is explicit and may fail. A crafted/external marker
        // must still never fall through to the ordinary pop/send path.
        if (!front_id.empty()) {
            if (!cancelled) {
                state.push_toast("PR wake stays queued",
                                 thread_id + ": the PR watch scheduler is not running; "
                                 "no ordinary queued send was attempted",
                                 true);
            }
            return true;
        }
        return false;
    }

    if (!front_id.empty()) {
        // UserMessageCommitted normally removes the marker before Done. If that
        // hook failed or its event was not drained, reconcile the transcript
        // before inspecting in_flight; otherwise the preserved marker could be
        // mistaken for a fresh wake and executed twice.
        const auto transcript = runtime->agent->messages();
        if (committed_wake_ids(transcript).count(front_id) != 0) {
            (void)pr_watch_desktop_user_message_committed(state, thread_id, queue.front());
            const auto remaining = runtime->agent->queued_turns();
            const std::string next_id = remaining.empty()
                                            ? std::string()
                                            : pr_watch_desktop_wake_event_id(remaining.front()).value_or("");
            if (next_id.empty()) return false;  // ordinary user/Goal may drain
            if (next_id == front_id) {
                if (!cancelled) {
                    state.push_toast("PR wake cleanup deferred",
                                     thread_id + ": the user message is already committed, but its "
                                     "durable queue marker could not be removed; no duplicate was sent",
                                     true);
                }
                return true;
            }
            // Cleanup exposed a different stacked PR marker. It must go through
            // the same transcript/in-flight/send-failure guards as every other
            // wake; returning false here would let AppState pop it as raw user text.
            if (cancelled) return true;
            WakePreparation prep;
            prep.runtime = runtime;
            prep.thread_id = thread_id;
            prep.thread_title = thread_id;
            prep.prompt = remaining.front();
            prep.queue_front = true;
            (void)maybe_start_wake(state, book, prep, next_id, now_ms);
            return true;
        }

        bool was_in_flight = false;
        {
            std::lock_guard<std::mutex> lock(book->mu);
            const auto it = book->in_flight.find(front_id);
            if (it != book->in_flight.end() && it->second.thread_id == thread_id) {
                was_in_flight = true;
                book->in_flight.erase(it);
            }
        }
        if (was_in_flight) {
            // Done without a preceding commit means the durable queue marker is
            // still the recovery copy. Never pop it and immediately resend in a
            // tight failure loop; a later explicit Done/user action can retry.
            if (!cancelled) {
                state.push_toast("PR wake remains queued",
                                 thread_id + ": the turn ended before its user message committed; "
                                 "the durable prompt was preserved",
                                 true);
            }
            return true;
        }
        if (cancelled) return true;
        WakePreparation prep;
        prep.runtime = runtime;
        prep.thread_id = thread_id;
        prep.thread_title = thread_id;
        prep.prompt = queue.front();
        prep.queue_front = true;
        (void)maybe_start_wake(state, book, prep, front_id, now_ms);
        return true;  // never let the ordinary path pop this marker
    }

    // If a queue edit removed an in-flight marker without a commit, clear its
    // stale bookkeeping but leave the ordinary user queue behavior untouched.
    std::lock_guard<std::mutex> lock(book->mu);
    for (auto it = book->in_flight.begin(); it != book->in_flight.end();) {
        if (it->second.thread_id == thread_id) {
            it = book->in_flight.erase(it);
        } else {
            ++it;
        }
    }
    return false;
}

}  // namespace greencode::ui
