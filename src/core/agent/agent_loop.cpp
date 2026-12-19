#include "greencode/core/agent.hpp"

#include "../tools/internal.hpp"

#include <chrono>
#include <map>
#include <thread>

namespace greencode {
namespace {

std::mutex active_backends_mutex;
std::map<const AgentSession*, std::shared_ptr<IBackend>> active_backends;

class ScopeGuard {
public:
    explicit ScopeGuard(std::function<void()> callback) : callback_(std::move(callback)) {}
    ~ScopeGuard() {
        if (callback_) {
            try {
                callback_();
            } catch (...) {
            }
        }
    }

private:
    std::function<void()> callback_;
};

class TurnFinalizer {
public:
    TurnFinalizer(std::atomic<bool>& running, EventQueue& events, const std::atomic<bool>& cancel,
                  std::shared_ptr<SessionStore> store, const std::string& session_id,
                  const std::string& turn_error, std::function<void()> on_running_false = {})
        : running_(running), events_(events), cancel_(cancel), store_(std::move(store)),
          session_id_(session_id), turn_error_(turn_error),
          on_running_false_(std::move(on_running_false)) {}
    ~TurnFinalizer() {
        // Best-effort transcript annotation for a failed turn: an assistant-role
        // message with empty content carrying the error text, so a dangling user
        // message still explains itself after a reload. Cancelled turns and turns
        // without a recorded error persist nothing. Runs before Done so a frontend
        // that reloads on Done already sees the annotation.
        if (store_ && !session_id_.empty() && !turn_error_.empty() &&
            !cancel_.load(std::memory_order_acquire)) {
            Message annotation;
            annotation.role = Role::Assistant;
            annotation.timestamp_ms = unix_time_ms();
            annotation.error = turn_error_;
            (void)store_->append_message(session_id_, annotation);
        }
        running_.store(false, std::memory_order_release);
        // Runs after running_ is cleared and before Done is pushed: sweeps any
        // steers that missed the turn's last drain point into durable queued
        // follow-ups (see run_turn_worker), so no steer is ever left dangling in
        // the memory-only steer queue.
        if (on_running_false_) {
            try {
                on_running_false_();
            } catch (...) {
            }
        }
        Event done;
        done.kind = Event::Kind::Done;
        if (cancel_.load(std::memory_order_acquire)) done.text = "cancelled";
        events_.push(std::move(done));
    }

private:
    std::atomic<bool>& running_;
    EventQueue& events_;
    const std::atomic<bool>& cancel_;
    std::shared_ptr<SessionStore> store_;
    // References the worker's live meta.id, which may still be created mid-turn.
    const std::string& session_id_;
    // References AgentSession::turn_error_ (worker thread only).
    const std::string& turn_error_;
    std::function<void()> on_running_false_;
};

// The thread so far as plain text, for an external agent that starts without it. Keeps the tail.
std::string transcript_text(const std::vector<Message>& messages) {
    std::string out;
    for (const Message& m : messages) {
        std::string text;
        for (const Block& b : m.content)
            if (b.kind == Block::Kind::Text) text += b.text;
        if (text.empty()) continue;
        out += m.role == Role::User ? "User: " : "Assistant: ";
        out += text;
        out += "\n\n";
    }
    constexpr size_t kMax = 24000;
    if (out.size() > kMax) out = "...\n" + out.substr(out.size() - kMax);
    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

void emit_notify(EventQueue& events, const std::string& text) {
    Event event;
    event.kind = Event::Kind::Notify;
    event.text = text;
    events.push(std::move(event));
}

size_t utf8_cut(std::string_view text, size_t maximum) {
    if (maximum >= text.size()) return text.size();
    size_t cut = maximum;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xc0) == 0x80) --cut;
    return cut;
}

std::string make_title(std::string_view prompt) {
    std::string title;
    title.reserve(prompt.size());
    bool space = false;
    for (const unsigned char c : prompt) {
        if (std::isspace(c)) {
            space = true;
        } else {
            if (space && !title.empty()) title.push_back(' ');
            space = false;
            title.push_back(static_cast<char>(c));
        }
    }
    if (title.empty()) return "New thread";
    constexpr size_t max_bytes = 56;
    if (title.size() <= max_bytes) return title;
    size_t cut = utf8_cut(title, max_bytes);
    const size_t word = title.rfind(' ', cut);
    if (word != std::string::npos && word > max_bytes / 2) cut = word;
    title = title.substr(0, cut);
    while (!title.empty() && std::isspace(static_cast<unsigned char>(title.back()))) title.pop_back();
    title += "...";
    return title;
}

struct DelegateState {
    Config cfg;
    SessionMeta parent_meta;
    std::shared_ptr<SessionStore> store;
    EventQueue* events = nullptr;
    const std::atomic<bool>* cancel = nullptr;
};

void forward_delegate_event(EventQueue* parent, Event event, const std::string& child_id, bool& had_error) {
    if (event.kind == Event::Kind::Done || event.kind == Event::Kind::UserMessageCommitted) return;
    if (event.kind == Event::Kind::Error) had_error = true;
    if (event.id.empty()) event.id = child_id;
    if (parent != nullptr) {
        parent->push(std::move(event));
    } else if (event.kind == Event::Kind::PermissionRequest && event.permission_reply) {
        event.permission_reply->set_value(Decision::Deny);
    }
}

ToolOutput run_delegate(const std::shared_ptr<DelegateState>& state, const Json& input) {
    const std::string prompt = tools_internal::first_string(input, {"prompt", "task", "text"});
    if (prompt.empty()) return tools_internal::tool_error("delegate_task requires a non-empty prompt");
    if (state->cancel != nullptr && state->cancel->load(std::memory_order_acquire))
        return tools_internal::tool_error("Delegated task cancelled");

    Config child_cfg = state->cfg;
    const int64_t depth = child_cfg.raw_extra.get_int("_delegate_depth", 0);
    if (depth > 0) return tools_internal::tool_error("Nested delegate_task calls are not allowed");
    child_cfg.raw_extra["_delegate_depth"] = Json(static_cast<int64_t>(depth + 1));

    std::string model = tools_internal::first_string(input, {"model"});
    if (model.empty()) model = child_cfg.subagent_model.value_or(child_cfg.model);
    if (model.empty()) model = state->parent_meta.model;
    std::string backend = tools_internal::first_string(input, {"backend"});
    if (backend.empty()) backend = "native";

    SessionMeta child_meta = SessionMeta::create_new(state->parent_meta.cwd, model, backend);
    child_meta.parent = state->parent_meta.id;
    child_meta.title = "Delegated: " + make_title(prompt);
    child_meta.mode = state->parent_meta.mode;
    child_cfg.mode = state->parent_meta.mode;

    std::shared_ptr<SessionStore> store = state->store;
    if (!store) store = std::make_shared<SessionStore>();
    AgentSession child(child_cfg, child_meta, store);
    auto started = child.send_prompt(prompt);
    if (!started) return tools_internal::tool_error("Unable to start delegated task: " + started.err);

    bool had_error = false;
    while (child.is_running()) {
        for (Event& event : child.events().drain())
            forward_delegate_event(state->events, std::move(event), child_meta.id, had_error);
        if (state->cancel != nullptr && state->cancel->load(std::memory_order_acquire)) child.cancel();
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    child.wait_idle();
    for (Event& event : child.events().drain())
        forward_delegate_event(state->events, std::move(event), child_meta.id, had_error);

    if (state->cancel != nullptr && state->cancel->load(std::memory_order_acquire))
        return tools_internal::tool_error("Delegated task cancelled");

    const std::vector<Message> messages = child.messages();
    std::string answer;
    for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
        if (it->role != Role::Assistant) continue;
        for (const auto& block : it->content) {
            if (block.kind != Block::Kind::Text || block.text.empty()) continue;
            if (!answer.empty()) answer += "\n";
            answer += block.text;
        }
        if (!answer.empty()) break;
    }
    if (answer.empty()) {
        if (had_error) return tools_internal::tool_error("Delegated task failed without a textual response");
        answer = "Delegated task completed without a textual response";
    }
    return ToolOutput{std::move(answer), had_error, {}};
}

std::unique_ptr<ITool> make_delegate_tool(const std::shared_ptr<DelegateState>& state) {
    ToolDef definition{
        "delegate_task",
        "Run a synchronous child agent turn with a self-contained prompt; optional model and backend overrides.",
        tools_internal::make_schema({{"prompt", tools_internal::string_schema()},
            {"model", tools_internal::string_schema()}, {"backend", tools_internal::string_schema()}}, {"prompt"})};
    return std::make_unique<tools_internal::BasicTool>(std::move(definition), true,
        [state](const Json& input, ToolContext&) { return run_delegate(state, input); },
        [](const Json& input) {
            const std::string prompt = tools_internal::first_string(input, {"prompt", "task", "text"});
            return "delegate_task " + (prompt.size() > 120 ? prompt.substr(0, 120) + "..." : prompt);
        });
}

}  // namespace

