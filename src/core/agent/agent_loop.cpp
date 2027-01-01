#include "greencode/core/agent.hpp"
#include "helper_bridge.hpp"
#include "greencode/core/auth.hpp"
#include "greencode/core/git.hpp"

#include "../tools/internal.hpp"

#include <charconv>
#include <chrono>
#include <cctype>
#include <map>
#include <sstream>
#include <thread>
#include <tuple>
#include <unordered_map>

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
                  const std::string& turn_error, const bool& handoff_committed,
                  const std::atomic<bool>& turn_committed,
                  std::function<void()> on_running_false = {})
        : running_(running), events_(events), cancel_(cancel), store_(std::move(store)),
          session_id_(session_id), turn_error_(turn_error), handoff_committed_(handoff_committed),
          turn_committed_(turn_committed), on_running_false_(std::move(on_running_false)) {}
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
        if (cancel_.load(std::memory_order_acquire) && !handoff_committed_ &&
            !turn_committed_.load(std::memory_order_acquire)) {
            done.text = "cancelled";
        }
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
    const bool& handoff_committed_;
    const std::atomic<bool>& turn_committed_;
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

void emit_error_event(EventQueue& events, const std::string& text) {
    Event event;
    event.kind = Event::Kind::Error;
    event.text = text;
    event.is_error = true;
    events.push(std::move(event));
}

// Read the checked cross-process primitive without taking AgentSession::state_mu_.
// This is required in worker/finalizer paths that already hold state or mutation
// locks. Errors return true so every caller fails closed, and the caller latches
// the atomic plus emits the visible error at its own safe boundary.
bool read_cancel_file_fail_closed(const std::string& session_id, std::string& error) {
    error.clear();
    if (session_id.empty()) return false;
    auto observed = cancel_file_requested(session_id);
    if (!observed) {
        error = observed.err;
        return true;
    }
    return observed.value();
}

void latch_cancel_observation_error(EventQueue& events, std::atomic<bool>& cancel_flag,
                                    const std::string& error) {
    cancel_flag.store(true, std::memory_order_release);
    emit_error_event(events, "Unable to observe cancellation: " + error);
}

bool same_goal_state(const std::optional<GoalState>& a, const std::optional<GoalState>& b) {
    if (a.has_value() != b.has_value()) return false;
    if (!a) return true;
    return a->criteria == b->criteria && a->paused == b->paused && a->updated == b->updated;
}

std::string goal_continuation_prompt(const std::string& criteria) {
    return "Continue working toward the persistent goal until every criterion is fully met.\n\n"
           "Goal criteria:\n" + criteria +
           "\n\nInspect the current transcript and workspace, make concrete and verifiable progress, "
           "and do not redefine success around a smaller task. When every criterion is fully satisfied, "
           "respond with GOAL_MET on a line by itself. If any criterion remains unmet, do not respond "
           "with GOAL_MET; continue working instead.";
}

bool has_goal_met_marker(std::string_view text) {
    size_t begin = 0;
    while (begin <= text.size()) {
        size_t end = text.find('\n', begin);
        if (end == std::string_view::npos) end = text.size();
        size_t first = begin;
        size_t last = end;
        while (first < last && std::isspace(static_cast<unsigned char>(text[first]))) ++first;
        while (last > first && std::isspace(static_cast<unsigned char>(text[last - 1]))) --last;
        if (last - first == 8 && text.substr(first, last - first) == "GOAL_MET") return true;
        if (end == text.size()) break;
        begin = end + 1;
    }
    return false;
}

void emit_goal_event(EventQueue& events, Event::Kind kind, const std::string& status,
                     const std::string& text, const SessionMeta& meta,
                     uint32_t continuation = 0) {
    Event event;
    event.kind = kind;
    event.name = "goal";
    event.text = text;
    event.is_error = kind == Event::Kind::Error;
    event.input = Json::object();
    event.input["status"] = status;
    event.input["criteria"] = meta.goal ? meta.goal->criteria : "";
    event.input["paused"] = meta.goal && meta.goal->paused;
    event.input["updated"] = static_cast<int64_t>(meta.goal ? meta.goal->updated : 0);
    event.input["continuation"] = static_cast<int64_t>(continuation);
    event.input["cap"] = static_cast<int64_t>(AgentSession::kGoalContinuationCap);
    event.input["armed"] = status == "active" || status == "continuation";
    event.input["waiting"] = status == "waiting";
    events.push(std::move(event));
}

constexpr const char* kModelHandoffEvent = "model_handoff";

Json model_handoff_input(std::string_view status, const ModelHandoffReport& report) {
    Json input = Json::object();
    input["status"] = std::string(status);
    input["session_id"] = report.session_id;
    input["previous_model"] = report.previous_model;
    input["model"] = report.model;
    input["token_budget"] = report.token_budget;
    input["before_tokens"] = report.before_tokens;
    input["after_tokens"] = report.after_tokens;
    input["before_messages"] = static_cast<uint64_t>(report.before_messages);
    input["after_messages"] = static_cast<uint64_t>(report.after_messages);
    input["before_annotations"] = static_cast<uint64_t>(report.before_annotations);
    input["after_annotations"] = static_cast<uint64_t>(report.after_annotations);
    input["method"] = report.method;
    input["truncated"] = report.truncated;
    input["rewritten"] = report.rewritten;
    input["unchanged"] = report.unchanged;
    input["cancelled"] = report.cancelled;
    Json warnings = Json::array();
    for (const auto& warning : report.warnings) warnings.push_back(warning);
    input["warnings"] = std::move(warnings);
    return input;
}

void emit_model_handoff_event(EventQueue& events, Event::Kind kind, std::string_view status,
                              const std::string& text, const ModelHandoffReport& report) {
    Event event;
    event.kind = kind;
    event.name = kModelHandoffEvent;
    event.id = report.session_id;
    event.text = text;
    event.is_error = kind == Event::Kind::Error;
    event.input = model_handoff_input(status, report);
    events.push(std::move(event));
}

std::string trim_handoff_copy(std::string_view text) {
    size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    size_t end = text.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return std::string(text.substr(begin, end - begin));
}

bool parse_handoff_budget(std::string_view text, uint64_t& budget) {
    if (text.empty()) return false;
    uint64_t parsed = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto result = std::from_chars(begin, end, parsed);
    if (result.ec != std::errc() || result.ptr != end || parsed == 0) return false;
    budget = parsed;
    return true;
}

uint64_t default_handoff_budget(const Config& cfg, const SessionMeta& session,
                                const std::string& target_model) {
    // Handoff runs in the session's existing harness, exactly like the turn
    // loop. The target provider does not select a different harness; only its
    // bare model id informs model-specific context defaults. Explicit budgets
    // bypass this function entirely.
    const std::string harness = session.backend.empty() ? "native" : session.backend;
    const std::string target_model_id = ProviderRegistry::split_model_spec(target_model).second;
    const uint64_t compact_at = cfg.effective_compact_at(harness, target_model_id);
    if (compact_at > 0) return compact_at;  // same input threshold as the turn loop
    const uint64_t window = cfg.effective_context_window(harness, target_model_id);
    const uint64_t output_reserve = cfg.effective_max_tokens(harness);
    const uint64_t budget = window > output_reserve ? window - output_reserve : window;
    return budget == 0 ? 1 : budget;
}

std::string message_list_generation(const std::vector<Message>& messages) {
    Json array = Json::array();
    for (const auto& message : messages) array.push_back(message.to_json());
    return array.dump();
}

struct AnnotationRestoreResult {
    std::vector<Message> messages;
    size_t preserved = 0;
    std::string error;
};

AnnotationRestoreResult restore_error_annotations(
    const std::vector<Message>& original,
    const std::vector<Message>& compacted,
    const std::vector<size_t>& sources) {
    AnnotationRestoreResult result;
    if (sources.size() != compacted.size()) {
        result.error = "compaction source map does not match transferred messages";
        return result;
    }
    for (size_t i = 1; i < sources.size(); ++i) {
        if (sources[i] < sources[i - 1]) {
            result.error = "compaction source map is not ordered";
            return result;
        }
    }

    // An annotation's anchor is the number of real conversation messages that
    // preceded it. Snap's identity map restores exact positions. Summary maps
    // old ranges to summary/ack and recent messages to their original indices,
    // so recent failed turns keep their original user prompt adjacent for
    // /retry while annotations inside summarized ranges remain ordered.
    std::vector<std::pair<size_t, Message>> annotations;
    size_t conversation_index = 0;
    for (const auto& message : original) {
        if (!message.error.empty()) {
            annotations.emplace_back(conversation_index, message);
        } else {
            ++conversation_index;
        }
    }

    result.messages.reserve(compacted.size() + annotations.size());
    size_t next_annotation = 0;
    for (size_t i = 0; i < compacted.size(); ++i) {
        while (next_annotation < annotations.size() &&
               annotations[next_annotation].first <= sources[i]) {
            result.messages.push_back(annotations[next_annotation].second);
            ++result.preserved;
            ++next_annotation;
        }
        result.messages.push_back(compacted[i]);
    }
    while (next_annotation < annotations.size()) {
        result.messages.push_back(annotations[next_annotation].second);
        ++result.preserved;
        ++next_annotation;
    }
    return result;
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

static std::string normalize_subagent_backend(std::string_view raw) {
    std::string b;
    b.reserve(raw.size());
    for (char c : raw) b.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    while (!b.empty() && std::isspace(static_cast<unsigned char>(b.front()))) b.erase(b.begin());
    while (!b.empty() && std::isspace(static_cast<unsigned char>(b.back()))) b.pop_back();
    if (b == "claude-code" || b == "claude_code") return "claude";
    if (b == "mistral" || b == "mistral-vibe" || b == "mistral_vibe") return "vibe";
    return b;
}

static void resolve_subagent_target(const Config& cfg, const SessionMeta& parent_meta,
                                    const Json& input, std::string& out_backend,
                                    std::string& out_model) {
    std::string model = tools_internal::first_string(input, {"model"});
    std::string backend = normalize_subagent_backend(
        tools_internal::first_string(input, {"backend", "harness"}));
    if (backend.empty() && !model.empty()) {
        if (auto bs = cfg.backend_spec(model)) {
            backend = bs->first;
            model = bs->second;
        }
    }
    if (backend.empty() && model.empty() && parent_meta.backend != "native") {
        backend = parent_meta.backend;
        model = parent_meta.model;
    }
    if (backend.empty()) backend = "native";
    if (backend == "native") {
        if (model.empty()) model = cfg.model;
        if (model.empty()) model = parent_meta.model;
    }
    out_backend = std::move(backend);
    out_model = std::move(model);
}

static PermissionMode resolve_subagent_mode(PermissionMode parent_mode, std::string_view raw) {
    PermissionMode mode = parent_mode;
    std::string m;
    for (char c : raw) m.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (m == "read_only" || m == "readonly" || m == "read-only") mode = PermissionMode::ReadOnly;
    else if (m == "plan") mode = PermissionMode::Plan;
    else if (m == "auto" || m == "auto_approve" || m == "auto-approve") mode = PermissionMode::AutoApprove;
    else if (m == "full") mode = PermissionMode::Full;
    else if (m == "ask") mode = PermissionMode::Ask;
    if (parent_mode == PermissionMode::ReadOnly || parent_mode == PermissionMode::Plan) {
        return PermissionMode::ReadOnly;
    }
    return mode;
}

static std::string sanitize_subagent_tag(std::string_view raw) {
    std::string out;
    out.reserve(std::min<size_t>(raw.size(), 48));
    for (char c : raw) {
        if (out.size() >= 48) break;
        if (c == '\r' || c == '\n' || c == ']' || c == '=') out.push_back(' ');
        else if (c == ' ') out.push_back('_');
        else out.push_back(c);
    }
    return out;
}

static std::string one_line_snippet(std::string_view s, size_t max_chars = 96) {
    std::string out;
    out.reserve(std::min(s.size(), max_chars + 4));
    bool sp = false;
    for (char c : s) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!out.empty()) sp = true;
            continue;
        }
        if (sp) {
            out.push_back(' ');
            sp = false;
        }
        out.push_back(c);
        if (out.size() >= max_chars) {
            out += "...";
            break;
        }
    }
    return out;
}

void forward_subagent_control_event(EventQueue* parent, Event event, const std::string& child_id,
                                    uint32_t& step_count, std::string& last_action,
                                    bool& had_error, bool& status_dirty, std::set<std::string>& edits) {
    if (event.kind == Event::Kind::Done || event.kind == Event::Kind::UserMessageCommitted) return;
    if (event.kind == Event::Kind::Error) {
        had_error = true;
        if (!event.text.empty()) {
            last_action = one_line_snippet("Error: " + event.text);
            status_dirty = true;
        }
        return;
    }
    // File edits join the parent's turn: its file list and undo are built from them.
    if (event.kind == Event::Kind::ToolEnd && edits.erase(event.id) > 0 && parent != nullptr) {
        event.id = child_id + ":" + event.id;
        return parent->push(std::move(event));
    }
    if (event.kind == Event::Kind::ToolStart) {
        static const std::set<std::string> kEdits = {"write", "write_file", "create_file", "edit", "edit_file",
                                                     "multi_edit", "multiedit", "notebookedit"};
        std::string lower = event.name;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (parent != nullptr && kEdits.count(lower) > 0) {
            edits.insert(event.id);
            Event edit = event;
            edit.id = child_id + ":" + event.id;
            parent->push(std::move(edit));
        }
        ++step_count;
        const std::string detail = one_line_snippet(event.name.empty() ? event.text : event.name, 72);
        if (!detail.empty()) {
            last_action = detail;
            status_dirty = true;
        }
        return;
    }
    if (event.kind == Event::Kind::TextDelta) {
        if (!event.text.empty()) {
            const std::string snip = one_line_snippet(event.text, 80);
            if (!snip.empty()) {
                last_action = snip;
                status_dirty = true;
            }
        }
        return;
    }
    if (event.kind == Event::Kind::PermissionRequest ||
        event.kind == Event::Kind::QuestionRequest ||
        event.kind == Event::Kind::UsageUpdate) {
        if (event.id.empty()) event.id = child_id;
        if (parent != nullptr) {
            parent->push(std::move(event));
        } else if (event.kind == Event::Kind::PermissionRequest && event.permission_reply) {
            event.permission_reply->set_value(Decision::Deny);
        } else if (event.kind == Event::Kind::QuestionRequest && event.question_reply) {
            try {
                event.question_reply->set_value("");
            } catch (const std::future_error&) {}
        }
    }
}

