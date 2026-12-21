#include "internal.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstring>
#include <exception>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#include "greencode/core/crypto.hpp"
#include "greencode/core/orchestrator.hpp"
#include "greencode/core/workflow.hpp"

#include "service_shared.hpp"
#include "tls.hpp"
#include "web_ui.hpp"

namespace greencode::cli {
namespace {

namespace fs = std::filesystem;

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxBodyBytes = 1024 * 1024;
constexpr int kTurnTimeoutSeconds = 120;
constexpr int kSocketTimeoutSeconds = 10;
constexpr int kHandshakeTimeoutMs = tls::kDefaultHandshakeTimeoutMs;
constexpr int kAcceptRetryInitialMs = 50;
constexpr int kAcceptRetryMaxMs = 1000;
constexpr int kLogThrottleSeconds = 5;

// Set timeouts before a worker can enter SSL_accept. SO_SNDTIMEO also bounds
// response, SSE, and close_notify writes; SO_RCVTIMEO retains the existing
// HTTP read policy. SO_NOSIGPIPE is defense-in-depth on platforms that offer
// it; run_serve also ignores SIGPIPE process-wide for OpenSSL and plain sends.
void configure_accepted_socket(int fd) {
    struct timeval tv;
    tv.tv_sec = kSocketTimeoutSeconds;
    tv.tv_usec = 0;
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

// Handshake failures are unauthenticated and can be attacker-controlled.
// Emit the first error, then at most one report per throttle interval rather
// than allowing a connection flood to fill logs or block workers on stderr.
class ThrottledLog {
public:
    void log(const std::string& message) {
        std::lock_guard<std::mutex> lock(mu_);
        const auto now = std::chrono::steady_clock::now();
        if (have_logged_ && now - last_ < std::chrono::seconds(kLogThrottleSeconds)) {
            ++suppressed_;
            return;
        }
        if (suppressed_ != 0) {
            std::fprintf(stderr, "serve: %llu earlier errors suppressed\n",
                         static_cast<unsigned long long>(suppressed_));
        }
        std::fprintf(stderr, "serve: %s\n", message.c_str());
        suppressed_ = 0;
        last_ = now;
        have_logged_ = true;
    }

private:
    std::mutex mu_;
    std::chrono::steady_clock::time_point last_{};
    uint64_t suppressed_ = 0;
    bool have_logged_ = false;
};

// ---------------------------------------------------------------------------
// Async turn registry: ?async=1 starts a turn on a detached thread and
// GET /api/threads/<id>/turn polls its state. The registry lives for the
// process lifetime; the cross-process turn marker covers turns started by
// other frontends.
// ---------------------------------------------------------------------------
struct TurnRecord {
    bool running = false;
    bool done = false;
    bool cancel_requested = false;  // set by POST .../cancel; applied by the pump
    bool cancelled = false;         // the turn ended with Done "cancelled"
    std::string reply;
    std::string error;
    uint64_t started_ms = 0;
    uint64_t finished_ms = 0;
};

std::mutex g_turns_mu;
std::map<std::string, TurnRecord> g_turns;

// ---------------------------------------------------------------------------
// Process-global orchestrator: serve is persistent, so async orchestration
// runs must live across requests. Lazily constructed on first use;
// load_persisted_runs() makes runs from earlier serve processes visible.
// ---------------------------------------------------------------------------
std::mutex g_orch_mu;
std::unique_ptr<Orchestrator> g_orch;

// Caller must hold g_orch_mu.
Orchestrator& orchestrator_locked(const Config& cfg) {
    if (!g_orch) {
        g_orch = std::make_unique<Orchestrator>(cfg, std::make_shared<SessionStore>());
        g_orch->load_persisted_runs();
    }
    return *g_orch;
}

uint64_t now_ms() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
}

// ---------------------------------------------------------------------------
// Webhook trigger registry (t3code parity: webhook triggers). Persisted hook
// registrations that fire workflow runs via a secret-bearing URL. Files live
// at <home>/workflow-webhooks/<id>.json:
//   {id, secret, workflow_file, created_at, last_run_id, last_status, run_count}
// Management routes (create/list/delete) are master-token only like the
// orchestration routes; the fire route authenticates by the secret in the
// URL path alone (timing-safe lookup, 404 on mismatch so hook existence is
// never revealed to unauthenticated callers).
// ---------------------------------------------------------------------------

struct HookRecord {
    std::string id;
    std::string secret;
    std::string workflow_file;
    uint64_t created_at = 0;
    std::string last_run_id;
    std::string last_status;
    uint64_t run_count = 0;

    Json to_json() const {
        Json j = Json::object();
        j["id"] = id;
        j["secret"] = secret;
        j["workflow_file"] = workflow_file;
        j["created_at"] = static_cast<int64_t>(created_at);
        j["last_run_id"] = last_run_id;
        j["last_status"] = last_status;
        j["run_count"] = static_cast<int64_t>(run_count);
        return j;
    }

    static HookRecord from_json(const Json& j) {
        HookRecord r;
        r.id = j.get_str("id");
        r.secret = j.get_str("secret");
        r.workflow_file = j.get_str("workflow_file");
        r.created_at = static_cast<uint64_t>(j.get_int("created_at", 0));
        r.last_run_id = j.get_str("last_run_id");
        r.last_status = j.get_str("last_status");
        r.run_count = static_cast<uint64_t>(j.get_int("run_count", 0));
        return r;
    }

    // Listing view: everything except the secret.
    Json to_json_public() const {
        Json j = Json::object();
        j["id"] = id;
        j["workflow_file"] = workflow_file;
        j["created_at"] = static_cast<int64_t>(created_at);
        j["last_run_id"] = last_run_id;
        j["last_status"] = last_status;
        j["run_count"] = static_cast<int64_t>(run_count);
        return j;
    }
};

std::mutex g_hooks_mu;
std::set<std::string> g_hook_in_flight;  // hook ids with a fire worker out

fs::path workflow_webhooks_dir() {
    return home_dir() / "workflow-webhooks";
}

// Constant-time string equality for secret lookup: comparison time must not
// depend on how many leading bytes match.
bool constant_time_equal(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    size_t diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<size_t>(a[i]) ^ static_cast<size_t>(b[i]);
    }
    return diff == 0;
}

Result<void> write_hook_json_atomic(const fs::path& path, const Json& j) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        return Result<void>::failure("cannot create directory " + path.parent_path().string() + ": " + ec.message());
    }
    const fs::path tmp = fs::path(path.string() + ".tmp");
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return Result<void>::failure("cannot write " + tmp.string());
        out << j.dump(2);
        out.flush();
        if (!out.good()) {
            fs::remove(tmp, ec);
            return Result<void>::failure("cannot write " + tmp.string());
        }
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return Result<void>::failure("cannot rename " + tmp.string() + " to " + path.string() + ": " + ec.message());
    }
    return Result<void>::success();
}

Result<void> save_hook_record(const HookRecord& rec) {
    if (rec.id.empty()) return Result<void>::failure("cannot save a hook with an empty id");
    return write_hook_json_atomic(workflow_webhooks_dir() / (rec.id + ".json"), rec.to_json());
}

Result<std::vector<HookRecord>> list_hook_records() {
    std::vector<HookRecord> out;
    const fs::path dir = workflow_webhooks_dir();
    std::error_code ec;
    if (!fs::exists(dir, ec)) return Result<std::vector<HookRecord>>::success(std::move(out));
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (entry.path().extension() != ".json") continue;
        std::ifstream in(entry.path(), std::ios::binary);
        if (!in) continue;
        std::ostringstream ss;
        ss << in.rdbuf();
        std::string error;
        const auto j = Json::parse(ss.str(), &error);
        if (!j.has_value()) continue;
        HookRecord rec = HookRecord::from_json(*j);
        if (rec.id.empty()) rec.id = entry.path().stem().string();
        out.push_back(std::move(rec));
    }
    std::sort(out.begin(), out.end(), [](const HookRecord& a, const HookRecord& b) {
        return a.created_at > b.created_at;  // newest first
    });
    return Result<std::vector<HookRecord>>::success(std::move(out));
}

