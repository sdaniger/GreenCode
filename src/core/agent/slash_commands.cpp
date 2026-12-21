#include "greencode/core/agent.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

#include "greencode/core/crypto.hpp"
#include "greencode/core/provider.hpp"

namespace fs = std::filesystem;

namespace greencode {
namespace {

void emit_command(EventQueue& events, const std::string& text) {
    Event event;
    event.kind = Event::Kind::CommandResult;
    event.text = text;
    events.push(std::move(event));
}

void emit_session_switch(EventQueue& events, const std::string& session_id, const std::string& text) {
    Event event;
    event.kind = Event::Kind::SessionSwitch;
    event.id = session_id;
    event.text = text;
    events.push(std::move(event));
}

void emit_error(EventQueue& events, const std::string& text) {
    Event event;
    event.kind = Event::Kind::Error;
    event.text = text;
    event.is_error = true;
    events.push(std::move(event));
}

std::string trim_copy(std::string_view text) {
    size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    size_t end = text.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return std::string(text.substr(begin, end - begin));
}

std::optional<PermissionMode> parse_mode_strict(std::string_view s) {
    if (s == "ask") return PermissionMode::Ask;
    if (s == "auto" || s == "approve-for-me") return PermissionMode::AutoApprove;
    if (s == "full" || s == "full-access" || s == "auto-approve" || s == "yolo") return PermissionMode::Full;
    if (s == "plan") return PermissionMode::Plan;
    if (s == "readonly" || s == "read-only") return PermissionMode::ReadOnly;
    return std::nullopt;
}

std::string short_id(const std::string& id) {
    return id.size() > 8 ? id.substr(0, 8) : id;
}

bool same_goal_state(const std::optional<GoalState>& a, const std::optional<GoalState>& b) {
    if (a.has_value() != b.has_value()) return false;
    if (!a) return true;
    return a->criteria == b->criteria && a->paused == b->paused && a->updated == b->updated;
}

}  // namespace

std::vector<SlashCommandInfo> AgentSession::slash_commands() {
    return {
        {"help", "/help", "list the commands the core handles itself"},
        {"model", "/model [spec]", "show or set the active model (e.g. anthropic/claude-sonnet-5-5)"},
        {"models", "/models", "list the configured models"},
        {"mode", "/mode [ask|full|plan|readonly]", "show or set the permission mode"},
        {"plan", "/plan", "toggle plan mode (restores the previous mode when toggled off)"},
        {"thinking", "/thinking [default|low|medium|high|xhigh|max]", "show or set the reasoning effort"},
        {"goal", "/goal <criteria>|show|pause|resume|clear", "set or control this session's persistent goal"},
        {"usage", "/usage", "show this session's token usage"},
        {"export", "/export [path]", "export the transcript (Markdown, or HTML for .html paths; no overwrite)"},
        {"compact", "/compact", "compact the context now (native sessions)"},
        {"clear", "/clear", "clear the context; the previous transcript is kept as a fork"},
        {"fork", "/fork", "fork this thread into a new session and switch to it"},
        {"resume", "/resume [id]", "switch to another session (id or unambiguous prefix); lists recents with no argument"},
    };
}

bool AgentSession::is_slash_command(const std::string& text) {
    if (text.size() < 2 || text[0] != '/') return false;
    const size_t sp = text.find_first_of(" \t");
    const std::string name = text.substr(1, sp == std::string::npos ? std::string::npos : sp - 1);
    if (name.empty()) return false;
    for (const SlashCommandInfo& info : slash_commands()) {
        if (info.name == name) return true;
    }
    return false;
}

bool AgentSession::try_run_slash_command(const std::string& text, SessionMeta& meta,
                                         const std::shared_ptr<SessionStore>& store, const Config& cfg,
                                         const std::shared_ptr<PermissionEngine>& permissions) {
    if (!is_slash_command(text)) return false;
    const size_t sp = text.find_first_of(" \t");
    const std::string name = text.substr(1, sp == std::string::npos ? std::string::npos : sp - 1);
    const std::string arg = sp == std::string::npos ? "" : trim_copy(text.substr(sp + 1));

    // Persist model/mode-owned fields without restoring a stale goal over a
    // concurrent writer. Goal memory itself changes only after a successful save.
    auto persist = [this]() {
        // Model/mode edits on a draft live only in meta_/cfg_. Most importantly,
        // do not enter mutate_meta_locked's allow_create path for local commands.
        if (is_ephemeral()) return;
        std::string persistence_error;
        {
            std::unique_lock<std::mutex> lock(state_mu_);
            const SessionMeta snapshot = meta_;
            auto result = mutate_meta_locked(
                [&](SessionMeta& latest) -> Result<void> {
                    latest.model = snapshot.model;
                    latest.mode = snapshot.mode;
                    latest.backend_session = snapshot.backend_session;
                    latest.updated = snapshot.updated;
                    return Result<void>::success();
                },
                [&](const SessionMeta& latest) {
                    if (!same_goal_state(snapshot.goal, latest.goal)) {
                        goal_continuation_pending_ = false;
                        goal_continuation_count_ = 0;
                        goal_turn_active_ = false;
                    }
                    meta_.goal = latest.goal;
                    meta_.updated = latest.updated;
                },
                true);
            if (!result) persistence_error = result.err;
        }
        if (!persistence_error.empty())
            emit_error(events_, "unable to save session metadata: " + persistence_error);
    };

    if (name == "help") {
        std::string out = "Core commands (handled locally, not sent to the model):";
        for (const SlashCommandInfo& info : slash_commands()) {
            out += "\n  " + info.usage;
            out += " - " + info.description;
        }
        emit_command(events_, out);
        return true;
    }

    if (name == "goal") {
        auto current_meta = [this]() {
            std::lock_guard<std::mutex> lock(state_mu_);
            return meta_;
        };
        auto emit_goal = [this](Event::Kind kind, const std::string& status,
                                const std::string& text, const SessionMeta& state,
                                std::optional<bool> armed_snapshot = std::nullopt) {
            const bool armed = armed_snapshot.has_value() ? *armed_snapshot : goal_armed();
            const bool waiting = state.goal && !state.goal->paused && !armed;
            Event event;
            event.kind = kind;
            event.name = "goal";
            event.text = text;
            event.is_error = kind == Event::Kind::Error;
            event.input = Json::object();
            event.input["status"] = status;
            event.input["criteria"] = state.goal ? state.goal->criteria : "";
            event.input["paused"] = state.goal && state.goal->paused;
            event.input["updated"] = static_cast<int64_t>(state.goal ? state.goal->updated : 0);
            event.input["continuation"] = 0;
            event.input["cap"] = static_cast<int64_t>(kGoalContinuationCap);
            event.input["armed"] = armed;
            event.input["waiting"] = waiting;
            events_.push(std::move(event));
        };
        auto goal_error = [&](const std::string& text) {
            emit_goal(Event::Kind::Error, "error", text, current_meta());
            return true;
        };
        // A goal is durable autonomy, never ephemeral draft state. Reject every
        // /goal action before show/reload/mutate/arm logic can touch the store,
        // create lock or turn files, or schedule a synthetic provider turn.
        if (is_ephemeral())
            return goal_error("goal failed: persist the draft before using /goal");

        std::string action = arg;
        const bool literal = action.size() >= 2 && action[0] == '-' && action[1] == '-' &&
                             (action.size() == 2 ||
                              std::isspace(static_cast<unsigned char>(action[2])));
        if (literal) action = trim_copy(action.substr(2));

        if (!literal && (action.empty() || action == "show")) {
            SessionMeta current;
            bool armed = false;
            std::string reload_error;
            {
                std::unique_lock<std::mutex> lock(state_mu_);
                if (store && !meta_.id.empty()) {
                    auto disk = store->load_meta(meta_.id);  // state -> mutation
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
                current = meta_;
                armed = goal_armed_locked();
            }
            if (!reload_error.empty()) {
                emit_goal(Event::Kind::Error, "error",
                          "goal show failed: " + reload_error, current, armed);
                return true;
            }
            if (!current.goal) {
                emit_goal(Event::Kind::CommandResult, "none", "goal: none", current, armed);
                return true;
            }
            const char* status = current.goal->paused ? "paused" : (armed ? "active (armed)" : "active (waiting)");
            std::ostringstream out;
            out << "goal: " << current.goal->criteria << "\nstatus: " << status
                << "\narmed: " << (armed ? "yes" : "no") << "\nupdated: " << current.goal->updated;
            if (!current.goal->paused && !armed) out << " (use /goal resume to arm)";
            emit_goal(Event::Kind::CommandResult,
                      current.goal->paused ? "paused" : (armed ? "active" : "waiting"),
                      out.str(), current, armed);
            return true;
        }

        if (action.empty()) return goal_error("usage: /goal <criteria>|show|pause|resume|clear");
        if (!store) return goal_error("goal update failed: no session store");

        SessionMeta committed;
        std::string validation_error;
        std::string persistence_error;
        std::string cleared_criteria;
        bool replaced = false;
        bool arm_goal = false;
        bool resumed_waiting = false;
        {
            std::unique_lock<std::mutex> lock(state_mu_);
            bool armed_before = goal_armed_locked();
            auto result = mutate_meta_locked(
                [&](SessionMeta& latest) -> Result<void> {
                    if (!same_goal_state(meta_.goal, latest.goal)) armed_before = false;
                    if (!literal && action == "clear") {
                        if (!latest.goal) {
                            validation_error = "no active goal to clear";
                        } else {
                            cleared_criteria = latest.goal->criteria;
                            latest.goal.reset();
                        }
                    } else if (!literal && action == "pause") {
                        if (!latest.goal) validation_error = "no active goal to pause";
                        else if (latest.goal->paused) validation_error = "goal is already paused";
                        else latest.goal->paused = true;
                    } else if (!literal && action == "resume") {
                        if (!latest.goal) {
                            validation_error = "no goal to resume";
                        } else if (latest.goal->paused) {
                            latest.goal->paused = false;
                            arm_goal = true;
                        } else if (!armed_before) {
                            // Restart loads active goals waiting/unarmed. Only
                            // this explicit command re-arms them; construction
                            // never launches an autonomous model call.
                            arm_goal = true;
                            resumed_waiting = true;
                        } else {
                            validation_error = "goal is already armed";
                        }
                    } else {
                        replaced = latest.goal.has_value();
                        latest.goal = GoalState{action, false, 0};
                        arm_goal = true;
                    }
                    if (!validation_error.empty()) return Result<void>::failure(validation_error);
                    latest.updated = unix_time_ms();
                    if (latest.goal) latest.goal->updated = latest.updated;
                    return Result<void>::success();
                },
                [&](const SessionMeta& latest) {
                    // Commit memory only after the guarded save succeeds.
                    meta_.goal = latest.goal;
                    meta_.updated = latest.updated;
                    goal_continuation_pending_ = arm_goal;
                    goal_continuation_count_ = 0;
                    goal_turn_active_ = false;
                },
                true);
            if (result) committed = std::move(result.value());
            else if (validation_error.empty()) persistence_error = result.err;
        }

        if (!validation_error.empty())
            return goal_error("goal " + action + " failed: " + validation_error);
        if (!persistence_error.empty()) return goal_error("goal update failed: " + persistence_error);

        meta.goal = committed.goal;
        meta.updated = committed.updated;
        std::string status;
        std::string out;
        if (!literal && action == "clear") {
            status = "cleared";
            out = "goal cleared" + (cleared_criteria.empty() ? "" : ": " + cleared_criteria);
        } else if (!literal && action == "pause") {
            status = "paused";
            out = "goal paused: " + committed.goal->criteria;
        } else if (!literal && action == "resume") {
            status = "active";
            out = std::string(resumed_waiting ? "goal armed: " : "goal resumed: ") +
                  committed.goal->criteria;
        } else {
            status = "active";
            out = std::string("goal ") + (replaced ? "replaced: " : "set: ") + committed.goal->criteria;
        }
        emit_goal(Event::Kind::CommandResult, status, out, committed);
        return true;
    }

    if (name == "model") {
        if (arg.empty()) {
            emit_command(events_, "model: " + meta.model);
            return true;
        }
        if (arg.find_first_of(" \t\n") != std::string::npos) {
            emit_error(events_, "usage: /model <provider/model> (no spaces)");
            return true;
        }
        const auto parts = ProviderRegistry::split_model_spec(arg);
        if (parts.first.empty() || parts.second.empty()) {
            emit_error(events_, "usage: /model <provider/model>");
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            meta_.model = arg;
            cfg_.model = arg;
        }
        meta.model = arg;
        persist();
        emit_command(events_, "model: " + arg);
        return true;
    }

    if (name == "models") {
        std::vector<std::string> models = cfg.all_picker_models();
        if (models.empty()) models = cfg.models;
        if (models.empty()) {
            emit_command(events_, "no models configured");
            return true;
        }
        std::string out = "models:";
        size_t shown = 0;
        for (const std::string& m : models) {
            if (shown >= 50) {
                out += "\n  ...";
                break;
            }
            out += "\n";
            out += (m == meta.model ? "* " : "  ");
            out += m;
            ++shown;
        }
        emit_command(events_, out);
        return true;
    }

    if (name == "mode") {
        if (arg.empty()) {
            emit_command(events_, std::string("mode: ") + permission_mode_to_str(permissions->mode()));
            return true;
        }
        const auto parsed = parse_mode_strict(arg);
        if (!parsed.has_value()) {
            emit_error(events_, "usage: /mode ask|full|plan|readonly");
            return true;
        }
        permissions->set_mode(*parsed);
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            meta_.mode = *parsed;
            cfg_.mode = *parsed;
        }
        meta.mode = *parsed;
        persist();
        emit_command(events_, std::string("mode: ") + permission_mode_to_str(*parsed));
        return true;
    }

    if (name == "plan") {
        PermissionMode next;
        if (permissions->mode() == PermissionMode::Plan) {
            next = pre_plan_mode_;
        } else {
            pre_plan_mode_ = permissions->mode();
            next = PermissionMode::Plan;
        }
        permissions->set_mode(next);
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            meta_.mode = next;
            cfg_.mode = next;
        }
        meta.mode = next;
        persist();
        emit_command(events_, std::string("mode: ") + permission_mode_to_str(next));
        return true;
    }