std::string bound_utf8_head_tail(std::string_view text, size_t max_bytes) {
    if (text.size() <= max_bytes) return std::string(text);
    const size_t raw_head = max_bytes * 65 / 100;
    const size_t raw_tail = max_bytes > raw_head ? (max_bytes - raw_head) : 0;
    size_t head_end = raw_head;
    while (head_end > 0 && (static_cast<unsigned char>(text[head_end]) & 0xC0) == 0x80) --head_end;
    size_t tail_start = text.size() > raw_tail ? (text.size() - raw_tail) : text.size();
    while (tail_start < text.size() && (static_cast<unsigned char>(text[tail_start]) & 0xC0) == 0x80) ++tail_start;
    if (tail_start <= head_end) return std::string(text.substr(0, head_end));
    const size_t omitted = tail_start - head_end;
    std::string out;
    out.reserve(head_end + (text.size() - tail_start) + 96);
    out.append(text.substr(0, head_end));
    out += "\n\n... [" + std::to_string(omitted) + " bytes omitted from verbose output] ...\n\n";
    out.append(text.substr(tail_start));
    return out;
}

ToolOutput run_subagent_call(const std::shared_ptr<DelegateState>& state, const Json& input,
                             const std::string& parent_call_id) {
    const std::string prompt = tools_internal::first_string(input, {"prompt", "task", "text"});
    if (prompt.empty()) return tools_internal::tool_error("spawn_subagent requires a non-empty prompt");
    if (state->cancel != nullptr && state->cancel->load(std::memory_order_acquire))
        return tools_internal::tool_error("Subagent cancelled");

    Config child_cfg = state->cfg;
    const int64_t depth = child_cfg.raw_extra.get_int("_delegate_depth", 0);
    if (depth > 0) return tools_internal::tool_error("Nested subagent calls are not allowed");
    child_cfg.raw_extra["_delegate_depth"] = Json(static_cast<int64_t>(depth + 1));

    // The user's choice for this kind of work wins over whatever the main model asks for.
    const SubagentRole* kind = find_subagent_role(tools_internal::first_string(input, {"agent"}));
    Json target = input;
    if (kind || tools_internal::first_string(input, {"model", "backend", "harness"}).empty()) {
        const SubagentChoice choice = child_cfg.effective_subagent(kind ? kind->id : "task");
        target = Json::object();
        target["model"] = choice.model;
        if (!choice.effort.empty()) child_cfg.effort = choice.effort;
    }
    if (kind != nullptr) {
        // Built-in coding roles never need the macOS computer-use tool schema or prompt.
        child_cfg.computer_use = false;
    }
    std::string backend;
    std::string model;
    resolve_subagent_target(child_cfg, state->parent_meta, target, backend, model);
    const PermissionMode child_mode =
        resolve_subagent_mode(state->parent_meta.mode, tools_internal::first_string(input, {"mode"}));
    std::string role = tools_internal::first_string(input, {"role", "description", "title"});
    if (role.empty()) role = make_title(prompt);
    std::set<std::string> forwarded_edits;

    std::filesystem::path child_cwd = state->parent_meta.cwd;
    std::string branch;
    const bool want_worktree = input.get_bool("worktree", false);
    if (want_worktree && child_mode != PermissionMode::ReadOnly && !child_cwd.empty() &&
        git::is_repo(child_cwd)) {
        git::WorktreeCreateOptions wopts;
        const std::string short_id = std::to_string(unix_time_ms() & 0xFFFFFFull);
        wopts.branch = "gc/sub/" + short_id;
        wopts.base_ref = "HEAD";
        auto wt = git::create_worktree_ex(child_cwd, wopts);
        if (wt) {
            child_cwd = wt.value().path;
            branch = wt.value().branch;
        }
    }

    SessionMeta child_meta = SessionMeta::create_new(child_cwd, model, backend);
    child_meta.parent = state->parent_meta.id;
    child_meta.title = "Subagent: " + role;
    child_meta.mode = child_mode;
    child_meta.temporary = true;  // the answer lives in the parent; no thread is left behind
    child_cfg.mode = child_mode;

    std::shared_ptr<SessionStore> store = state->store;
    if (!store) store = std::make_shared<SessionStore>();
    AgentSession child(child_cfg, child_meta, store, /*ephemeral=*/true);

    auto emit_subagent_update = [&](std::string_view status, std::string_view action, uint32_t steps) {
        if (state->events == nullptr || parent_call_id.empty()) return;
        Event up;
        up.kind = Event::Kind::SubagentUpdate;
        up.id = parent_call_id;
        up.text = std::string(action);
        Json meta = Json::object();
        meta["role"] = role;
        meta["backend"] = backend;
        meta["model"] = model;
        meta["branch"] = branch;
        meta["steps"] = static_cast<int64_t>(steps);
        meta["status"] = std::string(status);
        up.input = std::move(meta);
        state->events->push(std::move(up));
    };

    uint32_t step_count = 0;
    std::string last_action = "Starting " + Config::harness_display_name(backend) + "...";
    emit_subagent_update("running", last_action, step_count);

    auto started = child.send_prompt(
        kind ? std::string("You are a subagent. ") + kind->brief +
                   " Do only this work, then report briefly what you did, which files, and how you checked it.\n\n" + prompt
             : prompt);
    if (!started) {
        emit_subagent_update("error", started.err, step_count);
        return tools_internal::tool_error("Unable to start subagent: " + started.err);
    }

    bool had_error = false;
    auto last_emit = std::chrono::steady_clock::now();
    while (child.is_running()) {
        bool status_dirty = false;
        uint32_t steps_before = step_count;
        for (Event& event : child.events().drain()) {
            forward_subagent_control_event(state->events, std::move(event), child_meta.id,
                                           step_count, last_action, had_error, status_dirty, forwarded_edits);
        }
        const auto now = std::chrono::steady_clock::now();
        if (status_dirty &&
            (step_count != steps_before ||
             std::chrono::duration_cast<std::chrono::milliseconds>(now - last_emit).count() >= 120)) {
            emit_subagent_update("running", last_action, step_count);
            last_emit = now;
        }
        if (state->cancel != nullptr && state->cancel->load(std::memory_order_acquire)) child.cancel();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    child.wait_idle();
    bool tail_dirty = false;
    for (Event& event : child.events().drain()) {
        forward_subagent_control_event(state->events, std::move(event), child_meta.id,
                                       step_count, last_action, had_error, tail_dirty, forwarded_edits);
    }

    if (state->cancel != nullptr && state->cancel->load(std::memory_order_acquire)) {
        emit_subagent_update("cancelled", "Cancelled", step_count);
        return tools_internal::tool_error("Subagent cancelled");
    }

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
        if (had_error) {
            emit_subagent_update("error", "Failed without a textual response", step_count);
            return tools_internal::tool_error("Subagent failed without a textual response");
        }
        answer = "Subagent completed without a textual response";
    }
    answer = bound_utf8_head_tail(answer, 16 * 1024);
    emit_subagent_update(had_error ? "error" : "completed", "", step_count);
    std::string header = "[subagent harness=" + sanitize_subagent_tag(backend) +
                         " role=" + sanitize_subagent_tag(role) +
                         " steps=" + std::to_string(step_count) +
                         " branch=" + sanitize_subagent_tag(branch) + "]\n";
    return ToolOutput{header + answer, had_error, {}};
}

ToolOutput run_subagents_batch(const std::shared_ptr<DelegateState>& state, const Json& input,
                               const std::string& parent_call_id) {
    const Json& arr = input["agents"];
    if (!arr.is_array() || arr.as_array().empty()) {
        return tools_internal::tool_error("spawn_subagents requires a non-empty agents array");
    }
    const auto& items = arr.as_array();
    const size_t n = std::min<size_t>(items.size(), 6);
    const size_t max_conc = std::clamp<size_t>(
        static_cast<size_t>(std::max<int64_t>(1, input.get_int("max_concurrency", 4))), 1, 6);

    std::vector<ToolOutput> results(n);
    std::atomic<size_t> next_idx{0};
    const size_t workers = std::min(n, max_conc);
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (size_t w = 0; w < workers; ++w) {
        threads.emplace_back([&]() {
            for (;;) {
                const size_t i = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (i >= n) break;
                const std::string child_call_id =
                    (parent_call_id.empty() ? "batch" : parent_call_id) + ":sub:" + std::to_string(i);
                const Json& item = items[i];
                if (state->events != nullptr) {
                    Event ts;
                    ts.kind = Event::Kind::ToolStart;
                    ts.id = child_call_id;
                    ts.name = "spawn_subagent";
                    ts.input = item;
                    state->events->push(std::move(ts));
                }
                results[i] = item.is_object()
                                 ? run_subagent_call(state, item, child_call_id)
                                 : tools_internal::tool_error("Each agent entry must be an object");
                if (state->events != nullptr) {
                    Event te;
                    te.kind = Event::Kind::ToolEnd;
                    te.id = child_call_id;
                    te.name = "spawn_subagent";
                    te.input = item;
                    te.text = results[i].content;
                    te.is_error = results[i].is_error;
                    state->events->push(std::move(te));
                }
            }
        });
    }
    for (auto& th : threads) {
        if (th.joinable()) th.join();
    }

    std::string combined;
    bool any_error = false;
    for (size_t i = 0; i < n; ++i) {
        if (results[i].is_error) any_error = true;
        const std::string role = items[i].is_object()
                                     ? tools_internal::first_string(items[i], {"role", "description", "backend", "harness"})
                                     : ("agent " + std::to_string(i + 1));
        if (!combined.empty()) combined += "\n\n";
        combined += "### Subagent " + std::to_string(i + 1) +
                    (role.empty() ? "" : " (" + role + ")") + "\n" + results[i].content;
    }
    return ToolOutput{std::move(combined), any_error && n == 1, {}};
}

std::unique_ptr<ITool> make_spawn_subagent_tool(const std::shared_ptr<DelegateState>& state,
                                                const char* tool_name) {
    ToolDef definition{
        tool_name,
        "Run a subagent turn on another harness or native agent (returns its answer). "
        "Omit model for external harnesses unless overriding their default. "
        "`agent` (task, sonic, scout or reviewer) picks the model the user chose for that kind of work.",
        tools_internal::make_schema(
            {{"prompt", tools_internal::string_schema()},
             {"agent", tools_internal::string_schema()},
             {"role", tools_internal::string_schema()},
             {"backend", tools_internal::string_schema()},
             {"harness", tools_internal::string_schema()},
             {"model", tools_internal::string_schema()},
             {"mode", tools_internal::string_schema()},
             {"worktree", tools_internal::boolean_schema()}},
            {"prompt"})};
    return std::make_unique<tools_internal::BasicTool>(
        std::move(definition), false,
        [state](const Json& input, ToolContext& ctx) {
            return run_subagent_call(state, input, ctx.tool_call_id);
        },
        [tool_name](const Json& input) {
            const std::string role = tools_internal::first_string(input, {"role", "description"});
            const std::string prompt = tools_internal::first_string(input, {"prompt", "task", "text"});
            const std::string label = !role.empty() ? role : (prompt.size() > 80 ? prompt.substr(0, 80) + "..." : prompt);
            return std::string(tool_name) + " " + label;
        });
}

std::unique_ptr<ITool> make_spawn_subagents_tool(const std::shared_ptr<DelegateState>& state) {
    Json item_schema = tools_internal::make_schema(
        {{"prompt", tools_internal::string_schema()},
         {"agent", tools_internal::string_schema()},
         {"role", tools_internal::string_schema()},
         {"backend", tools_internal::string_schema()},
         {"harness", tools_internal::string_schema()},
         {"model", tools_internal::string_schema()},
         {"mode", tools_internal::string_schema()},
         {"worktree", tools_internal::boolean_schema()}},
        {"prompt"});
    Json agents_schema = Json::object();
    agents_schema["type"] = "array";
    agents_schema["items"] = std::move(item_schema);
    ToolDef definition{
        "spawn_subagents",
        "Run multiple subagents in parallel across different harnesses or roles, rendering live subagent cards in chat.",
        tools_internal::make_schema(
            {{"agents", std::move(agents_schema)},
             {"max_concurrency", tools_internal::integer_schema()}},
            {"agents"})};
    return std::make_unique<tools_internal::BasicTool>(
        std::move(definition), false,
        [state](const Json& input, ToolContext& ctx) {
            return run_subagents_batch(state, input, ctx.tool_call_id);
        },
        [](const Json& input) {
            const size_t n = input["agents"].is_array() ? input["agents"].as_array().size() : 0;
            return "spawn_subagents (" + std::to_string(n) + " agents)";
        });
}

}  // namespace

std::string deduplicate_unchanged_read_output(
    const std::vector<Message>& history,
    const std::filesystem::path& cwd,
    const Json& read_input,
    const std::string& raw_output,
    const Message* current_round_results) {
    constexpr size_t kMinDedupBytes = 1024;
    if (raw_output.size() < kMinDedupBytes) return raw_output;

    const std::string raw_path = tools_internal::first_string(read_input, {"path", "file_path", "file"});
    if (raw_path.empty()) return raw_output;

    auto normalize_key = [&](const Json& inp, const std::string& rp) {
        std::filesystem::path p(rp);
        if (!p.is_absolute() && !cwd.empty()) p = cwd / p;
        return std::make_tuple(p.lexically_normal().generic_string(),
                               inp.get_int("offset", 1),
                               inp.get_int("limit", 250));
    };
    const auto target_key = normalize_key(read_input, raw_path);

    std::unordered_map<std::string, std::tuple<std::string, int64_t, int64_t>> read_uses;
    for (const auto& msg : history) {
        for (const auto& blk : msg.content) {
            if (blk.kind != Block::Kind::ToolUse || blk.name != "read" || blk.id.empty()) continue;
            const std::string p = tools_internal::first_string(blk.input, {"path", "file_path", "file"});
            if (p.empty()) continue;
            read_uses.emplace(blk.id, normalize_key(blk.input, p));
        }
    }

    auto matches_message = [&](const Message& msg) -> bool {
        for (const auto& blk : msg.content) {
            if (blk.kind != Block::Kind::ToolResult || blk.is_error || blk.tool_use_id.empty()) continue;
            const auto it = read_uses.find(blk.tool_use_id);
            if (it == read_uses.end() || it->second != target_key) continue;
            if (blk.text == raw_output) return true;
        }
        return false;
    };

    bool found = false;
    for (const auto& msg : history) {
        if (matches_message(msg)) {
            found = true;
            break;
        }
    }
    if (!found && current_round_results != nullptr) {
        found = matches_message(*current_round_results);
    }
    if (!found) return raw_output;

    int64_t line_cnt = 0;
    for (char c : raw_output) {
        if (c == '\n') ++line_cnt;
    }
    if (!raw_output.empty() && raw_output.back() != '\n') ++line_cnt;
    const int64_t offset = std::get<1>(target_key);
    const int64_t end_line = offset + std::max<int64_t>(1, line_cnt) - 1;
    return "[unchanged since earlier read in this conversation — " + raw_path +
           " lines " + std::to_string(offset) + ".." + std::to_string(end_line) +
           " (" + std::to_string(raw_output.size()) + " bytes) is already shown verbatim above]";
}