Result<HookRecord> load_hook_record(const std::string& id) {
    const fs::path path = workflow_webhooks_dir() / (id + ".json");
    std::ifstream in(path, std::ios::binary);
    if (!in) return Result<HookRecord>::failure("unknown hook");
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string error;
    const auto j = Json::parse(ss.str(), &error);
    if (!j.has_value()) return Result<HookRecord>::failure("corrupt hook record: " + error);
    return Result<HookRecord>::success(HookRecord::from_json(*j));
}

// Finds a hook by secret using constant-time comparison against every
// registered secret. Returns nullopt when no hook matches; the caller
// responds 404 either way so existence is never revealed.
std::optional<HookRecord> find_hook_by_secret(const std::string& secret) {
    if (secret.empty()) return std::nullopt;
    auto all = list_hook_records();
    if (!all.ok) return std::nullopt;
    for (const auto& rec : all.value()) {
        if (constant_time_equal(rec.secret, secret)) return rec;
    }
    return std::nullopt;
}

// Detached-worker entry for POST /api/hooks/fire/<secret>. Loads the hook
// record and workflow file, executes via execute_workflow_persisted (which
// persists the run record under <home>/workflow-runs/ with trigger
// "webhook"), then updates the hook record's last_run_* bookkeeping and
// clears the in-flight guard. Mirrors the desktop board's WorkflowRunBook
// worker (src/ui/routes/secondary_views.cpp).
void hook_fire_worker(const std::string& hook_id, Config cfg) {
    auto hook = load_hook_record(hook_id);
    if (hook.ok) {
        std::string run_id;
        std::string status;
        auto wf = load_workflow_file(hook.value().workflow_file);
        if (!wf.ok) {
            status = "failed";
        } else {
            // trigger "webhook": execute_workflow_persisted accepts a
            // free-form trigger string; existing values are "manual",
            // "schedule", and "api" (POST /api/workflows/run). "webhook" is
            // the honest value for a secret-URL firing.
            auto rec = execute_workflow_persisted(wf.value(), hook.value().workflow_file, cfg,
                                                   nullptr, nullptr, "webhook", "");
            if (rec.ok) {
                run_id = rec.value().run_id;
                status = workflow_run_status_to_str(rec.value().status);
            } else {
                status = "failed";
            }
        }
        hook.value().last_run_id = run_id;
        hook.value().last_status = status;
        hook.value().run_count += 1;
        (void)save_hook_record(hook.value());
    }
    std::lock_guard<std::mutex> lock(g_hooks_mu);
    g_hook_in_flight.erase(hook_id);
}

// Best-effort "is a turn running on this thread" across this process
// (registry) and any other process (turn marker file).
bool turn_running(const std::string& thread_id) {
    {
        std::lock_guard<std::mutex> lock(g_turns_mu);
        const auto it = g_turns.find(thread_id);
        if (it != g_turns.end() && it->second.running) return true;
    }
    return session_turn_active(thread_id);
}

fs::path token_path() {
    return home_dir() / "serve-token";
}

// Loads the API token, creating it on first use; --rotate replaces it.
std::string load_or_create_token(bool rotate) {
    const fs::path path = token_path();
    if (!rotate) {
        std::ifstream file(path, std::ios::binary);
        if (file) {
            std::string token;
            std::getline(file, token);
            if (!token.empty()) return token;
        }
    }
    const std::string token = crypto::random_hex(24);
    {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << token << "\n";
    }
    ::chmod(path.c_str(), 0600);
    return token;
}

std::string json_string(const std::string& text) {
    Json j = text;
    return j.dump();
}

// A connection owns the socket close, while the TLS session is owned by the
// accept worker. Keeping the transport here (rather than in the routes) lets
// every existing HTTP/auth path work unchanged over either plain TCP or TLS.
class Connection {
public:
    explicit Connection(int fd, tls::Session* tls_session = nullptr)
        : fd(fd), tls_session(tls_session) {}
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    ~Connection() { close(); }

    ssize_t read(void* buffer, size_t size) {
        if (closed) return -1;
        return tls_session ? tls_session->read(buffer, size)
                           : ::recv(fd, buffer, size, 0);
    }

    ssize_t write(const void* buffer, size_t size) {
        if (closed) return -1;
        return tls_session ? tls_session->write(buffer, size)
                           : ::send(fd, static_cast<const char*>(buffer), size, 0);
    }

    void close() {
        if (closed) return;
        closed = true;
        if (tls_session) tls_session->shutdown();
        if (fd >= 0) ::close(fd);
        fd = -1;
    }

    int fd;
    tls::Session* tls_session;
    bool closed = false;
};

void send_all(Connection& conn, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = conn.write(data.data() + sent, data.size() - sent);
        if (n <= 0) return;
        sent += static_cast<size_t>(n);
    }
}

void send_json(Connection& conn, int status, const std::string& body) {
    const char* reason = status == 200 ? "OK" : status == 400 ? "Bad Request"
                         : status == 401 ? "Unauthorized" : status == 403 ? "Forbidden"
                         : status == 404 ? "Not Found" : status == 405 ? "Method Not Allowed"
                         : status == 409 ? "Conflict"
                         : "Internal Server Error";
    std::string head = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n"
        "Connection: close\r\n\r\n";
    send_all(conn, head + body);
}

void send_html(Connection& conn, int status, const std::string& body) {
    const char* reason = status == 200 ? "OK" : "Internal Server Error";
    std::string head = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n"
        "Connection: close\r\n\r\n";
    send_all(conn, head + body);
}

// One Server-Sent Events frame. Socket writes are unbuffered, so each frame
// reaches the client immediately.
void send_sse(Connection& conn, const Json& j) {
    send_all(conn, "data: " + j.dump() + "\n\n");
}

void send_sse_headers(Connection& conn) {
    send_all(conn, "HTTP/1.1 200 OK\r\n"
                 "Content-Type: text/event-stream\r\n"
                 "Cache-Control: no-cache\r\n"
                 "Connection: close\r\n\r\n");
}

struct Request {
    std::string method;
    std::string path;   // without query string
    std::string query;
    std::string body;
    std::string authorization;
};