    if (name == "thinking") {
        std::optional<std::string> current;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            current = cfg_.effort;
        }
        if (arg.empty()) {
            emit_command(events_, current.has_value() ? "thinking: " + *current : "thinking: default");
            return true;
        }
        std::optional<std::string> next;
        if (arg == "off" || arg == "none" || arg == "default") {
            next = std::nullopt;
        } else if (arg == "minimal" || arg == "low" || arg == "medium" || arg == "high" ||
                   arg == "max" || arg == "xhigh") {
            next = arg;
        } else {
            emit_error(events_, "usage: /thinking default|low|medium|high|xhigh|max");
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            cfg_.effort = next;
        }
        emit_command(events_, next.has_value() ? "thinking: " + *next : "thinking: default");
        return true;
    }

    if (name == "usage") {
        std::ostringstream out;
        out << "session " << short_id(meta.id) << ": " << meta.total_usage.input << " in / "
            << meta.total_usage.output << " out";
        if (meta.total_usage.cache_read > 0 || meta.total_usage.cache_write > 0) {
            out << " (" << meta.total_usage.cache_read << " cache read, "
                << meta.total_usage.cache_write << " cache write)";
        }
        if (!is_ephemeral()) {
            auto loaded = store ? store->load_full(meta.id) : Result<SessionRecord>::failure("no store");
            if (loaded) out << " across " << loaded.value().messages.size() << " messages";
        } else {
            out << " across 0 messages";
        }
        emit_command(events_, out.str());
        return true;
    }

    if (name == "export") {
        if (!store) {
            emit_error(events_, "export failed: no session store");
            return true;
        }
        // Export is an explicit file-producing command, but it must not create
        // a session record or mutation lock for an untouched draft. Its input
        // transcript is simply empty in that case.
        std::vector<Message> messages;
        if (!is_ephemeral()) {
            auto loaded = store->load_full(meta.id);
            if (!loaded) {
                emit_error(events_, "export failed: " + loaded.err);
                return true;
            }
            messages = std::move(loaded.value().messages);
        }
        fs::path path;
        if (arg.empty()) {
            path = home_dir() / "exports" / (meta.id + ".md");
        } else {
            path = fs::path(arg);
            if (path.is_relative()) path = meta.cwd / path;
        }
        auto exported = export_transcript_file(meta, messages, path);
        if (!exported) {
            emit_error(events_, "export failed: " + exported.err);
            return true;
        }
        emit_command(events_, "exported " + std::to_string(messages.size()) +
                                 " messages to " + path.string());
        return true;
    }

    if (name == "compact") {
        if (meta.backend != "native") {
            emit_error(events_, "compact is only available for native sessions");
            return true;
        }
        if (!store) {
            emit_error(events_, "compact failed: no session store");
            return true;
        }
        // An untouched draft has no transcript to compact. Most importantly,
        // do not hydrate it or invoke summary compaction's provider.
        if (is_ephemeral()) {
            emit_command(events_, "nothing to compact");
            return true;
        }
        auto loaded = store->load_full(meta.id);
        if (!loaded) {
            emit_error(events_, "compact failed: " + loaded.err);
            return true;
        }
        std::vector<Message> history = std::move(loaded.value().messages);
        // Error annotations are UI metadata, not conversation: keep them out of
        // the compactor (the summary method makes a model call with this
        // history). Remember their positions so they can be re-inserted
        // afterwards when compaction keeps the message count (snap truncates
        // in place); when the count changes (summary replaces history) they
        // are dropped along with the old messages — consistent with
        // compaction's destructive semantics.
        std::vector<Message> original = history;
        std::erase_if(history, [](const Message& m) { return !m.error.empty(); });
        if (history.size() < 2) {
            emit_command(events_, "nothing to compact");
            return true;
        }
        const std::string model = meta.model.empty() ? cfg.model : meta.model;
        const std::string api_model = ProviderRegistry::split_model_spec(model).second;
        const std::string system = build_system_prompt(cfg, meta.cwd);
        const uint64_t before = ContextCompactor::estimate_tokens(system, history);

        // "summary" needs a model call; "snap" is local, so no provider is required.
        std::unique_ptr<IProvider> provider;
        if (cfg.compaction_method == "summary") {
            auto created = ProviderRegistry::create_provider(cfg, model);
            if (!created) {
                emit_error(events_, "compact failed: " + created.err);
                return true;
            }
            provider = std::move(created.value());
        }
        auto compacted = ContextCompactor::compact(provider.get(), api_model, history, cfg.compaction_method);
        if (!compacted) {
            emit_error(events_, "compact failed: " + compacted.err);
            return true;
        }
        const size_t compacted_count = compacted.value().size();
        // Re-insert annotations at their original positions when compaction
        // preserved the filtered message count (snap truncates in place):
        // walk the original and compacted vectors in parallel. When the count
        // changed (summary), annotations are gone with the old history.
        std::vector<Message> final_messages = std::move(compacted.value());
        if (final_messages.size() == history.size() && original.size() != history.size()) {
            std::vector<Message> with_annotations;
            with_annotations.reserve(original.size());
            size_t j = 0;
            for (const auto& m : original) {
                if (!m.error.empty()) {
                    with_annotations.push_back(m);  // annotation message, verbatim
                } else {
                    with_annotations.push_back(std::move(final_messages[j++]));
                }
            }
            final_messages = std::move(with_annotations);
        }
        const uint64_t after = ContextCompactor::estimate_tokens(system, final_messages);
        // Snap compaction truncates tool outputs in place (same message count),
        // so success is fewer messages or a smaller token estimate.
        const bool changed = compacted_count < history.size() || after < before;
        if (!changed) {
            emit_command(events_, "context is already compact (" + std::to_string(history.size()) +
                                     " messages, ~" + std::to_string(before) + " tokens)");
            return true;
        }
        auto rewritten = store->rewrite_messages(meta.id, final_messages);
        if (!rewritten) {
            emit_error(events_, "compact failed: " + rewritten.err);
            return true;
        }
        std::string report;
        if (compacted_count != history.size()) {
            report = "compacted " + std::to_string(history.size()) + " -> " +
                     std::to_string(compacted_count) + " messages";
        } else {
            report = "compacted context (" + std::to_string(history.size()) + " messages)";
        }
        report += " (~" + std::to_string(before) + " -> ~" + std::to_string(after) + " tokens)";
        emit_command(events_, report);
        return true;
    }

    if (name == "clear") {
        if (!store) {
            emit_error(events_, "clear failed: no session store");
            return true;
        }
        // Clearing an untouched draft is a local no-op, not a reason to save
        // it or create the fork that clear creates for persisted transcripts.
        if (is_ephemeral()) {
            emit_command(events_, "context is already empty");
            return true;
        }
        auto loaded = store->load_full(meta.id);
        if (!loaded) {
            emit_error(events_, "clear failed: " + loaded.err);
            return true;
        }
        if (loaded.value().messages.empty()) {
            emit_command(events_, "context is already empty");
            return true;
        }
        // Keep the transcript reachable: fork first, then empty this session.
        auto forked = store->fork_session(meta.id);
        if (!forked) {
            emit_error(events_, "clear failed: " + forked.err);
            return true;
        }
        auto rewritten = store->rewrite_messages(meta.id, {});
        if (!rewritten) {
            emit_error(events_, "clear failed: " + rewritten.err);
            return true;
        }
        meta.backend_session.clear();
        backend_reset_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            meta_.backend_session.clear();
        }
        persist();
        emit_command(events_, "context cleared; previous transcript kept as " + short_id(forked.value().id));
        return true;
    }

    if (name == "fork") {
        if (!store) {
            emit_error(events_, "fork failed: no session store");
            return true;
        }
        // AppState handles /fork on a desktop draft as an explicit persistent
        // operation before starting a worker. Direct core callers fail closed
        // rather than silently creating a source record behind their back.
        if (is_ephemeral()) {
            emit_error(events_, "fork failed: persist the draft before forking");
            return true;
        }
        auto forked = store->fork_session(meta.id);
        if (!forked) {
            emit_error(events_, "fork failed: " + forked.err);
            return true;
        }
        // A fork starts a fresh context: drop any queued follow-ups the copy
        // inherited, so they are not auto-sent on the new thread.
        if (!forked.value().queue.empty()) {
            SessionMeta fresh = forked.value();
            fresh.queue.clear();
            (void)store->save_meta(fresh);
        }
        emit_session_switch(events_, forked.value().id,
                            "forked to " + short_id(forked.value().id));
        return true;
    }

    if (name == "resume") {
        if (!store) {
            emit_error(events_, "resume failed: no session store");
            return true;
        }
        if (arg.empty()) {
            auto metas = store->list_metas(false);
            if (!metas) {
                emit_error(events_, "resume: " + metas.err);
                return true;
            }
            std::vector<SessionMeta> list = std::move(metas.value());
            std::sort(list.begin(), list.end(), [](const SessionMeta& a, const SessionMeta& b) {
                return a.updated > b.updated;
            });
            if (list.empty()) {
                emit_command(events_, "no saved sessions");
                return true;
            }
            std::string out = "recent sessions:";
            size_t shown = 0;
            for (const SessionMeta& m : list) {
                if (shown >= 10) break;
                out += "\n  " + short_id(m.id) + "  " + m.model + "  " +
                       (m.title.empty() ? "(untitled)" : m.title);
                ++shown;
            }
            out += "\nusage: /resume <id>";
            emit_command(events_, out);
            return true;
        }
        // Resolve the draft itself in memory; resolve_id would take a mutation
        // lock and leave a sidecar for an ID that has no disk record.
        if (is_ephemeral() && arg.size() <= meta.id.size() &&
            meta.id.compare(0, arg.size(), arg) == 0) {
            emit_command(events_, "already on this session");
            return true;
        }
        auto resolved = store->resolve_id(arg);
        if (!resolved) {
            emit_error(events_, "resume failed: " + resolved.err);
            return true;
        }
        if (resolved.value() == meta.id) {
            emit_command(events_, "already on this session");
            return true;
        }
        auto target = store->load_meta(resolved.value());
        if (!target) {
            emit_error(events_, "resume failed: " + target.err);
            return true;
        }
        emit_session_switch(events_, resolved.value(), "resumed " + short_id(resolved.value()));
        return true;
    }

    return false;  // unreachable: is_slash_command matched the table above
}

}  // namespace greencode
