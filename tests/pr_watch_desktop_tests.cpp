#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <signal.h>
#include <unistd.h>

#include "greencode/core/config.hpp"
#include "greencode/core/git.hpp"
#include "greencode/core/pr_watch.hpp"
#include "greencode/core/session.hpp"
#include "greencode/ui/pr_watch_desktop.hpp"
#include "../src/ui/shell/internal.hpp"

namespace fs = std::filesystem;
using namespace greencode;
using namespace greencode::ui;
using Clock = std::chrono::steady_clock;

namespace {

struct TestFailure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

int g_assertions = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_assertions;                                                                  \
        if (!(cond)) {                                                                   \
            throw TestFailure(std::string("CHECK failed at ") + __FILE__ + ":" +         \
                              std::to_string(__LINE__) + ": " #cond);                   \
        }                                                                                \
    } while (0)
#define CHECK_EQ(a, b) CHECK((a) == (b))

void write_bytes(const fs::path& path, std::string_view bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) throw TestFailure("create_directories " + path.string() + ": " + ec.message());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!out.good()) throw TestFailure("write " + path.string());
}

std::string read_bytes(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

std::optional<std::string> env_get(const char* name) {
    if (const char* value = std::getenv(name)) return std::string(value);
    return std::nullopt;
}

void env_set(const char* name, const std::optional<std::string>& value) {
    if (value) setenv(name, value->c_str(), 1);
    else unsetenv(name);
}

std::atomic<uint64_t> g_temp_counter{0};

struct TestHome {
    fs::path root;
    fs::path gc_home;
    fs::path project_a;
    fs::path project_b;
    fs::path fake_state;
    std::map<std::string, std::optional<std::string>> saved_env;

    explicit TestHome(const std::string& prefix) {
        const auto suffix = std::to_string(::getpid()) + "_" + std::to_string(++g_temp_counter);
        root = fs::temp_directory_path() / ("gc_prw_desktop_" + prefix + "_" + suffix);
        gc_home = root / "home";
        project_a = root / "project-a";
        project_b = root / "project-b";
        fake_state = root / "fake-gh";
        fs::create_directories(gc_home);
        fs::create_directories(project_a);
        fs::create_directories(project_b);
        fs::create_directories(fake_state);
        fs::create_directories(root / "tmp");
        fs::create_directories(root / "bin");
        for (const char* name : {"HOME", "GREENCODE_HOME", "TMPDIR", "PATH", "GC_FAKE_GH_STATE"}) {
            saved_env[name] = env_get(name);
        }
        setenv("HOME", gc_home.c_str(), 1);
        setenv("GREENCODE_HOME", gc_home.c_str(), 1);
        setenv("TMPDIR", (root / "tmp").c_str(), 1);
        setenv("GC_FAKE_GH_STATE", fake_state.c_str(), 1);
        const std::string path = (root / "bin").string() + ":" + saved_env["PATH"].value_or("/usr/bin:/bin");
        setenv("PATH", path.c_str(), 1);
        set_test_home_override(gc_home);
        install_fake_gh();
    }

    ~TestHome() {
        // All AppStates are declared after this guard and must already be gone.
        set_test_home_override(std::nullopt);
        for (const auto& [name, value] : saved_env) env_set(name.c_str(), value);
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    void install_fake_gh() {
        const std::string script = R"GH(#!/usr/bin/python3
import fcntl
import json
import os
import pathlib
import sys
import time

state = pathlib.Path(os.environ["GC_FAKE_GH_STATE"])
state.mkdir(parents=True, exist_ok=True)
lock_path = state / "lock"
with open(lock_path, "a+") as lock:
    fcntl.flock(lock.fileno(), fcntl.LOCK_EX)
    try:
        count = int((state / "count").read_text()) if (state / "count").exists() else 0
    except Exception:
        count = 0
    count += 1
    (state / "count").write_text(str(count))
    with open(state / "calls.jsonl", "a") as calls:
        calls.write(json.dumps({"n": count, "argv": sys.argv, "cwd": os.getcwd()}) + "\n")
    response_count = 0
    if (state / "response-count").exists():
        response_count = int((state / "response-count").read_text())
    response = ""
    if response_count:
        index = min(count, response_count)
        response = (state / ("response-%d.json" % index)).read_text()
    fcntl.flock(lock.fileno(), fcntl.LOCK_UN)

if (state / "block").exists():
    (state / "in_flight").write_text(str(count))
    deadline = time.time() + 5.0
    while not (state / "release").exists() and time.time() < deadline:
        time.sleep(0.01)

if (state / "exit-code").exists():
    sys.stderr.write((state / "stderr").read_text() if (state / "stderr").exists() else "fake gh error\n")
    sys.exit(int((state / "exit-code").read_text()))
sys.stdout.write(response)
)GH";
        const fs::path gh = root / "bin" / "gh";
        write_bytes(gh, script);
        fs::permissions(gh, fs::perms::owner_all, fs::perm_options::replace);
    }

    void responses(const std::vector<std::string>& values) {
        write_bytes(fake_state / "response-count", std::to_string(values.size()));
        for (size_t i = 0; i < values.size(); ++i) {
            write_bytes(fake_state / ("response-" + std::to_string(i + 1) + ".json"), values[i]);
        }
    }

    void exit_with(int code, const std::string& error = "fake gh failure\n") {
        write_bytes(fake_state / "exit-code", std::to_string(code));
        write_bytes(fake_state / "stderr", error);
    }

    void clear_exit() {
        std::error_code ec;
        fs::remove(fake_state / "exit-code", ec);
        fs::remove(fake_state / "stderr", ec);
    }

    void block() {
        std::error_code ec;
        fs::remove(fake_state / "release", ec);
        fs::remove(fake_state / "in_flight", ec);
        write_bytes(fake_state / "block", "1");
    }

    void release() {
        write_bytes(fake_state / "release", "1");
        std::error_code ec;
        fs::remove(fake_state / "block", ec);
    }

    int calls() const {
        const fs::path path = fake_state / "count";
        if (!fs::exists(path)) return 0;
        try {
            return std::stoi(read_bytes(path));
        } catch (...) {
            return -1;
        }
    }
};

class FileSizeLimitGuard {
public:
    explicit FileSizeLimitGuard(rlim_t requested) {
        if (::getrlimit(RLIMIT_FSIZE, &previous_limit_) != 0) return;
        struct rlimit limited = previous_limit_;
        limited.rlim_cur = (previous_limit_.rlim_max == RLIM_INFINITY ||
                            previous_limit_.rlim_max > requested)
                               ? requested
                               : previous_limit_.rlim_max;
        struct sigaction ignore {};
        ignore.sa_handler = SIG_IGN;
        sigemptyset(&ignore.sa_mask);
        limit_changed_ = ::setrlimit(RLIMIT_FSIZE, &limited) == 0;
        signal_changed_ = ::sigaction(SIGXFSZ, &ignore, &previous_signal_) == 0;
        ok_ = limit_changed_ && signal_changed_;
    }
    ~FileSizeLimitGuard() {
        if (limit_changed_) (void)::setrlimit(RLIMIT_FSIZE, &previous_limit_);
        if (signal_changed_) (void)::sigaction(SIGXFSZ, &previous_signal_, nullptr);
    }
    bool ok() const { return ok_; }
    FileSizeLimitGuard(const FileSizeLimitGuard&) = delete;
    FileSizeLimitGuard& operator=(const FileSizeLimitGuard&) = delete;

private:
    struct rlimit previous_limit_ {};
    struct sigaction previous_signal_ {};
    bool limit_changed_ = false;
    bool signal_changed_ = false;
    bool ok_ = false;
};

struct RunnerProbe {
    git::CommandResult run(const fs::path& cwd,
                           const std::vector<std::string>& args,
                           int timeout_sec) {
        {
            std::lock_guard<std::mutex> lock(mu);
            const int active_now = ++active;
            max_active = std::max(max_active, active_now);
            threads.push_back(std::this_thread::get_id());
            timeouts.push_back(timeout_sec);
            starts.push_back(Clock::now());
        }
        struct Guard {
            RunnerProbe& probe;
            ~Guard() {
                std::lock_guard<std::mutex> lock(probe.mu);
                --probe.active;
            }
        } guard{*this};
        return git::run_command(cwd, args, timeout_sec);
    }

    std::vector<std::thread::id> thread_ids() {
        std::lock_guard<std::mutex> lock(mu);
        return threads;
    }

    std::vector<int> timeout_values() {
        std::lock_guard<std::mutex> lock(mu);
        return timeouts;
    }

    std::vector<Clock::time_point> start_times() {
        std::lock_guard<std::mutex> lock(mu);
        return starts;
    }

    int maximum_active() {
        std::lock_guard<std::mutex> lock(mu);
        return max_active;
    }

    std::mutex mu;
    int active = 0;
    int max_active = 0;
    std::vector<std::thread::id> threads;
    std::vector<int> timeouts;
    std::vector<Clock::time_point> starts;
};

PrWatchDesktopOptions options_for(const std::shared_ptr<RunnerProbe>& probe,
                                  uint64_t sweep_ms = 60,
                                  uint64_t lock_retry_ms = 100) {
    PrWatchDesktopOptions options;
    options.sweep_interval_ms = sweep_ms;
    options.lock_retry_interval_ms = lock_retry_ms;
    options.notice_throttle_ms = 100;
    options.runner = [probe](const fs::path& cwd, const std::vector<std::string>& args, int timeout) {
        return probe->run(cwd, args, timeout);
    };
    return options;
}

template <typename Predicate>
bool wait_until(Predicate&& predicate, uint64_t timeout_ms = 5000) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (Clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return predicate();
}

template <typename Predicate>
bool pump_until(AppState& state, Predicate&& predicate, uint64_t timeout_ms = 5000) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (Clock::now() < deadline) {
        (void)state.poll_agent_events();
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    (void)state.poll_agent_events();
    return predicate();
}

SessionMeta make_session(const std::shared_ptr<SessionStore>& store,
                         const fs::path& cwd,
                         const std::string& title) {
    SessionMeta meta = SessionMeta::create_new(cwd, "zzunknownprovider/model-x");
    meta.title = title;
    meta.draft = "preserve draft";
    meta.pinned = true;
    auto saved = store->save_meta(meta);
    CHECK(saved.ok);
    return meta;
}

std::unique_ptr<AppState> make_state(const std::shared_ptr<SessionStore>& store,
                                     const fs::path& cwd) {
    Config cfg = Config::defaults();
    cfg.model = "zzunknownprovider/model-x";
    auto state = std::make_unique<AppState>(cfg, store, nullptr);
    state->active_cwd = cwd;
    state->reload_sessions();
    return state;
}

PrWatchRecord add_watch(const fs::path& project,
                        const std::string& thread_id,
                        bool due,
                        bool stop_on_checks = false,
                        uint64_t max_errors = 3,
                        uint64_t interval_ms = 1) {
    PrWatchCreateOptions options;
    options.repository = "owner/repo";
    options.pr_number = 123;
    options.project_path = project;
    options.thread_id = thread_id;
    options.interval_ms = interval_ms;
    options.stop_on_checks_failed = stop_on_checks;
    options.max_consecutive_errors = max_errors;
    const uint64_t now = unix_time_ms();
    auto added = add_pr_watch(options, due ? now - 1000 : now);
    CHECK(added.ok);
    if (!due) CHECK_EQ(added.value().next_poll_at, now + interval_ms);
    return added.value();
}

std::string snapshot(const std::string& state = "OPEN",
                     const std::string& checks = "[]",
                     const std::string& comments = "[]",
                     const std::string& reviews = "[]",
                     const std::string& head = "abc123") {
    return std::string("{\"number\":123,\"state\":\"") + state +
           "\",\"title\":\"Demo PR\",\"url\":\"https://example.invalid/pr/123\","
           "\"headRefOid\":\"" + head +
           "\",\"mergeable\":\"MERGEABLE\",\"mergeStateStatus\":\"CLEAN\","
           "\"updatedAt\":\"2026-12-20T00:00:00Z\",\"statusCheckRollup\":" + checks +
           ",\"comments\":" + comments + ",\"reviews\":" + reviews + "}";
}

std::string comments_snapshot(size_t count) {
    Json comments = Json::array();
    for (size_t i = 1; i <= count; ++i) {
        Json item = Json::object();
        item["id"] = "comment-" + std::to_string(i);
        item["databaseId"] = static_cast<int64_t>(i);
        item["author"] = Json::object();
        item["author"]["login"] = "alice";
        item["body"] = "body " + std::to_string(i);
        item["url"] = "https://example.invalid/comment/" + std::to_string(i);
        item["createdAt"] = "2026-12-20T00:00:00Z";
        comments.push_back(std::move(item));
    }
    return snapshot("OPEN", "[]", comments.dump(), "[]");
}

PrWatchSweepResult run_desktop_sweep(const PrWatchDesktopOptions& options, uint64_t now) {
    auto swept = run_due_pr_watches(now, options.runner, nullptr, true);
    CHECK(swept.ok);
    return std::move(swept.value());
}

std::string failed_check(const std::string& id = "check-1") {
    return std::string("[{\"id\":\"") + id +
           "\",\"name\":\"build\",\"status\":\"COMPLETED\",\"conclusion\":\"FAILURE\","
           "\"detailsUrl\":\"https://example.invalid/check\"}]";
}

std::string comment(const std::string& id = "comment-1", const std::string& body = "Please fix this") {
    return std::string("[{\"id\":\"") + id + "\",\"databaseId\":\"1001\","
           "\"author\":{\"login\":\"alice\"},\"body\":\"" + body +
           "\",\"url\":\"https://example.invalid/comment\","
           "\"createdAt\":\"2026-12-20T00:00:00Z\"}]";
}

Event mirror_from_pr(const PrWatchEvent& source) {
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

Event manual_wake_event(const std::string& thread_id, const fs::path& project,
                        const std::string& message = "Manual ordering wake") {
    PrWatchEvent event;
    event.kind = PrWatchEventKind::NewComment;
    event.watch_id = "prw-manual";
    event.repository = "owner/repo";
    event.pr_number = 123;
    event.project_path = project;
    event.thread_id = thread_id;
    event.message = message;
    event.created_at = 42;
    event.details["comment"] = Json::object();
    return mirror_from_pr(event);
}

std::vector<std::string> session_tree_snapshot() {
    std::vector<std::string> entries;
    const fs::path root = SessionStore::sessions_dir();
    std::error_code ec;
    if (!fs::exists(root, ec)) return entries;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string relative = fs::relative(it->path(), root, ec).generic_string();
        if (ec) break;
        if (fs::is_directory(it->path(), ec))
            entries.push_back(relative + "/");
        else if (fs::is_regular_file(it->path(), ec))
            entries.push_back(relative + ":" + read_bytes(it->path()));
        else
            entries.push_back(relative + ":other");
    }
    std::sort(entries.begin(), entries.end());
    return entries;
}

struct StoredOutbox {
    std::string id;
    std::string status;
    std::string error;
    Event mirror;
};

std::vector<StoredOutbox> outbox_records(const fs::path& gc_home) {
    std::vector<StoredOutbox> out;
    const fs::path directory = gc_home / "pr-watch-desktop" / "events";
    if (!fs::exists(directory)) return out;
    for (const auto& entry : fs::directory_iterator(directory)) {
        if (entry.path().extension() != ".json") continue;
        auto json = Json::parse(read_bytes(entry.path()));
        CHECK(json.has_value());
        StoredOutbox record;
        record.id = (*json)["id"].as_string();
        record.status = (*json)["status"].as_string();
        record.error = (*json)["error"].as_string();
        const Json& mirror = (*json)["mirror"];
        record.mirror.kind = Event::Kind::Notify;
        record.mirror.text = mirror["text"].as_string();
        record.mirror.id = mirror["id"].as_string();
        record.mirror.name = mirror["name"].as_string();
        record.mirror.input = mirror["input"];
        record.mirror.is_error = mirror["is_error"].as_bool(false);
        CHECK_EQ(record.id, pr_watch_desktop_event_id(record.mirror));
        out.push_back(std::move(record));
    }
    return out;
}

std::vector<Message> messages(const std::shared_ptr<SessionStore>& store, const std::string& id) {
    store->evict_from_cache(id);
    auto full = store->load_full(id);
    CHECK(full.ok);
    return full.value().messages;
}

size_t marker_message_count(const std::shared_ptr<SessionStore>& store,
                            const std::string& thread_id,
                            const std::string& event_id = "") {
    size_t count = 0;
    for (const auto& message : messages(store, thread_id)) {
        if (message.role != Role::User) continue;
        for (const auto& block : message.content) {
            if (block.kind != Block::Kind::Text) continue;
            const auto marker = pr_watch_desktop_wake_event_id(block.text);
            if (marker && (event_id.empty() || *marker == event_id)) ++count;
        }
    }
    return count;
}

size_t marker_queue_count(const std::shared_ptr<SessionStore>& store,
                          const std::string& thread_id,
                          const std::string& event_id = "") {
    auto meta = store->load_meta(thread_id);
    CHECK(meta.ok);
    size_t count = 0;
    for (const auto& prompt : meta.value().queue) {
        const auto marker = pr_watch_desktop_wake_event_id(prompt.text);
        if (marker && (event_id.empty() || *marker == event_id)) ++count;
    }
    return count;
}

std::vector<std::string> user_texts(const std::shared_ptr<SessionStore>& store,
                                    const std::string& thread_id) {
    std::vector<std::string> out;
    for (const auto& message : messages(store, thread_id)) {
        if (message.role != Role::User) continue;
        for (const auto& block : message.content) {
            if (block.kind == Block::Kind::Text) out.push_back(block.text);
        }
    }
    return out;
}

bool toast_contains(const AppState& state, std::string_view needle) {
    for (const auto& toast : state.toasts) {
        if (toast.title.find(needle) != std::string::npos ||
            toast.detail.find(needle) != std::string::npos) return true;
    }
    return false;
}

size_t toast_count(const AppState& state, std::string_view title) {
    size_t count = 0;
    for (const auto& toast : state.toasts) {
        if (toast.title == title) ++count;
    }
    return count;
}

using TestFunction = void (*)();
std::vector<std::pair<std::string, TestFunction>>& registry() {
    static std::vector<std::pair<std::string, TestFunction>> tests;
    return tests;
}

struct Registrar {
    Registrar(const char* name, TestFunction function) {
        registry().push_back({name, function});
    }
};

#define TEST(name)                    \
    static void test_##name();        \
    static Registrar reg_##name(#name, &test_##name); \
    static void test_##name()

TEST(due_not_due_throttled_off_ui) {
    TestHome home("due");
    auto store = std::make_shared<SessionStore>(2);
    const auto thread = make_session(store, home.project_a, "Target");
    home.responses({snapshot()});
    auto watch = add_watch(home.project_a, thread.id, false, false, 3, 60000);
    auto state = make_state(store, home.project_a);
    auto probe = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state, options_for(probe, 60, 100)));

    std::this_thread::sleep_for(std::chrono::milliseconds(180));
    CHECK_EQ(home.calls(), 0);  // not due: sweeps happen, gh does not
    CHECK(pr_watch_desktop_status(*state).sweeps_started >= 1);

    auto mutated = mutate_pr_watch(watch.id, watch.revision, [](PrWatchRecord& record) {
        record.next_poll_at = 0;
        record.interval_ms = 1;
        return Result<void>::success();
    });
    CHECK(mutated.ok);
    CHECK(wait_until([&] { return home.calls() >= 2; }));
    CHECK(pump_until(*state, [&] { return home.calls() >= 2; }, 1000));
    std::this_thread::sleep_for(std::chrono::milliseconds(180));

    const auto threads = probe->thread_ids();
    CHECK(threads.size() >= 2);
    for (const auto& thread_id : threads) CHECK(thread_id != std::this_thread::get_id());
    for (const int timeout : probe->timeout_values()) CHECK_EQ(timeout, kPrWatchCommandTimeoutSec);
    CHECK_EQ(probe->timeout_values().size(), threads.size());
    CHECK_EQ(probe->maximum_active(), 1);  // no overlapping sweep in this consumer
    const auto starts = probe->start_times();
    for (size_t i = 1; i < starts.size(); ++i) {
        const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(starts[i] - starts[i - 1]).count();
        CHECK(gap >= 45);  // 50 ms clamp minus scheduler clock granularity
    }
    CHECK(home.calls() <= 6);  // 50 ms UI work cannot turn into a tight gh loop
    CHECK(pr_watch_desktop_status(*state).sweeps_completed >= 2);
    stop_pr_watch_desktop(*state);
}