// Reads one HTTP request (headers + Content-Length body). Returns false on
// EOF, timeout, or malformed input.
bool read_request(Connection& conn, Request& req) {
    struct timeval tv;
    tv.tv_sec = kSocketTimeoutSeconds;
    tv.tv_usec = 0;
    (void)::setsockopt(conn.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string data;
    char buf[8192];
    size_t header_end = std::string::npos;
    while (header_end == std::string::npos) {
        const ssize_t n = conn.read(buf, sizeof(buf));
        if (n <= 0) return false;
        data.append(buf, static_cast<size_t>(n));
        if (data.size() > kMaxHeaderBytes) return false;
        header_end = data.find("\r\n\r\n");
    }
    const std::string head = data.substr(0, header_end);
    std::string rest = data.substr(header_end + 4);

    // Request line.
    const size_t line_end = head.find("\r\n");
    const std::string line = head.substr(0, line_end);
    const size_t sp1 = line.find(' ');
    const size_t sp2 = line.find(' ', sp1 == std::string::npos ? sp1 : sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
    req.method = line.substr(0, sp1);
    const std::string target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    const size_t q = target.find('?');
    req.path = q == std::string::npos ? target : target.substr(0, q);
    req.query = q == std::string::npos ? "" : target.substr(q + 1);

    // Headers we care about.
    size_t content_length = 0;
    size_t pos = line_end == std::string::npos ? head.size() : line_end + 2;
    while (pos < head.size()) {
        const size_t eol = head.find("\r\n", pos);
        const std::string h = head.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        const size_t colon = h.find(':');
        if (colon != std::string::npos) {
            std::string name = h.substr(0, colon);
            std::string value = h.substr(colon + 1);
            for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            size_t b = 0;
            while (b < value.size() && value[b] == ' ') ++b;
            value = value.substr(b);
            if (name == "content-length") content_length = static_cast<size_t>(std::atol(value.c_str()));
            else if (name == "authorization") req.authorization = value;
        }
        if (eol == std::string::npos) break;
        pos = eol + 2;
    }
    if (content_length > kMaxBodyBytes) return false;

    while (rest.size() < content_length) {
        const ssize_t n = conn.read(buf, sizeof(buf));
        if (n <= 0) return false;
        rest.append(buf, static_cast<size_t>(n));
    }
    req.body = rest.substr(0, content_length);
    return true;
}

std::string query_param(const std::string& query, const std::string& name) {
    size_t pos = 0;
    while (pos <= query.size()) {
        const size_t amp = query.find('&', pos);
        const std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        const size_t eq = pair.find('=');
        if (eq != std::string::npos && pair.substr(0, eq) == name) return pair.substr(eq + 1);
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return "";
}

bool token_ok(const Request& req, const std::string& token) {
    if (query_param(req.query, "token") == token) return true;
    const std::string prefix = "Bearer ";
    if (req.authorization.rfind(prefix, 0) == 0 && req.authorization.substr(prefix.size()) == token) {
        return true;
    }
    return false;
}

// The presented credential: query ?token= or Authorization: Bearer.
std::string presented_token(const Request& req) {
    std::string presented = query_param(req.query, "token");
    if (presented.empty() && req.authorization.rfind("Bearer ", 0) == 0) {
        presented = req.authorization.substr(7);
    }
    return presented;
}

// Read-only tools may run without asking when a prompt arrives over the API;
// anything mutating is denied (the API has no interactive approver).
bool tool_is_read_only(const std::string& name) {
    static const char* kReadOnly[] = {"read_file", "search", "glob", "ls", "grep",
                                      "git_status", "git_diff", "web_search", "web_fetch"};
    for (const char* ro : kReadOnly) {
        if (name == ro) return true;
    }
    return false;
}

// Detached-thread entry point for ?async=1 prompts. Owns the AgentSession
// for the whole turn and publishes progress into the registry so
// GET /api/threads/<id>/turn can poll it.
void async_turn_main(Config cfg, SessionMeta meta, std::string thread_id, std::string text) {
    auto store = std::make_shared<SessionStore>();
    AgentSession session(cfg, meta, store);
    auto started = session.send_prompt(text);
    if (!started.ok) {
        std::lock_guard<std::mutex> lock(g_turns_mu);
        auto& rec = g_turns[thread_id];
        rec.running = false;
        rec.done = true;
        rec.error = started.err;
        rec.finished_ms = now_ms();
        return;
    }
    std::string reply;
    std::string turn_error;
    bool cancelled = false;
    bool cancel_sent = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kTurnTimeoutSeconds);
    bool done = false;
    while (!done && std::chrono::steady_clock::now() < deadline) {
        Event ev;
        if (!session.events().wait_pop(ev, 100)) {
            if (!session.is_running()) break;
            continue;
        }
        switch (ev.kind) {
            case Event::Kind::TextDelta:
                reply += ev.text;
                break;
            case Event::Kind::CommandResult:
                if (!reply.empty()) reply += "\n";
                reply += ev.text;
                break;
            case Event::Kind::Error:
                turn_error = ev.text;
                break;
            case Event::Kind::PermissionRequest:
                if (ev.permission_reply) {
                    ev.permission_reply->set_value(tool_is_read_only(ev.name) ? Decision::Allow
                                                                                : Decision::Deny);
                }
                break;
            case Event::Kind::Done:
                done = true;
                cancelled = (ev.text == "cancelled");
                break;
            default:
                break;
        }
        // Publish incremental progress so polls see the reply growing. A
        // cancel request from POST .../cancel is applied here after the
        // initial explicit send_prompt generation, so an immediate cancel
        // cannot be lost in the start-up window. Any future pop-derived
        // cascade must use send_prompt_automatic instead.
        {
            std::lock_guard<std::mutex> lock(g_turns_mu);
            auto& rec = g_turns[thread_id];
            rec.reply = reply;
            rec.error = turn_error;
            if (rec.cancel_requested && !cancel_sent) {
                cancel_sent = true;
                session.cancel();
            }
        }
    }
    session.wait_idle();
    std::lock_guard<std::mutex> lock(g_turns_mu);
    auto& rec = g_turns[thread_id];
    rec.reply = reply;
    rec.error = turn_error.empty() && !done ? "turn timed out" : turn_error;
    rec.running = false;
    rec.done = true;
    rec.cancelled = cancelled;
    rec.finished_ms = now_ms();
}

// ---------------------------------------------------------------------------
// Queued follow-up management over HTTP — the counterpart of the MCP queue_*
// tools (b8c4fa3). Mutations travel through the <id>.queue command file while
// a turn runs (the owning app applies them at its next round boundary or
// queue access); when the thread is idle they are applied to the saved meta
// immediately (applier of last resort) so edits materialize with no app open.
// ---------------------------------------------------------------------------

// Effective queue for listing/validation: the persisted queue with pending
// command-file ops applied in file order (read-only preview).
std::vector<std::string> queue_effective_view(SessionStore& store, const std::string& id, bool& running,
                                              size_t& pending_count) {
    auto meta = store.load_meta(id);
    std::vector<QueuedTurn> entries = meta.ok ? meta.value().queue : std::vector<QueuedTurn>{};
    running = session_turn_active(id);
    const std::vector<QueueCommand> pending = peek_queue_commands(id);
    pending_count = pending.size();
    if (!pending.empty()) (void)apply_queue_commands(entries, pending, running);
    std::vector<std::string> queue;
    queue.reserve(entries.size());
    for (const auto& turn : entries) queue.push_back(turn.text);
    return queue;
}

// Posts one command; when no turn is running, consumes everything pending and
// applies it to the saved meta now. Fills `out`; returns "" on success or an
// error message.
std::string queue_post_or_apply(SessionStore& store, const std::string& id, const QueueCommand& cmd,
                                const std::string& confirm, Json& out) {
    if (!post_queue_command(id, cmd))
        return "could not write the queue command file for thread " + id.substr(0, 8);
    out["ok"] = true;
    if (session_turn_active(id)) {
        out["mode"] = "posted";
        out["detail"] = confirm +
                        " (turn running: the owning app applies pending queue commands at its next round boundary or queue access)";
        return "";
    }
    auto meta = store.load_meta(id);
    if (!meta.ok) return meta.err;
    const std::vector<QueueCommand> commands = consume_queue_commands(id);
    auto queue = meta.value().queue;
    QueueApplyResult applied = apply_queue_commands(queue, commands, /*turn_running=*/false);
    if (applied.changed) {
        meta.value().queue = std::move(queue);
        meta.value().updated = now_ms();
        auto saved = store.save_meta(meta.value());
        if (!saved.ok) return saved.err;
    }
    out["mode"] = "applied";
    out["detail"] = confirm + " (no turn running; applied to the saved thread now)";
    Json outcomes = Json::array();
    for (const auto& o : applied.outcomes) {
        Json oj = Json::object();
        oj["op"] = o.op;
        oj["ok"] = o.ok;
        oj["detail"] = o.detail;
        outcomes.push_back(std::move(oj));
    }
    out["outcomes"] = std::move(outcomes);
    return "";
}

// POST /api/hooks/fire/<secret> handler — secret-in-URL auth, called before
// the master/guest check so external services can fire without the master
// token. Returns {ok, hook_id, status: "started"}; the run_id lands in the
// hook record's last_run_id once the detached worker finishes (poll
// GET /api/hooks or GET /api/workflows/runs).
void handle_hook_fire(Connection& conn, const Config& cfg, const std::string& secret) {
    const auto hook = find_hook_by_secret(secret);
    if (!hook.has_value()) {
        // 404 whether the secret is wrong or unknown — never reveal existence.
        send_json(conn, 404, "{\"error\":\"not found\"}");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_hooks_mu);
        if (!g_hook_in_flight.insert(hook->id).second) {
            send_json(conn, 409, "{\"error\":\"a run is already in flight for this hook\"}");
            return;
        }
    }
    std::thread([hook_id = hook->id, cfg]() { hook_fire_worker(hook_id, cfg); }).detach();
    Json root = Json::object();
    root["ok"] = true;
    root["hook_id"] = hook->id;
    root["status"] = "started";
    send_json(conn, 200, root.dump());
}

void handle_connection(Connection& conn, const Config& cfg, const std::string& token) {
    Request req;
    if (!read_request(conn, req)) {
        conn.close();
        return;
    }
    // Webhook fire: the secret in the URL path is the credential. Handled
    // before the master/guest auth so external services can fire hooks
    // without holding the master token. Wrong method -> 405; wrong or
    // unknown secret -> 404 (never reveal existence).
    if (req.path.rfind("/api/hooks/fire/", 0) == 0) {
        if (req.method != "POST") {
            send_json(conn, 405, "{\"error\":\"method or route not allowed\"}");
        } else {
            handle_hook_fire(conn, cfg, req.path.substr(std::string("/api/hooks/fire/").size()));
        }
        conn.close();
        return;
    }
    // Auth: the master token grants everything; a valid guest link grants
    // read-only GET access to its own thread only.
    const bool master = token_ok(req, token);
    std::optional<GuestLink> guest;
    if (!master) {
        guest = find_guest_link(presented_token(req));
    }
    if (!master && !guest.has_value()) {
        send_json(conn, 401, "{\"error\":\"unauthorized\"}");
        conn.close();
        return;
    }
    const auto forbid_guest = [&]() {
        send_json(conn, 403, "{\"error\":\"guest links are read-only for one thread\"}");
        conn.close();
    };

    SessionStore store;
    if (req.method == "GET" && (req.path == "/" || req.path == "/index.html")) {
        // Embedded single-page UI; the token arrives via the banner URL's
        // ?token= and the page sends it as a Bearer header on every call.
        send_html(conn, 200, web_ui_html());
    } else if (req.method == "GET" && req.path == "/api/health") {
        send_json(conn, 200, "{\"ok\":true}");
    } else if (req.method == "GET" && req.path == "/api/threads") {
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        auto metas = store.list_metas(true);
        if (!metas.ok) {
            send_json(conn, 500, "{\"error\":" + json_string(metas.err) + "}");
        } else {
            Json arr = Json::array();
            for (const SessionMeta& m : metas.value()) arr.push_back(m.to_json());
            Json root = Json::object();
            root["threads"] = std::move(arr);
            send_json(conn, 200, root.dump());
        }
    } else if (req.method == "GET" && req.path.rfind("/api/threads/", 0) == 0 &&
               req.path.size() > std::string("/api/threads/").size() + 5 &&
               req.path.compare(req.path.size() - 5, 5, "/turn") == 0) {
        // Poll the state of an API-started turn (registry) plus any turn
        // running on this thread from another process (marker file).
        const std::string id_arg = req.path.substr(std::string("/api/threads/").size(),
                                                   req.path.size() - std::string("/api/threads/").size() - 5);
        auto resolved = store.resolve_id(id_arg);
        if (!resolved.ok) {
            send_json(conn, 404, "{\"error\":" + json_string(resolved.err) + "}");
        } else if (guest.has_value() && guest->thread_id != resolved.value()) {
            send_json(conn, 403, "{\"error\":\"guest link covers a different thread\"}");
        } else {
            TurnRecord rec;
            bool known = false;
            {
                std::lock_guard<std::mutex> lock(g_turns_mu);
                const auto it = g_turns.find(resolved.value());
                if (it != g_turns.end()) {
                    known = true;
                    rec = it->second;
                }
            }
            const bool marker = session_turn_active(resolved.value());
            Json root = Json::object();
            root["known"] = known;
            root["running"] = (known && rec.running) || marker;
            root["done"] = known && rec.done;
            root["cancelled"] = known && rec.cancelled;
            root["reply"] = rec.reply;
            root["error"] = rec.error;
            root["started_ms"] = static_cast<int64_t>(rec.started_ms);
            root["finished_ms"] = static_cast<int64_t>(rec.finished_ms);
            send_json(conn, 200, root.dump());
        }
    } else if (req.path.rfind("/api/threads/", 0) == 0 &&
               req.path.find("/queue", std::string("/api/threads/").size()) != std::string::npos) {
        // Queued follow-up management (master token only) — HTTP counterpart
        // of the MCP queue_* tools. Routes:
        //   GET    /api/threads/<id>/queue              list (persisted + pending preview)
        //   POST   /api/threads/<id>/queue {"text"}     add a follow-up
        //   DELETE /api/threads/<id>/queue              clear
        //   PATCH  /api/threads/<id>/queue/<n> {"text"} edit item n (1-based)
        //   DELETE /api/threads/<id>/queue/<n>          remove item n (1-based)
        //   POST   /api/threads/<id>/queue/steer {"text"}|{"index":n}  steer / promote
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        const std::string rest = req.path.substr(std::string("/api/threads/").size());
        const size_t qpos = rest.find("/queue");
        const std::string id_arg = rest.substr(0, qpos);
        const std::string sub = rest.substr(qpos + std::string("/queue").size());
        auto resolved = store.resolve_id(id_arg);
        if (!resolved.ok) {
            send_json(conn, 404, "{\"error\":" + json_string(resolved.err) + "}");
            conn.close();
            return;
        }
        const std::string id = resolved.value();
        bool running = false;
        size_t pending_count = 0;
        const std::vector<std::string> effective = queue_effective_view(store, id, running, pending_count);
        const auto method_not_allowed = [&]() {
            send_json(conn, 405, "{\"error\":\"method or route not allowed\"}");
            conn.close();
        };
        const auto bad_request = [&](const std::string& msg) {
            send_json(conn, 400, "{\"error\":" + json_string(msg) + "}");
            conn.close();
        };
        if (sub.empty() && req.method == "GET") {
            Json root = Json::object();
            root["thread"] = id;
            root["running"] = running;
            root["pending_commands"] = static_cast<int64_t>(pending_count);
            Json arr = Json::array();
            for (const auto& text : effective) arr.push_back(Json(text));
            root["queue"] = std::move(arr);
            send_json(conn, 200, root.dump());
        } else if (sub.empty() && req.method == "POST") {
            std::string error;
            const auto body = Json::parse(req.body, &error);
            const std::string text = body.has_value() ? body->get_str("text") : "";
            if (text.empty()) {
                bad_request("missing 'text'");
                return;
            }
            Json out = Json::object();
            const std::string err = queue_post_or_apply(store, id, QueueCommand{"add", 0, text},
                                                        "queued follow-up added to thread " + id.substr(0, 8), out);
            if (!err.empty()) {
                send_json(conn, 500, "{\"error\":" + json_string(err) + "}");
            } else {
                send_json(conn, 200, out.dump());
            }
        } else if (sub.empty() && req.method == "DELETE") {
            Json out = Json::object();
            const std::string err = queue_post_or_apply(store, id, QueueCommand{"clear", 0, ""},
                                                        "queue cleared on thread " + id.substr(0, 8), out);
            if (!err.empty()) {
                send_json(conn, 500, "{\"error\":" + json_string(err) + "}");
            } else {
                send_json(conn, 200, out.dump());
            }
        } else if (sub == "/steer" && req.method == "POST") {
            std::string error;
            const auto body = Json::parse(req.body, &error);
            const std::string text = body.has_value() ? body->get_str("text") : "";
            const int64_t n = body.has_value() ? body->get_int("index", 0) : 0;
            if (!text.empty() && n != 0) {
                bad_request("pass either 'text' or 'index', not both");
                return;
            }
            if (text.empty() && n == 0) {
                bad_request("missing 'text' (inject a new instruction) or 'index' (promote a queued item, 1-based)");
                return;
            }
            Json out = Json::object();
            std::string err;
            if (!text.empty()) {
                err = queue_post_or_apply(store, id, QueueCommand{"steer", 0, text},
                                          "steer posted for thread " + id.substr(0, 8), out);
            } else {
                if (n < 1 || static_cast<size_t>(n) > effective.size()) {
                    bad_request("item " + std::to_string(n) + " out of range (queue has " +
                                std::to_string(effective.size()) + " item(s))");
                    return;
                }
                err = queue_post_or_apply(store, id, QueueCommand{"steer_at", static_cast<size_t>(n - 1), ""},
                                          "queued item " + std::to_string(n) + " promoted to steer on thread " +
                                              id.substr(0, 8),
                                          out);
            }
            if (!err.empty()) {
                send_json(conn, 500, "{\"error\":" + json_string(err) + "}");
            } else {
                send_json(conn, 200, out.dump());
            }
        } else if (sub.size() > 1 && sub.size() <= 12 && sub[0] == '/' &&
                   sub.find_first_not_of("0123456789", 1) == std::string::npos) {
            // /<n> — item index, 1-based as listed by GET .../queue.
            const int64_t n = std::stoll(sub.substr(1));
            if (n < 1 || static_cast<size_t>(n) > effective.size()) {
                bad_request("item " + std::to_string(n) + " out of range (queue has " +
                            std::to_string(effective.size()) + " item(s))");
                return;
            }
            if (req.method == "DELETE") {
                Json out = Json::object();
                const std::string err = queue_post_or_apply(store, id,
                                                            QueueCommand{"remove", static_cast<size_t>(n - 1), ""},
                                                            "queue item " + std::to_string(n) + " removed from thread " +
                                                                id.substr(0, 8),
                                                            out);
                if (!err.empty()) {
                    send_json(conn, 500, "{\"error\":" + json_string(err) + "}");
                } else {
                    send_json(conn, 200, out.dump());
                }
            } else if (req.method == "PATCH") {
                std::string error;
                const auto body = Json::parse(req.body, &error);
                const std::string text = body.has_value() ? body->get_str("text") : "";
                if (text.empty()) {
                    bad_request("missing 'text'");
                    return;
                }
                Json out = Json::object();
                const std::string err = queue_post_or_apply(store, id,
                                                            QueueCommand{"edit", static_cast<size_t>(n - 1), text},
                                                            "queue item " + std::to_string(n) + " updated on thread " +
                                                                id.substr(0, 8),
                                                            out);
                if (!err.empty()) {
                    send_json(conn, 500, "{\"error\":" + json_string(err) + "}");
                } else {
                    send_json(conn, 200, out.dump());
                }
            } else {
                method_not_allowed();
            }
        } else if (!sub.empty()) {
            send_json(conn, 404, "{\"error\":\"unknown queue route\"}");
            conn.close();
        } else {
            method_not_allowed();
        }
    } else if (req.method == "GET" && req.path.rfind("/api/threads/", 0) == 0) {
        const std::string id_arg = req.path.substr(std::string("/api/threads/").size());
        auto resolved = store.resolve_id(id_arg);
        if (!resolved.ok) {
            send_json(conn, 404, "{\"error\":" + json_string(resolved.err) + "}");
        } else if (guest.has_value() && guest->thread_id != resolved.value()) {
            send_json(conn, 403, "{\"error\":\"guest link covers a different thread\"}");
        } else {
            auto full = store.load_full(resolved.value());
            if (!full.ok) {
                send_json(conn, 404, "{\"error\":" + json_string(full.err) + "}");
            } else {
                Json root = Json::object();
                root["meta"] = full.value().meta.to_json();
                Json msgs = Json::array();
                for (const Message& m : full.value().messages) msgs.push_back(m.to_json());
                root["messages"] = std::move(msgs);
                send_json(conn, 200, root.dump());
            }
        }
    } else if (req.method == "POST" && req.path == "/api/threads") {
        // Create a thread (the web UI's + button). Master token only.
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        std::string error;
        const auto body = Json::parse(req.body, &error);
        std::filesystem::path cwd = std::filesystem::current_path();
        if (body.has_value()) {
            const std::string cwd_arg = body->get_str("cwd");
            if (!cwd_arg.empty()) cwd = cwd_arg;
        }
        SessionMeta meta = SessionMeta::create_new(cwd, cfg.model, "native");
        meta.mode = cfg.mode;
        auto saved = store.save_meta(meta);
        if (!saved.ok) {
            send_json(conn, 500, "{\"error\":" + json_string(saved.err) + "}");
        } else {
            send_json(conn, 200, meta.to_json().dump());
        }
    } else if (req.method == "POST" && req.path.rfind("/api/threads/", 0) == 0 &&
               req.path.size() > std::string("/api/threads/").size() + 7 &&
               req.path.compare(req.path.size() - 7, 7, "/cancel") == 0) {
        // Cooperative cancel for the running turn on this thread (the API
        // equivalent of MCP stop_thread). Master token only.
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        const std::string id_arg = req.path.substr(std::string("/api/threads/").size(),
                                                   req.path.size() - std::string("/api/threads/").size() - 7);
        auto resolved = store.resolve_id(id_arg);
        if (!resolved.ok) {
            send_json(conn, 404, "{\"error\":" + json_string(resolved.err) + "}");
            conn.close();
            return;
        }
        const bool running = turn_running(resolved.value());
        if (running) {
            // The cancel file covers turns in other processes; the registry
            // flag lets this process's async pump apply it after send_prompt.
            // Set the local fail-closed flag even when publication fails, but
            // never report that the cross-process request was delivered.
            auto delivery = request_turn_cancel(resolved.value());
            {
                std::lock_guard<std::mutex> lock(g_turns_mu);
                auto it = g_turns.find(resolved.value());
                if (it != g_turns.end()) it->second.cancel_requested = true;
            }
            if (!delivery) {
                Json root = Json::object();
                root["cancel_requested"] = false;
                root["running"] = running;
                root["error"] = "unable to deliver cancellation: " + delivery.err;
                send_json(conn, 503, root.dump());
                conn.close();
                return;
            }
        }
        Json root = Json::object();
        root["cancel_requested"] = running;
        root["running"] = running;
        send_json(conn, 200, root.dump());
    } else if (req.method == "POST" && req.path.rfind("/api/threads/", 0) == 0 &&
               req.path.size() > std::string("/api/threads/").size() &&
               req.path.compare(req.path.size() - 7, 7, "/prompt") == 0) {
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        const std::string id_arg = req.path.substr(std::string("/api/threads/").size(),
                                                   req.path.size() - std::string("/api/threads/").size() - 7);
        auto resolved = store.resolve_id(id_arg);
        if (!resolved.ok) {
            send_json(conn, 404, "{\"error\":" + json_string(resolved.err) + "}");
            conn.close();
            return;
        }
        auto meta = store.load_meta(resolved.value());
        if (!meta.ok) {
            send_json(conn, 404, "{\"error\":" + json_string(meta.err) + "}");
            conn.close();
            return;
        }
        std::string error;
        const auto body = Json::parse(req.body, &error);
        const std::string text = body.has_value() ? body->get_str("text") : "";
        if (text.empty()) {
            send_json(conn, 400, "{\"error\":\"missing 'text'\"}");
            conn.close();
            return;
        }
        // Streaming is opt-in: {"stream": true} in the body or ?stream=1.
        // The event frames mirror the headless --json NDJSON shapes.
        const bool stream = query_param(req.query, "stream") == "1" ||
                            (body.has_value() && body->get_bool("stream", false));
        // Async is opt-in too: ?async=1 or {"async": true} starts the turn on
        // a detached thread and returns immediately; GET .../turn polls it.
        const bool async_mode = query_param(req.query, "async") == "1" ||
                                (body.has_value() && body->get_bool("async", false));
        if (turn_running(resolved.value())) {
            send_json(conn, 409, "{\"error\":\"a turn is already running on this thread\"}");
            conn.close();
            return;
        }
        if (async_mode) {
            {
                std::lock_guard<std::mutex> lock(g_turns_mu);
                TurnRecord rec;
                rec.running = true;
                rec.started_ms = now_ms();
                g_turns[resolved.value()] = rec;
            }
            std::thread([cfg, meta = meta.value(), thread_id = resolved.value(), text]() {
                async_turn_main(cfg, meta, thread_id, text);
            }).detach();
            Json root = Json::object();
            root["started"] = true;
            root["thread"] = resolved.value();
            send_json(conn, 200, root.dump());
            conn.close();
            return;
        }
        auto store_shared = std::make_shared<SessionStore>();
        AgentSession session(cfg, meta.value(), store_shared);
        auto started = session.send_prompt(text);
        if (!started.ok) {
            send_json(conn, 500, "{\"error\":" + json_string(started.err) + "}");
            conn.close();
            return;
        }
        if (stream) send_sse_headers(conn);
        std::string reply;
        std::string turn_error;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kTurnTimeoutSeconds);
        bool done = false;
        while (!done && std::chrono::steady_clock::now() < deadline) {
            Event ev;
            if (!session.events().wait_pop(ev, 100)) {
                if (!session.is_running()) break;
                continue;
            }
            switch (ev.kind) {
                case Event::Kind::TextDelta:
                    reply += ev.text;
                    if (stream) send_sse(conn, json_obj({{"type", "text"}, {"text", ev.text}}));
                    break;
                case Event::Kind::ThinkingDelta:
                    if (stream) send_sse(conn, json_obj({{"type", "thinking"}, {"text", ev.text}}));
                    break;
                case Event::Kind::ToolStart:
                    if (stream) {
                        send_sse(conn, json_obj({{"type", "tool_start"},
                                               {"id", ev.id},
                                               {"name", ev.name},
                                               {"input", ev.input}}));
                    }
                    break;
                case Event::Kind::ToolEnd:
                    if (stream) {
                        send_sse(conn, json_obj({{"type", "tool_end"},
                                               {"id", ev.id},
                                               {"name", ev.name},
                                               {"is_error", ev.is_error},
                                               {"output", ev.text}}));
                    }
                    break;
                case Event::Kind::CommandResult:
                    if (!reply.empty()) reply += "\n";
                    reply += ev.text;
                    if (stream) send_sse(conn, json_obj({{"type", "command"}, {"text", ev.text}}));
                    break;
                case Event::Kind::Error:
                    turn_error = ev.text;
                    if (stream) send_sse(conn, json_obj({{"type", "error"}, {"message", ev.text}}));
                    break;
                case Event::Kind::PermissionRequest: {
                    const Decision d = tool_is_read_only(ev.name) ? Decision::Allow : Decision::Deny;
                    if (ev.permission_reply) ev.permission_reply->set_value(d);
                    if (stream) {
                        send_sse(conn, json_obj({{"type", "permission"},
                                               {"id", ev.id},
                                               {"name", ev.name},
                                               {"summary", ev.text},
                                               {"decision", decision_str(d)}}));
                    }
                    break;
                }
                case Event::Kind::UsageUpdate:
                    if (stream) {
                        send_sse(conn, json_obj({{"type", "usage"},
                                               {"input", static_cast<int64_t>(ev.usage.input)},
                                               {"output", static_cast<int64_t>(ev.usage.output)},
                                               {"cache_read", static_cast<int64_t>(ev.usage.cache_read)},
                                               {"cache_write", static_cast<int64_t>(ev.usage.cache_write)}}));
                    }
                    break;
                case Event::Kind::Done:
                    done = true;
                    break;
                default:
                    break;
            }
        }
        session.wait_idle();
        if (stream) {
            if (!done) {
                send_sse(conn, json_obj({{"type", "error"}, {"message", "turn timed out"}}));
            }
            send_sse(conn, json_obj({{"type", "done"}}));
            send_all(conn, "data: [DONE]\n\n");
        } else {
            Json root = Json::object();
            root["reply"] = reply;
            root["error"] = turn_error;
            root["done"] = done;
            send_json(conn, 200, root.dump());
        }
    } else if (req.method == "POST" && req.path == "/api/orchestrations") {
        // Launch an orchestration run: {"type":"pipeline"|"fanout","goal":"..."}.
        // pipeline = Planner -> Worker -> Reviewer; fanout = parallel candidates
        // + synthesizer. Master token only.
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        std::string error;
        const auto body = Json::parse(req.body, &error);
        const std::string type = body.has_value() ? body->get_str("type") : "";
        const std::string goal = body.has_value() ? body->get_str("goal") : "";
        if (type != "pipeline" && type != "fanout") {
            send_json(conn, 400, "{\"error\":\"'type' must be \\\"pipeline\\\" or \\\"fanout\\\"\"}");
            conn.close();
            return;
        }
        if (goal.empty()) {
            send_json(conn, 400, "{\"error\":\"missing 'goal'\"}");
            conn.close();
            return;
        }
        OrchestrationPlan plan;
        if (type == "pipeline") {
            plan = OrchestrationPlan::make_pipeline(std::filesystem::current_path(), goal,
                                                    cfg.model, cfg.model, cfg.model);
        } else {
            // Same backend pairing as AppState::launch_fanout_orchestration:
            // available+enabled backends up to 3, else fall back to native with
            // the subagent model for the second candidate.
            std::vector<std::pair<std::string, std::string>> pairs;
            for (const auto& b : cfg.backends) {
                if (b.available && b.enabled && pairs.size() < 3) {
                    pairs.push_back({b.name, cfg.model});
                }
            }
            if (pairs.size() < 2) {
                pairs.clear();
                pairs.push_back({"native", cfg.model});
                pairs.push_back({"native", cfg.subagent_model.value_or(cfg.model)});
            }
            plan = OrchestrationPlan::make_fanout(std::filesystem::current_path(), goal, pairs);
        }
        std::string run_id;
        {
            std::lock_guard<std::mutex> lock(g_orch_mu);
            run_id = orchestrator_locked(cfg).start_async(plan);
        }
        Json root = Json::object();
        root["run_id"] = run_id;
        root["type"] = type;
        root["goal"] = goal;
        send_json(conn, 200, root.dump());
    } else if (req.method == "GET" && req.path == "/api/orchestrations") {
        // List all orchestration runs, newest first (list_runs sorts by
        // created_at descending). Master token only.
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        std::vector<OrchestrationRun> runs;
        {
            std::lock_guard<std::mutex> lock(g_orch_mu);
            runs = orchestrator_locked(cfg).list_runs();
        }
        Json arr = Json::array();
        for (const OrchestrationRun& r : runs) arr.push_back(r.to_json());
        Json root = Json::object();
        root["runs"] = std::move(arr);
        send_json(conn, 200, root.dump());
    } else if (req.method == "POST" && req.path.rfind("/api/orchestrations/", 0) == 0 &&
               req.path.size() > std::string("/api/orchestrations/").size() + 7 &&
               req.path.compare(req.path.size() - 7, 7, "/cancel") == 0) {
        // Cooperatively cancel an orchestration run. Master token only.
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        const std::string run_id = req.path.substr(std::string("/api/orchestrations/").size(),
                                                   req.path.size() - std::string("/api/orchestrations/").size() - 7);
        bool known = false;
        {
            std::lock_guard<std::mutex> lock(g_orch_mu);
            Orchestrator& orch = orchestrator_locked(cfg);
            known = orch.get_run(run_id).has_value();
            if (known) orch.cancel_run(run_id);
        }
        if (!known) {
            send_json(conn, 404, "{\"error\":\"unknown orchestration run\"}");
            conn.close();
            return;
        }
        Json root = Json::object();
        root["cancel_requested"] = true;
        root["run_id"] = run_id;
        send_json(conn, 200, root.dump());
    } else if (req.method == "GET" && req.path.rfind("/api/orchestrations/", 0) == 0) {
        // Fetch a single orchestration run by id. Master token only.
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        const std::string run_id = req.path.substr(std::string("/api/orchestrations/").size());
        std::optional<OrchestrationRun> run;
        {
            std::lock_guard<std::mutex> lock(g_orch_mu);
            run = orchestrator_locked(cfg).get_run(run_id);
        }
        if (!run.has_value()) {
            send_json(conn, 404, "{\"error\":\"unknown orchestration run\"}");
        } else {
            send_json(conn, 200, run->to_json().dump());
        }
    } else if (req.method == "GET" && req.path == "/api/workflows/runs") {
        // List persisted workflow run records, newest first (master only).
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        auto runs = list_workflow_runs();
        if (!runs.ok) {
            send_json(conn, 500, "{\"error\":" + json_string(runs.err) + "}");
        } else {
            Json arr = Json::array();
            size_t n = 0;
            for (const auto& r : runs.value()) {
                if (n++ >= 50) break;
                arr.push_back(r.to_json());
            }
            Json root = Json::object();
            root["runs"] = std::move(arr);
            send_json(conn, 200, root.dump());
        }
    } else if (req.method == "GET" && req.path.rfind("/api/workflows/runs/", 0) == 0) {
        // One run record by id or unambiguous prefix (master only).
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        const std::string id_arg = req.path.substr(std::string("/api/workflows/runs/").size());
        auto rec = load_workflow_run(id_arg);
        if (!rec.ok) {
            send_json(conn, 404, "{\"error\":" + json_string(rec.err) + "}");
        } else {
            send_json(conn, 200, rec.value().to_json().dump());
        }
    } else if (req.method == "POST" && req.path == "/api/workflows/run") {
        // Trigger a workflow run over HTTP: {"file": "<absolute path>"}.
        // Executes synchronously (like POST .../prompt without async=1) and
        // persists the run record with trigger "api"; the response carries the
        // record, whose status field is "completed" | "failed" | "cancelled".
        // Master token only; the file path is taken as given (local API).
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        std::string error;
        const auto body = Json::parse(req.body, &error);
        const std::string file = body.has_value() ? body->get_str("file") : "";
        if (file.empty()) {
            send_json(conn, 400, "{\"error\":\"missing 'file' (absolute path to a workflow JSON/TOML)\"}");
            conn.close();
            return;
        }
        const auto wf = load_workflow_file(file);
        if (!wf.ok) {
            send_json(conn, 400, "{\"error\":" + json_string(wf.err) + "}");
            conn.close();
            return;
        }
        auto rec = execute_workflow_persisted(wf.value(), file, cfg, nullptr, nullptr, "api", "");
        if (!rec.ok) {
            send_json(conn, 500, "{\"error\":" + json_string(rec.err) + "}");
        } else {
            send_json(conn, 200, rec.value().to_json().dump());
        }
    } else if (req.method == "GET" && req.path == "/api/workflows/approvals") {
        // Pending human-approval questions, longest-waiting first (master only).
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        auto pending = list_pending_approvals();
        if (!pending.ok) {
            send_json(conn, 500, "{\"error\":" + json_string(pending.err) + "}");
        } else {
            Json arr = Json::array();
            for (const auto& r : pending.value()) arr.push_back(r.to_json());
            Json root = Json::object();
            root["approvals"] = std::move(arr);
            send_json(conn, 200, root.dump());
        }
    } else if (req.method == "POST" && req.path.rfind("/api/workflows/runs/", 0) == 0 &&
               (req.path.size() > 8 && (req.path.compare(req.path.size() - 8, 8, "/approve") == 0 ||
                                        req.path.compare(req.path.size() - 7, 7, "/cancel") == 0))) {
        // Answer or withdraw a waiting approval (master only):
        //   POST /api/workflows/runs/<id>/approve {"approve": true|false, "reason": "..."}
        //   POST /api/workflows/runs/<id>/approve {"choice": "<value>", "reason": "..."}
        //       (object-form gates; exactly one of approve/choice is required)
        //   POST /api/workflows/runs/<id>/cancel  {"reason": "..."}
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        const bool is_approve = req.path.compare(req.path.size() - 8, 8, "/approve") == 0;
        const size_t suffix = is_approve ? 8 : 7;
        const std::string id_arg = req.path.substr(std::string("/api/workflows/runs/").size(),
                                                   req.path.size() - std::string("/api/workflows/runs/").size() - suffix);
        auto existing = load_workflow_run(id_arg);
        if (!existing.ok) {
            send_json(conn, 404, "{\"error\":" + json_string(existing.err) + "}");
            conn.close();
            return;
        }
        std::string error;
        const auto body = Json::parse(req.body, &error);
        const std::string reason = body.has_value() ? body->get_str("reason") : "";
        Result<WorkflowRunRecord> result;
        if (is_approve) {
            const bool has_approve = body.has_value() && body->contains("approve");
            const bool has_choice = body.has_value() && body->contains("choice");
            if (has_approve == has_choice) {
                // Exactly one answer mode is required — never default a missing
                // flag to a rejection (fail closed, like the MCP tool).
                send_json(conn, 400,
                          "{\"error\":\"provide exactly one of 'approve' (bool) or 'choice' (string)\"}");
                conn.close();
                return;
            }
            result = has_choice
                ? answer_workflow_approval_choice(id_arg, body->get_str("choice"), reason, cfg, nullptr)
                : answer_workflow_approval(id_arg, body->get_bool("approve", false), reason, cfg, nullptr);
        } else {
            result = cancel_workflow_run(id_arg, reason);
        }
        if (!result.ok) {
            // State errors (not waiting, incompatible file edit) are conflicts.
            send_json(conn, 409, "{\"error\":" + json_string(result.err) + "}");
        } else {
            send_json(conn, 200, result.value().to_json().dump());
        }
    } else if (req.method == "POST" && req.path == "/api/hooks") {
        // Register a webhook trigger: {"workflow_file": "<abs path>", "secret": "..."}
        // (secret optional; auto-generated when omitted). Returns {id, secret}
        // once — the secret is never returned again (GET /api/hooks omits it).
        // Master token only.
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        std::string error;
        const auto body = Json::parse(req.body, &error);
        const std::string file = body.has_value() ? body->get_str("workflow_file") : "";
        if (file.empty()) {
            send_json(conn, 400, "{\"error\":\"missing 'workflow_file' (absolute path to a workflow JSON/TOML)\"}");
            conn.close();
            return;
        }
        // Validate the workflow file parses before registering.
        const auto wf = load_workflow_file(file);
        if (!wf.ok) {
            send_json(conn, 400, "{\"error\":" + json_string(wf.err) + "}");
            conn.close();
            return;
        }
        HookRecord rec;
        rec.id = "wfhook-" + crypto::random_hex(8);
        const std::string secret_arg = body.has_value() ? body->get_str("secret") : "";
        rec.secret = secret_arg.empty() ? crypto::random_hex(24) : secret_arg;
        rec.workflow_file = file;
        rec.created_at = now_ms();
        const auto saved = save_hook_record(rec);
        if (!saved.ok) {
            send_json(conn, 500, "{\"error\":" + json_string(saved.err) + "}");
        } else {
            Json root = Json::object();
            root["id"] = rec.id;
            root["secret"] = rec.secret;
            root["workflow_file"] = rec.workflow_file;
            send_json(conn, 200, root.dump());
        }
    } else if (req.method == "GET" && req.path == "/api/hooks") {
        // List registered hooks WITHOUT secrets (master only).
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        auto hooks = list_hook_records();
        if (!hooks.ok) {
            send_json(conn, 500, "{\"error\":" + json_string(hooks.err) + "}");
        } else {
            Json arr = Json::array();
            for (const auto& h : hooks.value()) arr.push_back(h.to_json_public());
            Json root = Json::object();
            root["hooks"] = std::move(arr);
            send_json(conn, 200, root.dump());
        }
    } else if (req.method == "DELETE" && req.path.rfind("/api/hooks/", 0) == 0) {
        // Delete a hook registration by id (master only).
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        const std::string id = req.path.substr(std::string("/api/hooks/").size());
        if (id.empty() || id.find('/') != std::string::npos) {
            send_json(conn, 400, "{\"error\":\"missing or invalid hook id\"}");
            conn.close();
            return;
        }
        const fs::path path = workflow_webhooks_dir() / (id + ".json");
        std::error_code ec;
        if (!fs::exists(path, ec)) {
            send_json(conn, 404, "{\"error\":\"unknown hook\"}");
        } else {
            fs::remove(path, ec);
            if (ec) {
                send_json(conn, 500, "{\"error\":" + json_string(ec.message()) + "}");
            } else {
                send_json(conn, 200, "{\"ok\":true}");
            }
        }
    } else if (req.path.rfind("/api/", 0) == 0) {
        send_json(conn, 405, "{\"error\":\"method or route not allowed\"}");
    } else {
        send_json(conn, 404, "{\"error\":\"not found\"}");
    }
    conn.close();
}