bool is_synthetic_summary_anchor(std::string_view text) noexcept {
    constexpr std::string_view marker = "[Conversation summary]";
    if (!text.starts_with(marker)) return false;
    // compact.cpp writes marker + '\n' at byte zero. Treat the marker alone,
    // CRLF, and other whitespace boundaries as synthetic too (fail closed for
    // malformed/hand-edited handoffs), but do not reject a longer word such as
    // "[Conversation summary]ish" or marker-like prose later in a prompt.
    if (text.size() == marker.size()) return true;
    return std::isspace(static_cast<unsigned char>(text[marker.size()])) != 0;
}

bool is_retry_anchor_valid(std::string_view text) noexcept {
    return !is_synthetic_summary_anchor(text);
}

bool is_retry_anchor_valid(const Message& message) {
    std::string text;
    for (const Block& block : message.content) {
        if (block.kind != Block::Kind::Text) continue;
        if (!text.empty()) text += '\n';
        text += block.text;
    }
    return is_retry_anchor_valid(text);
}

static std::optional<std::string> turn_effort(const Config& cfg, const SessionMeta& meta) {
    if (!meta.backend.empty() && meta.backend != "native") return cfg.effective_effort(meta.backend);
    const std::string& model = meta.model.empty() ? cfg.model : meta.model;
    return cfg.effective_effort(ProviderRegistry::split_model_spec(model).first);
}

// Tells the thread's model to hand the coding to its subagents.
static std::string orchestration_prompt() {
    std::string out =
        "Orchestration mode is on. You are the lead. Subagents, which run on models the user picked for each kind of "
        "work, do the implementation. Start them with the `spawn_subagent` tool (from the `greencode` server if you "
        "have MCP servers), not with subagents of your own.\n"
        "`agent` is one of:\n";
    for (const SubagentRole& role : subagent_roles())
        out += std::string("- ") + role.id + ": " + role.purpose + "\n";
    out +=
        "Rules:\n"
        "- You do: understand the request, read the code you need, decide the approach, split the work, review.\n"
        "- Delegate every file change and its test runs, even when you could do it faster yourself. Only fix a line "
        "or two yourself, during review.\n"
        "- A subagent does not see this conversation. Give it the goal, the exact files, the decisions you made, the "
        "limits, and how to check the result.\n"
        "- Run subagents in parallel only when they touch different files.\n"
        "- If a call returns an id because the subagent is still working, call `wait_subagent` until you have the "
        "report. Work still running when you finish your reply is stopped.\n"
        "- Then read the actual changes yourself. Send wrong work back with specific corrections, and finish only "
        "when it is right.\n"
        "- Answer questions that need no file change directly, without subagents.";
    return out;
}

// The subagents an external agent started during one turn, through HelperBridge.
class HelperJobs {
public:
    HelperJobs(std::shared_ptr<DelegateState> state, std::chrono::seconds patience)
        : state_(std::move(state)), patience_(patience) {
        state_->cancel = &stopped_;
    }

    Json call(const std::string& tool, const Json& input) {
        const std::string id = tool == "wait_subagent" ? input.get_str("id") : start(input);
        std::unique_lock<std::mutex> lk(mu_);
        const auto job = jobs_.find(id);
        if (job == jobs_.end()) return reply(id.empty() ? "GreenCode is stopping this turn" : "No such subagent: " + id, true);
        // Many agents give up on a tool call after a minute, so a long job is waited for in pieces.
        cv_.wait_for(lk, patience_, [&] { return job->second.done; });
        if (!job->second.done)
            return reply("Subagent " + id + " is still working. Call wait_subagent with id \"" + id + "\".", false);
        return reply(job->second.out.content, job->second.out.is_error);
    }

    void stop() { stopped_ = true; }

    // Ends every job; none touches the event queue afterwards.
    void finish() {
        stop();
        std::vector<std::thread> threads;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& [id, job] : jobs_) threads.push_back(std::move(job.thread));
        }
        for (std::thread& t : threads) t.join();
    }

private:
    struct Job {
        std::thread thread;
        ToolOutput out;
        bool done = false;
    };

    static Json reply(const std::string& text, bool error) {
        Json out = Json::object();
        out["text"] = text;
        out["error"] = error;
        return out;
    }

    std::string start(const Json& request) {
        Json input = Json::object();
        const SubagentRole* kind = find_subagent_role(request.get_str("agent"));
        input["agent"] = kind ? kind->id : "task";
        input["prompt"] = request.get_str("prompt");
        input["role"] = request.get_str("title");
        std::lock_guard<std::mutex> lk(mu_);
        if (stopped_) return {};
        const std::string id = "sub-" + std::to_string(jobs_.size() + 1);
        jobs_[id].thread = std::thread([this, id, input] {
            const std::string card = state_->parent_meta.id + ":" + std::to_string(unix_time_ms()) + ":" + id;
            Event begin;
            begin.kind = Event::Kind::ToolStart;
            begin.id = card;
            begin.name = "spawn_subagent";
            begin.input = input;
            state_->events->push(std::move(begin));
            ToolOutput out;
            try {
                out = run_subagent_call(state_, input, card);
            } catch (const std::exception& e) {
                out = tools_internal::tool_error(std::string("Subagent failed: ") + e.what());
            }
            Event end;
            end.kind = Event::Kind::ToolEnd;
            end.id = card;
            end.name = "spawn_subagent";
            end.text = out.content;
            end.is_error = out.is_error;
            state_->events->push(std::move(end));
            {
                std::lock_guard<std::mutex> done(mu_);
                jobs_[id].out = std::move(out);
                jobs_[id].done = true;
            }
            cv_.notify_all();
        });
        return id;
    }

    std::shared_ptr<DelegateState> state_;
    const std::chrono::seconds patience_;
    std::atomic<bool> stopped_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    std::map<std::string, Job> jobs_;
};

static bool orchestrates(const Config& cfg, const SessionMeta& meta) {
    return cfg.orchestration && cfg.can_orchestrate(meta.backend) &&
           meta.mode != PermissionMode::Plan && meta.mode != PermissionMode::ReadOnly &&  // nothing to implement
           !meta.orchestration_run_id && cfg.raw_extra.get_int("_delegate_depth", 0) == 0;  // is a helper itself
}

void AgentSession::route_to_agent(const Config& cfg, SessionMeta& meta) {
    if (meta.backend != "native") return;
    if (auto spec = cfg.backend_spec(meta.model)) {
        std::tie(meta.backend, meta.model) = *spec;
        return;
    }
    // The API answers a Claude Code sign-in with 429.
    const auto [provider, model] = ProviderRegistry::split_model_spec(meta.model);
    if (provider == "anthropic" &&
        std::any_of(cfg.backends.begin(), cfg.backends.end(),
                    [](const BackendCfg& b) { return b.name == "claude" && b.available && b.enabled; }) &&
        AuthStore::status("anthropic", cfg).source == "claude-cli") {
        meta.backend = "claude";
        meta.model = model;
    }
}

AgentSession::AgentSession(Config cfg, SessionMeta meta, std::shared_ptr<SessionStore> store,
                           bool ephemeral)
    : cfg_(std::move(cfg)), meta_(std::move(meta)), store_(std::move(store)) {
    ephemeral_.store(ephemeral, std::memory_order_release);
    temporary_.store(ephemeral && meta_.temporary, std::memory_order_release);
    meta_.temporary = ephemeral && meta_.temporary;
    if (!store_) store_ = std::make_shared<SessionStore>();
    if (meta_.cwd.empty()) {
        std::error_code ec;
        meta_.cwd = std::filesystem::current_path(ec);
        if (ec) meta_.cwd = ".";
    }
    if (meta_.backend.empty()) meta_.backend = "native";
    // An agent backend without a model runs its own default; cfg.model names a native one.
    if (meta_.model.empty() && meta_.backend == "native") meta_.model = cfg_.model;
    route_to_agent(cfg_, meta_);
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
}

AgentSession::~AgentSession() {
    // Destroying an idle session must not pause a persisted active goal. An
    // actual active-turn shutdown is an explicit stop and does pause it.
    if (running_.load(std::memory_order_acquire) || handoff_active_.load(std::memory_order_acquire)) cancel();
    join_worker();
    std::lock_guard<std::mutex> lock(active_backends_mutex);
    active_backends.erase(this);
}

SessionMeta AgentSession::meta() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return meta_;
}

bool AgentSession::goal_armed_locked() const noexcept {
    return !ephemeral_.load(std::memory_order_acquire) && meta_.goal && !meta_.goal->paused &&
           !cancel_flag_.load(std::memory_order_acquire) &&
           (goal_continuation_pending_ || goal_turn_active_);
}

bool AgentSession::goal_armed() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return goal_armed_locked();
}

uint32_t AgentSession::goal_continuation_count() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return goal_continuation_count_;
}

Result<SessionMeta> AgentSession::mutate_queue(const QueueUpdate& update) {
    // Fail closed before apply_pending_queue_commands: even that read path can
    // create command/lock sidecars for an untouched desktop draft.
    if (is_ephemeral())
        return Result<SessionMeta>::failure("queue mutation requires a persisted thread");
    apply_pending_queue_commands();

    std::unique_lock<std::mutex> state_lock(state_mu_);
    if (is_ephemeral())
        return Result<SessionMeta>::failure("queue mutation requires a persisted thread");
    if (!store_ || meta_.id.empty())
        return Result<SessionMeta>::failure("no session store or session id");
    const std::string id = meta_.id;

    // Never reverse this order. In particular, callers must not hold a store
    // mutation guard and then call queued_turns/enqueue_turn/remove_queued_turn.
    auto mutation = SessionStore::lock_mutation(id);
    if (!mutation.ok()) return Result<SessionMeta>::failure(mutation.error());
    auto loaded = store_->load_meta(id);
    if (!loaded) return Result<SessionMeta>::failure(loaded.err);
    SessionMeta latest = std::move(loaded.value());
    if (latest.id != id)
        return Result<SessionMeta>::failure("session identity changed during queue mutation");

    auto next = latest.queue;
    auto updated = update(next, latest);
    if (!updated) return Result<SessionMeta>::failure(updated.err);

    const SessionMeta before = meta_;
    auto commit = [&](const SessionMeta& committed) {
        if (!same_goal_state(before.goal, committed.goal)) {
            // A queue writer must never leave a synthetic continuation armed
            // against a goal generation it did not knowingly preserve.
            goal_continuation_pending_ = false;
            goal_continuation_count_ = 0;
            goal_turn_active_ = false;
        }
        meta_.queue = committed.queue;
        meta_.goal = committed.goal;
        meta_.updated = committed.updated;
        std::error_code ec;
        const auto stamp = std::filesystem::last_write_time(session_meta_path(id), ec);
        if (ec)
            queue_sync_stamp_.reset();
        else
            queue_sync_stamp_ = stamp;
    };

    if (next == latest.queue) {
        // A duplicate/already-committed check is often a no-op. Adopt the disk
        // generation without an unnecessary rewrite, but still return it only
        // while both guards prove that it is current.
        commit(latest);
        return Result<SessionMeta>::success(std::move(latest));
    }

    latest.queue = std::move(next);
    latest.updated = unix_time_ms();
    auto saved = store_->save_meta(latest);
    if (!saved) return Result<SessionMeta>::failure(saved.err);
    commit(latest);
    return Result<SessionMeta>::success(std::move(latest));
}

Result<SessionMeta> AgentSession::mutate_meta_locked(const MetaUpdate& update,
                                                      const MetaCommit& commit,
                                                      bool allow_create) const {
    // Caller holds state_mu_. Never reverse this order: handoff CAS uses the
    // same state -> mutation order, and store methods are reentrant here.
    // Fail closed before lock_mutation/load_meta: either can create sidecars,
    // and allow_create must never turn an untouched draft into a saved thread.
    if (is_ephemeral())
        return Result<SessionMeta>::failure("operation requires a persisted thread");
    if (!store_ || meta_.id.empty())
        return Result<SessionMeta>::failure("no session store or session id");
    auto mutation = SessionStore::lock_mutation(meta_.id);
    if (!mutation.ok()) return Result<SessionMeta>::failure(mutation.error());

    auto loaded = store_->load_meta(meta_.id);
    SessionMeta latest;
    if (loaded) {
        latest = std::move(loaded.value());
    } else if (allow_create && loaded.err.rfind("session not found:", 0) == 0) {
        latest = meta_;
    } else {
        return Result<SessionMeta>::failure(loaded.err);
    }

    auto updated = update(latest);
    if (!updated) return Result<SessionMeta>::failure(updated.err);
    auto saved = store_->save_meta(latest);
    if (!saved) return Result<SessionMeta>::failure(saved.err);

    // Memory changes happen only after persistence succeeds, while the outer
    // state and mutation guards still exclude handoff and other goal writers.
    commit(latest);
    return Result<SessionMeta>::success(std::move(latest));
}

Result<SessionMeta> AgentSession::save_queue_locked(const std::vector<QueuedTurn>& queue) const {
    // Caller holds state_mu_. Draft queues are deliberately memory-only.
    if (is_ephemeral()) {
        meta_.queue = queue;
        meta_.updated = unix_time_ms();
        goal_continuation_pending_ = false;
        goal_continuation_count_ = 0;
        goal_turn_active_ = false;
        return Result<SessionMeta>::success(meta_);
    }
    const SessionMeta before = meta_;
    return mutate_meta_locked(
        [&](SessionMeta& latest) -> Result<void> {
            latest.queue = queue;
            latest.updated = unix_time_ms();
            return Result<void>::success();
        },
        [&](const SessionMeta& latest) {
            if (!same_goal_state(before.goal, latest.goal)) {
                goal_continuation_pending_ = false;
                goal_continuation_count_ = 0;
                goal_turn_active_ = false;
            }
            meta_.queue = latest.queue;
            meta_.goal = latest.goal;
            meta_.updated = latest.updated;
        },
        true);
}