AgentSession::AgentSession(Config cfg, SessionMeta meta, std::shared_ptr<SessionStore> store)
    : cfg_(std::move(cfg)), meta_(std::move(meta)), store_(std::move(store)) {
    if (!store_) store_ = std::make_shared<SessionStore>();
    if (meta_.cwd.empty()) {
        std::error_code ec;
        meta_.cwd = std::filesystem::current_path(ec);
        if (ec) meta_.cwd = ".";
    }
    if (meta_.model.empty()) meta_.model = cfg_.model;
    if (meta_.backend.empty()) meta_.backend = "native";
    if (meta_.id.empty()) {
        const SessionMeta generated = SessionMeta::create_new(meta_.cwd, meta_.model, meta_.backend);
        meta_.id = generated.id;
        if (meta_.created == 0) meta_.created = generated.created;
        if (meta_.updated == 0) meta_.updated = generated.updated;
    }
    const PermissionMode initial_mode = meta_.mode == PermissionMode::Ask && cfg_.mode != PermissionMode::Ask
        ? cfg_.mode : meta_.mode;
    meta_.mode = initial_mode;
    cfg_.mode = initial_mode;
    perms_ = std::make_shared<PermissionEngine>(initial_mode);
    tools_ = ToolRegistry::create_default(cfg_);
}

AgentSession::~AgentSession() {
    cancel();
    join_worker();
    std::lock_guard<std::mutex> lock(active_backends_mutex);
    active_backends.erase(this);
}