// Kept for the existing in-process socketpair tests and for plain callers.
// New accept workers use the Connection overload so they can supply TLS.
void handle_connection(int fd, const Config& cfg, const std::string& token) {
    Connection conn(fd);
    handle_connection(conn, cfg, token);
}

int usage_serve() {
    std::fprintf(stderr, "usage: greencode-cli serve [--port N] [--rotate] "
                         "[--tls-cert PATH --tls-key PATH]\n"
                         "serves a token-authenticated JSON API on 127.0.0.1\n"
                         "TLS is enabled only when both paths are supplied; "
                         "GREENCODE_TLS_CERT/GREENCODE_TLS_KEY are also accepted\n");
    return 2;
}
}  // namespace

int run_serve(const CliOptions& opts, const Config& cfg) {
#ifdef SIGPIPE
    // OpenSSL writes during handshake, response, and SSL_shutdown can all
    // raise SIGPIPE after a peer RST. Never let an unauthenticated client
    // terminate the whole serve process.
    (void)std::signal(SIGPIPE, SIG_IGN);
#endif

    service::ServeTlsOptions local_tls;
    std::string tls_option_error;
    if (!service::parse_serve_tls_options(opts.sub_args, local_tls, tls_option_error)) {
        std::fprintf(stderr, "serve: %s\n", tls_option_error.c_str());
        return usage_serve();
    }

    service::ServeTlsOptions tls_options = service::serve_tls_options_from_env();
    if (!local_tls.cert_file.empty()) tls_options.cert_file = local_tls.cert_file;
    if (!local_tls.key_file.empty()) tls_options.key_file = local_tls.key_file;

    const uint16_t port = opts.serve_port;
    if (port == 0) return usage_serve();

    const bool use_tls = service::serve_tls_requested(tls_options);
    if (use_tls && !service::serve_tls_complete(tls_options)) {
        std::fprintf(stderr,
                     "serve: TLS requires both certificate and key; supply --tls-cert and --tls-key "
                     "or GREENCODE_TLS_CERT and GREENCODE_TLS_KEY\n");
        return 2;
    }

    std::shared_ptr<tls::Context> tls_context;
    auto handshake_log = std::make_shared<ThrottledLog>();
    if (use_tls) {
        tls_context = std::make_shared<tls::Context>();
        std::string tls_error;
        if (!tls_context->initialize(tls_options.cert_file, tls_options.key_file, tls_error)) {
            std::fprintf(stderr, "serve: %s\n", tls_error.c_str());
            return 1;
        }
    }

    const std::string token = load_or_create_token(opts.serve_rotate);

    const int server = ::socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) {
        std::fprintf(stderr, "serve: socket failed: %s\n", std::strerror(errno));
        return 1;
    }
    int one = 1;
    ::setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(server, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::fprintf(stderr, "serve: bind failed on port %u: %s\n", port, std::strerror(errno));
        ::close(server);
        return 1;
    }
    if (::listen(server, 16) < 0) {
        std::fprintf(stderr, "serve: listen failed: %s\n", std::strerror(errno));
        ::close(server);
        return 1;
    }

    std::printf("greencode serve: %s://127.0.0.1:%u/?token=%s\n",
                use_tls ? "https" : "http", port, token.c_str());
    std::printf("Web UI: open the URL above in a browser.\n");
    if (use_tls) {
        std::printf("TLS: verify with curl --cacert <ca-cert>; use -k only for local self-signed testing.\n");
    }
    std::printf("API: GET /api/health | GET /api/threads | POST /api/threads | GET /api/threads/<id> | "
                "GET /api/threads/<id>/turn | POST /api/threads/<id>/prompt {\"text\":\"...\" "
                "(add \"stream\":true or ?stream=1 for SSE, \"async\":true or ?async=1 to start "
                "a background turn and poll /turn) | POST /api/threads/<id>/cancel\n");
    std::printf("Orchestrations: POST /api/orchestrations {\"type\":\"pipeline\"|\"fanout\",\"goal\":\"...\"} | "
                "GET /api/orchestrations | GET /api/orchestrations/<run_id> | "
                "POST /api/orchestrations/<run_id>/cancel\n");
    std::printf("Queue: GET /api/threads/<id>/queue | POST /api/threads/<id>/queue {\"text\"} | "
                "DELETE /api/threads/<id>/queue | PATCH|DELETE /api/threads/<id>/queue/<n> | "
                "POST /api/threads/<id>/queue/steer {\"text\"|\"index\"}\n");
    std::printf("Workflows: POST /api/workflows/run {\"file\":\"<abs path>\"} | "
                "GET /api/workflows/runs | GET /api/workflows/runs/<id> | "
                "GET /api/workflows/approvals | POST /api/workflows/runs/<id>/approve|cancel\n");
    std::printf("Webhooks: POST /api/hooks {\"workflow_file\":\"<abs path>\",\"secret\":\"...\"} | "
                "GET /api/hooks | DELETE /api/hooks/<id> | "
                "POST /api/hooks/fire/<secret> (secret auth, no token needed)\n");
    std::fflush(stdout);

    ThrottledLog accept_log;
    int accept_backoff_ms = kAcceptRetryInitialMs;
    for (;;) {
        const int client = ::accept(server, nullptr, nullptr);
        if (client < 0) {
            if (errno == EINTR) continue;
            if (errno == EMFILE || errno == ENFILE) {
                // Descriptor exhaustion is transient when handshake/read
                // deadlines reap workers. Never turn it into a server exit.
                accept_log.log(std::string("accept failed: ") + std::strerror(errno) +
                               "; retrying with bounded backoff");
                std::this_thread::sleep_for(std::chrono::milliseconds(accept_backoff_ms));
                accept_backoff_ms = std::min(accept_backoff_ms * 2, kAcceptRetryMaxMs);
                continue;
            }
            if (errno == ECONNABORTED) continue;
            accept_log.log(std::string("accept failed: ") + std::strerror(errno));
            break;
        }
        accept_backoff_ms = kAcceptRetryInitialMs;
        configure_accepted_socket(client);
        try {
            std::thread([client, cfg, token, tls_context, handshake_log]() {
                if (!tls_context) {
                    handle_connection(client, cfg, token);
                    return;
                }
                std::string tls_error;
                std::unique_ptr<tls::Session> session =
                    tls_context->accept(client, tls_error, kHandshakeTimeoutMs);
                if (!session) {
                    handshake_log->log(tls_error);
                    ::close(client);
                    return;
                }
                Connection conn(client, session.get());
                handle_connection(conn, cfg, token);
            }).detach();
        } catch (const std::exception& error) {
            // thread creation can fail under the same resource pressure as
            // accept. Drop only this connection and keep the listener alive.
            ::close(client);
            accept_log.log(std::string("could not start connection worker: ") + error.what());
            std::this_thread::sleep_for(std::chrono::milliseconds(accept_backoff_ms));
            accept_backoff_ms = std::min(accept_backoff_ms * 2, kAcceptRetryMaxMs);
        }
    }
    ::close(server);
    return 0;
}

}  // namespace greencode::cli