std::vector<Message> AgentSession::messages() const {
    // An untouched desktop draft has no persisted transcript. In particular,
    // do not call load_full here: MutationGuard would create a lock sidecar.
    if (is_ephemeral()) {
        if (!is_temporary()) return {};
        std::lock_guard<std::mutex> lock(state_mu_);
        return temp_messages_;
    }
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

bool AgentSession::is_ephemeral() const noexcept {
    return ephemeral_.load(std::memory_order_acquire);
}

void AgentSession::set_temporary(bool temporary) {
    std::lock_guard<std::mutex> lock(state_mu_);
    if (!ephemeral_.load(std::memory_order_acquire)) return;
    if (running_.load(std::memory_order_acquire) || !temp_messages_.empty()) return;
    meta_.temporary = temporary;
    temporary_.store(temporary, std::memory_order_release);
}

bool AgentSession::is_temporary() const noexcept {
    return temporary_.load(std::memory_order_acquire);
}

Result<void> AgentSession::promote_ephemeral(const SessionMeta& meta) {
    // Autonomy is never draft state. Even a crafted caller cannot persist or
    // arm a goal by promoting an ephemeral session.
    if (meta.temporary)
        return Result<void>::failure("temporary chat cannot be persisted");
    if (meta.goal)
        return Result<void>::failure("a goal requires an already persisted thread");
    // send_prompt and public handoff_model take worker_mu_ for their complete
    // lifecycle. Holding it here makes "check idle + save + clear ephemeral"
    // one serialized operation, not a racy sequence of public setters.
    std::lock_guard<std::mutex> worker_lock(worker_mu_);
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        if (!ephemeral_.load(std::memory_order_acquire))
            return Result<void>::failure("session is not an ephemeral draft");
        if (meta_.temporary || meta.temporary)
            return Result<void>::failure("temporary chat cannot be persisted");
        if (meta.id != meta_.id)
            return Result<void>::failure("draft promotion must preserve the same session id");
        if (running_.load(std::memory_order_acquire) ||
            handoff_active_.load(std::memory_order_acquire)) {
            return Result<void>::failure("cannot promote a draft while a turn, command, or handoff is active");
        }
    }

    // A finished worker may still be inside its finalizer even though running_
    // is already false. Reap it before touching meta_; send/handoff remain
    // excluded by worker_mu_ while the join and recheck complete.
    if (worker_.joinable()) {
        if (worker_.get_id() == std::this_thread::get_id())
            return Result<void>::failure("cannot promote a draft from its own worker");
        worker_.join();
    }

    std::lock_guard<std::mutex> state_lock(state_mu_);
    if (!ephemeral_.load(std::memory_order_acquire))
        return Result<void>::failure("session is not an ephemeral draft");
    if (meta.id != meta_.id)
        return Result<void>::failure("draft promotion must preserve the same session id");
    if (running_.load(std::memory_order_acquire) ||
        handoff_active_.load(std::memory_order_acquire)) {
        return Result<void>::failure("cannot promote a draft while a turn, command, or handoff is active");
    }
    if (!store_) return Result<void>::failure("no session store");
    // First promotion is create-only. If another publisher created this ID
    // while the draft was in memory, fail rather than overwriting its metadata.
    auto saved = store_->create_meta(meta);
    if (!saved) return Result<void>::failure(saved.err);

    // No public unchecked update_meta/set_ephemeral path exists: metadata and
    // draft mode change only after the save succeeds and while lifecycle-
    // serialized and state-locked.
    meta_ = meta;
    cfg_.model = meta_.model;
    cfg_.mode = meta_.mode;
    if (perms_) perms_->set_mode(meta_.mode);
    ephemeral_.store(false, std::memory_order_release);
    return Result<void>::success();
}

void AgentSession::set_model(std::string model) {
    std::lock_guard<std::mutex> lock(state_mu_);
    meta_.model = std::move(model);
    cfg_.model = meta_.model;
}

Result<ModelHandoffReport> AgentSession::handoff_model(std::string model, uint64_t token_budget) {
    if (is_ephemeral())
        return Result<ModelHandoffReport>::failure("model handoff requires a persisted thread");
    ModelHandoffReport report;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        report.session_id = meta_.id;
        report.previous_model = meta_.model;
    }
    report.model = model;
    report.token_budget = token_budget;

    bool expected = false;
    if (!handoff_active_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        const std::string text = "model handoff failed: another handoff is already active";
        emit_model_handoff_event(events_, Event::Kind::Error, "error", text, report);
        return Result<ModelHandoffReport>::failure(text);
    }
    ScopeGuard active_guard([this]() { handoff_active_.store(false, std::memory_order_release); });
    // Serialize the complete handoff with send_prompt and promote_ephemeral.
    // The atomic flag still gives concurrent submitters a fast failure.
    std::lock_guard<std::mutex> worker_lock(worker_mu_);

    auto busy = [&](const std::string& reason) {
        const std::string text = "model handoff failed: " + reason;
        emit_model_handoff_event(events_, Event::Kind::Error, "error", text, report);
        return Result<ModelHandoffReport>::failure(text);
    };
    bool turn_running = false;
    {
        // Same mutex as send_prompt's running/handoff check: if a turn won the
        // race just before handoff_active_ was set, its running flag is visible
        // here before this operation proceeds.
        std::lock_guard<std::mutex> lock(state_mu_);
        turn_running = running_.load(std::memory_order_acquire);
    }
    if (turn_running) return busy("wait for the active turn to finish");
    // Reap a completed worker outside state_mu_: its finalizer may still need
    // that mutex while pushing Done. worker_mu_ is already held, so join
    // directly rather than recursively taking it through join_worker().
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) worker_.join();
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        turn_running = running_.load(std::memory_order_acquire);
    }
    if (turn_running) return busy("wait for the active turn to finish");
    // Promotion may have won while this handoff waited for worker_mu_.
    if (is_ephemeral()) return busy("model handoff requires a persisted thread");
    // A new explicit operation starts with a fresh cooperative cancellation
    // generation, matching send_prompt. Acknowledge a request that predates
    // this handoff once under the same mutation guard; marker creation must not
    // be the acknowledgement mechanism. Later requests remain visible to the
    // impl's cancel_requested checks. Observation failure is fail-closed and
    // never enters the handoff or reports a successful model switch.
    std::string start_observation_error;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        if (store_ && !meta_.id.empty()) {
            auto mutation = SessionStore::lock_mutation(meta_.id);
            if (!mutation.ok()) {
                start_observation_error = mutation.error();
            } else {
                auto stale = cancel_file_requested(meta_.id);
                if (!stale) start_observation_error = stale.err;
                // stale.value() is intentionally ignored for this explicit
                // operation, just as it is for explicit send_prompt.
            }
        }
    }
    if (!start_observation_error.empty()) {
        cancel_flag_.store(true, std::memory_order_release);
        auto failed = busy("unable to observe cancellation: " + start_observation_error);
        cancel();  // no state/mutation guard remains held; disk errors stay visible
        return failed;
    }
    cancel_flag_.store(false, std::memory_order_release);
    auto result = handoff_model_impl(model, token_budget);
    if (handoff_goal_cancel_) cancel();  // impl returned; no CAS guard remains
    return result;
}

Result<ModelHandoffReport> AgentSession::handoff_model_impl(
    const std::string& model, uint64_t token_budget) {
    handoff_goal_cancel_ = false;
    if (is_ephemeral())
        return Result<ModelHandoffReport>::failure("model handoff requires a persisted thread");
    Config cfg;
    SessionMeta meta;
    std::shared_ptr<SessionStore> store;
    ModelHandoffReport report;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        cfg = cfg_;
        meta = meta_;
        store = store_;
        report.session_id = meta.id;
        report.previous_model = meta.model;
    }
    report.model = model;
    report.token_budget = token_budget;

    auto cancel_requested = [&]() {
        if (cancel_flag_.load(std::memory_order_acquire)) return true;
        std::string observation_error;
        if (read_cancel_file_fail_closed(meta.id, observation_error)) {
            if (!observation_error.empty())
                latch_cancel_observation_error(events_, cancel_flag_, observation_error);
            else
                cancel_flag_.store(true, std::memory_order_release);
            return true;
        }
        return false;
    };
    auto fail = [&](const std::string& reason) -> Result<ModelHandoffReport> {
        const std::string text = "model handoff failed: " + reason +
                                 "; model remains " + (meta.model.empty() ? cfg.model : meta.model);
        emit_model_handoff_event(events_, Event::Kind::Error, "error", text, report);
        return Result<ModelHandoffReport>::failure(text);
    };
    auto cancelled = [&](const std::string& reason) -> Result<ModelHandoffReport> {
        report.cancelled = true;
        // The caller pauses the goal after this function returns and every
        // state/mutation guard is gone. Never lock state_mu_ while CAS holds
        // its mutation guard here.
        handoff_goal_cancel_ = true;
        const std::string text = "model handoff cancelled: " + reason +
                                 "; model remains " + (meta.model.empty() ? cfg.model : meta.model);
        emit_model_handoff_event(events_, Event::Kind::Notify, "cancelled", text, report);
        return Result<ModelHandoffReport>::failure(text);
    };

    // MCP/serve use this marker to defer whole-file mutations. Hold it for the
    // entire operation on both the public and worker paths, including summary,
    // validation, CAS, commit, rollback, and status emission.
    write_turn_marker(meta.id);
    ScopeGuard marker_guard([session_id = meta.id]() { clear_turn_marker(session_id); });

    if (cancel_requested()) return cancelled("cancellation requested");
    if (model.empty() || model.find_first_of(" \t\r\n") != std::string::npos)
        return fail("usage: /model <provider/model> [token-budget]");
    const auto parts = ProviderRegistry::split_model_spec(model);
    if (parts.first.empty() || parts.second.empty())
        return fail("usage: /model <provider/model> [token-budget]");
    if (token_budget == 0) return fail("token budget must be greater than zero");

    emit_model_handoff_event(
        events_, Event::Kind::Notify, "started",
        "model handoff: " + report.previous_model + " -> " + model + " (budget ~" +
            std::to_string(token_budget) + " tokens, including system prompt)",
        report);

    if (meta.backend != "native") return fail("provider/model handoff is only available for native sessions");
    if (!store) return fail("no session store");

    // Bypass the transcript cache for both the baseline and final CAS so a
    // different SessionStore/process cannot hide an append behind stale cache.
    store->evict_from_cache(meta.id);
    auto loaded = store->load_full(meta.id);
    if (!loaded) return fail("unable to load session history: " + loaded.err);
    if (cancel_requested()) return cancelled("cancellation requested while loading history");

    const std::vector<Message> original_messages = loaded.value().messages;
    const std::string original_meta_generation = loaded.value().meta.to_json().dump();
    const std::string original_messages_generation = message_list_generation(original_messages);
    std::vector<Message> history;
    history.reserve(original_messages.size());
    for (const auto& message : original_messages) {
        if (message.error.empty()) history.push_back(message);
        else ++report.before_annotations;
    }
    report.before_messages = original_messages.size();
    report.after_messages = original_messages.size();
    report.after_annotations = report.before_annotations;

    const std::string system = build_system_prompt(cfg, meta.cwd);
    report.before_tokens = ContextCompactor::estimate_tokens(system, history);
    report.after_tokens = report.before_tokens;

    if (model == meta.model) {
        if (cancel_requested()) return cancelled("cancellation requested");
        report.unchanged = true;
        if (report.before_tokens > token_budget) {
            report.warnings.push_back(
                "existing context is over the requested budget; no model switch was requested, so no context was changed");
        }
        for (const auto& warning : report.warnings)
            emit_model_handoff_event(events_, Event::Kind::Notify, "warning", warning, report);
        const std::string text = "model: " + model + " (unchanged; context ~" +
                                 std::to_string(report.before_tokens) + "/" +
                                 std::to_string(token_budget) + " tokens; same session)";
        emit_model_handoff_event(events_, Event::Kind::CommandResult, "completed", text, report);
        return Result<ModelHandoffReport>::success(std::move(report));
    }

    // Validate the destination even when the current context already fits;
    // an unknown provider must never result in a persisted model switch.
    auto provider_result = ProviderRegistry::create_provider(cfg, model);
    if (!provider_result) return fail(provider_result.err);
    std::unique_ptr<IProvider> provider = std::move(provider_result.value());
    if (cancel_requested()) return cancelled("cancellation requested before compaction");

    ContextTransferReport failure_details;
    auto transferred = ContextCompactor::transfer(
        provider.get(), parts.second, system, history, token_budget, cfg.compaction_method,
        &cancel_flag_, &failure_details);
    auto apply_transfer_report = [&](const ContextTransferReport& transfer) {
        report.before_tokens = transfer.before_tokens;
        report.after_tokens = transfer.after_tokens;
        report.method = transfer.method;
        report.truncated = transfer.truncated;
        report.cancelled = report.cancelled || transfer.cancelled;
        report.warnings = transfer.warnings;
    };
    if (!transferred) {
        apply_transfer_report(failure_details);
        if (report.cancelled || cancel_requested()) return cancelled(transferred.err);
        return fail(transferred.err);
    }
    apply_transfer_report(transferred.value());
    if (cancel_requested()) return cancelled("cancellation requested after compaction");

    report.rewritten = report.method != "none";
    const std::vector<size_t> sources = transferred.value().message_sources;
    std::vector<Message> transferred_messages = std::move(transferred.value().messages);
    if (report.rewritten) {
        auto restored = restore_error_annotations(original_messages, transferred_messages, sources);
        report.after_annotations = restored.preserved;
        if (!restored.error.empty()) return fail(restored.error);
        if (restored.preserved != report.before_annotations) {
            return fail("failed-turn annotation preservation mismatch: expected " +
                        std::to_string(report.before_annotations) + ", restored " +
                        std::to_string(restored.preserved));
        }
        transferred_messages = std::move(restored.messages);
        report.after_messages = transferred_messages.size();
    }

    if (cancel_requested()) return cancelled("cancellation requested before commit");

    // Serialize local model/backend changes and queue accessors with the final
    // disk CAS and commit. The latest in-memory meta is used only after the
    // persisted generation is proven unchanged, so local queue/UI fields are
    // preserved without overwriting a concurrent writer.
    std::unique_lock<std::mutex> state_lock(state_mu_);
    if (meta_.id != meta.id || meta_.model != meta.model || meta_.backend != meta.backend) {
        state_lock.unlock();
        return fail("session model or backend changed while context was being transferred");
    }

    // The generation read and both commit writes must share the same mutation
    // generation. SessionStore serializes this guard with append/rewrite/save
    // in every store instance and process; holding it only for the comparison
    // would reopen the stale-read/rename data-loss window.
    auto mutation = SessionStore::lock_mutation(meta.id);
    if (!mutation.ok()) {
        state_lock.unlock();
        return fail("unable to lock session for compare-and-swap: " + mutation.error());
    }

    store->evict_from_cache(meta.id);
    auto latest = store->load_full(meta.id);
    if (!latest) {
        state_lock.unlock();
        return fail("unable to reload session for compare-and-swap: " + latest.err);
    }
    if (latest.value().meta.to_json().dump() != original_meta_generation) {
        state_lock.unlock();
        return fail("session metadata generation changed during handoff; compare-and-swap rejected");
    }
    if (message_list_generation(latest.value().messages) != original_messages_generation) {
        state_lock.unlock();
        return fail("session messages changed during handoff; compare-and-swap rejected");
    }
    if (cancel_requested()) {
        state_lock.unlock();
        return cancelled("cancellation requested before transcript commit");
    }

    SessionMeta next = meta_;
    next.model = model;
    next.updated = unix_time_ms();
    const std::string transferred_generation = message_list_generation(transferred_messages);
    auto rollback_transcript = [&](const std::string& expected_generation) -> std::string {
        // Never erase a newer concurrent append while attempting rollback.
        store->evict_from_cache(meta.id);
        auto current = store->load_full(meta.id);
        if (!current) return "; rollback reload failed: " + current.err;
        if (message_list_generation(current.value().messages) != expected_generation)
            return "; concurrent transcript change detected; rollback skipped to avoid data loss";
        auto restored = store->rewrite_messages(meta.id, original_messages);
        if (!restored) return "; transcript rollback failed: " + restored.err;
        return "";
    };

    if (report.rewritten) {
        auto rewritten = store->rewrite_messages(meta.id, transferred_messages);
        if (!rewritten) {
            state_lock.unlock();
            return fail("unable to persist transferred context: " + rewritten.err);
        }
    }

    // This is the second commit boundary. If cancellation arrives after the
    // transcript rewrite, restore the original before reporting cancellation.
    if (cancel_requested()) {
        std::string rollback;
        if (report.rewritten) rollback = rollback_transcript(transferred_generation);
        state_lock.unlock();
        if (!rollback.empty()) return fail("cancellation rollback failed" + rollback);
        return cancelled(report.rewritten
            ? "cancellation requested before metadata commit; original transcript restored"
            : "cancellation requested before metadata commit");
    }

    auto saved = store->save_meta(next);
    if (!saved) {
        std::string rollback;
        if (report.rewritten) rollback = rollback_transcript(transferred_generation);
        state_lock.unlock();
        return fail("unable to save session metadata: " + saved.err + rollback);
    }
    meta_ = std::move(next);
    cfg_.model = model;
    state_lock.unlock();
    mutation.reset();

    for (const auto& warning : report.warnings)
        emit_model_handoff_event(events_, Event::Kind::Notify, "warning", warning, report);

    std::ostringstream text;
    text << "model: " << report.previous_model << " -> " << model << "; same session, ";
    if (report.rewritten) {
        text << "context transferred via " << report.method << " (~" << report.before_tokens << " -> ~"
             << report.after_tokens << "/" << report.token_budget << " tokens, "
             << report.before_messages << " -> " << report.after_messages << " messages)";
    } else {
        text << "context already fits (~" << report.after_tokens << "/" << report.token_budget
             << " tokens); no compaction needed";
    }
    if (report.before_annotations > 0) {
        text << "; annotations " << report.after_annotations << "/" << report.before_annotations
             << " preserved";
    }
    if (report.truncated) text << "; content omission reported above";
    emit_model_handoff_event(events_, Event::Kind::CommandResult, "completed", text.str(), report);
    return Result<ModelHandoffReport>::success(std::move(report));
}