TEST(failed_checks_surface_and_auto_stop) {
    TestHome home("checks");
    auto store = std::make_shared<SessionStore>(2);
    const auto thread = make_session(store, home.project_a, "Checks thread");
    home.responses({snapshot("OPEN", failed_check())});
    add_watch(home.project_a, thread.id, true, true);
    auto state = make_state(store, home.project_a);
    auto probe = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state, options_for(probe)));

    CHECK(wait_until([&] { return pr_watch_desktop_status(*state).outstanding_events == 1; }));
    const auto status = pr_watch_desktop_status(*state);
    CHECK_EQ(status.outcomes.size(), size_t{1});
    CHECK(status.outcomes[0].ok);  // failed checks are a detection, not a poll failure
    CHECK_EQ(status.outcomes[0].record.stop_reason, std::string("checks_failed"));
    CHECK_EQ(status.outcomes[0].events.size(), size_t{1});
    const std::string event_id = pr_watch_desktop_event_id(mirror_from_pr(status.outcomes[0].events[0]));

    CHECK(pump_until(*state, [&] {
        return marker_message_count(store, thread.id, event_id) == 1 &&
               marker_queue_count(store, thread.id, event_id) == 0;
    }));
    auto runtime = state->ensure_runtime(thread.id);
    CHECK(runtime != nullptr);
    CHECK(pump_until(*state, [&] { return !runtime->running && !runtime->agent->is_running(); }));
    CHECK_EQ(marker_message_count(store, thread.id, event_id), 1);
    CHECK(toast_contains(*state, "PR checks failed"));
    CHECK(toast_contains(*state, "stop_reason: checks_failed"));
    const auto record = load_pr_watch(status.outcomes[0].watch_id);
    CHECK(record.ok);
    CHECK(!record.value().active);
    CHECK_EQ(record.value().stop_reason, std::string("checks_failed"));
    CHECK_EQ(outbox_records(home.gc_home).size(), size_t{1});
    CHECK_EQ(outbox_records(home.gc_home)[0].status, std::string("delivered"));
    stop_pr_watch_desktop(*state);
}

TEST(comment_exactly_once_consumption) {
    TestHome home("comment");
    auto store = std::make_shared<SessionStore>(2);
    const auto thread = make_session(store, home.project_a, "Comment thread");
    home.responses({snapshot(), snapshot("OPEN", "[]", comment()), snapshot("OPEN", "[]", comment())});
    add_watch(home.project_a, thread.id, true);
    auto state = make_state(store, home.project_a);
    auto probe = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state, options_for(probe)));

    CHECK(wait_until([&] { return pr_watch_desktop_status(*state).outstanding_events == 1; }, 6000));
    const auto status = pr_watch_desktop_status(*state);
    bool found_comment = false;
    std::string event_id;
    for (const auto& outcome : status.outcomes) {
        for (const auto& event : outcome.events) {
            if (event.kind == PrWatchEventKind::NewComment) {
                found_comment = true;
                event_id = pr_watch_desktop_event_id(mirror_from_pr(event));
            }
        }
    }
    CHECK(found_comment);
    CHECK(pump_until(*state, [&] {
        return marker_message_count(store, thread.id, event_id) == 1 &&
               marker_queue_count(store, thread.id, event_id) == 0;
    }));
    auto runtime = state->ensure_runtime(thread.id);
    CHECK(pump_until(*state, [&] { return !runtime->running && !runtime->agent->is_running(); }));
    for (int i = 0; i < 5; ++i) (void)state->poll_agent_events();
    CHECK_EQ(marker_message_count(store, thread.id, event_id), 1);
    CHECK_EQ(marker_queue_count(store, thread.id, event_id), 0);
    CHECK_EQ(pr_watch_desktop_status(*state).events_consumed, uint64_t{1});
    CHECK_EQ(pr_watch_desktop_status(*state).outstanding_events, size_t{0});
    CHECK(toast_contains(*state, "Please fix this"));
    CHECK(pr_watch_desktop_wake_event_id("ordinary prefix [greencode-pr-watch-event:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa]").has_value() == false);
    stop_pr_watch_desktop(*state);
}