SessionMeta AgentSession::meta() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return meta_;
}

std::vector<Message> AgentSession::messages() const {
    std::shared_ptr<SessionStore> store;
    std::string id;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        store = store_;
        id = meta_.id;
    }
    if (!store || id.empty()) return {};
    auto record = store->load_full(id);
    return record ? std::move(record.value().messages) : std::vector<Message>{};
}

bool AgentSession::is_running() const noexcept {
    return running_.load(std::memory_order_acquire);
}

void AgentSession::set_model(std::string model) {
    std::lock_guard<std::mutex> lock(state_mu_);
    meta_.model = std::move(model);
    cfg_.model = meta_.model;
}

void AgentSession::set_backend(std::string backend) {
    std::lock_guard<std::mutex> lock(state_mu_);
    if (backend.empty()) backend = "native";
    if (backend != meta_.backend) meta_.backend_session.clear();  // belongs to the previous agent
    meta_.backend = std::move(backend);
}

void AgentSession::set_mode(PermissionMode mode) {
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        meta_.mode = mode;
        cfg_.mode = mode;
    }
    perms_->set_mode(mode);
}

void AgentSession::set_effort(std::optional<std::string> effort) {
    std::lock_guard<std::mutex> lock(state_mu_);
    cfg_.effort = std::move(effort);
}

void AgentSession::update_config(Config cfg) {
    std::lock_guard<std::mutex> lock(state_mu_);
    cfg_ = std::move(cfg);
    if (meta_.model.empty()) meta_.model = cfg_.model;
    cfg_.mode = meta_.mode;
}

Result<void> AgentSession::send_prompt(std::string text, std::vector<ImageAttachment> images) {
    std::lock_guard<std::mutex> lock(state_mu_);
    if (running_.load(std::memory_order_acquire))
        return Result<void>::failure("Agent session is already running");
    if (worker_.joinable()) worker_.join();
    cancel_flag_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    try {
        worker_ = std::thread(&AgentSession::run_turn_worker, this, std::move(text), std::move(images));
    } catch (const std::exception& exception) {
        running_.store(false, std::memory_order_release);
        return Result<void>::failure("Unable to start agent worker: " + std::string(exception.what()));
    }
    return Result<void>::success();
}

// Re-adopts the persisted queue when another process rewrote the meta file
// (the MCP queue tools apply directly to the saved meta while no turn is
// running, and this process may have the session open but idle). Gated on
// mtime so render-driven queued_turns() calls only stat the file; a failed or
// partial read never clobbers the in-memory queue.
void AgentSession::resync_queue_from_disk() const {
    std::string id;
    std::shared_ptr<SessionStore> store;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        id = meta_.id;
        store = store_;
    }
    if (id.empty() || !store) return;
    std::error_code ec;
    const auto stamp = std::filesystem::last_write_time(session_meta_path(id), ec);
    if (ec) return;
    std::lock_guard<std::mutex> lock(state_mu_);
    if (queue_sync_stamp_.has_value() && *queue_sync_stamp_ == stamp) return;
    auto disk = store->load_meta(id);
    if (disk.ok) meta_.queue = disk.value().queue;
    queue_sync_stamp_ = stamp;
}

// Applies pending cross-process queue commands (<id>.queue) and re-adopts the
// persisted queue when another process rewrote the meta file. Runs before every
// queue accessor is served and at turn-round boundaries, so external edits made
// through the MCP queue_* tools show up in every frontend with zero frontend
// changes. Steer commands are routed to external_steer_queue_ while a turn is
// running (drained at round boundaries like in-process steers); with no running
// turn apply_queue_commands converts them into queued follow-ups (persisted,
// visible in /queue) instead of dropping them.
void AgentSession::apply_pending_queue_commands() const {
    resync_queue_from_disk();

    std::string id;
    std::shared_ptr<SessionStore> store;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        id = meta_.id;
        store = store_;
    }
    if (id.empty() || !store) return;

    // Consume and apply pending command-file operations.
    const std::vector<QueueCommand> commands = consume_queue_commands(id);
    if (commands.empty()) return;
    const bool turn_running = running_.load(std::memory_order_acquire);
    std::vector<std::string> steers;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        QueueApplyResult applied = apply_queue_commands(meta_.queue, commands, turn_running);
        changed = applied.changed;
        steers = std::move(applied.steers);
        if (changed) meta_.updated = unix_time_ms();
    }
    if (!steers.empty()) {
        // Mirror steer(): an active external backend receives steers directly;
        // otherwise they wait in external_steer_queue_ for the native turn loop.
        std::shared_ptr<IBackend> backend;
        {
            std::lock_guard<std::mutex> lock(active_backends_mutex);
            const auto it = active_backends.find(this);
            if (it != active_backends.end()) backend = it->second;
        }
        if (backend) {
            for (std::string& text : steers) backend->steer(text);
        } else {
            // Re-check running_ under steer_mu_: the turn may have ended between
            // the apply above and now (e.g. this accessor ran on the UI thread
            // after the worker's final drain point). An external steer that
            // missed the turn must not dangle in a memory-only queue — convert
            // it to a durable queued follow-up instead. The turn-end sweep in
            // run_turn_worker pairs with this check (it clears running_ before
            // swapping external_steer_queue_ under the same mutex), so no
            // interleaving can lose an external steer. In-process steers keep
            // their existing semantics (late ones ride the next turn).
            bool pushed = false;
            {
                std::lock_guard<std::mutex> lock(steer_mu_);
                if (running_.load(std::memory_order_acquire)) {
                    for (std::string& text : steers) external_steer_queue_.push_back(std::move(text));
                    pushed = true;
                }
            }
            if (!pushed) {
                std::lock_guard<std::mutex> lock(state_mu_);
                for (std::string& text : steers) meta_.queue.push_back(std::move(text));
                meta_.updated = unix_time_ms();
                changed = true;
            }
        }
    }
    if (changed) {
        SessionMeta snapshot;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            snapshot = meta_;
        }
        (void)store->save_meta(snapshot);
        // Record the mtime our own save just produced so the next call does not
        // re-read what we wrote (best effort; a failed save leaves it stale and
        // the next call simply re-reads).
        std::error_code sec;
        const auto saved_stamp = std::filesystem::last_write_time(session_meta_path(id), sec);
        if (!sec) {
            std::lock_guard<std::mutex> lock(state_mu_);
            queue_sync_stamp_ = saved_stamp;
        }
    }
}