bool AgentSession::try_run_model_handoff(const std::string& text) {
    if (text.size() < 2 || text[0] != '/') return false;
    const size_t sp = text.find_first_of(" \t");
    const std::string name = text.substr(1, sp == std::string::npos ? std::string::npos : sp - 1);
    if (name != "model") return false;
    const std::string arg = sp == std::string::npos ? "" : trim_handoff_copy(text.substr(sp + 1));
    // Bare /model remains a status query handled by the existing slash command.
    if (arg.empty()) return false;
    // On an untouched draft, /model is a memory-only metadata edit. Never
    // start a provider-backed context handoff or create turn/lock files.
    if (is_ephemeral()) return false;

    ModelHandoffReport report;
    Config cfg;
    SessionMeta session;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        cfg = cfg_;
        session = meta_;
        report.session_id = meta_.id;
        report.previous_model = meta_.model;
    }
    auto usage = [&]() {
        const std::string message =
            "usage: /model <provider/model> [token-budget] (or /model <provider/model> --budget <token-budget>)";
        emit_model_handoff_event(events_, Event::Kind::Error, "error", message, report);
        return true;
    };

    std::istringstream stream(arg);
    std::vector<std::string> tokens;
    for (std::string token; stream >> token;) tokens.push_back(std::move(token));
    if (tokens.empty() || tokens.size() > 3) return usage();
    report.model = tokens[0];

    std::string budget_text;
    if (tokens.size() == 2) {
        if (tokens[1] == "--budget") return usage();
        if (tokens[1].rfind("--budget=", 0) == 0) budget_text = tokens[1].substr(9);
        else budget_text = tokens[1];
    } else if (tokens.size() == 3) {
        if (tokens[1] != "--budget") return usage();
        budget_text = tokens[2];
    }

    uint64_t budget = 0;
    if (!budget_text.empty()) {
        if (!parse_handoff_budget(budget_text, budget)) return usage();
    } else {
        if (tokens.size() > 1) return usage();
        budget = default_handoff_budget(cfg, session, report.model);
    }

    // This worker route is reached through send_prompt_impl: the explicit send
    // acknowledged stale state before launch. The worker start gate and this
    // impl's cancel_requested checks honor later requests around its marker.
    // Do not add a second acknowledgement here.
    auto result = handoff_model_impl(report.model, budget);
    if (handoff_goal_cancel_) cancel();  // impl returned; no CAS guard remains
    handoff_committed_ = result.ok && !result.value().unchanged;
    return true;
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

std::optional<std::string> AgentSession::effective_effort() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return turn_effort(cfg_, meta_);
}

void AgentSession::update_config(Config cfg) {
    std::lock_guard<std::mutex> lock(state_mu_);
    cfg_ = std::move(cfg);
    if (meta_.model.empty() && meta_.backend == "native") meta_.model = cfg_.model;
    cfg_.mode = meta_.mode;
}

Result<void> AgentSession::send_prompt(std::string text, std::vector<ImageAttachment> images) {
    return send_prompt_impl(std::move(text), std::move(images), false);
}

Result<void> AgentSession::send_prompt_automatic(std::string text, std::vector<ImageAttachment> images) {
    return send_prompt_impl(std::move(text), std::move(images), true);
}

Result<void> AgentSession::send_prompt_impl(std::string text, std::vector<ImageAttachment> images,
                                            bool automatic) {
    // A real prompt must be promoted by AppState first, unless this is a
    // Synara-style temporary chat that intentionally runs strictly in memory.
    if (is_ephemeral() && !is_temporary() && !AgentSession::is_slash_command(text))
        return Result<void>::failure("the draft has not been persisted");
    // Fail fast before taking the lifecycle lock or joining a worker. In
    // particular, a concurrent submit must not wait for the active turn and
    // then accidentally run as a second turn.
    if (running_.load(std::memory_order_acquire))
        return Result<void>::failure("Agent session is already running");
    if (handoff_active_.load(std::memory_order_acquire))
        return Result<void>::failure("Agent session has a model handoff in progress");

    // Worker lifecycle lock is taken before state_mu_. The first locked check
    // closes the race between the atomic pre-check and this thread waiting for
    // worker_mu_; only an idle worker is joined below.
    std::lock_guard<std::mutex> worker_lock(worker_mu_);
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        if (running_.load(std::memory_order_acquire))
            return Result<void>::failure("Agent session is already running");
        if (handoff_active_.load(std::memory_order_acquire))
            return Result<void>::failure("Agent session has a model handoff in progress");
    }
    // Join without state_mu_ held: the finishing worker's finalizer may need
    // that mutex to push Done. send_prompt_impl callers are serialized by worker_mu_,
    // so no new turn can start between the check above and this join.
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) worker_.join();
    std::string start_error;
    bool cancel_before_start = false;
    {
        std::unique_lock<std::mutex> lock(state_mu_);
        // A handoff can begin while the old worker is being reaped; recheck
        // both flags before publishing the new running generation.
        if (running_.load(std::memory_order_acquire))
            return Result<void>::failure("Agent session is already running");
        if (handoff_active_.load(std::memory_order_acquire))
            return Result<void>::failure("Agent session has a model handoff in progress");

        // Both paths serialize with publishers and pop observers. Explicit
        // input acknowledges a pre-existing request as stale; automatic input
        // consumes it as cancellation and preserves the latched generation.
        if (!is_ephemeral() && store_ && !meta_.id.empty()) {
            auto mutation = SessionStore::lock_mutation(meta_.id);
            if (!mutation.ok()) {
                start_error = mutation.error();
            } else {
                auto observed = cancel_file_requested(meta_.id);
                if (!observed) {
                    start_error = observed.err;
                } else if (automatic &&
                           (observed.value() || cancel_flag_.load(std::memory_order_acquire))) {
                    cancel_before_start = true;
                }
                // For explicit input, observed.value() is intentionally ignored:
                // this is the user acknowledgement, not an automatic drain.
            }
        } else if (automatic && cancel_flag_.load(std::memory_order_acquire)) {
            cancel_before_start = true;
        }
        if (start_error.empty()) {
            if (!automatic) cancel_flag_.store(false, std::memory_order_release);
            if (cancel_before_start) cancel_flag_.store(true, std::memory_order_release);
            turn_committed_.store(false, std::memory_order_release);
            running_.store(true, std::memory_order_release);
        }
    }
    if (!start_error.empty()) {
        cancel_flag_.store(true, std::memory_order_release);
        emit_error_event(events_, "Unable to serialize turn-start cancellation: " + start_error);
        return Result<void>::failure("Unable to start agent turn: " + start_error);
    }
    if (automatic && cancel_before_start) {
        // Pause/disarm before the worker emits its cancelled Done. No provider
        // or user-message commit is reachable because the start gate below
        // observes the preserved flag and returns before dispatch.
        cancel();  // worker_mu_ is held, but state/mutation guards are not
    }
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
    if (is_ephemeral()) return;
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
    // Draft queues are memory-only and must not consume external command files
    // or create metadata/lock records before the first real prompt.
    if (is_ephemeral()) return;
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
    std::vector<QueuedTurn> steers;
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
        const bool direct_steer = backend && backend->can_steer() &&
            std::all_of(steers.begin(), steers.end(), [](const QueuedTurn& turn) {
                return turn.images.empty();
            });
        if (direct_steer) {
            for (const auto& turn : steers) backend->steer(turn.text);
        } else {
            // Re-check running_ under steer_mu_: the turn may have ended between
            // the apply above and now (e.g. this accessor ran on the UI thread
            // after the worker's final drain point). An external steer that
            // missed the turn must not dangle in a memory-only queue — convert
            // it to a durable queued follow-up instead. The turn-end sweep in
            // run_turn_worker pairs with this check (it clears running_ before
            // swapping external_steer_queue_ under the same mutex), so no
            // interleaving can lose an external steer. In-process steers keep
            // their existing semantics (late ones ride the next turn). Image
            // steers always take this path because external steer is text-only.
            bool pushed = false;
            {
                std::lock_guard<std::mutex> lock(steer_mu_);
                if (running_.load(std::memory_order_acquire)) {
                    for (auto& turn : steers) external_steer_queue_.push_back(std::move(turn));
                    pushed = true;
                }
            }
            if (!pushed) {
                std::lock_guard<std::mutex> lock(state_mu_);
                for (auto& turn : steers) meta_.queue.push_back(std::move(turn));
                meta_.updated = unix_time_ms();
                changed = true;
            }
        }
    }
    if (changed) {
        std::string persistence_error;
        {
            std::unique_lock<std::mutex> lock(state_mu_);
            auto result = save_queue_locked(meta_.queue);
            if (!result) persistence_error = result.err;
        }
        if (!persistence_error.empty())
            emit_error_event(events_, "Unable to save queue commands: " + persistence_error);
        // Record only a successful save. A failed save leaves the stamp stale
        // so the next accessor reloads instead of hiding the divergence.
        if (persistence_error.empty()) {
            std::error_code sec;
            const auto saved_stamp = std::filesystem::last_write_time(session_meta_path(id), sec);
            if (!sec) {
                std::lock_guard<std::mutex> lock(state_mu_);
                queue_sync_stamp_ = saved_stamp;
            }
        }
    }
}

void AgentSession::enqueue_turn(std::string text, std::vector<ImageAttachment> images) {
    if (text.empty() && images.empty()) return;
    apply_pending_queue_commands();
    std::string persistence_error;
    {
        std::unique_lock<std::mutex> lock(state_mu_);
        std::vector<QueuedTurn> next = meta_.queue;
        next.emplace_back(std::move(text), std::move(images));
        auto result = save_queue_locked(next);
        if (!result) persistence_error = result.err;
    }
    if (!persistence_error.empty())
        emit_error_event(events_, "Unable to save queued turn: " + persistence_error);
}

std::vector<std::string> AgentSession::queued_turns() const {
    const auto entries = queued_turn_entries();
    std::vector<std::string> texts;
    texts.reserve(entries.size());
    for (const auto& turn : entries) texts.push_back(turn.text);
    return texts;
}

std::vector<QueuedTurn> AgentSession::queued_turn_entries() const {
    apply_pending_queue_commands();
    std::lock_guard<std::mutex> lock(state_mu_);
    return meta_.queue;
}

bool AgentSession::remove_queued_turn(size_t index) {
    apply_pending_queue_commands();
    std::string persistence_error;
    {
        std::unique_lock<std::mutex> lock(state_mu_);
        if (index >= meta_.queue.size()) return false;
        std::vector<QueuedTurn> next = meta_.queue;
        next.erase(next.begin() + static_cast<std::ptrdiff_t>(index));
        auto result = save_queue_locked(next);
        if (!result) persistence_error = result.err;
    }
    if (!persistence_error.empty()) {
        emit_error_event(events_, "Unable to remove queued turn: " + persistence_error);
        return false;
    }
    return true;
}

bool AgentSession::set_queued_turn(size_t index, std::string text) {
    if (text.empty()) return false;
    apply_pending_queue_commands();
    std::string persistence_error;
    {
        std::unique_lock<std::mutex> lock(state_mu_);
        if (index >= meta_.queue.size()) return false;
        std::vector<QueuedTurn> next = meta_.queue;
        next[index].text = std::move(text);
        auto result = save_queue_locked(next);
        if (!result) persistence_error = result.err;
    }
    if (!persistence_error.empty()) {
        emit_error_event(events_, "Unable to edit queued turn: " + persistence_error);
        return false;
    }
    return true;
}

void AgentSession::clear_queued_turns() {
    apply_pending_queue_commands();
    std::string persistence_error;
    {
        std::unique_lock<std::mutex> lock(state_mu_);
        auto result = save_queue_locked({});
        if (!result) persistence_error = result.err;
    }
    if (!persistence_error.empty())
        emit_error_event(events_, "Unable to clear queued turns: " + persistence_error);
}

std::optional<QueuedTurn> AgentSession::pop_next_queued_turn() {
    return pop_next_queued_turn_impl(true);
}

std::optional<QueuedTurn> AgentSession::pop_next_queued_turn_explicit() {
    return pop_next_queued_turn_impl(false);
}