void terminal_case(const std::string& gh_state, const std::string& expected_stop,
                   const std::string& expected_toast) {
    TestHome home("terminal_" + expected_stop);
    auto store = std::make_shared<SessionStore>(2);
    const auto thread = make_session(store, home.project_a, "Terminal thread");
    home.responses({snapshot(gh_state)});
    const auto watch = add_watch(home.project_a, thread.id, true);
    auto state = make_state(store, home.project_a);
    auto probe = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state, options_for(probe)));
    CHECK(wait_until([&] {
        const auto status = pr_watch_desktop_status(*state);
        return status.outstanding_events == 1 && !status.outcomes.empty();
    }));
    CHECK(pump_until(*state, [&] { return pr_watch_desktop_status(*state).events_consumed == 1; }));
    const auto record = load_pr_watch(watch.id);
    CHECK(record.ok);
    CHECK(!record.value().active);
    CHECK_EQ(record.value().stop_reason, expected_stop);
    CHECK_EQ(marker_message_count(store, thread.id), size_t{0});
    CHECK_EQ(marker_queue_count(store, thread.id), size_t{0});
    CHECK(state->runtimes.empty());  // notification-only never hydrates a runtime
    CHECK(toast_contains(*state, expected_toast));
    CHECK(toast_contains(*state, "Notification only by policy"));
    const auto records = outbox_records(home.gc_home);
    CHECK_EQ(records.size(), size_t{1});
    CHECK_EQ(records[0].status, std::string("notification_only"));
    stop_pr_watch_desktop(*state);
}

TEST(merged_and_closed_auto_stop_notification_policy) {
    terminal_case("MERGED", "merged", "PR merged");
    terminal_case("CLOSED", "closed", "PR closed");
}

TEST(poll_error_and_file_error_surface) {
    TestHome home("errors");
    auto store = std::make_shared<SessionStore>(2);
    const auto thread = make_session(store, home.project_a, "Error thread");
    home.exit_with(7, "synthetic gh outage\n");
    const auto watch = add_watch(home.project_a, thread.id, true, false, 1);
    write_bytes(pr_watches_dir() / "corrupt.json", "{definitely not json\n");
    auto state = make_state(store, home.project_a);
    auto probe = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state, options_for(probe)));

    CHECK(wait_until([&] {
        const auto status = pr_watch_desktop_status(*state);
        return status.outstanding_events == 1 && !status.outcomes.empty() &&
               !status.file_errors.empty();
    }));
    const auto status = pr_watch_desktop_status(*state);
    CHECK_EQ(status.outcomes.size(), size_t{1});
    CHECK(!status.outcomes[0].ok);
    CHECK_EQ(status.outcomes[0].record.stop_reason, std::string("consecutive_poll_errors"));
    CHECK(status.file_errors[0].path.find("corrupt.json") != std::string::npos);
    CHECK(pump_until(*state, [&] { return pr_watch_desktop_status(*state).events_consumed == 1; }));
    CHECK(toast_contains(*state, "PR watch file error"));
    CHECK(toast_contains(*state, "PR watch poll error"));
    // The stopped watch is reported by its own notice, which may arrive a pump later.
    CHECK(pump_until(*state, [&] { return toast_contains(*state, "consecutive_poll_errors"); }));
    CHECK(toast_contains(*state, "synthetic gh outage"));
    CHECK_EQ(marker_message_count(store, thread.id), size_t{0});
    CHECK_EQ(marker_queue_count(store, thread.id), size_t{0});
    const auto record = load_pr_watch(watch.id);
    CHECK(record.ok);
    CHECK(!record.value().active);
    CHECK_EQ(record.value().stop_reason, std::string("consecutive_poll_errors"));
    CHECK_EQ(outbox_records(home.gc_home)[0].status, std::string("notification_only"));
    stop_pr_watch_desktop(*state);
}

TEST(lock_contention_skips_then_retries) {
    TestHome home("lock");
    auto store = std::make_shared<SessionStore>(2);
    const auto thread = make_session(store, home.project_a, "Lock thread");
    home.responses({snapshot()});
    const auto watch = add_watch(home.project_a, thread.id, true);
    const fs::path lock_path = pr_watches_dir() / ".sweep.lock";
    const int fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    struct LockGuard {
        int fd = -1;
        ~LockGuard() {
            if (fd < 0) return;
            ::flock(fd, LOCK_UN);
            ::close(fd);
        }
    } guard{fd};
    CHECK_EQ(::flock(fd, LOCK_EX | LOCK_NB), 0);

    auto state = make_state(store, home.project_a);
    auto probe = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state, options_for(probe, 60, 100)));
    CHECK(wait_until([&] { return pr_watch_desktop_status(*state).skipped_sweeps >= 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(160));
    CHECK_EQ(home.calls(), 0);
    CHECK(pr_watch_desktop_status(*state).last_sweep_skipped);
    CHECK(pr_watch_desktop_status(*state).last_skip_reason.find("already running") != std::string::npos);
    CHECK_EQ(::flock(fd, LOCK_UN), 0);
    ::close(fd);
    guard.fd = -1;

    CHECK(pump_until(*state, [&] {
        return home.calls() >= 1 && !pr_watch_desktop_status(*state).last_sweep_skipped;
    }));
    const auto record = load_pr_watch(watch.id);
    CHECK(record.ok);
    CHECK(record.value().last_polled_at > 0);
    CHECK_EQ(marker_message_count(store, thread.id), size_t{0});
    stop_pr_watch_desktop(*state);
}

TEST(two_desktop_consumers_no_duplicate_wake) {
    TestHome home("two_consumers");
    auto store1 = std::make_shared<SessionStore>(2);
    auto store2 = std::make_shared<SessionStore>(2);
    const auto target = make_session(store1, home.project_a, "Target");
    const auto other = make_session(store1, home.project_b, "Other");
    home.responses({snapshot(), snapshot("OPEN", "[]", comment()), snapshot("OPEN", "[]", comment())});
    add_watch(home.project_a, target.id, true);

    auto state1 = make_state(store1, home.project_b);
    state1->open_thread(other.id);
    auto probe1 = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state1, options_for(probe1, 60, 100)));
    CHECK(wait_until([&] { return pr_watch_desktop_status(*state1).outstanding_events == 1; }, 6000));

    // Start the second consumer after the first has persisted but not consumed
    // the event. Both recover/own a UI copy, so the receipt lock must elect one.
    auto state2 = make_state(store2, home.project_b);
    state2->open_thread(other.id);
    auto probe2 = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state2, options_for(probe2, 70, 100)));
    CHECK(wait_until([&] { return pr_watch_desktop_status(*state2).events_recovered >= 1; }));

    bool settled = false;
    const auto deadline = Clock::now() + std::chrono::seconds(8);
    while (Clock::now() < deadline) {
        (void)state1->poll_agent_events();
        (void)state2->poll_agent_events();
        size_t running = 0;
        for (AppState* state : {state1.get(), state2.get()}) {
            const auto it = state->runtimes.find(target.id);
            if (it != state->runtimes.end() && it->second) {
                if (it->second->running || it->second->agent->is_running()) ++running;
            }
        }
        const auto status1 = pr_watch_desktop_status(*state1);
        const auto status2 = pr_watch_desktop_status(*state2);
        if (marker_message_count(store1, target.id) == 1 &&
            marker_queue_count(store1, target.id) == 0 && running == 0 &&
            status1.outstanding_events == 0 && status2.outstanding_events == 0) {
            settled = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(settled);
    const auto status1 = pr_watch_desktop_status(*state1);
    const auto status2 = pr_watch_desktop_status(*state2);
    CHECK_EQ(status1.events_consumed + status2.events_consumed, uint64_t{1});
    CHECK_EQ(marker_message_count(store1, target.id), size_t{1});
    CHECK_EQ(marker_message_count(store1, other.id), size_t{0});
    CHECK_EQ(marker_queue_count(store1, other.id), size_t{0});
    CHECK_EQ(toast_count(*state1, "New PR comment") + toast_count(*state2, "New PR comment"), size_t{1});
    CHECK_EQ(state1->active_session_id, other.id);
    CHECK_EQ(state2->active_session_id, other.id);
    const auto records = outbox_records(home.gc_home);
    CHECK_EQ(records.size(), size_t{1});
    CHECK_EQ(records[0].status, std::string("delivered"));
    stop_pr_watch_desktop(*state1);
    stop_pr_watch_desktop(*state2);
}

TEST(wrong_thread_routing_and_project_mismatch) {
    {
        TestHome home("right_thread");
        auto store = std::make_shared<SessionStore>(2);
        const auto target = make_session(store, home.project_a, "Target A");
        const auto other = make_session(store, home.project_b, "Active B");
        home.responses({snapshot("OPEN", failed_check())});
        add_watch(home.project_a, target.id, true, true);
        auto state = make_state(store, home.project_b);
        state->open_thread(other.id);
        auto probe = std::make_shared<RunnerProbe>();
        CHECK(start_pr_watch_desktop(*state, options_for(probe)));
        CHECK(pump_until(*state, [&] { return marker_message_count(store, target.id) == 1; }));
        auto runtime = state->ensure_runtime(target.id);
        CHECK(pump_until(*state, [&] { return !runtime->running && !runtime->agent->is_running(); }));
        CHECK_EQ(state->active_session_id, other.id);
        CHECK_EQ(marker_message_count(store, target.id), size_t{1});
        CHECK_EQ(marker_message_count(store, other.id), size_t{0});
        CHECK_EQ(marker_queue_count(store, other.id), size_t{0});
        CHECK(user_texts(store, other.id).empty());
        stop_pr_watch_desktop(*state);
    }
    {
        TestHome home("wrong_project");
        auto store = std::make_shared<SessionStore>(2);
        const auto target = make_session(store, home.project_a, "Target A");
        const auto other = make_session(store, home.project_b, "Active B");
        home.responses({snapshot("OPEN", failed_check())});
        add_watch(home.project_b, target.id, true, true);  // deliberate route mismatch
        auto state = make_state(store, home.project_b);
        state->open_thread(other.id);
        auto probe = std::make_shared<RunnerProbe>();
        CHECK(start_pr_watch_desktop(*state, options_for(probe)));
        CHECK(pump_until(*state, [&] { return pr_watch_desktop_status(*state).events_consumed == 1; }));
        CHECK_EQ(marker_message_count(store, target.id), size_t{0});
        CHECK_EQ(marker_message_count(store, other.id), size_t{0});
        CHECK_EQ(marker_queue_count(store, target.id), size_t{0});
        CHECK_EQ(marker_queue_count(store, other.id), size_t{0});
        CHECK_EQ(state->active_session_id, other.id);
        CHECK(toast_contains(*state, "PR watch wake not delivered"));
        CHECK(toast_contains(*state, "active thread was not used as a fallback"));
        const auto records = outbox_records(home.gc_home);
        CHECK_EQ(records.size(), size_t{1});
        CHECK_EQ(records[0].status, std::string("route_error"));
        stop_pr_watch_desktop(*state);
    }
}

TEST(running_thread_queue_and_background_done) {
    TestHome home("running_queue");
    auto store = std::make_shared<SessionStore>(2);
    const auto target = make_session(store, home.project_a, "Running A");
    const auto other = make_session(store, home.project_b, "Active B");
    Message existing = Message::user("keep me");
    existing.timestamp_ms = 1;
    CHECK(store->append_message(target.id, existing).ok);
    home.responses({snapshot("OPEN", failed_check())});
    add_watch(home.project_a, target.id, true, true);
    auto state = make_state(store, home.project_b);
    state->open_thread(other.id);
    auto runtime = state->ensure_runtime(target.id);
    CHECK(runtime != nullptr);
    runtime->running = true;  // real AppState runtime with a simulated in-flight turn
    auto probe = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state, options_for(probe)));

    CHECK(pump_until(*state, [&] {
        return pr_watch_desktop_status(*state).events_consumed == 1 &&
               marker_queue_count(store, target.id) == 1;
    }));
    CHECK_EQ(state->active_session_id, other.id);
    CHECK_EQ(runtime->agent->pending_steers().size(), size_t{0});
    CHECK_EQ(marker_message_count(store, target.id), size_t{0});
    CHECK_EQ(marker_message_count(store, other.id), size_t{0});
    runtime->agent->enqueue_turn("user after");  // concurrent ordinary queue item

    Event done;
    done.kind = Event::Kind::Done;
    done.id = target.id;
    runtime->agent->events().push(done);
    CHECK(pump_until(*state, [&] {
        auto meta = store->load_meta(target.id);
        return marker_message_count(store, target.id) == 1 &&
               marker_queue_count(store, target.id) == 0 && !runtime->running &&
               !runtime->agent->is_running() && meta.ok && meta.value().queue.size() == 1 &&
               meta.value().queue[0] == "user after";
    }));
    CHECK_EQ(marker_message_count(store, target.id), size_t{1});
    CHECK_EQ(marker_message_count(store, other.id), size_t{0});
    CHECK_EQ(state->active_session_id, other.id);
    const auto meta = store->load_meta(target.id);
    CHECK(meta.ok);
    CHECK_EQ(meta.value().draft, std::string("preserve draft"));
    CHECK(meta.value().pinned);
    CHECK_EQ(meta.value().queue.size(), size_t{1});
    CHECK_EQ(meta.value().queue[0], std::string("user after"));
    const auto texts = user_texts(store, target.id);
    CHECK(std::find(texts.begin(), texts.end(), "keep me") != texts.end());
    CHECK(std::find(texts.begin(), texts.end(), "user after") == texts.end());
    stop_pr_watch_desktop(*state);
}