void AgentSession::enqueue_turn(std::string text) {
    if (text.empty()) return;
    apply_pending_queue_commands();
    SessionMeta snapshot;
    std::shared_ptr<SessionStore> store;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        meta_.queue.push_back(std::move(text));
        meta_.updated = unix_time_ms();
        snapshot = meta_;
        store = store_;
    }
    if (store && !snapshot.id.empty()) (void)store->save_meta(snapshot);
}

std::vector<std::string> AgentSession::queued_turns() const {
    apply_pending_queue_commands();
    std::lock_guard<std::mutex> lock(state_mu_);
    return meta_.queue;
}

bool AgentSession::remove_queued_turn(size_t index) {
    apply_pending_queue_commands();
    SessionMeta snapshot;
    std::shared_ptr<SessionStore> store;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        if (index >= meta_.queue.size()) return false;
        meta_.queue.erase(meta_.queue.begin() + static_cast<std::ptrdiff_t>(index));
        meta_.updated = unix_time_ms();
        snapshot = meta_;
        store = store_;
    }
    if (store && !snapshot.id.empty()) (void)store->save_meta(snapshot);
    return true;
}

bool AgentSession::set_queued_turn(size_t index, std::string text) {
    if (text.empty()) return false;
    apply_pending_queue_commands();
    SessionMeta snapshot;
    std::shared_ptr<SessionStore> store;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        if (index >= meta_.queue.size()) return false;
        meta_.queue[index] = std::move(text);
        meta_.updated = unix_time_ms();
        snapshot = meta_;
        store = store_;
    }
    if (store && !snapshot.id.empty()) (void)store->save_meta(snapshot);
    return true;
}

void AgentSession::clear_queued_turns() {
    apply_pending_queue_commands();
    SessionMeta snapshot;
    std::shared_ptr<SessionStore> store;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        meta_.queue.clear();
        meta_.updated = unix_time_ms();
        snapshot = meta_;
        store = store_;
    }
    if (store && !snapshot.id.empty()) (void)store->save_meta(snapshot);
}

std::optional<std::string> AgentSession::pop_next_queued_turn() {
    apply_pending_queue_commands();
    std::optional<std::string> next;
    SessionMeta snapshot;
    std::shared_ptr<SessionStore> store;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        if (meta_.queue.empty()) return std::nullopt;
        next = std::move(meta_.queue.front());
        meta_.queue.erase(meta_.queue.begin());
        meta_.updated = unix_time_ms();
        snapshot = meta_;
        store = store_;
    }
    if (store && !snapshot.id.empty()) (void)store->save_meta(snapshot);
    return next;
}

void AgentSession::steer(std::string text) {
    if (text.empty()) return;
    apply_pending_queue_commands();
    std::shared_ptr<IBackend> backend;
    {
        std::lock_guard<std::mutex> lock(active_backends_mutex);
        const auto it = active_backends.find(this);
        if (it != active_backends.end()) backend = it->second;
    }
    if (backend) {
        backend->steer(text);
        return;
    }
    std::lock_guard<std::mutex> lock(steer_mu_);
    steer_queue_.push_back(std::move(text));
}

std::vector<std::string> AgentSession::pending_steers() const {
    std::lock_guard<std::mutex> lock(steer_mu_);
    return steer_queue_;
}

void AgentSession::cancel() {
    cancel_flag_.store(true, std::memory_order_release);
}

void AgentSession::join_worker() {
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) worker_.join();
}

void AgentSession::wait_idle() {
    join_worker();
}

Result<void> AgentSession::rewind_to(size_t message_index) {
    if (is_running()) return Result<void>::failure("Cannot rewind while the agent is running");
    std::shared_ptr<SessionStore> store;
    SessionMeta meta;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        store = store_;
        meta = meta_;
    }
    auto record = store->load_full(meta.id);
    if (!record) return Result<void>::failure(record.err);
    if (message_index > record.value().messages.size())
        return Result<void>::failure("Rewind index is past the end of the transcript");
    auto& messages = record.value().messages;
    messages.erase(messages.begin() + static_cast<std::ptrdiff_t>(message_index), messages.end());
    auto rewritten = store->rewrite_messages(meta.id, messages);
    if (!rewritten) return Result<void>::failure(rewritten.err);
    meta.updated = unix_time_ms();
    // The agent's own session still holds the dropped turns: start it over from the transcript.
    meta.backend_session.clear();
    backend_reset_ = true;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        meta_ = meta;
    }
    auto saved = store->save_meta(meta);
    return saved ? Result<void>::success() : Result<void>::failure(saved.err);
}