std::optional<QueuedTurn> AgentSession::pop_next_queued_turn_impl(bool observe_cancellation) {
    // Automatic Done drains observe before command I/O and again after it,
    // then close the final observation/pop race with the durable save's guard.
    // The explicit Resume variant deliberately skips only those observations;
    // its following fresh send_prompt performs the stale-file acknowledgement.
    if (observe_cancellation && cancel_observed()) return std::nullopt;
    apply_pending_queue_commands();
    if (observe_cancellation && cancel_observed()) return std::nullopt;

    std::optional<QueuedTurn> next;
    std::string persistence_error;
    std::string observation_error;
    bool cancelled = false;
    {
        std::unique_lock<std::mutex> lock(state_mu_);
        std::optional<SessionStore::MutationGuard> mutation;
        if (!is_ephemeral() && store_ && !meta_.id.empty()) {
            mutation.emplace(SessionStore::lock_mutation(meta_.id));
            if (!mutation->ok()) {
                if (observe_cancellation) observation_error = mutation->error();
                else persistence_error = mutation->error();
            }
        }
        if (observe_cancellation && observation_error.empty()) {
            cancelled = mutation ? cancel_observed_locked(observation_error)
                                 : cancel_flag_.load(std::memory_order_acquire);
        }
        if (observation_error.empty() && persistence_error.empty() && !cancelled &&
            !meta_.queue.empty()) {
            next = meta_.queue.front();
            std::vector<QueuedTurn> remaining = meta_.queue;
            remaining.erase(remaining.begin());
            auto result = save_queue_locked(remaining);
            if (!result) persistence_error = result.err;
        }
    }
    if (!observation_error.empty()) {
        latch_cancel_observation_error(events_, cancel_flag_, observation_error);
        cancel();
        return std::nullopt;
    }
    if (cancelled) {
        cancel();  // no state/mutation guard remains held
        return std::nullopt;
    }
    if (!persistence_error.empty()) {
        emit_error_event(events_, "Unable to pop queued turn: " + persistence_error);
        return std::nullopt;
    }
    return next;
}

std::optional<std::string> AgentSession::pop_next_goal_continuation() {
    // Drafts have no durable goal or autonomous continuation. Return before
    // queue command processing or load_meta can create lock/metadata sidecars.
    if (is_ephemeral()) return std::nullopt;
    if (cancel_observed()) return std::nullopt;
    // Queue commands may have arrived since the frontend's Done event. Check
    // them here as well as in the finalizer so user work always has priority.
    apply_pending_queue_commands();
    if (cancel_observed()) return std::nullopt;

    SessionMeta snapshot;
    std::string prompt;
    std::string persistence_error;
    uint32_t continuation = 0;
    bool cap_reached = false;
    {
        std::unique_lock<std::mutex> lock(state_mu_);
        std::optional<SessionStore::MutationGuard> mutation;
        std::string observation_error;
        if (store_ && !meta_.id.empty()) {
            mutation.emplace(SessionStore::lock_mutation(meta_.id));
            if (!mutation->ok()) observation_error = mutation->error();
        }
        bool cancelled = false;
        if (observation_error.empty())
            cancelled = cancel_observed_locked(observation_error);
        if (!observation_error.empty() || cancelled) {
            // Fail closed without claiming an unknown disk pause. Release in
            // state -> mutation reverse order before re-entering cancel().
            goal_continuation_pending_ = false;
            goal_turn_active_ = false;
            mutation.reset();
            lock.unlock();
            if (!observation_error.empty())
                latch_cancel_observation_error(events_, cancel_flag_, observation_error);
            cancel();
            return std::nullopt;
        }

        std::string reload_error;
        if (store_ && !meta_.id.empty()) {
            // Reentrant with the boundary guard: reload, observation and the
            // prompt/cap decision share one state -> mutation critical section.
            auto disk = store_->load_meta(meta_.id);
            if (disk) {
                if (!same_goal_state(meta_.goal, disk.value().goal)) {
                    meta_.goal = disk.value().goal;
                    meta_.updated = disk.value().updated;
                    goal_continuation_pending_ = false;
                    goal_continuation_count_ = 0;
                    goal_turn_active_ = false;
                }
            } else {
                reload_error = disk.err;
            }
        }
        if (!reload_error.empty()) {
            goal_continuation_pending_ = false;
            goal_turn_active_ = false;
            mutation.reset();
            lock.unlock();
            emit_error_event(events_, "Unable to reload goal before continuation: " + reload_error);
            return std::nullopt;
        }
        if (running_.load(std::memory_order_acquire) || !goal_continuation_pending_)
            return std::nullopt;
        if (!meta_.goal || meta_.goal->paused || cancel_flag_.load(std::memory_order_acquire)) {
            goal_continuation_pending_ = false;
            goal_turn_active_ = false;
            return std::nullopt;
        }
        // Leave the pending mark intact: after the queued user turn (or a
        // queued local command) finishes, the same eligibility can be served.
        if (!meta_.queue.empty()) return std::nullopt;

        snapshot = meta_;
        if (goal_continuation_count_ >= kGoalContinuationCap) {
            cap_reached = true;
            continuation = goal_continuation_count_;
            const std::optional<GoalState> expected_goal = snapshot.goal;
            auto result = mutate_meta_locked(
                [&](SessionMeta& latest) -> Result<void> {
                    if (!latest.goal)
                        return Result<void>::failure("goal disappeared before cap commit");
                    if (!same_goal_state(expected_goal, latest.goal))
                        return Result<void>::failure("goal changed before cap commit");
                    latest.goal->paused = true;
                    latest.updated = unix_time_ms();
                    latest.goal->updated = latest.updated;
                    return Result<void>::success();
                },
                [&](const SessionMeta& latest) {
                    meta_.goal = latest.goal;
                    meta_.updated = latest.updated;
                    goal_continuation_pending_ = false;
                    goal_turn_active_ = false;
                    snapshot = latest;
                });
            if (result) snapshot = std::move(result.value());
            else {
                persistence_error = result.err;
                // Fail closed without changing meta_.goal: a failed pause write
                // must never leave a retryable armed loop.
                goal_continuation_pending_ = false;
                goal_turn_active_ = false;
                snapshot = meta_;
            }
        } else {
            goal_continuation_pending_ = false;
            goal_turn_active_ = true;
            continuation = ++goal_continuation_count_;
            prompt = goal_continuation_prompt(meta_.goal->criteria);
        }
    }

    if (cap_reached) {
        if (!persistence_error.empty()) {
            emit_goal_event(events_, Event::Kind::Error, "error",
                            "goal cap commit failed: " + persistence_error, snapshot, continuation);
        } else {
            emit_goal_event(events_, Event::Kind::Notify, "cap_reached",
                            "goal paused: automatic continuation cap (" +
                                std::to_string(kGoalContinuationCap) + ") reached",
                            snapshot, continuation);
        }
        return std::nullopt;
    }

    emit_goal_event(events_, Event::Kind::Notify, "continuation",
                    "goal continuation " + std::to_string(continuation) + "/" +
                        std::to_string(kGoalContinuationCap) + ": " + snapshot.goal->criteria,
                    snapshot, continuation);
    return prompt;
}

void AgentSession::steer(std::string text, std::vector<ImageAttachment> images) {
    if (text.empty() && images.empty()) return;
    apply_pending_queue_commands();
    bool external_turn = false;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        external_turn = !meta_.backend.empty() && meta_.backend != "native";
    }
    std::shared_ptr<IBackend> backend;
    {
        std::lock_guard<std::mutex> lock(active_backends_mutex);
        const auto it = active_backends.find(this);
        if (it != active_backends.end()) backend = it->second;
    }
    if (backend || external_turn) {
        if (backend && images.empty() && backend->can_steer()) return backend->steer(text);
        // External steer is text-only. Images run as a follow-up instead: the
        // turn-end sweep moves these to the durable queue without dropping them.
        // external_turn also covers the small startup window before the worker
        // publishes its backend, which must never look like a native turn.
        std::unique_lock<std::mutex> lock(steer_mu_);
        if (running_.load(std::memory_order_acquire)) {
            external_steer_queue_.emplace_back(std::move(text), std::move(images));
            return;
        }
        lock.unlock();
        return enqueue_turn(std::move(text), std::move(images));
    }
    std::lock_guard<std::mutex> lock(steer_mu_);
    steer_queue_.emplace_back(std::move(text), std::move(images));
}

bool AgentSession::can_steer() const {
    std::lock_guard<std::mutex> lock(active_backends_mutex);
    const auto it = active_backends.find(this);
    return it == active_backends.end() || it->second->can_steer();
}

bool AgentSession::can_steer_images() const {
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        if (!meta_.backend.empty() && meta_.backend != "native") return false;
    }
    std::lock_guard<std::mutex> lock(active_backends_mutex);
    return active_backends.find(this) == active_backends.end();
}

std::vector<std::string> AgentSession::pending_steers() const {
    const auto entries = pending_steer_entries();
    std::vector<std::string> texts;
    texts.reserve(entries.size());
    for (const auto& turn : entries) texts.push_back(turn.text);
    return texts;
}

std::vector<QueuedTurn> AgentSession::pending_steer_entries() const {
    std::lock_guard<std::mutex> lock(steer_mu_);
    return steer_queue_;
}

void AgentSession::cancel() {
    cancel_flag_.store(true, std::memory_order_release);
    // Cancellation of a draft is memory-only even if a crafted caller somehow
    // attached goal-like state; it must not create or pause a disk record.
    if (is_ephemeral()) return;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        if ((!meta_.goal || meta_.goal->paused) &&
            !goal_continuation_pending_ && !goal_turn_active_) {
            return;  // no persistent/active autonomy needs a metadata write
        }
    }
    SessionMeta snapshot;
    std::string persistence_error;
    bool changed = false;
    uint32_t continuation = 0;
    {
        std::unique_lock<std::mutex> lock(state_mu_);
        continuation = goal_continuation_count_;
        snapshot = meta_;
        auto result = mutate_meta_locked(
            [&](SessionMeta& latest) -> Result<void> {
                if (latest.goal && !latest.goal->paused) {
                    changed = true;
                    latest.goal->paused = true;
                    latest.updated = unix_time_ms();
                    latest.goal->updated = latest.updated;
                }
                return Result<void>::success();
            },
            [&](const SessionMeta& latest) {
                meta_.goal = latest.goal;
                meta_.updated = latest.updated;
                goal_continuation_pending_ = false;
                goal_turn_active_ = false;
                snapshot = latest;
            },
            true);
        if (result) {
            snapshot = std::move(result.value());
        } else {
            persistence_error = result.err;
            // Preserve meta_.goal on failure, but disarm the runtime so the
            // failed stop cannot be bypassed by a frontend Done drain.
            goal_continuation_pending_ = false;
            goal_turn_active_ = false;
            snapshot = meta_;
        }
    }
    if (!persistence_error.empty()) {
        emit_goal_event(events_, Event::Kind::Error, "error",
                        "goal pause persistence failed: " + persistence_error, snapshot, continuation);
    } else if (changed) {
        emit_goal_event(events_, Event::Kind::Notify, "paused",
                        "goal paused: cancellation requested", snapshot, continuation);
    }
}

bool AgentSession::cancel_observed_locked(std::string& error) {
    error.clear();
    if (cancel_flag_.load(std::memory_order_acquire)) return true;
    if (is_ephemeral() || !store_ || meta_.id.empty()) return false;
    // The caller holds the outer mutation guard; this public primitive is
    // reentrant on the owning thread and therefore cannot self-deadlock.
    auto observed = cancel_file_requested(meta_.id);
    if (!observed) {
        error = observed.err;
        return true;
    }
    if (observed.value()) {
        cancel_flag_.store(true, std::memory_order_release);
        return true;
    }
    return cancel_flag_.load(std::memory_order_acquire);
}

bool AgentSession::cancel_observed() {
    // Once latched, cancellation is sticky until an explicit fresh send. Do
    // not repeatedly emit lock errors or consume a newer request on every poll.
    if (cancel_flag_.load(std::memory_order_acquire)) return true;
    if (is_ephemeral()) return false;
    bool observed = false;
    std::string observation_error;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        if (!store_ || meta_.id.empty()) return cancel_flag_.load(std::memory_order_acquire);
        auto mutation = SessionStore::lock_mutation(meta_.id);
        if (!mutation.ok()) observation_error = mutation.error();
        else observed = cancel_observed_locked(observation_error);
    }
    // cancel() re-enters state_mu_ and the metadata guard, so it must remain
    // outside the critical section above. On an observation error it disarms
    // runtime autonomy but cannot truthfully promise a disk pause; its own
    // Result/Error path reports that separate persistence failure.
    if (!observation_error.empty()) {
        latch_cancel_observation_error(events_, cancel_flag_, observation_error);
        cancel();
        return true;
    }
    if (observed) {
        cancel();
        return true;
    }
    return cancel_flag_.load(std::memory_order_acquire);
}

void AgentSession::join_worker() {
    std::lock_guard<std::mutex> lock(worker_mu_);
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) worker_.join();
}

void AgentSession::wait_idle() {
    join_worker();
}