TEST(restart_recovery_and_no_duplicate_prompt) {
    TestHome home("restart");
    auto store1 = std::make_shared<SessionStore>(2);
    const auto thread = make_session(store1, home.project_a, "Restart thread");
    home.responses({snapshot(), snapshot("OPEN", "[]", comment()), snapshot("OPEN", "[]", comment())});
    add_watch(home.project_a, thread.id, true);
    std::string event_id;
    {
        auto state = make_state(store1, home.project_a);
        auto probe = std::make_shared<RunnerProbe>();
        CHECK(start_pr_watch_desktop(*state, options_for(probe)));
        CHECK(wait_until([&] { return pr_watch_desktop_status(*state).outstanding_events == 1; }, 6000));
        // Deliberately do not poll AppState: shutdown leaves a pending outbox item.
        stop_pr_watch_desktop(*state);
        const auto records = outbox_records(home.gc_home);
        CHECK_EQ(records.size(), size_t{1});
        CHECK_EQ(records[0].status, std::string("pending"));
        event_id = records[0].id;
        CHECK_EQ(marker_message_count(store1, thread.id, event_id), size_t{0});
        CHECK_EQ(marker_queue_count(store1, thread.id, event_id), size_t{0});
    }
    {
        auto store2 = std::make_shared<SessionStore>(2);
        auto state = make_state(store2, home.project_a);
        auto probe = std::make_shared<RunnerProbe>();
        CHECK(start_pr_watch_desktop(*state, options_for(probe)));
        CHECK(pump_until(*state, [&] {
            return pr_watch_desktop_status(*state).events_recovered >= 1 &&
                   marker_message_count(store2, thread.id, event_id) == 1 &&
                   marker_queue_count(store2, thread.id, event_id) == 0;
        }, 7000));
        auto runtime = state->ensure_runtime(thread.id);
        CHECK(pump_until(*state, [&] { return !runtime->running && !runtime->agent->is_running(); }));
        CHECK_EQ(marker_message_count(store2, thread.id, event_id), 1);
        CHECK_EQ(pr_watch_desktop_status(*state).events_consumed, uint64_t{1});
        stop_pr_watch_desktop(*state);

        // Simulate the crash window after UserMessageCommitted but before the
        // queue marker removal/receipt cleanup. Startup must reconcile it.
        std::string wake_prompt;
        for (const auto& text : user_texts(store2, thread.id)) {
            if (pr_watch_desktop_wake_event_id(text).value_or("") == event_id) wake_prompt = text;
        }
        CHECK(!wake_prompt.empty());
        auto guard = SessionStore::lock_mutation(thread.id);
        CHECK(guard.ok());
        auto meta = store2->load_meta(thread.id);
        CHECK(meta.ok);
        meta.value().queue.push_back(wake_prompt);
        CHECK(store2->save_meta(meta.value()).ok);
        guard.reset();
        CHECK_EQ(marker_queue_count(store2, thread.id, event_id), 1);
    }
    {
        auto store3 = std::make_shared<SessionStore>(2);
        auto state = make_state(store3, home.project_a);
        auto probe = std::make_shared<RunnerProbe>();
        CHECK(start_pr_watch_desktop(*state, options_for(probe)));
        const auto deadline = Clock::now() + std::chrono::milliseconds(300);
        while (Clock::now() < deadline) {
            (void)state->poll_agent_events();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK_EQ(marker_message_count(store3, thread.id, event_id), 1);
        CHECK_EQ(marker_queue_count(store3, thread.id, event_id), 0);
        CHECK_EQ(pr_watch_desktop_status(*state).events_consumed, uint64_t{0});
        CHECK_EQ(pr_watch_desktop_status(*state).outstanding_events, size_t{0});
        CHECK_EQ(toast_count(*state, "New PR comment"), size_t{0});
        const auto records = outbox_records(home.gc_home);
        CHECK_EQ(records.size(), size_t{1});
        CHECK_EQ(records[0].status, std::string("delivered"));
        stop_pr_watch_desktop(*state);
    }
}

TEST(teardown_during_in_flight_fake_gh) {
    TestHome home("teardown");
    auto store1 = std::make_shared<SessionStore>(2);
    const auto thread = make_session(store1, home.project_a, "Teardown thread");
    home.responses({snapshot("OPEN", failed_check())});
    add_watch(home.project_a, thread.id, true, true);
    home.block();
    auto state = make_state(store1, home.project_a);
    auto probe = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state, options_for(probe)));
    CHECK(wait_until([&] {
        return home.calls() == 1 && fs::exists(home.fake_state / "in_flight");
    }));

    const auto ui_start = Clock::now();
    (void)state->poll_agent_events();
    const auto ui_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - ui_start).count();
    CHECK(ui_elapsed < 500);  // blocked gh is not on the UI thread

    auto destruction = std::async(std::launch::async, [&state] { state.reset(); });
    CHECK(destruction.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout);
    home.release();
    CHECK(destruction.wait_for(std::chrono::seconds(6)) == std::future_status::ready);
    destruction.get();
    CHECK(state == nullptr);
    const auto pending = outbox_records(home.gc_home);
    CHECK_EQ(pending.size(), size_t{1});
    CHECK_EQ(pending[0].status, std::string("pending"));
    CHECK_EQ(marker_message_count(store1, thread.id), size_t{0});

    auto store2 = std::make_shared<SessionStore>(2);
    auto recovered = make_state(store2, home.project_a);
    auto probe2 = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*recovered, options_for(probe2)));
    CHECK(pump_until(*recovered, [&] {
        return pr_watch_desktop_status(*recovered).events_recovered >= 1 &&
               marker_message_count(store2, thread.id) == 1 &&
               marker_queue_count(store2, thread.id) == 0;
    }, 7000));
    auto runtime = recovered->ensure_runtime(thread.id);
    CHECK(pump_until(*recovered, [&] { return !runtime->running && !runtime->agent->is_running(); }));
    CHECK_EQ(marker_message_count(store2, thread.id), size_t{1});
    stop_pr_watch_desktop(*recovered);
}

TEST(default_core_sweep_has_no_desktop_journal) {
    TestHome home("default_core");
    auto store = std::make_shared<SessionStore>(2);
    const auto thread = make_session(store, home.project_a, "Default core thread");
    home.responses({snapshot("OPEN", failed_check())});
    const auto watch = add_watch(home.project_a, thread.id, true, true);
    auto probe = std::make_shared<RunnerProbe>();
    auto options = options_for(probe);
    EventQueue mirror;
    auto swept = run_due_pr_watches(unix_time_ms(), options.runner, &mirror);
    CHECK(swept.ok);
    CHECK_EQ(swept.value().events.size(), size_t{1});
    CHECK_EQ(mirror.drain().size(), size_t{1});
    CHECK(swept.value().desktop_records.empty());
    CHECK(!swept.value().to_json().contains("desktop_records"));
    const auto record = load_pr_watch(watch.id);
    CHECK(record.ok);
    CHECK(record.value().desktop_pending_events.empty());
    CHECK(!record.value().to_json().contains("desktop_pending_events"));
    CHECK(outbox_records(home.gc_home).empty());
}

TEST(core_pending_recovers_without_frontend_outbox) {
    TestHome home("core_pending");
    auto store = std::make_shared<SessionStore>(2);
    const auto thread = make_session(store, home.project_a, "Core pending thread");
    home.responses({snapshot("OPEN", failed_check())});
    const auto watch = add_watch(home.project_a, thread.id, true, true);
    auto probe = std::make_shared<RunnerProbe>();
    auto options = options_for(probe);

    // Simulate a process dying after the atomic core record commit but before
    // any frontend outbox write: opt-in core sweep, no EventQueue consumer.
    auto swept = run_due_pr_watches(unix_time_ms(), options.runner, nullptr, true);
    CHECK(swept.ok);
    CHECK_EQ(swept.value().events.size(), size_t{1});
    CHECK_EQ(swept.value().desktop_records.size(), size_t{1});
    CHECK_EQ(swept.value().desktop_records[0].desktop_pending_events.size(), size_t{1});
    CHECK(outbox_records(home.gc_home).empty());
    auto pending_record = load_pr_watch(watch.id);
    CHECK(pending_record.ok);
    CHECK_EQ(pending_record.value().desktop_pending_events.size(), size_t{1});
    const auto& pending = pending_record.value().desktop_pending_events[0];
    const std::string event_id = pr_watch_event_key(pending);
    CHECK_EQ(event_id, pr_watch_desktop_event_id(mirror_from_pr(pending)));

    // Ordinary stale/public mutations cannot erase the delivery journal.
    auto erased = mutate_pr_watch(watch.id, pending_record.value().revision,
                                  [](PrWatchRecord& record) {
                                      record.desktop_pending_events.clear();
                                      return Result<void>::success();
                                  });
    CHECK(!erased.ok);
    CHECK_EQ(load_pr_watch(watch.id).value().desktop_pending_events.size(), size_t{1});

    auto state = make_state(store, home.project_a);
    CHECK(start_pr_watch_desktop(*state, options_for(probe)));
    CHECK(pump_until(*state, [&] {
        return marker_message_count(store, thread.id, event_id) == 1 &&
               marker_queue_count(store, thread.id, event_id) == 0;
    }, 7000));
    auto runtime = state->ensure_runtime(thread.id);
    CHECK(pump_until(*state, [&] { return !runtime->running && !runtime->agent->is_running(); }));
    CHECK_EQ(marker_message_count(store, thread.id, event_id), 1);
    CHECK_EQ(home.calls(), 1);  // terminal watch was not polled a second time
    const auto records = outbox_records(home.gc_home);
    CHECK_EQ(records.size(), size_t{1});
    CHECK_EQ(records[0].status, std::string("delivered"));
    CHECK(wait_until([&] {
        auto current = load_pr_watch(watch.id);
        return current.ok && current.value().desktop_pending_events.empty();
    }));
    stop_pr_watch_desktop(*state);
    const auto current = load_pr_watch(watch.id);
    CHECK(current.ok);
    auto acknowledged = ack_pr_watch_desktop_events(watch.id, current.value().revision, {event_id});
    CHECK(acknowledged.ok);  // already-acked key is an idempotent no-op
    CHECK_EQ(acknowledged.value().revision, current.value().revision);
    CHECK(!ack_pr_watch_desktop_events(watch.id, current.value().revision, {"not-a-key"}).ok);
}