void AgentSession::emit_turn_error(const std::string& text) {
    // Worker thread only: remember the failure so TurnFinalizer can persist it as
    // a transcript annotation, then surface it to the UI exactly as before.
    turn_error_ = text;
    Event event;
    event.kind = Event::Kind::Error;
    event.text = text;
    event.is_error = true;
    events_.push(std::move(event));
}

void AgentSession::run_turn_worker(std::string prompt, std::vector<ImageAttachment> images) {
    // Apply cross-process queue commands before snapshotting, so the turn-start
    // save persists them and round 1 already sees external steers.
    apply_pending_queue_commands();
    Config cfg;
    SessionMeta meta;
    std::shared_ptr<SessionStore> store;
    std::shared_ptr<PermissionEngine> permissions;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        cfg = cfg_;
        meta = meta_;
        store = store_;
        permissions = perms_;
    }
    // Fresh turn: drop the previous turn's recorded error (worker thread only).
    turn_error_.clear();
    // Constructed after the snapshot variables so they outlive it (reverse
    // destruction order); session_id binds to meta.id, which may be created below.
    // on_running_false sweeps steers that missed the turn's last drain point into
    // durable queued follow-ups: it runs after running_ is cleared and before Done
    // is pushed, so a steer consumed by a concurrent queue accessor in that window
    // is converted instead of dangling in the memory-only steer queue.
    TurnFinalizer turn_finalizer(running_, events_, cancel_flag_, store, meta.id, turn_error_,
        [this, &store]() {
            // Sweep external steers that missed the turn's last drain point into
            // durable queued follow-ups. Runs after running_ is cleared and
            // before Done is pushed, paired with the running_ re-check under
            // steer_mu_ in apply_pending_queue_commands, so no interleaving can
            // lose an external steer. In-process steers (steer_queue_) are left
            // untouched: late ones keep riding the next turn, as before.
            std::vector<std::string> orphaned;
            {
                std::lock_guard<std::mutex> lock(steer_mu_);
                orphaned.swap(external_steer_queue_);
            }
            if (orphaned.empty()) return;
            std::shared_ptr<SessionStore> st = store;
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                for (std::string& text : orphaned) meta_.queue.push_back(std::move(text));
                meta_.updated = unix_time_ms();
                if (st && !meta_.id.empty()) (void)st->save_meta(meta_);
            }
        });

    ScopeGuard meta_finalizer([this, &meta, &store, &permissions]() {
        meta.updated = unix_time_ms();
        // The turn marker is already cleared at this point, so MCP queue tools
        // may have applied edits directly to the saved meta while the turn was
        // ending; adopt them instead of clobbering with this save. (Command
        // file ops are deliberately NOT consumed here: running_ is still true,
        // and a steer applied now would never be drained by this turn — the
        // next queue accessor applies them with the correct idle semantics.)
        resync_queue_from_disk();
        std::lock_guard<std::mutex> lock(state_mu_);
        meta_.title = meta.title;
        meta_.total_usage = meta.total_usage;
        meta_.updated = meta.updated;
        meta_.mode = permissions->mode();
        if (meta_.backend == meta.backend) meta_.backend_session = meta.backend_session;
        (void)store->save_meta(meta_);
    });

    try {
        if (meta.id.empty()) {
            meta = SessionMeta::create_new(meta.cwd, meta.model, meta.backend);
            std::lock_guard<std::mutex> lock(state_mu_);
            meta_.id = meta.id;
        }
        // The turn-start save must not clobber queue edits that landed in
        // meta_.queue after this worker's snapshot (in-app enqueues or
        // cross-process commands applied by another thread): always persist
        // the freshest queue.
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            meta.queue = meta_.queue;
        }
        auto saved = store->save_meta(meta);
        if (!saved) {
            emit_turn_error("Unable to save session metadata: " + saved.err);
            return;
        }

        // Core slash commands run instead of a turn: no user message is
        // persisted and the model is never called. Frontends share these
        // through AgentSession::is_slash_command / slash_commands().
        if (try_run_slash_command(prompt, meta, store, cfg, permissions)) return;

        // Cross-process turn marker so other processes (MCP wait_thread) can
        // observe that this session is running a turn. Removed on every exit
        // path, including errors and cancellation.
        write_turn_marker(meta.id);
        ScopeGuard marker_guard([&meta]() { clear_turn_marker(meta.id); });

        if (meta.title.empty()) {
            meta.title = make_title(prompt.empty() && !images.empty() ? "Image message" : prompt);
            std::lock_guard<std::mutex> lock(state_mu_);
            meta_.title = meta.title;
            (void)store->save_meta(meta_);
        }

        Message user;
        user.role = Role::User;
        user.timestamp_ms = unix_time_ms();
        if (!prompt.empty()) user.content.push_back(Block::make_text(prompt));
        for (const auto& img : images) {
            user.content.push_back(Block::make_image(img.mime_type, img.data_base64));
        }
        if (user.content.empty()) user.content.push_back(Block::make_text(std::string()));
        if (meta.backend != "native") {
            auto earlier = store->load_full(meta.id);
            if (earlier) {
                // Error annotations are UI-only; keep them out of the backend's history text.
                std::erase_if(earlier.value().messages, [](const Message& m) { return !m.error.empty(); });
            }
            const std::string history = earlier ? transcript_text(earlier.value().messages) : std::string();
            auto appended = store->append_message(meta.id, user);
            if (!appended) {
                emit_turn_error("Unable to persist user message: " + appended.err);
                return;
            }
            Event committed;
            committed.kind = Event::Kind::UserMessageCommitted;
            committed.id = meta.id;
            committed.text = prompt;
            events_.push(std::move(committed));
            if (!images.empty()) {
                emit_notify(events_,
                            "Images are saved to the transcript; external backends receive text only");
            }

            // The backend (and an ACP agent's live session) lives across this thread's turns.
            if (backend_reset_.exchange(false) || (backend_ && backend_->name() != meta.backend)) backend_.reset();
            if (!backend_) {
                auto backend_result = ProviderRegistry::create_external_backend(cfg, meta.backend);
                if (!backend_result) {
                    emit_turn_error(backend_result.err);
                    return;
                }
                backend_ = std::shared_ptr<IBackend>(std::move(backend_result.value()));
            }
            std::shared_ptr<IBackend> backend = backend_;
            {
                std::lock_guard<std::mutex> lock(active_backends_mutex);
                active_backends[this] = backend;
            }
            ScopeGuard backend_guard([this]() {
                std::lock_guard<std::mutex> lock(active_backends_mutex);
                active_backends.erase(this);
            });

            EventQueue backend_events;
            std::atomic<bool> finished{false};
            Result<void> backend_status;
            // Persisted like a native turn: assistant blocks in order, then the tool results.
            Message assistant;
            assistant.role = Role::Assistant;
            Message results;
            results.role = Role::User;
            auto flush = [&]() {
                const uint64_t now = unix_time_ms();
                for (Message* m : {&assistant, &results}) {
                    if (m->content.empty()) continue;
                    m->timestamp_ms = now;
                    (void)store->append_message(meta.id, *m);
                    m->content.clear();
                }
            };
            auto append_delta = [&](Block::Kind kind, const std::string& delta) {
                if (assistant.content.empty() || assistant.content.back().kind != kind)
                    assistant.content.push_back(kind == Block::Kind::Text ? Block::make_text({}) : Block::make_thinking({}));
                assistant.content.back().text += delta;
            };
            auto forward = [&](Event event) {
                switch (event.kind) {
                    case Event::Kind::Done:
                        return;
                    case Event::Kind::UserMessageCommitted: {  // steering the backend sent as a new prompt
                        flush();
                        Message steered = Message::user(event.text);
                        steered.timestamp_ms = unix_time_ms();
                        (void)store->append_message(meta.id, steered);
                        return;  // the UI already shows it
                    }
                    case Event::Kind::TextDelta:
                        append_delta(Block::Kind::Text, event.text);
                        break;
                    case Event::Kind::ThinkingDelta:
                        append_delta(Block::Kind::Thinking, event.text);
                        break;
                    case Event::Kind::ToolStart:
                        // Provider APIs require an object input when the thread later runs natively.
                        assistant.content.push_back(Block::make_tool_use(
                            event.id, event.name, event.input.is_object() ? event.input : Json::object()));
                        break;
                    case Event::Kind::ToolEnd:
                        results.content.push_back(Block::make_tool_result(event.id, event.text, event.is_error));
                        break;
                    case Event::Kind::UsageUpdate:
                        meta.total_usage.add(event.usage);
                        break;
                    default:
                        break;
                }
                events_.push(std::move(event));
            };
            std::thread backend_thread([&]() {
                try {
                    BackendTurn turn;
                    turn.prompt = prompt;
                    turn.cwd = meta.cwd;
                    turn.model = meta.model;
                    turn.mode = permissions->mode();
                    turn.resume_id = meta.backend_session;
                    turn.history = history;
                    backend_status = backend->run_prompt(turn, backend_events, cancel_flag_);
                } catch (const std::exception& exception) {
                    backend_status = Result<void>::failure(std::string("External backend failed: ") + exception.what());
                } catch (...) {
                    backend_status = Result<void>::failure("External backend failed with an unknown error");
                }
                finished.store(true, std::memory_order_release);
            });
            while (!finished.load(std::memory_order_acquire)) {
                for (Event& event : backend_events.drain()) forward(std::move(event));
                std::this_thread::sleep_for(std::chrono::milliseconds(3));
            }
            backend_thread.join();
            for (Event& event : backend_events.drain()) forward(std::move(event));
            flush();
            meta.backend_session = backend->session_id().empty() ? meta.backend_session : backend->session_id();
            if (!backend_status) emit_turn_error(backend_status.err);
            return;
        }

        auto loaded = store->load_full(meta.id);
        if (!loaded) {
            emit_turn_error("Unable to load session history: " + loaded.err);
            return;
        }
        std::vector<Message> history = std::move(loaded.value().messages);
        // Error annotations are UI-only; never send them to the provider.
        std::erase_if(history, [](const Message& m) { return !m.error.empty(); });
        auto appended = store->append_message(meta.id, user);
        if (!appended) {
            emit_turn_error("Unable to persist user message: " + appended.err);
            return;
        }
        history.push_back(std::move(user));
        Event committed;
        committed.kind = Event::Kind::UserMessageCommitted;
        committed.id = meta.id;
        committed.text = prompt;
        events_.push(std::move(committed));

        const std::string model = meta.model.empty() ? cfg.model : meta.model;
        auto provider_result = ProviderRegistry::create_provider(cfg, model);
        if (!provider_result) {
            emit_turn_error(provider_result.err);
            return;
        }
        std::unique_ptr<IProvider> provider = std::move(provider_result.value());
        // APIs take the bare id; "anthropic/claude-x" only picks the provider.
        const std::string api_model = ProviderRegistry::split_model_spec(model).second;
        const std::string system = build_system_prompt(cfg, meta.cwd);
        auto registry = ToolRegistry::create_default(cfg);
        const int64_t delegate_depth = cfg.raw_extra.get_int("_delegate_depth", 0);
        if (delegate_depth == 0) {
            auto delegate_state = std::make_shared<DelegateState>();
            delegate_state->cfg = cfg;
            delegate_state->parent_meta = meta;
            delegate_state->store = store;
            delegate_state->events = &events_;
            delegate_state->cancel = &cancel_flag_;
            registry->register_tool(make_delegate_tool(delegate_state));
        }
        const std::vector<ToolDef> tool_definitions = registry->definitions(cfg);
        ToolContext tool_context{meta.cwd, &cfg, permissions.get(), &events_, meta.id, &cancel_flag_};

        uint32_t completed_tool_rounds = 0;
        // Cooperative cancellation: the in-process atomic plus the
        // cross-process cancel file (MCP stop_thread). A file request also
        // sets the atomic so the Done event reports "cancelled".
        auto cancel_requested = [this, &meta]() {
            if (cancel_flag_.load(std::memory_order_acquire)) return true;
            if (cancel_file_requested(meta.id)) {
                cancel_flag_.store(true, std::memory_order_release);
                return true;
            }
            return false;
        };
        for (;;) {
            if (cancel_requested()) return;

            // Pick up cross-process queue commands (MCP queue_* tools) before
            // draining in-process steers, so external steers ride the same path
            // and external adds/edits/removes land before the next round.
            apply_pending_queue_commands();

            std::vector<std::string> steering;
            {
                std::lock_guard<std::mutex> lock(steer_mu_);
                steering.swap(steer_queue_);
                // External steers (command file) ride the same rounds; drain
                // them after any in-process steers.
                for (std::string& text : external_steer_queue_) steering.push_back(std::move(text));
                external_steer_queue_.clear();
            }
            for (const auto& text : steering) {
                Message steer_message = Message::user(text);
                steer_message.timestamp_ms = unix_time_ms();
                auto steer_saved = store->append_message(meta.id, steer_message);
                if (!steer_saved) {
                    emit_turn_error("Unable to persist steering message: " + steer_saved.err);
                    return;
                }
                history.push_back(std::move(steer_message));
            }

            // Resolve per-harness token limits, compaction threshold, and effort
            const std::string active_harness = meta.backend.empty() ? "native" : meta.backend;
            const HarnessSettings hs = cfg.effective_harness(active_harness);
            const uint64_t effective_compact = cfg.effective_compact_at(active_harness, meta.model);
            const uint32_t effective_max_tokens = cfg.effective_max_tokens(active_harness);
            const std::optional<std::string> effective_effort =
                cfg.effort.has_value() ? cfg.effort : hs.effort;

            // Guard against compaction retry storms if history stays above threshold
            bool attempted_compaction_this_round = false;
            if (hs.compaction_enabled && effective_compact > 0 &&
                !attempted_compaction_this_round &&
                (completed_tool_rounds == 0 || cfg.compaction_mid_turn)) {
                const uint64_t estimated = ContextCompactor::estimate_tokens(system, history);
                if (estimated > effective_compact && history.size() > 4) {
                    attempted_compaction_this_round = true;
                    auto compacted = ContextCompactor::compact(provider.get(), api_model, history, cfg.compaction_method);
                    if (compacted && compacted.value().size() < history.size()) {
                        history = std::move(compacted.value());
                        auto rewritten = store->rewrite_messages(meta.id, history);
                        if (!rewritten) emit_notify(events_, "Context compacted in memory; transcript update failed: " + rewritten.err);
                    } else if (!compacted) {
                        emit_notify(events_, "Context compaction failed: " + compacted.err);
                    }
                }
            }

            CompletionRequest request;
            request.model = api_model;
            request.system = system;
            request.messages = history;
            request.tools = tool_definitions;
            request.max_tokens = effective_max_tokens;
            request.effort = effective_effort;

            std::string streamed_text;
            std::string streamed_thinking;
            bool text_callback = false;
            bool thinking_callback = false;
            auto completion = provider->complete(
                request,
                [this, &streamed_text, &text_callback](std::string_view delta) {
                    text_callback = true;
                    streamed_text.append(delta);
                    Event event;
                    event.kind = Event::Kind::TextDelta;
                    event.text = std::string(delta);
                    events_.push(std::move(event));
                },
                [this, &streamed_thinking, &thinking_callback](std::string_view delta) {
                    thinking_callback = true;
                    streamed_thinking.append(delta);
                    Event event;
                    event.kind = Event::Kind::ThinkingDelta;
                    event.text = std::string(delta);
                    events_.push(std::move(event));
                },
                &cancel_flag_);
            if (!completion) {
                if (!streamed_text.empty() || !streamed_thinking.empty()) {
                    Message partial;
                    partial.role = Role::Assistant;
                    partial.timestamp_ms = unix_time_ms();
                    if (!streamed_thinking.empty()) partial.content.push_back(Block::make_thinking(std::move(streamed_thinking)));
                    if (!streamed_text.empty()) partial.content.push_back(Block::make_text(std::move(streamed_text)));
                    (void)store->append_message(meta.id, partial);
                }
                emit_turn_error(completion.err);
                return;
            }

            CompletionReply reply = std::move(completion.value());
            if (reply.blocks.empty()) {
                if (!streamed_thinking.empty()) reply.blocks.push_back(Block::make_thinking(std::move(streamed_thinking)));
                if (!streamed_text.empty()) reply.blocks.push_back(Block::make_text(std::move(streamed_text)));
            } else {
                if (!text_callback) {
                    for (const auto& block : reply.blocks) {
                        if (block.kind != Block::Kind::Text || block.text.empty()) continue;
                        Event event;
                        event.kind = Event::Kind::TextDelta;
                        event.text = block.text;
                        events_.push(std::move(event));
                    }
                }
                if (!thinking_callback) {
                    for (const auto& block : reply.blocks) {
                        if (block.kind != Block::Kind::Thinking || block.text.empty()) continue;
                        Event event;
                        event.kind = Event::Kind::ThinkingDelta;
                        event.text = block.text;
                        events_.push(std::move(event));
                    }
                }
            }

            Event usage_event;
            usage_event.kind = Event::Kind::UsageUpdate;
            usage_event.id = meta.id;
            usage_event.usage = reply.usage;
            events_.push(usage_event);
            meta.total_usage.add(reply.usage);
            try {
                WorkspaceDb db;
                (void)db.record_usage(meta.id, model, reply.usage);
            } catch (const std::exception&) {
            }

            Message assistant;
            assistant.role = Role::Assistant;
            assistant.timestamp_ms = unix_time_ms();
            assistant.content = reply.blocks;
            auto assistant_saved = store->append_message(meta.id, assistant);
            if (!assistant_saved) {
                emit_turn_error("Unable to persist assistant message: " + assistant_saved.err);
                return;
            }
            history.push_back(std::move(assistant));

            std::vector<Block> tool_calls;
            for (const auto& block : reply.blocks) {
                if (block.kind == Block::Kind::ToolUse) tool_calls.push_back(block);
            }
            if (cancel_requested()) return;
            if (tool_calls.empty()) {
                // Steering that arrived while the model was streaming still
                // deserves its own round; otherwise it would sit in the queue
                // until some later, unrelated turn. The top of the loop drains
                // the queue, so this cannot spin: once drained, an empty queue
                // ends the turn. External steer commands posted mid-stream are
                // applied here first so they get their round too.
                apply_pending_queue_commands();
                std::lock_guard<std::mutex> lock(steer_mu_);
                if (steer_queue_.empty() && external_steer_queue_.empty()) return;
                continue;
            }

            Message tool_results;
            tool_results.role = Role::User;
            tool_results.timestamp_ms = unix_time_ms();
            for (const auto& call : tool_calls) {
                if (cancel_requested()) break;
                Event started;
                started.kind = Event::Kind::ToolStart;
                started.id = call.id;
                started.name = call.name;
                started.input = call.input;
                events_.push(started);

                ToolOutput output = registry->invoke(call.name, call.input, tool_context);
                Event finished;
                finished.kind = Event::Kind::ToolEnd;
                finished.id = call.id;
                finished.name = call.name;
                finished.input = call.input;
                // Tool cards show a short human line, never base64 image data.
                finished.text = output.content;
                finished.is_error = output.is_error;
                events_.push(finished);
                Block result_block = Block::make_tool_result(call.id, std::move(output.content), output.is_error);
                for (auto& img : output.images) {
                    result_block.images.emplace_back(std::move(img.mime_type), std::move(img.data_base64));
                }
                tool_results.content.push_back(std::move(result_block));
            }
            if (!tool_results.content.empty()) {
                auto results_saved = store->append_message(meta.id, tool_results);
                if (!results_saved) {
                    emit_turn_error("Unable to persist tool results: " + results_saved.err);
                    return;
                }
                history.push_back(std::move(tool_results));
            }
            ++completed_tool_rounds;
            if (cancel_requested()) return;
            if (cfg.max_tool_calls > 0 && completed_tool_rounds >= cfg.max_tool_calls) {
                emit_notify(events_, "Maximum tool-call rounds reached");
                return;
            }
        }
    } catch (const std::exception& exception) {
        emit_turn_error(std::string("Agent turn failed: ") + exception.what());
    } catch (...) {
        emit_turn_error("Agent turn failed with an unknown error");
    }
}

}  // namespace greencode