Result<void> AgentSession::rewind_to(size_t message_index) {
    if (is_ephemeral()) return Result<void>::failure("Cannot rewind an unsaved draft");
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

    // The transcript changed, so any external agent must be restarted even if
    // the following metadata save reports an error.
    backend_reset_.store(true, std::memory_order_release);
    std::unique_lock<std::mutex> lock(state_mu_);
    auto result = mutate_meta_locked(
        [&](SessionMeta& latest) -> Result<void> {
            latest.updated = unix_time_ms();
            latest.backend_session.clear();
            // Preserve the reloaded goal and every unrelated concurrent field.
            return Result<void>::success();
        },
        [&](const SessionMeta& latest) {
            meta_.updated = latest.updated;
            meta_.backend_session = latest.backend_session;
            meta_.goal = latest.goal;
            // A synthetic prompt based on the dropped context is no longer
            // safe. Active goals become waiting and need explicit resume.
            goal_continuation_pending_ = false;
            goal_continuation_count_ = 0;
            goal_turn_active_ = false;
        },
        true);
    if (!result) return Result<void>::failure(result.err);
    return Result<void>::success();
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
    // Capture draft mode for this worker generation. Promotion happens on the
    // UI thread before either send entry point, never underneath an active worker.
    const bool ephemeral = is_ephemeral();
    // Fresh turn: drop the previous turn's recorded error and handoff outcome
    // (worker thread only).
    turn_error_.clear();
    handoff_committed_ = false;
    turn_committed_.store(false, std::memory_order_release);
    goal_met_ = false;
    bool model_handoff = false;
    bool model_turn = false;
    // Only an already-armed activation may evaluate GOAL_MET or schedule its
    // next synthetic turn. In particular, a normal user turn after restart
    // must not implicitly re-arm a persisted active-but-waiting goal.
    bool goal_turn_was_armed = false;
    std::optional<GoalState> goal_turn_generation;
    // Constructed after the snapshot variables so they outlive it (reverse
    // destruction order); session_id binds to meta.id, which may be created below.
    // on_running_false sweeps steers that missed the turn's last drain point into
    // durable queued follow-ups: it runs after running_ is cleared and before Done
    // is pushed, so a steer consumed by a concurrent queue accessor in that window
    // is converted instead of dangling in the memory-only steer queue.
    TurnFinalizer turn_finalizer(running_, events_, cancel_flag_,
        ephemeral ? nullptr : store, meta.id, turn_error_,
        handoff_committed_, turn_committed_, [this, ephemeral]() {
            // Sweep external steers that missed the turn's last drain point into
            // durable queued follow-ups. Runs after running_ is cleared and
            // before Done is pushed, paired with the running_ re-check under
            // steer_mu_ in apply_pending_queue_commands, so no interleaving can
            // lose an external steer. In-process steers (steer_queue_) are left
            // untouched: late ones keep riding the next turn, as before.
            std::vector<QueuedTurn> orphaned;
            {
                std::lock_guard<std::mutex> lock(steer_mu_);
                orphaned.swap(external_steer_queue_);
            }
            if (orphaned.empty()) return;
            if (ephemeral) {
                std::lock_guard<std::mutex> lock(state_mu_);
                for (const auto& turn : orphaned) meta_.queue.push_back(turn);
                meta_.updated = unix_time_ms();
                return;
            }
            std::string persistence_error;
            {
                std::unique_lock<std::mutex> lock(state_mu_);
                const SessionMeta before = meta_;
                auto result = mutate_meta_locked(
                    [&](SessionMeta& latest) -> Result<void> {
                        for (const auto& turn : orphaned) latest.queue.push_back(turn);
                        latest.updated = unix_time_ms();
                        return Result<void>::success();
                    },
                    [&](const SessionMeta& latest) {
                        if (!same_goal_state(before.goal, latest.goal)) {
                            goal_continuation_pending_ = false;
                            goal_continuation_count_ = 0;
                            goal_turn_active_ = false;
                        }
                        meta_.queue = latest.queue;
                        meta_.goal = latest.goal;
                        meta_.updated = latest.updated;
                    },
                    true);
                if (!result) persistence_error = result.err;
            }
            if (!persistence_error.empty()) {
                // Do not drop the steer silently on a failed save. Requeue it
                // for the next idle queue sweep and surface the failure.
                {
                    std::lock_guard<std::mutex> lock(steer_mu_);
                    external_steer_queue_.insert(external_steer_queue_.begin(),
                                                 orphaned.begin(), orphaned.end());
                }
                Event event;
                event.kind = Event::Kind::Error;
                event.text = "Unable to save orphaned steering: " + persistence_error;
                event.is_error = true;
                events_.push(std::move(event));
            }
        });

    ScopeGuard meta_finalizer([this, &meta, &permissions, &model_handoff, &model_turn,
                               &goal_turn_was_armed, &goal_turn_generation, ephemeral]() {
        // Handoff owns its metadata CAS/commit/rollback. A generic turn-final
        // save here could overwrite the concurrent generation that CAS just
        // rejected, so do not save stale worker metadata on this path.
        if (model_handoff) return;
        meta.updated = unix_time_ms();
        // Adopt queue edits before taking the outer transaction. Command-file
        // operations are deliberately not consumed while running_ is true.
        resync_queue_from_disk();

        // Local commands on an untouched draft update memory only. In
        // particular, do not call mutate_meta_locked here: its allow_create
        // path would persist the draft merely because a local command ended.
        if (ephemeral) {
            std::lock_guard<std::mutex> lock(state_mu_);
            meta_.title = meta.title;
            meta_.total_usage = meta.total_usage;
            meta_.updated = meta.updated;
            meta_.mode = permissions->mode();
            if (meta_.backend == meta.backend) meta_.backend_session = meta.backend_session;
            goal_continuation_pending_ = false;
            goal_continuation_count_ = 0;
            goal_turn_active_ = false;
            turn_committed_.store(turn_error_.empty() &&
                                      !cancel_flag_.load(std::memory_order_acquire),
                                  std::memory_order_release);
            return;
        }

        bool emit_goal = false;
        Event::Kind goal_kind = Event::Kind::Notify;
        std::string goal_status;
        std::string goal_text;
        SessionMeta goal_event_meta;
        uint32_t goal_continuation = 0;
        bool cancellation_observed = false;
        std::string persistence_error;
        SessionMeta before;
        {
            std::unique_lock<std::mutex> lock(state_mu_);
            before = meta_;
            bool next_pending = model_turn ? false : goal_continuation_pending_;
            uint32_t next_count = goal_continuation_count_;
            auto result = mutate_meta_locked(
                [&](SessionMeta& latest) -> Result<void> {
                    // Merge only turn-owned fields into the latest generation;
                    // all concurrent goal/draft/model/UI fields stay intact.
                    latest.title = meta.title;
                    latest.total_usage = meta.total_usage;
                    latest.updated = meta.updated;
                    latest.mode = permissions->mode();
                    if (latest.backend == meta.backend) latest.backend_session = meta.backend_session;
                    latest.queue = meta_.queue;

                    cancellation_observed = cancel_flag_.load(std::memory_order_acquire);
                    if (model_turn && !cancellation_observed) {
                        std::string observation_error;
                        const bool file_cancelled = read_cancel_file_fail_closed(meta.id, observation_error);
                        if (!observation_error.empty()) {
                            // The metadata guard is reentrant, so this checked
                            // read cannot deadlock the finalizer. Latch only;
                            // goal pausing remains in this transaction below.
                            latch_cancel_observation_error(events_, cancel_flag_, observation_error);
                            cancellation_observed = true;
                        } else if (file_cancelled) {
                            cancel_flag_.store(true, std::memory_order_release);
                            cancellation_observed = true;
                        }
                    }
                    if (!model_turn) return Result<void>::success();
                    if (!same_goal_state(goal_turn_generation, latest.goal) ||
                        !same_goal_state(before.goal, latest.goal)) {
                        // The marker and continuation count belong to the old
                        // generation. Compare with the turn-start generation as
                        // well as the latest memory snapshot: a queue reload may
                        // already have adopted the new goal into meta_. Adopt the
                        // new goal as waiting, never met.
                        next_pending = false;
                        next_count = 0;
                        goal_continuation = 0;
                        return Result<void>::success();
                    }

                    goal_continuation = next_count;
                    if (!latest.goal) {
                        next_pending = false;
                        next_count = 0;
                    } else if (cancellation_observed) {
                        next_pending = false;
                        if (!latest.goal->paused) {
                            latest.goal->paused = true;
                            latest.updated = unix_time_ms();
                            latest.goal->updated = latest.updated;
                            goal_event_meta = latest;
                            emit_goal = true;
                            goal_status = "paused";
                            goal_text = "goal paused: cancellation requested";
                        }
                    } else if (!turn_error_.empty()) {
                        next_pending = false;
                        if (!latest.goal->paused) {
                            latest.goal->paused = true;
                            latest.updated = unix_time_ms();
                            latest.goal->updated = latest.updated;
                            goal_event_meta = latest;
                            emit_goal = true;
                            goal_status = "paused";
                            goal_text = "goal paused after turn error; resume explicitly to retry";
                        }
                    } else if (latest.goal->paused) {
                        // Paused goals are not active evaluation loops.
                        next_pending = false;
                    } else if (!goal_turn_was_armed) {
                        // Active-but-waiting is inert: ordinary model output,
                        // including a marker-like GOAL_MET line, neither clears
                        // nor re-arms it. Explicit /goal resume is required.
                        next_pending = false;
                        next_count = 0;
                    } else if (goal_met_) {
                        goal_event_meta = latest;
                        goal_text = "goal met; goal cleared: " + latest.goal->criteria;
                        latest.goal.reset();
                        latest.updated = unix_time_ms();
                        next_pending = false;
                        next_count = 0;
                        goal_continuation = 0;
                        emit_goal = true;
                        // Autonomous status is a Notify: non-JSON headless
                        // reserves stdout for model text, not goal metadata.
                        goal_kind = Event::Kind::Notify;
                        goal_status = "met";
                    } else if (next_count >= kGoalContinuationCap) {
                        next_pending = false;
                        latest.goal->paused = true;
                        latest.updated = unix_time_ms();
                        latest.goal->updated = latest.updated;
                        goal_event_meta = latest;
                        emit_goal = true;
                        goal_status = "cap_reached";
                        goal_text = "goal paused: automatic continuation cap (" +
                                    std::to_string(kGoalContinuationCap) + ") reached";
                    } else {
                        // pop_next_goal_continuation re-checks the queue before
                        // handing out this armed synthetic prompt.
                        next_pending = true;
                    }
                    return Result<void>::success();
                },
                [&](const SessionMeta& latest) {
                    // Post-save memory commit, still under state + mutation.
                    meta_.title = latest.title;
                    meta_.total_usage = latest.total_usage;
                    meta_.updated = latest.updated;
                    meta_.mode = latest.mode;
                    if (meta_.backend == meta.backend && latest.backend == meta.backend)
                        meta_.backend_session = latest.backend_session;
                    meta_.queue = latest.queue;
                    meta_.goal = latest.goal;
                    goal_continuation_pending_ = next_pending;
                    goal_continuation_count_ = next_count;
                    goal_turn_active_ = false;
                },
                true);
            if (result) {
                // Cancellation observed before this transaction still wins.
                // Later Esc arrives after the commit and cannot relabel Done.
                turn_committed_.store(turn_error_.empty() && !cancellation_observed,
                                      std::memory_order_release);
            } else {
                persistence_error = result.err;
                goal_continuation_pending_ = false;
                goal_turn_active_ = false;
                turn_committed_.store(false, std::memory_order_release);
            }
        }

        if (!persistence_error.empty()) {
            const std::string text = "Unable to save session metadata: " + persistence_error;
            if (emit_goal) {
                // TurnFinalizer annotates turn_error_; the structured goal
                // Error is the visible event, avoiding a duplicate generic one.
                turn_error_ = text;
                goal_kind = Event::Kind::Error;
                goal_status = "error";
                goal_text = text;
                goal_event_meta = before;
            } else {
                emit_turn_error(text);
            }
        }
        if (emit_goal) {
            emit_goal_event(events_, goal_kind, goal_status, goal_text,
                            goal_event_meta, goal_continuation);
        }
    });

    // Observe at the worker boundary without holding locks while cancel()
    // re-enters metadata. The second call below closes the start-save/marker
    // window before any user message or provider dispatch.
    auto start_cancelled = [this, ephemeral]() {
        bool observed = false;
        std::string observation_error;
        {
            std::unique_lock<std::mutex> lock(state_mu_);
            if (!ephemeral && store_ && !meta_.id.empty()) {
                auto mutation = SessionStore::lock_mutation(meta_.id);
                if (!mutation.ok()) observation_error = mutation.error();
                else observed = cancel_observed_locked(observation_error);
            } else {
                observed = cancel_flag_.load(std::memory_order_acquire);
            }
        }
        if (!observation_error.empty())
            latch_cancel_observation_error(events_, cancel_flag_, observation_error);
        if (observed || !observation_error.empty()) {
            cancel();  // state/mutation guards are released
            return true;
        }
        return false;
    };

    try {
        // A non-command prompt may never run while the session is still an
        // unsaved desktop draft. AppState saves and promotes it synchronously
        // before the send API; this fail-safe prevents any other caller from
        // accidentally creating records or reaching a provider. Keep it before
        // even the in-memory id creation so the rejected generation is inert.
        if (ephemeral && !is_temporary() && !AgentSession::is_slash_command(prompt)) {
            emit_turn_error("Unable to send message: the draft has not been persisted");
            return;
        }
        if (meta.id.empty()) {
            meta = SessionMeta::create_new(meta.cwd, meta.model, meta.backend);
            std::lock_guard<std::mutex> lock(state_mu_);
            meta_.id = meta.id;
        }
        if (start_cancelled()) return;
        if (!ephemeral) {
            SessionMeta started;
            std::string start_error;
            {
                std::unique_lock<std::mutex> lock(state_mu_);
                const SessionMeta before = meta_;
                auto result = mutate_meta_locked(
                    [&](SessionMeta& latest) -> Result<void> {
                        latest.id = meta.id;
                        latest.cwd = meta.cwd;
                        if (latest.created == 0) latest.created = meta.created;
                        if (latest.title.empty()) latest.title = meta.title;
                        latest.model = meta.model;
                        latest.backend = meta.backend;
                        latest.backend_session = meta.backend_session;
                        latest.mode = meta.mode;
                        latest.total_usage = meta.total_usage;
                        latest.queue = meta_.queue;
                        latest.updated = unix_time_ms();
                        // latest.goal is intentionally authoritative: all goal
                        // mutations commit disk before memory, so never restore a
                        // stale worker snapshot over a concurrent goal write.
                        return Result<void>::success();
                    },
                    [&](const SessionMeta& latest) {
                        if (!same_goal_state(before.goal, latest.goal)) {
                            goal_continuation_pending_ = false;
                            goal_continuation_count_ = 0;
                            goal_turn_active_ = false;
                        }
                        meta_.created = latest.created;
                        meta_.title = latest.title;
                        meta_.model = latest.model;
                        meta_.backend = latest.backend;
                        meta_.backend_session = latest.backend_session;
                        meta_.mode = latest.mode;
                        meta_.total_usage = latest.total_usage;
                        meta_.queue = latest.queue;
                        meta_.goal = latest.goal;
                        meta_.updated = latest.updated;
                    },
                    true);
                if (result) started = std::move(result.value());
                else start_error = result.err;
            }
            if (!start_error.empty()) {
                emit_turn_error("Unable to save session metadata: " + start_error);
                return;
            }
            meta = std::move(started);
        } else {
            // Local draft commands skip the turn-start save and all marker,
            // transcript, and provider paths below.
            std::lock_guard<std::mutex> lock(state_mu_);
            meta.queue = meta_.queue;
        }

        // /model with a target is a budgeted same-session handoff. Bare
        // /model and every other core slash command keep their existing path.
        if (try_run_model_handoff(prompt)) {
            model_handoff = true;
            return;
        }

        // Core slash commands run instead of a turn: no user message is
        // persisted and the model is never called. Frontends share these
        // through AgentSession::is_slash_command / slash_commands().
        if (try_run_slash_command(prompt, meta, store, cfg, permissions)) return;
        if (ephemeral && !is_temporary()) {
            emit_turn_error("Unable to run command on an unsaved draft");
            return;
        }

        model_turn = true;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            // A manual turn supersedes an armed prompt. This turn's finalizer
            // will arm at most one fresh continuation after it completes, but
            // only if this activation was explicitly armed before the turn.
            goal_turn_was_armed = goal_armed_locked();
            goal_turn_generation = meta_.goal;
            goal_continuation_pending_ = false;
        }

        // Cross-process turn marker so other processes (MCP wait_thread) can
        // observe that this session is running a turn. Removed on every exit
        // path, including errors and cancellation. Temporary chats never write files.
        if (!ephemeral) write_turn_marker(meta.id);
        ScopeGuard marker_guard([&meta, ephemeral]() {
            if (!ephemeral) clear_turn_marker(meta.id);
        });
        // Marker creation never acknowledges cancellation. Re-check after the
        // start save and marker publication, before title/user/provider work.
        if (start_cancelled()) return;

        if (meta.title.empty()) {
            meta.title = make_title(prompt.empty() && !images.empty() ? "Image message" : prompt);
            if (ephemeral) {
                std::lock_guard<std::mutex> lock(state_mu_);
                meta_.title = meta.title;
                meta_.updated = unix_time_ms();
            } else {
                SessionMeta titled;
                std::string title_error;
                {
                    std::unique_lock<std::mutex> lock(state_mu_);
                    const SessionMeta before = meta_;
                    auto result = mutate_meta_locked(
                        [&](SessionMeta& latest) -> Result<void> {
                            if (latest.title.empty()) {
                                latest.title = meta.title;
                                latest.updated = unix_time_ms();
                            }
                            return Result<void>::success();
                        },
                        [&](const SessionMeta& latest) {
                            if (!same_goal_state(before.goal, latest.goal)) {
                                goal_continuation_pending_ = false;
                                goal_continuation_count_ = 0;
                                goal_turn_active_ = false;
                            }
                            meta_.title = latest.title;
                            meta_.goal = latest.goal;
                            meta_.updated = latest.updated;
                        },
                        true);
                    if (result) titled = std::move(result.value());
                    else title_error = result.err;
                }
                if (!title_error.empty()) {
                    emit_turn_error("Unable to save session metadata: " + title_error);
                    return;
                }
                meta = std::move(titled);
            }
        }

        Message user = make_user_message(prompt, images);
        user.timestamp_ms = unix_time_ms();
        auto save_msg = [&](const Message& msg) -> Result<void> {
            if (ephemeral) {
                std::lock_guard<std::mutex> lock(state_mu_);
                temp_messages_.push_back(msg);
                return Result<void>::success();
            }
            return store->append_message(meta.id, msg);
        };
        auto rewrite_msgs = [&](const std::vector<Message>& msgs) -> Result<void> {
            if (ephemeral) {
                std::lock_guard<std::mutex> lock(state_mu_);
                temp_messages_ = msgs;
                return Result<void>::success();
            }
            return store->rewrite_messages(meta.id, msgs);
        };
        if (meta.backend != "native") {
            std::vector<Message> earlier_msgs;
            if (ephemeral) {
                std::lock_guard<std::mutex> lock(state_mu_);
                earlier_msgs = temp_messages_;
            } else {
                auto earlier = store->load_full(meta.id);
                if (earlier) earlier_msgs = std::move(earlier.value().messages);
            }
            // Error annotations are UI-only; keep them out of the backend's history text.
            std::erase_if(earlier_msgs, [](const Message& m) { return !m.error.empty(); });
            const std::string history = transcript_text(earlier_msgs);
            if (start_cancelled()) return;
            auto appended = save_msg(user);
            if (!appended) {
                emit_turn_error("Unable to persist user message: " + appended.err);
                return;
            }
            Event committed;
            committed.kind = Event::Kind::UserMessageCommitted;
            committed.id = meta.id;
            committed.text = prompt;
            events_.push(std::move(committed));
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
                for (const Block& block : assistant.content) {
                    if (block.kind == Block::Kind::Text && has_goal_met_marker(block.text)) goal_met_ = true;
                }
                const uint64_t now = unix_time_ms();
                for (Message* m : {&assistant, &results}) {
                    if (m->content.empty()) continue;
                    m->timestamp_ms = now;
                    (void)save_msg(*m);
                    m->content.clear();
                }
            };
            auto append_delta = [&](Block::Kind kind, const std::string& delta) {
                if (assistant.content.empty() || assistant.content.back().kind != kind)
                    assistant.content.push_back(kind == Block::Kind::Text ? Block::make_text({}) : Block::make_thinking({}));
                assistant.content.back().text += delta;
            };
            std::set<std::string> helper_calls;
            auto forward = [&](Event event) {
                // The subagent's own card already shows this call.
                if (event.kind == Event::Kind::ToolStart && is_helper_tool(event.name)) helper_calls.insert(event.id);
                if ((event.kind == Event::Kind::ToolStart || event.kind == Event::Kind::ToolEnd) &&
                    helper_calls.count(event.id) > 0)
                    return;
                switch (event.kind) {
                    case Event::Kind::Done:
                        return;
                    case Event::Kind::UserMessageCommitted: {  // steering the backend sent as a new prompt
                        flush();
                        Message steered = Message::user(event.text);
                        steered.timestamp_ms = unix_time_ms();
                        (void)save_msg(steered);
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
                        if (event.input.is_object() && !event.input.as_object().empty()) {
                            for (auto it = assistant.content.rbegin(); it != assistant.content.rend(); ++it) {
                                if (it->kind == Block::Kind::ToolUse && it->id == event.id) {
                                    if (!event.name.empty()) it->name = event.name;
                                    it->input = event.input;
                                    break;
                                }
                            }
                        }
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
            const std::string instructions = orchestration_prompt();
            std::shared_ptr<HelperJobs> jobs;
            if (orchestrates(cfg, meta)) {
                if (!helper_bridge_) helper_bridge_ = HelperBridge::open();
                if (helper_bridge_ && !greencode_cli_path().empty()) {
                    auto delegate = std::make_shared<DelegateState>();
                    delegate->cfg = cfg;
                    delegate->parent_meta = meta;
                    delegate->store = store;
                    delegate->events = &backend_events;  // so that `forward` also saves the cards
                    jobs = std::make_shared<HelperJobs>(
                        std::move(delegate),
                        std::chrono::seconds(meta.backend == "claude" || meta.backend == "codex" ? 1500 : 45));
                    helper_bridge_->set_handler(
                        [jobs](const std::string& tool, const Json& input) { return jobs->call(tool, input); });
                } else {
                    Event ev;
                    ev.kind = Event::Kind::Notify;
                    ev.text = "Orchestration is unavailable: greencode-cli was not found next to GreenCode";
                    events_.push(std::move(ev));
                }
            }
            std::thread backend_thread([&]() {
                try {
                    BackendTurn turn;
                    turn.prompt = prompt;
                    turn.cwd = meta.cwd;
                    turn.model = meta.model;
                    turn.mode = permissions->mode();
                    turn.effort = turn_effort(cfg, meta).value_or("");
                    turn.resume_id = meta.backend_session;
                    turn.history = history;
                    turn.images = images;
                    turn.computer_use = cfg.computer_use;
                    // The agent's own helpers can only run its own models.
                    if (const auto own = cfg.backend_spec(cfg.effective_subagent("task").model);
                        own && own->first == meta.backend)
                        turn.subagent_model = own->second;
                    if (jobs) {
                        turn.instructions = instructions;
                        turn.helper_socket = helper_bridge_->path();
                    }
                    backend_status = backend->run_prompt(turn, backend_events, cancel_flag_);
                } catch (const std::exception& exception) {
                    backend_status = Result<void>::failure(std::string("External backend failed: ") + exception.what());
                } catch (...) {
                    backend_status = Result<void>::failure("External backend failed with an unknown error");
                }
                finished.store(true, std::memory_order_release);
            });
            while (!finished.load(std::memory_order_acquire)) {
                // MCP/serve stop is file-based. Route it through cancel() so an
                // active goal is paused as well as asking the backend to stop.
                if (!ephemeral && !cancel_flag_.load(std::memory_order_acquire)) {
                    std::string observation_error;
                    const bool file_cancelled = read_cancel_file_fail_closed(meta.id, observation_error);
                    if (!observation_error.empty())
                        latch_cancel_observation_error(events_, cancel_flag_, observation_error);
                    if (file_cancelled || !observation_error.empty()) cancel();
                }
                if (jobs && cancel_flag_.load(std::memory_order_acquire)) jobs->stop();
                for (Event& event : backend_events.drain()) forward(std::move(event));
                std::this_thread::sleep_for(std::chrono::milliseconds(3));
            }
            backend_thread.join();
            if (jobs) {
                helper_bridge_->set_handler(nullptr);
                jobs->finish();
            }
            for (Event& event : backend_events.drain()) forward(std::move(event));
            flush();
            meta.backend_session = backend->session_id().empty() ? meta.backend_session : backend->session_id();
            if (!backend_status) emit_turn_error(backend_status.err);
            return;
        }

        std::vector<Message> history;
        if (ephemeral) {
            std::lock_guard<std::mutex> lock(state_mu_);
            history = temp_messages_;
        } else {
            auto loaded = store->load_full(meta.id);
            if (!loaded) {
                emit_turn_error("Unable to load session history: " + loaded.err);
                return;
            }
            history = std::move(loaded.value().messages);
        }
        // Error annotations are UI-only; never send them to the provider.
        std::erase_if(history, [](const Message& m) { return !m.error.empty(); });
        auto appended = save_msg(user);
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
        std::string system = build_system_prompt(cfg, meta.cwd);
        if (orchestrates(cfg, meta)) {
            system += "\n\n" + orchestration_prompt();
            if (!cfg.tools.empty()) cfg.tools.push_back("subagent");  // off by default
        }
        auto registry = ToolRegistry::create_default(cfg);
        const int64_t delegate_depth = cfg.raw_extra.get_int("_delegate_depth", 0);
        if (delegate_depth == 0) {
            auto delegate_state = std::make_shared<DelegateState>();
            delegate_state->cfg = cfg;
            delegate_state->parent_meta = meta;
            delegate_state->store = store;
            delegate_state->events = &events_;
            delegate_state->cancel = &cancel_flag_;
            registry->register_tool(make_spawn_subagent_tool(delegate_state, "spawn_subagent"));
            registry->register_tool(make_spawn_subagents_tool(delegate_state));
        }
        const std::vector<ToolDef> tool_definitions = registry->definitions(cfg);
        ToolContext tool_context{meta.cwd, &cfg, permissions.get(), &events_, meta.id, &cancel_flag_, {}};

        uint32_t completed_tool_rounds = 0;
        // Cooperative cancellation: the in-process atomic plus the
        // cross-process cancel file (MCP stop_thread). A file request also
        // sets the atomic so the Done event reports "cancelled".
        auto cancel_requested = [this, &meta, ephemeral]() {
            if (cancel_flag_.load(std::memory_order_acquire)) return true;
            if (ephemeral) return false;  // no other process knows it; looking leaves a lock file
            std::string observation_error;
            const bool file_cancelled = read_cancel_file_fail_closed(meta.id, observation_error);
            if (!observation_error.empty())
                latch_cancel_observation_error(events_, cancel_flag_, observation_error);
            if (file_cancelled || !observation_error.empty()) {
                // Unified with Esc/stop: besides setting the atomic consumed by
                // providers, pause persistent goal autonomy immediately. An
                // observation error is sticky and follows this same fail-closed
                // path rather than masquerading as an empty cancel file.
                cancel();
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

            std::vector<QueuedTurn> steering;
            {
                std::lock_guard<std::mutex> lock(steer_mu_);
                steering.swap(steer_queue_);
                // External steers (command file) ride the same rounds; drain
                // them after any in-process steers.
                for (auto& turn : external_steer_queue_) steering.push_back(std::move(turn));
                external_steer_queue_.clear();
            }
            for (const auto& turn : steering) {
                Message steer_message = make_user_message(turn.text, turn.images);
                steer_message.timestamp_ms = unix_time_ms();
                auto steer_saved = save_msg(steer_message);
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
                        auto rewritten = rewrite_msgs(history);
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
            request.effort = turn_effort(cfg, meta);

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
                    (void)save_msg(partial);
                }
                emit_turn_error(completion.err);
                return;
            }

            CompletionReply reply = std::move(completion.value());
            if (has_goal_met_marker(streamed_text)) goal_met_ = true;
            for (const Block& block : reply.blocks) {
                if (block.kind == Block::Kind::Text && has_goal_met_marker(block.text)) goal_met_ = true;
            }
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
            if (!ephemeral) {
                try {
                    WorkspaceDb db;
                    (void)db.record_usage(meta.id, model, reply.usage);
                } catch (const std::exception&) {
                }
            }

            Message assistant;
            assistant.role = Role::Assistant;
            assistant.timestamp_ms = unix_time_ms();
            assistant.content = reply.blocks;
            auto assistant_saved = save_msg(assistant);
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
            auto is_parallel_subagent = [](const Block& c) {
                return c.name == "spawn_subagent" || c.name == "delegate_task";
            };
            for (size_t ci = 0; ci < tool_calls.size();) {
                if (cancel_requested()) break;
                size_t batch_end = ci + 1;
                if (is_parallel_subagent(tool_calls[ci])) {
                    while (batch_end < tool_calls.size() &&
                           is_parallel_subagent(tool_calls[batch_end]) &&
                           (batch_end - ci) < 6) {
                        ++batch_end;
                    }
                }
                const size_t batch_len = batch_end - ci;
                if (batch_len >= 2) {
                    std::vector<ToolOutput> outputs(batch_len);
                    for (size_t bi = 0; bi < batch_len; ++bi) {
                        const auto& call = tool_calls[ci + bi];
                        Event started;
                        started.kind = Event::Kind::ToolStart;
                        started.id = call.id;
                        started.name = call.name;
                        started.input = call.input;
                        events_.push(started);
                    }
                    std::vector<std::thread> workers;
                    workers.reserve(batch_len);
                    for (size_t bi = 0; bi < batch_len; ++bi) {
                        workers.emplace_back([&, ci, bi]() {
                            const auto& call = tool_calls[ci + bi];
                            ToolContext call_ctx = tool_context;
                            call_ctx.tool_call_id = call.id;
                            outputs[bi] = registry->invoke(call.name, call.input, call_ctx);
                            Event finished;
                            finished.kind = Event::Kind::ToolEnd;
                            finished.id = call.id;
                            finished.name = call.name;
                            finished.input = call.input;
                            finished.text = outputs[bi].content;
                            finished.is_error = outputs[bi].is_error;
                            events_.push(finished);
                        });
                    }
                    for (auto& w : workers) {
                        if (w.joinable()) w.join();
                    }
                    for (size_t bi = 0; bi < batch_len; ++bi) {
                        const auto& call = tool_calls[ci + bi];
                        Block result_block = Block::make_tool_result(
                            call.id, std::move(outputs[bi].content), outputs[bi].is_error);
                        for (auto& img : outputs[bi].images) {
                            result_block.images.emplace_back(std::move(img.mime_type),
                                                             std::move(img.data_base64));
                        }
                        tool_results.content.push_back(std::move(result_block));
                    }
                } else {
                    const auto& call = tool_calls[ci];
                    Event started;
                    started.kind = Event::Kind::ToolStart;
                    started.id = call.id;
                    started.name = call.name;
                    started.input = call.input;
                    events_.push(started);

                    ToolContext call_ctx = tool_context;
                    call_ctx.tool_call_id = call.id;
                    ToolOutput output = registry->invoke(call.name, call.input, call_ctx);
                    if (cfg.old_read_previews && call.name == "read" && !output.is_error) {
                        output.content = deduplicate_unchanged_read_output(
                            history, meta.cwd, call.input, output.content, &tool_results);
                    }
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
                ci = batch_end;
            }
            if (!tool_results.content.empty()) {
                auto results_saved = save_msg(tool_results);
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