TEST(journal_cap_backoff_ack_and_remove_guards) {
    TestHome home("journal_cap");
    auto store = std::make_shared<SessionStore>(2);
    const auto thread = make_session(store, home.project_a, "Cap thread");
    home.responses({snapshot(), comments_snapshot(256), comments_snapshot(257), comments_snapshot(257)});
    const auto watch = add_watch(home.project_a, thread.id, true, false, 3, 1);
    auto probe = std::make_shared<RunnerProbe>();
    const auto options = options_for(probe);
    const uint64_t now = unix_time_ms() + 1000;

    const auto baseline = run_desktop_sweep(options, now);
    CHECK_EQ(baseline.outcomes.size(), size_t{1});
    CHECK(baseline.outcomes[0].ok);
    CHECK(baseline.outcomes[0].record.desktop_pending_events.empty());

    const auto full = run_desktop_sweep(options, now + 10);
    CHECK_EQ(full.outcomes.size(), size_t{1});
    CHECK(full.outcomes[0].ok);
    CHECK_EQ(full.outcomes[0].events.size(), kMaxDesktopPendingEvents);
    CHECK_EQ(full.outcomes[0].record.desktop_pending_events.size(), kMaxDesktopPendingEvents);

    // One new comment cannot fit. The new snapshot/dedup generation and event
    // are not saved, but a revised backoff generation is persisted.
    const auto capped = run_desktop_sweep(options, now + 20);
    CHECK_EQ(capped.outcomes.size(), size_t{1});
    CHECK(!capped.outcomes[0].ok);
    CHECK(capped.outcomes[0].error.find("desktop pending event cap 256") != std::string::npos);
    CHECK(capped.outcomes[0].events.empty());
    CHECK(capped.events.empty());
    const auto capped_record = capped.outcomes[0].record;
    CHECK_EQ(capped_record.desktop_pending_events.size(), kMaxDesktopPendingEvents);
    CHECK_EQ(capped_record.consecutive_errors, uint64_t{1});
    CHECK_EQ(capped_record.next_poll_at, now + 20 + 1000);
    CHECK(capped_record.active);
    CHECK_EQ(capped_record.last_seen.comments.size(), size_t{256});
    const auto persisted_cap = load_pr_watch(watch.id);
    CHECK(persisted_cap.ok);
    CHECK_EQ(persisted_cap.value().revision, capped_record.revision);
    CHECK_EQ(persisted_cap.value().next_poll_at, capped_record.next_poll_at);
    CHECK_EQ(persisted_cap.value().desktop_pending_events.size(), kMaxDesktopPendingEvents);

    // Before the backoff deadline there is no due record and no gh call.
    const auto early = run_desktop_sweep(options, capped_record.next_poll_at - 1);
    CHECK(early.outcomes.empty());
    CHECK_EQ(home.calls(), 3);

    auto current = persisted_cap.value();
    const std::string first_key = pr_watch_event_key(current.desktop_pending_events.front());
    auto conflict = ack_pr_watch_desktop_events(watch.id, current.revision - 1, {first_key});
    CHECK(!conflict.ok);
    CHECK(conflict.err.find("revision conflict") != std::string::npos);
    CHECK_EQ(load_pr_watch(watch.id).value().desktop_pending_events.size(), kMaxDesktopPendingEvents);

    const fs::path lock_path = pr_watches_dir() / ".sweep.lock";
    const int fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    CHECK_EQ(::flock(fd, LOCK_EX), 0);
    auto contended = ack_pr_watch_desktop_events(watch.id, current.revision, {first_key}, false);
    CHECK(!contended.ok);
    CHECK(contended.err.find("lock contention") != std::string::npos);
    CHECK_EQ(::flock(fd, LOCK_UN), 0);
    ::close(fd);
    CHECK_EQ(load_pr_watch(watch.id).value().desktop_pending_events.size(), kMaxDesktopPendingEvents);

    // Ordinary save preserves the journal byte-for-byte; clear/reroute and a
    // revision-0 seed are all rejected without changing the persisted record.
    auto preserved = current;
    preserved.interval_ms = 2;
    CHECK(save_pr_watch(preserved).ok);
    current = load_pr_watch(watch.id).value();
    CHECK_EQ(current.interval_ms, uint64_t{2});
    CHECK_EQ(current.desktop_pending_events.size(), kMaxDesktopPendingEvents);
    CHECK_EQ(pr_watch_event_key(current.desktop_pending_events.front()), first_key);

    auto cleared = current;
    cleared.desktop_pending_events.clear();
    CHECK(!save_pr_watch(cleared).ok);
    auto rerouted = current;
    rerouted.thread_id = "another-thread";
    auto routing = save_pr_watch(rerouted);
    CHECK(!routing.ok);
    CHECK(routing.err.find("drain and acknowledge") != std::string::npos);

    auto seeded = current;
    seeded.id = "prw-seeded";
    seeded.revision = 0;
    for (auto& event : seeded.desktop_pending_events) event.watch_id = seeded.id;
    auto seed_result = save_pr_watch(seeded);
    CHECK(!seed_result.ok);
    CHECK(seed_result.err.find("cannot seed pending events") != std::string::npos);
    CHECK(!fs::exists(pr_watches_dir() / "prw-seeded.json"));
    CHECK_EQ(load_pr_watch(watch.id).value().desktop_pending_events.size(), kMaxDesktopPendingEvents);

    auto removed = remove_pr_watch(watch.id);
    CHECK(!removed.ok);
    CHECK(removed.err.find("must be drained and acknowledged") != std::string::npos);
    CHECK(load_pr_watch(watch.id).ok);

    // Acknowledgement frees exactly one slot. At the backoff deadline the same
    // 257-comment snapshot re-detects only the one new comment and succeeds.
    current = load_pr_watch(watch.id).value();
    auto acked = ack_pr_watch_desktop_events(watch.id, current.revision, {first_key});
    CHECK(acked.ok);
    CHECK_EQ(acked.value().desktop_pending_events.size(), kMaxDesktopPendingEvents - 1);
    const auto recovered = run_desktop_sweep(options, capped_record.next_poll_at);
    CHECK_EQ(recovered.outcomes.size(), size_t{1});
    CHECK(recovered.outcomes[0].ok);
    CHECK_EQ(recovered.outcomes[0].events.size(), size_t{1});
    CHECK_EQ(recovered.outcomes[0].record.desktop_pending_events.size(), kMaxDesktopPendingEvents);
    CHECK_EQ(recovered.outcomes[0].record.consecutive_errors, uint64_t{0});
    CHECK_EQ(recovered.outcomes[0].record.last_seen.comments.size(), size_t{257});
    CHECK_EQ(home.calls(), 4);
    bool first_key_present = false;
    for (const auto& event : recovered.outcomes[0].record.desktop_pending_events) {
        if (pr_watch_event_key(event) == first_key) first_key_present = true;
    }
    CHECK(!first_key_present);

    current = recovered.outcomes[0].record;
    std::vector<std::string> all_keys;
    for (const auto& event : current.desktop_pending_events) {
        all_keys.push_back(pr_watch_event_key(event));
    }
    auto drained = ack_pr_watch_desktop_events(watch.id, current.revision, all_keys);
    CHECK(drained.ok);
    CHECK(drained.value().desktop_pending_events.empty());
    auto removed_after_drain = remove_pr_watch(watch.id);
    CHECK(removed_after_drain.ok);
    CHECK(removed_after_drain.value());
    CHECK(!load_pr_watch(watch.id).ok);
}

TEST(default_cli_preserves_journal_and_consecutive_dedup) {
    TestHome home("default_preserves_journal");
    auto store = std::make_shared<SessionStore>(2);
    const auto thread = make_session(store, home.project_a, "Default preserve thread");
    home.responses({snapshot(), comments_snapshot(1), comments_snapshot(1), comments_snapshot(2)});
    const auto watch = add_watch(home.project_a, thread.id, true, false, 3, 1);
    auto probe = std::make_shared<RunnerProbe>();
    const auto options = options_for(probe);
    const uint64_t now = unix_time_ms() + 1000;
    (void)run_desktop_sweep(options, now);
    const auto journaled = run_desktop_sweep(options, now + 10);
    CHECK_EQ(journaled.outcomes[0].record.desktop_pending_events.size(), size_t{1});
    const std::string key = pr_watch_event_key(journaled.outcomes[0].record.desktop_pending_events[0]);

    // The same comment on a consecutive desktop sweep is not appended again.
    const auto duplicate = run_desktop_sweep(options, now + 20);
    CHECK(duplicate.outcomes[0].events.empty());
    CHECK_EQ(duplicate.outcomes[0].record.desktop_pending_events.size(), size_t{1});

    // A default CLI sweep emits its ordinary event but cannot append to or
    // erase the desktop-owned journal, even when new work is detected.
    EventQueue mirrored;
    auto cli = run_due_pr_watches(now + 30, options.runner, &mirrored);
    CHECK(cli.ok);
    CHECK_EQ(cli.value().outcomes.size(), size_t{1});
    CHECK_EQ(cli.value().outcomes[0].events.size(), size_t{1});
    CHECK_EQ(cli.value().events.size(), size_t{1});
    CHECK_EQ(mirrored.drain().size(), size_t{1});
    const auto current = load_pr_watch(watch.id);
    CHECK(current.ok);
    CHECK_EQ(current.value().desktop_pending_events.size(), size_t{1});
    CHECK_EQ(pr_watch_event_key(current.value().desktop_pending_events[0]), key);
    CHECK_EQ(current.value().last_seen.comments.size(), size_t{2});
}

TEST(ephemeral_draft_wake_is_route_error_without_side_effects) {
    TestHome home("ephemeral_draft");
    auto store = std::make_shared<SessionStore>(2);
    auto state = make_state(store, home.project_a);
    const std::string draft_id = state->create_new_thread(home.project_a);
    CHECK(!draft_id.empty());
    CHECK(state->is_ephemeral_draft(draft_id));
    auto runtime = state->ensure_runtime(draft_id);
    CHECK(runtime != nullptr);
    CHECK(runtime->agent->is_ephemeral());
    home.responses({snapshot("OPEN", failed_check())});
    add_watch(home.project_a, draft_id, true, true);
    const auto artifacts_before = session_tree_snapshot();
    const std::string config_before = read_bytes(Config::config_path());
    auto probe = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state, options_for(probe)));

    CHECK(pump_until(*state, [&] {
        return pr_watch_desktop_status(*state).events_consumed == 1;
    }, 7000));
    const auto records = outbox_records(home.gc_home);
    CHECK_EQ(records.size(), size_t{1});
    CHECK_EQ(records[0].status, std::string("route_error"));
    CHECK(records[0].error.find("unsaved draft") != std::string::npos);
    CHECK(state->is_ephemeral_draft(draft_id));
    CHECK(runtime->agent->is_ephemeral());
    CHECK(!runtime->running);
    CHECK(!runtime->agent->is_running());
    CHECK(runtime->turns.empty());
    CHECK(runtime->agent->messages().empty());
    CHECK_EQ(session_tree_snapshot(), artifacts_before);
    CHECK_EQ(read_bytes(Config::config_path()), config_before);
    CHECK(toast_contains(*state, "PR watch wake not delivered"));
    CHECK(toast_contains(*state, "unsaved draft"));
    stop_pr_watch_desktop(*state);
}

TEST(cancelled_done_and_failed_send_preserve_user_pr_and_goal) {
    TestHome home("cancel_failed_order");
    auto store = std::make_shared<SessionStore>(2);
    const auto target = make_session(store, home.project_a, "Target");
    const auto other = make_session(store, home.project_b, "Other");
    auto state = make_state(store, home.project_a);
    state->open_thread(target.id);
    auto runtime = state->ensure_runtime(target.id);
    CHECK(runtime != nullptr);

    auto goal_started = runtime->agent->send_prompt("/goal preserve ordering");
    CHECK(goal_started.ok);
    runtime->running = true;
    runtime->agent->wait_idle();
    (void)runtime->agent->events().drain();
    runtime->running = false;
    CHECK(runtime->agent->goal_armed());

    const Event mirror = manual_wake_event(target.id, home.project_a);
    const std::string event_id = pr_watch_desktop_event_id(mirror);
    const std::string prompt = pr_watch_desktop_wake_prompt(mirror);
    runtime->agent->enqueue_turn(prompt);
    runtime->agent->enqueue_turn("user after");

    auto probe = std::make_shared<RunnerProbe>();
    auto options = options_for(probe);
    int send_calls = 0;
    std::string sent_thread;
    std::string sent_prompt;
    options.send_wake = [&](ThreadRuntime& addressed, const std::string& text) {
        ++send_calls;
        sent_thread = addressed.session_id;
        sent_prompt = text;
        return Result<void>::failure("injected synchronous PR send failure");
    };
    CHECK(start_pr_watch_desktop(*state, options));

    // Cancelled Done with a PR marker at the front must not start PR work, pop
    // the following user prompt, or consume the armed Goal continuation.
    runtime->running = true;
    Event cancelled;
    cancelled.kind = Event::Kind::Done;
    cancelled.text = "cancelled";
    runtime->agent->events().push(cancelled);
    (void)state->poll_agent_events();
    CHECK_EQ(send_calls, 0);
    CHECK(!runtime->running);
    CHECK(runtime->agent->goal_armed());
    auto queued = runtime->agent->queued_turns();
    CHECK_EQ(queued.size(), size_t{2});
    CHECK_EQ(queued[0], prompt);
    CHECK_EQ(queued[1], std::string("user after"));
    CHECK_EQ(marker_queue_count(store, target.id, event_id), size_t{1});
    CHECK_EQ(marker_message_count(store, target.id, event_id), size_t{0});

    // A later non-cancelled Done may drain a PR marker on its exact background
    // runtime. Inject synchronous failure: the durable marker and all later
    // work stay put, and no active/wrong thread receives the prompt.
    state->open_thread(other.id);
    runtime->running = true;
    Event done;
    done.kind = Event::Kind::Done;
    runtime->agent->events().push(done);
    (void)state->poll_agent_events();
    CHECK_EQ(send_calls, 1);
    CHECK_EQ(sent_thread, target.id);
    CHECK_EQ(sent_prompt, prompt);
    CHECK_EQ(state->active_session_id, other.id);
    CHECK(!runtime->running);
    CHECK(!runtime->agent->is_running());
    CHECK(runtime->agent->goal_armed());
    queued = runtime->agent->queued_turns();
    CHECK_EQ(queued.size(), size_t{2});
    CHECK_EQ(queued[0], prompt);
    CHECK_EQ(queued[1], std::string("user after"));
    CHECK_EQ(marker_queue_count(store, target.id, event_id), size_t{1});
    CHECK_EQ(marker_message_count(store, target.id, event_id), size_t{0});
    CHECK_EQ(marker_message_count(store, other.id), size_t{0});
    CHECK(toast_contains(*state, "PR wake stays queued"));
    CHECK(toast_contains(*state, "injected synchronous PR send failure"));

    // UI ticks and another cancelled Done are not a retry loop. Only a later
    // explicit non-cancelled Done may attempt the preserved marker again.
    for (int i = 0; i < 10; ++i) {
        (void)state->poll_agent_events();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK_EQ(send_calls, 1);
    runtime->running = true;
    runtime->agent->events().push(cancelled);
    (void)state->poll_agent_events();
    CHECK_EQ(send_calls, 1);
    CHECK_EQ(marker_queue_count(store, target.id, event_id), size_t{1});
    CHECK_EQ(runtime->agent->queued_turns().size(), size_t{2});
    CHECK(runtime->agent->goal_armed());
    stop_pr_watch_desktop(*state);
}

TEST(user_pr_user_then_goal_order_uses_real_commit_path) {
    TestHome home("user_pr_goal_order");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta target = SessionMeta::create_new(home.project_a, "fake-model", "fake-success");
    target.title = "Ordering target";
    target.draft = "preserve draft";
    target.pinned = true;
    CHECK(store->save_meta(target).ok);

    // Successful local turns are necessary here: the existing core deliberately
    // pauses an armed Goal after any provider error. This fake CLI succeeds for
    // user/PR turns and answers GOAL_MET only for the synthetic Goal turn.
    const fs::path script = home.root / "fake-success.sh";
    write_bytes(script, R"SH(#!/bin/sh
for last do :; done
case "$last" in
  *"Goal criteria:"*) printf 'GOAL_MET\n' ;;
  *) printf 'ok\n' ;;
esac
)SH");
    fs::permissions(script, fs::perms::owner_all);
    BackendCfg backend;
    backend.name = "fake-success";
    backend.protocol = ExternalProtocol::CliStream;
    backend.command = {script.string()};
    backend.enabled = true;
    Config cfg = Config::defaults();
    cfg.model = "fake-model";
    cfg.backends.push_back(backend);
    auto state = std::make_unique<AppState>(cfg, store, nullptr);
    state->active_cwd = home.project_a;
    state->reload_sessions();
    state->open_thread(target.id);
    auto runtime = state->ensure_runtime(target.id);
    CHECK(runtime != nullptr);

    auto goal_started = runtime->agent->send_prompt("/goal ordering goal");
    CHECK(goal_started.ok);
    runtime->running = true;
    runtime->agent->wait_idle();
    (void)runtime->agent->events().drain();
    runtime->running = false;
    CHECK(runtime->agent->goal_armed());

    const Event mirror = manual_wake_event(target.id, home.project_a);
    const std::string event_id = pr_watch_desktop_event_id(mirror);
    const std::string prompt = pr_watch_desktop_wake_prompt(mirror);
    runtime->agent->enqueue_turn("user first");
    runtime->agent->enqueue_turn(prompt);
    runtime->agent->enqueue_turn("user last");

    auto probe = std::make_shared<RunnerProbe>();
    auto options = options_for(probe);
    int pr_send_calls = 0;
    options.send_wake = [&](ThreadRuntime& addressed, const std::string& text) {
        ++pr_send_calls;
        CHECK_EQ(addressed.session_id, target.id);
        CHECK_EQ(text, prompt);
        return addressed.agent->send_prompt(text);  // real commit/Done path
    };
    CHECK(start_pr_watch_desktop(*state, options));

    // Done with an ordinary user at the front uses the existing user path, not
    // the PR hook. The local fake backend completes after the real user commit.
    runtime->running = true;
    Event done;
    done.kind = Event::Kind::Done;
    runtime->agent->events().push(done);
    (void)state->poll_agent_events();
    CHECK_EQ(pr_send_calls, 0);
    CHECK(runtime->running);
    auto queued = runtime->agent->queued_turns();
    CHECK_EQ(queued.size(), size_t{2});
    CHECK_EQ(queued[0], prompt);
    CHECK_EQ(queued[1], std::string("user last"));

    // The user Done drains the PR marker on the same runtime. The hook delegates
    // to the real agent, so UserMessageCommitted must remove exactly that marker
    // through mutate_queue without deadlocking the event pump.
    runtime->agent->wait_idle();
    (void)state->poll_agent_events();
    CHECK_EQ(pr_send_calls, 1);
    CHECK(runtime->running);
    runtime->agent->wait_idle();
    (void)state->poll_agent_events();
    CHECK_EQ(pr_send_calls, 1);
    CHECK(runtime->running);  // user last, not Goal, is now active
    CHECK(runtime->agent->queued_turns().empty());

    // Only after user last finishes may the armed Goal continuation start.
    runtime->agent->wait_idle();
    (void)state->poll_agent_events();
    CHECK(runtime->running);
    CHECK(runtime->agent->queued_turns().empty());
    CHECK(pump_until(*state, [&] {
        return !runtime->running && !runtime->agent->is_running();
    }, 7000));

    const auto texts = user_texts(store, target.id);
    CHECK_EQ(texts.size(), size_t{4});
    if (texts.size() == 4) {
        CHECK_EQ(texts[0], std::string("user first"));
        CHECK_EQ(texts[1], prompt);
        CHECK_EQ(texts[2], std::string("user last"));
        CHECK(texts[3].find("Goal criteria:\nordering goal\n") != std::string::npos);
        CHECK(texts[3].find("GOAL_MET on a line by itself") != std::string::npos);
    }
    CHECK_EQ(marker_message_count(store, target.id, event_id), size_t{1});
    CHECK_EQ(marker_queue_count(store, target.id, event_id), size_t{0});
    const auto meta = store->load_meta(target.id);
    CHECK(meta.ok);
    CHECK(!meta.value().goal.has_value());  // fake Goal turn returned GOAL_MET
    CHECK(!runtime->agent->goal_armed());
    for (int i = 0; i < 5; ++i) (void)state->poll_agent_events();
    CHECK_EQ(user_texts(store, target.id).size(), size_t{4});
    CHECK_EQ(pr_send_calls, 1);
    stop_pr_watch_desktop(*state);
}

TEST(core_journal_two_consumers_no_duplicate_wake) {
    TestHome home("core_journal_two_consumers");
    auto store1 = std::make_shared<SessionStore>(2);
    auto store2 = std::make_shared<SessionStore>(2);
    const auto target = make_session(store1, home.project_a, "Core target");
    const auto other = make_session(store1, home.project_b, "Other");
    home.responses({snapshot(), snapshot("OPEN", "[]", comment()), snapshot("OPEN", "[]", comment())});
    const auto watch = add_watch(home.project_a, target.id, true);
    auto seed_probe = std::make_shared<RunnerProbe>();
    const auto seed_options = options_for(seed_probe);
    const uint64_t now = unix_time_ms() + 1000;
    (void)run_desktop_sweep(seed_options, now);
    const auto seeded = run_desktop_sweep(seed_options, now + 10);
    CHECK_EQ(seeded.outcomes.size(), size_t{1});
    CHECK_EQ(seeded.outcomes[0].record.desktop_pending_events.size(), size_t{1});
    CHECK(outbox_records(home.gc_home).empty());

    auto state1 = make_state(store1, home.project_b);
    state1->open_thread(other.id);
    auto state2 = make_state(store2, home.project_b);
    state2->open_thread(other.id);
    auto probe1 = std::make_shared<RunnerProbe>();
    auto probe2 = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state1, options_for(probe1, 60, 100)));
    CHECK(start_pr_watch_desktop(*state2, options_for(probe2, 60, 100)));

    bool settled = false;
    const auto deadline = Clock::now() + std::chrono::seconds(8);
    while (Clock::now() < deadline) {
        (void)state1->poll_agent_events();
        (void)state2->poll_agent_events();
        size_t running = 0;
        for (AppState* state : {state1.get(), state2.get()}) {
            const auto it = state->runtimes.find(target.id);
            if (it != state->runtimes.end() && it->second &&
                (it->second->running || it->second->agent->is_running())) ++running;
        }
        const auto current = load_pr_watch(watch.id);
        if (marker_message_count(store1, target.id) == 1 &&
            marker_queue_count(store1, target.id) == 0 && running == 0 &&
            pr_watch_desktop_status(*state1).outstanding_events == 0 &&
            pr_watch_desktop_status(*state2).outstanding_events == 0 && current.ok &&
            current.value().desktop_pending_events.empty()) {
            settled = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(settled);
    const auto status1 = pr_watch_desktop_status(*state1);
    const auto status2 = pr_watch_desktop_status(*state2);
    CHECK_EQ(status1.events_consumed + status2.events_consumed, uint64_t{1});
    CHECK_EQ(marker_message_count(store1, target.id), size_t{1});
    CHECK_EQ(marker_message_count(store1, other.id), size_t{0});
    CHECK_EQ(toast_count(*state1, "New PR comment") + toast_count(*state2, "New PR comment"), size_t{1});
    const auto records = outbox_records(home.gc_home);
    CHECK_EQ(records.size(), size_t{1});
    CHECK_EQ(records[0].status, std::string("delivered"));
    CHECK(load_pr_watch(watch.id).value().desktop_pending_events.empty());
    stop_pr_watch_desktop(*state1);
    stop_pr_watch_desktop(*state2);
}

TEST(restart_preserves_uncommitted_marker_until_explicit_done) {
    TestHome home("restart_uncommitted");
    auto store1 = std::make_shared<SessionStore>(2);
    const auto target = make_session(store1, home.project_a, "Restart uncommitted");
    home.responses({snapshot(), snapshot("OPEN", "[]", comment()), snapshot("OPEN", "[]", comment())});
    const auto watch = add_watch(home.project_a, target.id, true);
    std::string event_id;
    {
        auto state = make_state(store1, home.project_a);
        state->open_thread(target.id);
        auto runtime = state->ensure_runtime(target.id);
        CHECK(runtime != nullptr);
        runtime->running = true;  // consume queues but cannot start
        auto probe = std::make_shared<RunnerProbe>();
        int send_calls = 0;
        auto options = options_for(probe);
        options.send_wake = [&](ThreadRuntime& addressed, const std::string& text) {
            ++send_calls;
            return addressed.agent->send_prompt(text);
        };
        CHECK(start_pr_watch_desktop(*state, options));
        CHECK(pump_until(*state, [&] {
            return pr_watch_desktop_status(*state).events_consumed == 1 &&
                   marker_queue_count(store1, target.id) == 1;
        }, 7000));
        CHECK_EQ(send_calls, 0);
        CHECK_EQ(marker_message_count(store1, target.id), size_t{0});
        const auto records = outbox_records(home.gc_home);
        CHECK_EQ(records.size(), size_t{1});
        CHECK_EQ(records[0].status, std::string("delivered"));
        event_id = records[0].id;
        stop_pr_watch_desktop(*state);
    }

    auto store2 = std::make_shared<SessionStore>(2);
    auto state = make_state(store2, home.project_a);
    state->open_thread(target.id);
    auto runtime = state->ensure_runtime(target.id);
    CHECK(runtime != nullptr);
    auto probe = std::make_shared<RunnerProbe>();
    int send_calls = 0;
    auto options = options_for(probe);
    options.send_wake = [&](ThreadRuntime& addressed, const std::string& text) {
        ++send_calls;
        return addressed.agent->send_prompt(text);
    };
    CHECK(start_pr_watch_desktop(*state, options));
    const auto deadline = Clock::now() + std::chrono::milliseconds(300);
    while (Clock::now() < deadline) {
        (void)state->poll_agent_events();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // A final receipt means durable queue delivery, not permission to duplicate
    // an autonomous send after restart. The marker remains visible/recoverable.
    CHECK_EQ(send_calls, 0);
    CHECK_EQ(pr_watch_desktop_status(*state).events_consumed, uint64_t{0});
    CHECK_EQ(marker_queue_count(store2, target.id, event_id), size_t{1});
    CHECK_EQ(marker_message_count(store2, target.id, event_id), size_t{0});
    CHECK(wait_until([&] {
        const auto current = load_pr_watch(watch.id);
        return current.ok && current.value().desktop_pending_events.empty();
    }));

    // Explicit Done on the exact runtime is the recovery path; it sends once,
    // then the normal commit hook removes the durable marker.
    runtime->running = true;
    Event done;
    done.kind = Event::Kind::Done;
    runtime->agent->events().push(done);
    (void)state->poll_agent_events();
    CHECK_EQ(send_calls, 1);
    CHECK(pump_until(*state, [&] {
        return marker_message_count(store2, target.id, event_id) == 1 &&
               marker_queue_count(store2, target.id, event_id) == 0 &&
               !runtime->running && !runtime->agent->is_running();
    }, 7000));
    CHECK_EQ(send_calls, 1);
    CHECK_EQ(marker_message_count(store2, target.id, event_id), size_t{1});
    CHECK_EQ(pr_watch_desktop_status(*state).events_consumed, uint64_t{0});
    stop_pr_watch_desktop(*state);
}

TEST(committed_marker_cleanup_failure_never_duplicates_send) {
    TestHome home("commit_cleanup_failure");
    auto store = std::make_shared<SessionStore>(2);
    const auto target = make_session(store, home.project_a, "Cleanup target");
    auto state = make_state(store, home.project_a);
    state->open_thread(target.id);
    auto runtime = state->ensure_runtime(target.id);
    CHECK(runtime != nullptr);
    const Event mirror = manual_wake_event(target.id, home.project_a);
    const std::string event_id = pr_watch_desktop_event_id(mirror);
    const std::string prompt = pr_watch_desktop_wake_prompt(mirror);
    runtime->agent->enqueue_turn(prompt);

    auto probe = std::make_shared<RunnerProbe>();
    auto options = options_for(probe);
    int send_calls = 0;
    options.send_wake = [&](ThreadRuntime& addressed, const std::string& text) {
        ++send_calls;
        return addressed.agent->send_prompt(text);
    };
    CHECK(start_pr_watch_desktop(*state, options));
    // Let startup transcript reconciliation finish before the deliberate send;
    // otherwise a fast commit can be reconciled before the fault-injection premise.
    CHECK(wait_until([&] { return pr_watch_desktop_status(*state).sweeps_started >= 1; }));
    runtime->running = true;
    Event done;
    done.kind = Event::Kind::Done;
    runtime->agent->events().push(done);
    (void)state->poll_agent_events();
    CHECK_EQ(send_calls, 1);
    runtime->agent->wait_idle();  // user message and Done are now durable/queued
    CHECK_EQ(marker_message_count(store, target.id, event_id), size_t{1});
    CHECK_EQ(marker_queue_count(store, target.id, event_id), size_t{1});

    {
        FileSizeLimitGuard limit(1);
        CHECK(limit.ok());
        CHECK(!pr_watch_desktop_user_message_committed(*state, target.id, prompt));
        CHECK_EQ(marker_queue_count(store, target.id, event_id), size_t{1});

        // The real commit and Done events now drain while every cleanup save
        // fails. Neither the commit hook nor Done may start a second turn.
        (void)state->poll_agent_events();
        CHECK_EQ(send_calls, 1);
        CHECK_EQ(marker_message_count(store, target.id, event_id), size_t{1});
        CHECK_EQ(marker_queue_count(store, target.id, event_id), size_t{1});
        CHECK(!runtime->running);
        CHECK(!runtime->agent->is_running());
        CHECK(toast_contains(*state, "PR wake cleanup deferred"));
        CHECK(toast_contains(*state, "no duplicate was sent"));
    }

    // Once writes recover, a later Done removes the already-committed marker
    // without sending it again and allows ordinary queue processing to continue.
    runtime->running = true;
    runtime->agent->events().push(done);
    (void)state->poll_agent_events();
    CHECK_EQ(send_calls, 1);
    CHECK_EQ(marker_message_count(store, target.id, event_id), size_t{1});
    CHECK_EQ(marker_queue_count(store, target.id, event_id), size_t{0});
    CHECK(!runtime->running);
    stop_pr_watch_desktop(*state);
}

TEST(stacked_markers_done_cleanup_never_uses_ordinary_pop) {
    TestHome home("stacked_marker_done_cleanup");
    auto store = std::make_shared<SessionStore>(2);
    const auto target = make_session(store, home.project_a, "Stacked marker target");
    auto state = make_state(store, home.project_a);
    state->open_thread(target.id);
    auto runtime = state->ensure_runtime(target.id);
    CHECK(runtime != nullptr);

    const Event first = manual_wake_event(target.id, home.project_a, "First distinct wake");
    const Event second = manual_wake_event(target.id, home.project_a, "Second distinct wake");
    const std::string first_id = pr_watch_desktop_event_id(first);
    const std::string second_id = pr_watch_desktop_event_id(second);
    CHECK(first_id != second_id);
    const std::string first_prompt = pr_watch_desktop_wake_prompt(first);
    const std::string second_prompt = pr_watch_desktop_wake_prompt(second);
    runtime->agent->enqueue_turn(first_prompt);
    runtime->agent->enqueue_turn(second_prompt);

    auto probe = std::make_shared<RunnerProbe>();
    auto options = options_for(probe);
    int send_calls = 0;
    std::vector<std::string> pr_sent_prompts;
    options.send_wake = [&](ThreadRuntime& addressed, const std::string& text) {
        ++send_calls;
        pr_sent_prompts.push_back(text);
        return addressed.agent->send_prompt(text);
    };
    CHECK(start_pr_watch_desktop(*state, options));
    CHECK(wait_until([&] { return pr_watch_desktop_status(*state).sweeps_started >= 1; }));

    // Start only the first marker through the instrumented PR send path.
    runtime->running = true;
    Event done;
    done.kind = Event::Kind::Done;
    runtime->agent->events().push(done);
    (void)state->poll_agent_events();
    CHECK_EQ(send_calls, 1);
    runtime->agent->wait_idle();
    CHECK_EQ(marker_message_count(store, target.id, first_id), size_t{1});
    CHECK_EQ(marker_message_count(store, target.id, second_id), size_t{0});
    CHECK_EQ(marker_queue_count(store, target.id, first_id), size_t{1});
    CHECK_EQ(marker_queue_count(store, target.id, second_id), size_t{1});

    // Simulate the real UserMessageCommitted hook failing once. Remove its
    // already-handled event and the old Done, then deliver a fresh explicit
    // Done through AppState so cleanup succeeds and exposes the stacked marker.
    {
        FileSizeLimitGuard limit(1);
        CHECK(limit.ok());
        CHECK(!pr_watch_desktop_user_message_committed(*state, target.id, first_prompt));
        CHECK_EQ(marker_queue_count(store, target.id, first_id), size_t{1});
    }
    (void)runtime->agent->events().drain();
    runtime->running = true;
    runtime->agent->events().push(done);
    (void)state->poll_agent_events();

    // The second marker must be redispatched through maybe_start_wake/send_wake,
    // never popped by AppState's ordinary user-queue path.
    CHECK_EQ(send_calls, 2);
    CHECK_EQ(pr_sent_prompts.size(), size_t{2});
    CHECK_EQ(pr_sent_prompts[0], first_prompt);
    CHECK_EQ(pr_sent_prompts[1], second_prompt);
    runtime->agent->wait_idle();
    CHECK(pump_until(*state, [&] {
        return marker_message_count(store, target.id, first_id) == 1 &&
               marker_message_count(store, target.id, second_id) == 1 &&
               marker_queue_count(store, target.id, first_id) == 0 &&
               marker_queue_count(store, target.id, second_id) == 0 &&
               !runtime->running && !runtime->agent->is_running();
    }, 7000));
    CHECK_EQ(send_calls, 2);
    CHECK_EQ(marker_message_count(store, target.id, first_id), size_t{1});
    CHECK_EQ(marker_message_count(store, target.id, second_id), size_t{1});
    stop_pr_watch_desktop(*state);
}

TEST(queue_strip_and_recall_never_bypass_pr_marker_protections) {
    TestHome home("marker_strip_guards");
    auto store = std::make_shared<SessionStore>(2);
    const auto target = make_session(store, home.project_a, "Strip target");
    auto state = make_state(store, home.project_a);
    state->open_thread(target.id);
    auto runtime = state->ensure_runtime(target.id);
    CHECK(runtime != nullptr);
    const Event mirror = manual_wake_event(target.id, home.project_a);
    const std::string prompt = pr_watch_desktop_wake_prompt(mirror);
    runtime->agent->enqueue_turn(prompt);
    runtime->agent->enqueue_turn("user after");
    auto probe = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state, options_for(probe)));

    CHECK(!send_oldest_queued(*state));
    CHECK(!steer_queued(*state, 0));
    CHECK(!edit_queued(*state, 0).has_value());
    auto queued = runtime->agent->queued_turns();
    CHECK_EQ(queued.size(), size_t{2});
    CHECK_EQ(queued[0], prompt);
    CHECK_EQ(queued[1], std::string("user after"));
    CHECK(!runtime->agent->is_running());

    // Delete is the explicit escape hatch and removes only the selected marker.
    CHECK(delete_queued(*state, 0));
    queued = runtime->agent->queued_turns();
    CHECK_EQ(queued.size(), size_t{1});
    CHECK_EQ(queued[0], std::string("user after"));
    runtime->agent->enqueue_turn(prompt);
    CHECK(!state->recall_last_queued().has_value());
    CHECK_EQ(runtime->agent->queued_turns().size(), size_t{2});
    CHECK(delete_queued(*state, 1));
    CHECK(delete_queued(*state, 0));
    CHECK(runtime->agent->queued_turns().empty());

    // Even with no scheduler Book, a crafted marker cannot fall through Done to
    // the ordinary pop/send path. Explicit delete remains available.
    runtime->agent->enqueue_turn(prompt);
    stop_pr_watch_desktop(*state);
    runtime->running = true;
    Event done;
    done.kind = Event::Kind::Done;
    runtime->agent->events().push(done);
    (void)state->poll_agent_events();
    CHECK_EQ(runtime->agent->queued_turns().size(), size_t{1});
    CHECK_EQ(runtime->agent->queued_turns()[0], prompt);
    CHECK(!runtime->running);
    CHECK(!runtime->agent->is_running());
    CHECK(toast_contains(*state, "scheduler is not running"));
    CHECK(delete_queued(*state, 0));
    CHECK(runtime->agent->queued_turns().empty());
}

TEST(consume_send_failure_unwinds_bubble_and_explicit_done_retries_once) {
    TestHome home("consume_send_failure");
    auto store = std::make_shared<SessionStore>(2);
    const auto target = make_session(store, home.project_a, "Consume failure target");
    home.responses({snapshot(), snapshot("OPEN", "[]", comment()), snapshot("OPEN", "[]", comment())});
    add_watch(home.project_a, target.id, true);
    auto state = make_state(store, home.project_a);
    state->open_thread(target.id);
    auto runtime = state->ensure_runtime(target.id);
    CHECK(runtime != nullptr);
    auto probe = std::make_shared<RunnerProbe>();
    auto options = options_for(probe);
    bool fail_send = true;
    int send_calls = 0;
    std::string sent_prompt;
    options.send_wake = [&](ThreadRuntime& addressed, const std::string& text) {
        ++send_calls;
        sent_prompt = text;
        if (fail_send) return Result<void>::failure("injected consume send failure");
        return addressed.agent->send_prompt(text);
    };
    CHECK(start_pr_watch_desktop(*state, options));
    CHECK(pump_until(*state, [&] {
        return send_calls == 1 && pr_watch_desktop_status(*state).events_consumed == 1 &&
               marker_queue_count(store, target.id) == 1;
    }, 7000));
    const std::string event_id = pr_watch_desktop_wake_event_id(sent_prompt).value_or("");
    CHECK_EQ(event_id.size(), size_t{64});
    CHECK_EQ(marker_message_count(store, target.id, event_id), size_t{0});
    CHECK(!runtime->running);
    CHECK(!runtime->agent->is_running());
    CHECK(toast_contains(*state, "PR wake stays queued"));
    CHECK(toast_contains(*state, "injected consume send failure"));
    size_t optimistic_users = 0;
    for (const auto& turn : runtime->turns) {
        if (turn.kind == TranscriptTurn::Kind::User && turn.text == sent_prompt) ++optimistic_users;
    }
    CHECK_EQ(optimistic_users, size_t{0});  // failed start unwinds bubble + book count
    auto records = outbox_records(home.gc_home);
    CHECK_EQ(records.size(), size_t{1});
    CHECK_EQ(records[0].status, std::string("delivered"));  // durable queue delivery, not provider success

    for (int i = 0; i < 5; ++i) (void)state->poll_agent_events();
    CHECK_EQ(send_calls, 1);

    // A later explicit non-cancelled Done retries the preserved marker once.
    // The real commit then removes it and creates exactly one visible user turn.
    fail_send = false;
    runtime->running = true;
    Event done;
    done.kind = Event::Kind::Done;
    runtime->agent->events().push(done);
    (void)state->poll_agent_events();
    CHECK_EQ(send_calls, 2);
    CHECK(pump_until(*state, [&] {
        return marker_message_count(store, target.id, event_id) == 1 &&
               marker_queue_count(store, target.id, event_id) == 0 &&
               !runtime->running && !runtime->agent->is_running();
    }, 7000));
    CHECK_EQ(send_calls, 2);
    CHECK_EQ(marker_message_count(store, target.id, event_id), size_t{1});
    optimistic_users = 0;
    for (const auto& turn : runtime->turns) {
        if (turn.kind == TranscriptTurn::Kind::User && turn.text == sent_prompt) ++optimistic_users;
    }
    CHECK_EQ(optimistic_users, size_t{1});
    CHECK_EQ(pr_watch_desktop_status(*state).events_consumed, uint64_t{1});
    for (int i = 0; i < 5; ++i) (void)state->poll_agent_events();
    CHECK_EQ(send_calls, 2);
    CHECK_EQ(marker_message_count(store, target.id, event_id), size_t{1});
    stop_pr_watch_desktop(*state);
}

TEST(done_and_consume_keep_running_and_bubble_consistent) {
    TestHome home("done_consume");
    auto store = std::make_shared<SessionStore>(2);
    const auto target = make_session(store, home.project_a, "Done consume target");
    home.responses({snapshot(), snapshot("OPEN", "[]", comment()), snapshot("OPEN", "[]", comment())});
    add_watch(home.project_a, target.id, true);
    auto state = make_state(store, home.project_a);
    state->open_thread(target.id);
    auto runtime = state->ensure_runtime(target.id);
    CHECK(runtime != nullptr);
    runtime->running = true;
    auto probe = std::make_shared<RunnerProbe>();
    auto options = options_for(probe);
    int send_calls = 0;
    std::string sent_prompt;
    options.send_wake = [&](ThreadRuntime&, const std::string& text) {
        ++send_calls;
        sent_prompt = text;
        return Result<void>::failure("injected Done failure");
    };
    CHECK(start_pr_watch_desktop(*state, options));

    // Finish consumption while the old runtime mirror still prevents an early
    // wake. Lock contention may rotate this over several ticks. Once the durable
    // marker and optimistic bubble both exist, the following Done is the only
    // possible send path; a later automatic consume retry cannot satisfy it.
    CHECK(pump_until(*state, [&] {
        return pr_watch_desktop_status(*state).events_consumed == 1 &&
               marker_queue_count(store, target.id) == 1 &&
               send_calls == 0 && runtime->running;
    }, 7000));
    CHECK_EQ(send_calls, 0);
    CHECK(runtime->running);
    const auto records = outbox_records(home.gc_home);
    CHECK_EQ(records.size(), size_t{1});
    const std::string event_id = records[0].id;
    auto meta = store->load_meta(target.id);
    CHECK(meta.ok);
    CHECK_EQ(meta.value().queue.size(), size_t{1});
    const std::string prompt = meta.value().queue.front().text;
    CHECK_EQ(pr_watch_desktop_wake_event_id(prompt).value_or(""), event_id);
    size_t optimistic_users = 0;
    for (const auto& turn : runtime->turns) {
        if (turn.kind == TranscriptTurn::Kind::User && turn.text == prompt) ++optimistic_users;
    }
    CHECK_EQ(optimistic_users, size_t{1});

    Event done;
    done.kind = Event::Kind::Done;
    runtime->agent->events().push(done);
    (void)state->poll_agent_events();
    CHECK_EQ(send_calls, 1);
    CHECK_EQ(sent_prompt, prompt);
    CHECK(!runtime->running);
    CHECK(!runtime->agent->is_running());
    CHECK_EQ(marker_queue_count(store, target.id, event_id), size_t{1});
    CHECK_EQ(marker_message_count(store, target.id, event_id), size_t{0});
    optimistic_users = 0;
    for (const auto& turn : runtime->turns) {
        if (turn.kind == TranscriptTurn::Kind::User && turn.text == sent_prompt) ++optimistic_users;
    }
    CHECK_EQ(optimistic_users, size_t{0});
    for (const auto& tab : state->tabs) {
        if (tab.session_id == target.id) CHECK(!tab.running);
    }
    CHECK_EQ(toast_count(*state, "PR wake remains queued"), size_t{0});
    CHECK(toast_contains(*state, "PR wake stays queued"));
    for (int i = 0; i < 5; ++i) (void)state->poll_agent_events();
    CHECK_EQ(send_calls, 1);
    stop_pr_watch_desktop(*state);
}

TEST(app_state_address_reuse_gets_a_fresh_pr_watch_book) {
    TestHome home("address_reuse");
    auto store = std::make_shared<SessionStore>(2);
    Config cfg = Config::defaults();
    cfg.model = "zzunknownprovider/model-x";
    using Storage = std::aligned_storage_t<sizeof(AppState), alignof(AppState)>;
    Storage storage;
    auto destroy = [](AppState* state) { state->~AppState(); };
    std::unique_ptr<AppState, void (*)(AppState*)> first(
        new (&storage) AppState(cfg, store, nullptr), destroy);
    auto probe1 = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*first, options_for(probe1)));
    CHECK(wait_until([&] { return pr_watch_desktop_status(*first).sweeps_started >= 1; }));
    first.reset();

    std::unique_ptr<AppState, void (*)(AppState*)> second(
        new (&storage) AppState(cfg, store, nullptr), destroy);
    auto probe2 = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*second, options_for(probe2)));
    CHECK(pr_watch_desktop_running(*second));
    CHECK(pr_watch_desktop_status(*second).worker_running);
    CHECK(wait_until([&] { return pr_watch_desktop_status(*second).sweeps_started >= 1; }));
    CHECK_EQ(pr_watch_desktop_status(*second).events_consumed, uint64_t{0});
    CHECK_EQ(pr_watch_desktop_status(*second).outstanding_events, size_t{0});
    second.reset();
}

TEST(delivery_lock_contention_does_not_hang_teardown_or_drop_recovery) {
    TestHome home("delivery_lock_teardown");
    auto store1 = std::make_shared<SessionStore>(2);
    const auto target = make_session(store1, home.project_a, "Delivery lock target");
    home.responses({snapshot(), snapshot("OPEN", "[]", comment()), snapshot("OPEN", "[]", comment())});
    add_watch(home.project_a, target.id, true);
    auto seed_probe = std::make_shared<RunnerProbe>();
    const auto seed_options = options_for(seed_probe);
    const uint64_t now = unix_time_ms() + 1000;
    (void)run_desktop_sweep(seed_options, now);
    (void)run_desktop_sweep(seed_options, now + 10);
    CHECK(outbox_records(home.gc_home).empty());

    const fs::path lock_path = home.gc_home / "pr-watch-desktop" / ".delivery.lock";
    fs::create_directories(lock_path.parent_path());
    const int fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    CHECK_EQ(::flock(fd, LOCK_EX), 0);
    {
        auto state = make_state(store1, home.project_a);
        auto probe = std::make_shared<RunnerProbe>();
        CHECK(start_pr_watch_desktop(*state, options_for(probe, 50, 50)));
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        const auto started = Clock::now();
        stop_pr_watch_desktop(*state);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now() - started).count();
        CHECK(elapsed < 500);
    }
    CHECK_EQ(::flock(fd, LOCK_UN), 0);
    ::close(fd);

    auto store2 = std::make_shared<SessionStore>(2);
    auto recovered = make_state(store2, home.project_a);
    auto probe2 = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*recovered, options_for(probe2)));
    CHECK(pump_until(*recovered, [&] {
        return marker_message_count(store2, target.id) == 1 &&
               marker_queue_count(store2, target.id) == 0;
    }, 7000));
    CHECK_EQ(marker_message_count(store2, target.id), size_t{1});
    stop_pr_watch_desktop(*recovered);
}

void poison_outbox_does_not_starve_valid_event(size_t corrupt_index) {
    TestHome home("poison_outbox_" + std::to_string(corrupt_index));
    auto store = std::make_shared<SessionStore>(2);
    const auto target = make_session(store, home.project_a, "Poison target");
    home.responses({snapshot(), comments_snapshot(2), comments_snapshot(2)});
    add_watch(home.project_a, target.id, true);
    auto state = make_state(store, home.project_a);
    auto runtime = state->ensure_runtime(target.id);
    CHECK(runtime != nullptr);
    auto probe = std::make_shared<RunnerProbe>();
    CHECK(start_pr_watch_desktop(*state, options_for(probe)));
    CHECK(wait_until([&] { return pr_watch_desktop_status(*state).outstanding_events == 2; }, 7000));
    const auto records = outbox_records(home.gc_home);
    CHECK_EQ(records.size(), size_t{2});
    CHECK(corrupt_index < records.size());
    const fs::path corrupt_path = home.gc_home / "pr-watch-desktop" / "events" /
                                  (records[corrupt_index].id + ".json");
    write_bytes(corrupt_path, "{poison after registration\n");

    CHECK(pump_until(*state, [&] {
        return pr_watch_desktop_status(*state).events_consumed == 1 &&
               marker_message_count(store, target.id) == 1 &&
               marker_queue_count(store, target.id) == 0 &&
               !runtime->running && !runtime->agent->is_running() &&
               toast_contains(*state, "PR watch outbox error");
    }, 7000));
    CHECK_EQ(pr_watch_desktop_status(*state).events_consumed, uint64_t{1});
    CHECK_EQ(pr_watch_desktop_status(*state).outstanding_events, size_t{1});
    CHECK_EQ(marker_message_count(store, target.id), size_t{1});
    CHECK_EQ(read_bytes(corrupt_path), std::string("{poison after registration\n"));
    CHECK(toast_contains(*state, "PR watch outbox error"));
    stop_pr_watch_desktop(*state);
}

TEST(poison_outbox_rotation_preserves_valid_event_in_either_order) {
    poison_outbox_does_not_starve_valid_event(0);
    poison_outbox_does_not_starve_valid_event(1);
}

TEST(wake_marker_identity_is_stable_and_scoped) {
    PrWatchEvent event;
    event.kind = PrWatchEventKind::NewComment;
    event.watch_id = "prw-test";
    event.repository = "owner/repo";
    event.pr_number = 123;
    event.project_path = "/tmp/project";
    event.thread_id = "thread-a";
    event.message = "New comment";
    event.created_at = 42;
    event.details["comment"] = Json::object();
    const Event mirror = mirror_from_pr(event);
    const std::string id = pr_watch_desktop_event_id(mirror);
    CHECK_EQ(id.size(), size_t{64});
    CHECK_EQ(id, pr_watch_desktop_event_id(mirror));
    const std::string prompt = pr_watch_desktop_wake_prompt(mirror);
    CHECK_EQ(pr_watch_desktop_wake_event_id(prompt).value_or(""), id);
    CHECK_EQ(pr_watch_desktop_wake_event_id("quote:\n" + prompt).has_value(), false);
    Event other = mirror;
    other.id = "thread-b";
    CHECK(pr_watch_desktop_event_id(other) != id);

    event.message = std::string("New \"comment\" \\ path\nnext\t\x01 日本語 🔥");
    event.details["comment"]["body"] = event.message;
    const Event hostile = mirror_from_pr(event);
    const std::string hostile_id = pr_watch_desktop_event_id(hostile);
    auto json = Json::parse(hostile.input.dump());
    CHECK(json.has_value());
    Event decoded = hostile;
    decoded.input = *json;
    CHECK_EQ(pr_watch_desktop_event_id(decoded), hostile_id);
    auto roundtrip = PrWatchEvent::from_json(hostile.input);
    CHECK(roundtrip.ok);
    CHECK_EQ(pr_watch_event_key(roundtrip.value()), hostile_id);
    CHECK_EQ(roundtrip.value().details["comment"]["body"].as_string(), event.message);
    const std::string hostile_prompt = pr_watch_desktop_wake_prompt(hostile);
    CHECK_EQ(pr_watch_desktop_wake_event_id(hostile_prompt).value_or(""), hostile_id);
}

}  // namespace

int main() {
    std::cout << "PR watch desktop tests\n";
    int failed = 0;
    for (const auto& [name, function] : registry()) {
        const int before = g_assertions;
        try {
            function();
            std::cout << "  ok   " << name << " (" << (g_assertions - before) << " assertions)\n";
        } catch (const std::exception& error) {
            ++failed;
            std::cout << "  FAIL " << name << ": " << error.what() << "\n";
        }
    }
    std::cout << (registry().size() - failed) << " passed, " << failed << " failed, "
              << g_assertions << " assertions\n";
    return failed == 0 ? 0 : 1;
}
