#include "greencode/core/agent.hpp"

#include "greencode/core/toml.hpp"
#include "greencode/core/workflow.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <future>
#include <iomanip>
#include <random>
#include <set>
#include <sstream>
#include <thread>

namespace greencode {
namespace {

namespace fs = std::filesystem;

std::string first_text(const Json& value, std::initializer_list<std::string_view> keys) {
    for (const auto key : keys) {
        if (value[key].is_string()) return value[key].as_string();
    }
    return {};
}

std::vector<std::string> dependencies(const Json& value) {
    const Json* raw = &value["depends_on"];
    if (!raw->is_array() && !raw->is_string()) raw = &value["depends"];
    std::vector<std::string> result;
    if (raw->is_string()) {
        if (!raw->as_string().empty()) result.push_back(raw->as_string());
    } else {
        for (const auto& item : raw->as_array()) {
            if (item.is_string() && !item.as_string().empty()) result.push_back(item.as_string());
        }
    }
    return result;
}

bool parse_step(Json value, const std::optional<std::string>& object_id,
                WorkflowStep& step, std::string& error) {
    if (!value.is_object()) {
        error = "Each workflow step must be an object";
        return false;
    }
    step.id = first_text(value, {"id", "name"});
    if (step.id.empty() && object_id) step.id = *object_id;
    step.prompt = first_text(value, {"prompt", "task", "text"});
    step.model = first_text(value, {"model"});
    step.depends_on = dependencies(value);
    if (step.id.empty()) {
        error = "Workflow step is missing a non-empty id";
        return false;
    }
    if (step.prompt.empty()) {
        error = "Workflow step '" + step.id + "' is missing a prompt";
        return false;
    }
    return true;
}

bool validate_workflow(const WorkflowDef& wf, std::string& error) {
    std::set<std::string> ids;
    for (const auto& step : wf.steps) {
        if (step.id.empty()) {
            error = "Workflow contains a step without an id";
            return false;
        }
        if (!ids.insert(step.id).second) {
            error = "Duplicate workflow step id: " + step.id;
            return false;
        }
    }
    for (const auto& step : wf.steps) {
        for (const auto& dependency : step.depends_on) {
            if (ids.count(dependency) == 0) {
                error = "Workflow step '" + step.id + "' depends on unknown step '" + dependency + "'";
                return false;
            }
            if (dependency == step.id) {
                error = "Workflow step '" + step.id + "' depends on itself";
                return false;
            }
        }
    }
    return true;
}

bool cancelled(const std::atomic<bool>* flag) {
    return flag != nullptr && flag->load(std::memory_order_acquire);
}

struct StepOutcome {
    std::string id;
    bool ok = false;
    std::string text;
    std::string error;
};

void forward_event(EventQueue* events, Event event, const std::string& step_id, bool& had_error,
                   std::string& first_error) {
    if (event.kind == Event::Kind::Done) return;
    if (event.kind == Event::Kind::Error) {
        had_error = true;
        if (first_error.empty()) first_error = event.text;
    }
    if (event.id.empty()) event.id = step_id;
    if (events != nullptr) {
        events->push(std::move(event));
    } else if (event.kind == Event::Kind::PermissionRequest && event.permission_reply) {
        event.permission_reply->set_value(Decision::Deny);
    }
}

StepOutcome execute_step(
    const WorkflowStep& step,
    const fs::path& cwd,
    const Config& cfg,
    const std::shared_ptr<SessionStore>& store,
    EventQueue* events,
    const std::atomic<bool>* cancel_flag) {
    StepOutcome outcome;
    outcome.id = step.id;
    if (cancelled(cancel_flag)) {
        outcome.error = "Workflow cancelled";
        return outcome;
    }

    Config step_cfg = cfg;
    if (!step.model.empty()) step_cfg.model = step.model;
    SessionMeta meta = SessionMeta::create_new(cwd, step_cfg.model, "native");
    meta.title = step.id;
    meta.mode = cfg.mode;
    meta.temporary = true;  // the step's output is returned; no thread is left behind
    AgentSession agent(step_cfg, meta, store, /*ephemeral=*/true);
    auto started = agent.send_prompt(step.prompt);
    if (!started) {
        outcome.error = started.err;
        return outcome;
    }

    bool had_error = false;
    std::string first_error;
    while (agent.is_running()) {
        for (Event& event : agent.events().drain())
            forward_event(events, std::move(event), step.id, had_error, first_error);
        if (cancelled(cancel_flag)) agent.cancel();
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    agent.wait_idle();
    for (Event& event : agent.events().drain())
        forward_event(events, std::move(event), step.id, had_error, first_error);
    if (cancelled(cancel_flag)) {
        outcome.error = "Workflow cancelled";
        return outcome;
    }
    if (had_error) {
        outcome.error = "Agent step '" + step.id + "' reported an error";
        if (!first_error.empty()) outcome.error += ": " + first_error;
        return outcome;
    }

    const std::vector<Message> messages = agent.messages();
    for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
        if (it->role != Role::Assistant) continue;
        for (const auto& block : it->content) {
            if (block.kind != Block::Kind::Text || block.text.empty()) continue;
            if (!outcome.text.empty()) outcome.text += "\n";
            outcome.text += block.text;
        }
        if (!outcome.text.empty()) break;
    }
    outcome.ok = true;
    return outcome;
}

// Parses a step's optional "approval" gate. Accepted forms:
//   "approval": true            gate; question = "question"/"title" or the prompt
//   "approval": "<question>"    gate with an explicit question string
//   "approval": { "question": "...", "choices": [...], "timeout": "30m" }
//                               object form (t3code ask() parity); choices are
//                               strings or {value, description, requireReason}
//   "approval": false / absent  no gate
// A step-level "approval_timeout": "30m" alias adds a timeout to any form (an
// object-form "timeout" wins). Anything else is a parse error (strict, like
// t3code's option checking).
bool parse_approval_gate(const Json& value, const WorkflowStep& step,
                         WorkflowApprovalGate& gate, std::string& error) {
    const auto trim = [](const std::string& s) {
        const size_t b = s.find_first_not_of(" \t\n\r");
        if (b == std::string::npos) return std::string();
        const size_t e = s.find_last_not_of(" \t\n\r");
        return s.substr(b, e - b + 1);
    };

    // Step-level timeout alias (applies to every gate form; object form wins).
    uint64_t step_timeout_ms = 0;
    if (value.contains("approval_timeout")) {
        const Json& t = value["approval_timeout"];
        if (!t.is_string()) {
            error = "Workflow step '" + step.id + "' has a non-string 'approval_timeout'";
            return false;
        }
        const auto parsed = parse_interval_ms(t.as_string());
        if (!parsed.ok) {
            error = "Workflow step '" + step.id + "' has an invalid 'approval_timeout': " + parsed.err;
            return false;
        }
        step_timeout_ms = parsed.value();
    }

    if (!value.contains("approval")) return true;  // an alias alone creates no gate
    const Json& approval = value["approval"];
    if (approval.is_null()) return true;
    if (approval.is_bool()) {
        if (!approval.as_bool()) return true;  // explicit false = no gate
        gate.step_id = step.id;
        gate.question = first_text(value, {"question", "title"});
        if (gate.question.empty()) gate.question = step.prompt;
        gate.timeout_ms = step_timeout_ms;
        return true;
    }
    if (approval.is_string()) {
        std::string text = approval.as_string();
        const size_t begin = text.find_first_not_of(" \t\n\r");
        if (begin == std::string::npos) {
            error = "Workflow step '" + step.id + "' has an empty approval question";
            return false;
        }
        const size_t end = text.find_last_not_of(" \t\n\r");
        gate.step_id = step.id;
        gate.question = text.substr(begin, end - begin + 1);
        gate.timeout_ms = step_timeout_ms;
        return true;
    }
    if (approval.is_object()) {
        // Strict: refuse keys the object form does not take (t3code parity).
        for (const auto& entry : approval.as_object()) {
            if (entry.first != "question" && entry.first != "title" &&
                entry.first != "choices" && entry.first != "timeout") {
                error = "Workflow step '" + step.id + "' has an unknown 'approval' key '" +
                        entry.first + "' (expected question, choices, timeout)";
                return false;
            }
        }
        gate.step_id = step.id;
        gate.question = first_text(approval, {"question", "title"});
        if (gate.question.empty()) gate.question = first_text(value, {"question", "title"});
        if (gate.question.empty()) gate.question = step.prompt;

        if (approval.contains("choices")) {
            const Json& ch = approval["choices"];
            if (!ch.is_array() || ch.as_array().empty()) {
                error = "Workflow step '" + step.id +
                        "' has an invalid 'approval.choices' (expected a non-empty array)";
                return false;
            }
            std::set<std::string> seen;
            for (const auto& item : ch.as_array()) {
                WorkflowApprovalChoice choice;
                if (item.is_string()) {
                    choice.value = trim(item.as_string());
                } else if (item.is_object()) {
                    for (const auto& ck : item.as_object()) {
                        if (ck.first != "value" && ck.first != "description" && ck.first != "requireReason") {
                            error = "Workflow step '" + step.id + "' has an unknown approval choice key '" +
                                    ck.first + "' (expected value, description, requireReason)";
                            return false;
                        }
                    }
                    choice.value = trim(item.get_str("value"));
                    choice.description = item.get_str("description");
                    choice.require_reason = item.get_bool("requireReason", false);
                } else {
                    error = "Workflow step '" + step.id +
                            "' has an invalid approval choice (expected a string or an object)";
                    return false;
                }
                if (choice.value.empty()) {
                    error = "Workflow step '" + step.id + "' has an approval choice with an empty value";
                    return false;
                }
                if (!seen.insert(choice.value).second) {
                    error = "Workflow step '" + step.id + "' has a duplicate approval choice value '" +
                            choice.value + "'";
                    return false;
                }
                gate.choices.push_back(std::move(choice));
            }
        }

        uint64_t timeout_ms = step_timeout_ms;
        if (approval.contains("timeout")) {
            const Json& t = approval["timeout"];
            if (!t.is_string()) {
                error = "Workflow step '" + step.id + "' has a non-string 'approval.timeout'";
                return false;
            }
            const auto parsed = parse_interval_ms(t.as_string());
            if (!parsed.ok) {
                error = "Workflow step '" + step.id + "' has an invalid 'approval.timeout': " + parsed.err;
                return false;
            }
            timeout_ms = parsed.value();
        }
        gate.timeout_ms = timeout_ms;
        return true;
    }
    error = "Workflow step '" + step.id +
            "' has an invalid 'approval' (expected true, false, a question string, or an object)";
    return false;
}

// Parsed workflow file: the agent.hpp WorkflowDef plus its approval gates.
struct ParsedWorkflow {
    WorkflowDef def;
    std::vector<WorkflowApprovalGate> gates;
};

Result<ParsedWorkflow> parse_workflow_file(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return Result<ParsedWorkflow>::failure("Unable to open workflow file: " + path.string());
    std::ostringstream contents;
    contents << stream.rdbuf();
    const std::string text = contents.str();

    std::string json_error;
    std::optional<Json> root = Json::parse(text, &json_error);
    std::string toml_error;
    if (!root) root = toml::parse(text, &toml_error);
    if (!root) {
        return Result<ParsedWorkflow>::failure("Unable to parse workflow as JSON or TOML: " +
            (json_error.empty() ? toml_error : json_error + "; " + toml_error));
    }

    const Json* definition = &root.value();
    if (definition->is_object() && (*definition)["workflow"].is_object()) definition = &(*definition)["workflow"];
    ParsedWorkflow parsed;
    parsed.def.name = path.stem().string();
    if (definition->is_object()) {
        const std::string name = first_text(*definition, {"name"});
        if (!name.empty()) parsed.def.name = name;
    }

    fs::path parent = path.parent_path();
    if (parent.empty()) parent = ".";
    parsed.def.cwd = parent;
    if (definition->is_object()) {
        const std::string cwd = first_text(*definition, {"cwd", "directory"});
        if (!cwd.empty()) {
            parsed.def.cwd = fs::path(cwd);
            if (parsed.def.cwd.is_relative()) parsed.def.cwd = parent / parsed.def.cwd;
        }
    }
    parsed.def.cwd = parsed.def.cwd.lexically_normal();

    const Json* steps = nullptr;
    if (definition->is_array()) steps = definition;
    else if ((*definition)["steps"].is_array() || (*definition)["steps"].is_object()) steps = &(*definition)["steps"];
    else if ((*definition)["step"].is_array() || (*definition)["step"].is_object()) steps = &(*definition)["step"];
    if (steps == nullptr) return Result<ParsedWorkflow>::failure("Workflow has no steps array");

    std::string parse_error;
    if (steps->is_array()) {
        for (const auto& value : steps->as_array()) {
            WorkflowStep step;
            if (!parse_step(value, std::nullopt, step, parse_error))
                return Result<ParsedWorkflow>::failure(parse_error);
            WorkflowApprovalGate gate;
            if (!parse_approval_gate(value, step, gate, parse_error))
                return Result<ParsedWorkflow>::failure(parse_error);
            if (!gate.step_id.empty()) parsed.gates.push_back(std::move(gate));
            parsed.def.steps.push_back(std::move(step));
        }
    } else {
        for (const auto& entry : steps->as_object()) {
            WorkflowStep step;
            if (!parse_step(entry.second, entry.first, step, parse_error))
                return Result<ParsedWorkflow>::failure(parse_error);
            WorkflowApprovalGate gate;
            if (!parse_approval_gate(entry.second, step, gate, parse_error))
                return Result<ParsedWorkflow>::failure(parse_error);
            if (!gate.step_id.empty()) parsed.gates.push_back(std::move(gate));
            parsed.def.steps.push_back(std::move(step));
        }
    }
    if (parsed.def.steps.empty()) return Result<ParsedWorkflow>::failure("Workflow has no steps");
    std::string validation_error;
    if (!validate_workflow(parsed.def, validation_error)) return Result<ParsedWorkflow>::failure(validation_error);
    return Result<ParsedWorkflow>::success(std::move(parsed));
}

// Options for run_workflow_engine. Default-constructed = exact legacy
// run_workflow behavior (no resume seeds, no approval gates).
struct EngineOptions {
    std::map<std::string, std::string> seed_outputs;  // resume: steps already completed
    std::set<std::string> gates;                      // step ids behind an approval gate
    std::set<std::string> approved;                   // gates already answered "yes"
};

struct EngineOutcome {
    bool ok = false;
    bool waiting_for_approval = false;
    bool cancelled = false;
    std::string pending_gate;  // gated step id when waiting_for_approval
    std::string error;         // when !ok && !waiting_for_approval
    std::map<std::string, std::string> outputs;  // completed steps (partial on pause/failure)
};

// The shared step scheduler behind run_workflow, extended with a resume
// skip-set (seed_outputs) and approval gates. A gated step pauses the run
// BEFORE it executes, once its dependencies are complete; ready non-gated
// steps in the same batch still run, and the run pauses once only
// gated-unanswered steps remain ready (pending_gate = smallest step id,
// deterministic). Seeded steps are never re-executed.
EngineOutcome run_workflow_engine(const WorkflowDef& wf,
                                  const Config& cfg,
                                  EventQueue* events,
                                  const std::atomic<bool>* cancel_flag,
                                  const EngineOptions& options) {
    EngineOutcome out;
    std::string validation_error;
    if (!validate_workflow(wf, validation_error)) {
        out.error = validation_error;
        return out;
    }

    std::map<std::string, const WorkflowStep*> by_id;
    std::set<std::string> pending;
    for (const auto& step : wf.steps) {
        by_id.emplace(step.id, &step);
        pending.insert(step.id);
    }
    std::map<std::string, std::string> results = options.seed_outputs;
    std::set<std::string> completed;
    for (const auto& entry : options.seed_outputs) {
        if (by_id.count(entry.first) == 0) {
            out.error = "workflow file no longer contains step '" + entry.first +
                        "' that already completed; refusing to resume";
            return out;
        }
        completed.insert(entry.first);
        pending.erase(entry.first);
    }
    auto store = std::make_shared<SessionStore>();

    while (!pending.empty()) {
        if (cancelled(cancel_flag)) {
            out.cancelled = true;
            out.error = "Workflow cancelled";
            out.outputs = std::move(results);
            return out;
        }
        std::vector<const WorkflowStep*> ready;
        for (const auto& id : pending) {
            const WorkflowStep* step = by_id[id];
            bool dependencies_done = true;
            for (const auto& dependency : step->depends_on) {
                if (completed.count(dependency) == 0) {
                    dependencies_done = false;
                    break;
                }
            }
            if (dependencies_done) ready.push_back(step);
        }
        if (ready.empty()) {
            out.error = "Workflow dependency graph contains a cycle";
            out.outputs = std::move(results);
            return out;
        }

        std::vector<const WorkflowStep*> runnable;
        std::set<std::string> blocked;
        for (const WorkflowStep* step : ready) {
            if (options.gates.count(step->id) != 0 && options.approved.count(step->id) == 0) {
                blocked.insert(step->id);
            } else {
                runnable.push_back(step);
            }
        }
        if (runnable.empty()) {
            // ready is non-empty here, so every ready step is gated and
            // unanswered: pause before the first one (smallest id).
            out.waiting_for_approval = true;
            out.pending_gate = *blocked.begin();
            out.outputs = std::move(results);
            return out;
        }

        std::vector<std::future<StepOutcome>> futures;
        futures.reserve(runnable.size());
        for (const WorkflowStep* step : runnable) {
            futures.push_back(std::async(std::launch::async,
                [step = *step, cwd = wf.cwd, cfg, store, events, cancel_flag]() mutable {
                    return execute_step(step, cwd, cfg, store, events, cancel_flag);
                }));
        }

        std::string step_error;
        for (size_t i = 0; i < futures.size(); ++i) {
            StepOutcome outcome = futures[i].get();
            if (!outcome.ok) {
                if (step_error.empty()) step_error = outcome.id + ": " + outcome.error;
                continue;
            }
            results[outcome.id] = std::move(outcome.text);
            completed.insert(outcome.id);
        }
        if (cancelled(cancel_flag)) {
            out.cancelled = true;
            out.error = "Workflow cancelled";
            out.outputs = std::move(results);
            return out;
        }
        if (!step_error.empty()) {
            out.error = step_error;
            out.outputs = std::move(results);
            return out;
        }
        for (const WorkflowStep* step : runnable) pending.erase(step->id);
    }
    out.ok = true;
    out.outputs = std::move(results);
    return out;
}

}  // namespace

Result<WorkflowDef> load_workflow_file(const std::filesystem::path& path) {
    auto parsed = parse_workflow_file(path);
    if (!parsed.ok) return Result<WorkflowDef>::failure(parsed.err);
    return Result<WorkflowDef>::success(std::move(parsed.value().def));
}

Result<WorkflowFileEx> load_workflow_file_ex(const std::filesystem::path& path) {
    auto parsed = parse_workflow_file(path);
    if (!parsed.ok) return Result<WorkflowFileEx>::failure(parsed.err);
    WorkflowFileEx out;
    out.def = std::move(parsed.value().def);
    out.gates = std::move(parsed.value().gates);
    return Result<WorkflowFileEx>::success(std::move(out));
}

Result<std::map<std::string, std::string>> run_workflow(
    const WorkflowDef& wf,
    const Config& cfg,
    EventQueue* events,
    const std::atomic<bool>* cancel_flag) {
    // Default options: no resume seeds, no gates — exact legacy behavior
    // (partial outputs are dropped on failure, as before).
    EngineOutcome out = run_workflow_engine(wf, cfg, events, cancel_flag, EngineOptions{});
    if (out.ok) return Result<std::map<std::string, std::string>>::success(std::move(out.outputs));
    return Result<std::map<std::string, std::string>>::failure(out.error);
}

// ---------------------------------------------------------------------------
// Durable workflow run records + run schedules (see workflow.hpp).
// ---------------------------------------------------------------------------

namespace {

namespace fsx = std::filesystem;

// Time + per-process random tag + sequence: unique across processes without
// coordinating, and fixed-width so ids sort and display consistently.
std::string make_workflow_id(const char* prefix) {
    static std::atomic<uint64_t> seq{1};
    static const uint64_t tag = [] {
        std::random_device rd;
        return (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    }();
    const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed);
    const uint64_t mixed = unix_time_ms() ^ (tag << 1) ^ (n * 0x9E3779B97F4A7C15ull);
    std::ostringstream oss;
    oss << prefix << '-' << std::hex << std::setw(16) << std::setfill('0') << mixed;
    return oss.str();
}

std::string strip_copy(const std::string& s) {
    size_t begin = 0;
    while (begin < s.size() && (s[begin] == ' ' || s[begin] == '\t' || s[begin] == '\n' || s[begin] == '\r')) ++begin;
    size_t end = s.size();
    while (end > begin && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\n' || s[end - 1] == '\r')) --end;
    return s.substr(begin, end - begin);
}

std::string lower_copy(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool parse_uint_digits(const std::string& s, uint64_t& out) {
    if (s.empty()) return false;
    uint64_t v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') return false;
        const uint64_t d = static_cast<uint64_t>(c - '0');
        if (v > (UINT64_MAX - d) / 10) return false;
        v = v * 10 + d;
    }
    out = v;
    return true;
}

Result<void> write_json_atomic(const fsx::path& path, const Json& j) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return Result<void>::failure("cannot create directory " + path.parent_path().string() + ": " + ec.message());
    }
    const fsx::path tmp = fsx::path(path.string() + ".tmp");
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return Result<void>::failure("cannot write " + tmp.string());
        out << j.dump(2);
        out.flush();
        if (!out.good()) {
            std::filesystem::remove(tmp, ec);
            return Result<void>::failure("cannot write " + tmp.string());
        }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return Result<void>::failure("cannot rename " + tmp.string() + " to " + path.string() + ": " + ec.message());
    }
    return Result<void>::success();
}

std::optional<Json> read_json_file(const fsx::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    return Json::parse(ss.str());
}

// Exact match wins; otherwise a unique prefix. success(nullopt) = no match,
// failure = ambiguous prefix.
Result<std::optional<std::string>> match_id_prefix(const std::string& id_or_prefix,
                                                   const std::vector<std::string>& ids) {
    for (const auto& id : ids) {
        if (id == id_or_prefix) return Result<std::optional<std::string>>::success(id);
    }
    std::optional<std::string> match;
    for (const auto& id : ids) {
        if (id.rfind(id_or_prefix, 0) != 0) continue;
        if (match.has_value()) {
            return Result<std::optional<std::string>>::failure("ambiguous id prefix '" + id_or_prefix + "'");
        }
        match = id;
    }
    return Result<std::optional<std::string>>::success(std::move(match));
}

}  // namespace

const char* workflow_run_status_to_str(WorkflowRunStatus s) {
    switch (s) {
        case WorkflowRunStatus::Running: return "running";
        case WorkflowRunStatus::Completed: return "completed";
        case WorkflowRunStatus::Failed: return "failed";
        case WorkflowRunStatus::Cancelled: return "cancelled";
        case WorkflowRunStatus::WaitingForApproval: return "waiting_for_approval";
    }
    return "running";
}

WorkflowRunStatus workflow_run_status_from_str(std::string_view s) {
    if (s == "completed") return WorkflowRunStatus::Completed;
    if (s == "failed") return WorkflowRunStatus::Failed;
    if (s == "cancelled") return WorkflowRunStatus::Cancelled;
    if (s == "waiting_for_approval") return WorkflowRunStatus::WaitingForApproval;
    return WorkflowRunStatus::Running;  // safe default (incl. "running" and unknown values)
}

bool workflow_approval_value_proceeds(const std::string& value) {
    // Rejection values never resume a run; every other value (including "yes"
    // and any object-form choice value) proceeds. Keep in sync with the values
    // recorded by answer_workflow_approval*() and sweep_timed_out_approvals().
    std::string v;
    v.reserve(value.size());
    for (const char c : value) {
        v.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    }
    return v != "no" && v != "<timeout>";
}

Json WorkflowRunRecord::to_json() const {
    Json j = Json::object();
    j["run_id"] = run_id;
    j["workflow_name"] = workflow_name;
    j["workflow_file"] = workflow_file;
    j["schedule_id"] = schedule_id;
    j["trigger"] = trigger;
    j["status"] = workflow_run_status_to_str(status);
    j["created_at"] = static_cast<int64_t>(created_at);
    j["started_at"] = static_cast<int64_t>(started_at);
    j["finished_at"] = static_cast<int64_t>(finished_at);
    j["error"] = error;
    Json steps = Json::object();
    for (const auto& entry : step_outputs) steps[entry.first] = entry.second;
    j["step_outputs"] = std::move(steps);
    j["pending_approval_step"] = pending_approval_step;
    j["pending_approval_question"] = pending_approval_question;
    j["approval_requested_at"] = static_cast<int64_t>(approval_requested_at);
    j["pending_approval_timeout_ms"] = static_cast<int64_t>(pending_approval_timeout_ms);
    Json pchoices = Json::array();
    for (const auto& c : pending_approval_choices) {
        Json cj = Json::object();
        cj["value"] = c.value;
        cj["description"] = c.description;
        cj["requireReason"] = c.require_reason;
        pchoices.push_back(std::move(cj));
    }
    j["pending_approval_choices"] = std::move(pchoices);
    Json apps = Json::object();
    for (const auto& entry : approvals) apps[entry.first] = entry.second;
    j["approvals"] = std::move(apps);
    Json reasons = Json::object();
    for (const auto& entry : approval_reasons) reasons[entry.first] = entry.second;
    j["approval_reasons"] = std::move(reasons);
    return j;
}

WorkflowRunRecord WorkflowRunRecord::from_json(const Json& j) {
    WorkflowRunRecord r;
    r.run_id = j.get_str("run_id");
    r.workflow_name = j.get_str("workflow_name");
    r.workflow_file = j.get_str("workflow_file");
    r.schedule_id = j.get_str("schedule_id");
    r.trigger = j.get_str("trigger", "manual");
    r.status = workflow_run_status_from_str(j.get_str("status", "running"));
    r.created_at = static_cast<uint64_t>(j.get_int("created_at", 0));
    r.started_at = static_cast<uint64_t>(j.get_int("started_at", 0));
    r.finished_at = static_cast<uint64_t>(j.get_int("finished_at", 0));
    r.error = j.get_str("error");
    if (j.contains("step_outputs") && j["step_outputs"].is_object()) {
        for (const auto& entry : j["step_outputs"].as_object()) {
            if (entry.second.is_string()) r.step_outputs[entry.first] = entry.second.as_string();
        }
    }
    r.pending_approval_step = j.get_str("pending_approval_step");
    r.pending_approval_question = j.get_str("pending_approval_question");
    r.approval_requested_at = static_cast<uint64_t>(j.get_int("approval_requested_at", 0));
    r.pending_approval_timeout_ms = static_cast<uint64_t>(j.get_int("pending_approval_timeout_ms", 0));
    if (j.contains("pending_approval_choices") && j["pending_approval_choices"].is_array()) {
        for (const auto& c : j["pending_approval_choices"].as_array()) {
            if (!c.is_object()) continue;
            WorkflowApprovalChoice choice;
            choice.value = c.get_str("value");
            choice.description = c.get_str("description");
            choice.require_reason = c.get_bool("requireReason", false);
            if (!choice.value.empty()) r.pending_approval_choices.push_back(std::move(choice));
        }
    }
    if (j.contains("approvals") && j["approvals"].is_object()) {
        for (const auto& entry : j["approvals"].as_object()) {
            if (entry.second.is_string()) r.approvals[entry.first] = entry.second.as_string();
        }
    }
    if (j.contains("approval_reasons") && j["approval_reasons"].is_object()) {
        for (const auto& entry : j["approval_reasons"].as_object()) {
            if (entry.second.is_string()) r.approval_reasons[entry.first] = entry.second.as_string();
        }
    }
    return r;
}

Json WorkflowSchedule::to_json() const {
    Json j = Json::object();
    j["id"] = id;
    j["name"] = name;
    j["workflow_file"] = workflow_file;
    j["kind"] = kind;
    j["interval_ms"] = static_cast<int64_t>(interval_ms);
    j["daily_hhmm"] = daily_hhmm;
    // Emitted only for cron schedules so interval/daily records stay
    // byte-identical to the pre-cron format.
    if (kind == "cron") j["cron_expr"] = cron_expr;
    j["created_at"] = static_cast<int64_t>(created_at);
    j["next_due_at"] = static_cast<int64_t>(next_due_at);
    j["last_run_at"] = static_cast<int64_t>(last_run_at);
    j["last_run_id"] = last_run_id;
    j["last_status"] = last_status;
    j["last_error"] = last_error;
    j["run_count"] = static_cast<int64_t>(run_count);
    return j;
}

WorkflowSchedule WorkflowSchedule::from_json(const Json& j) {
    WorkflowSchedule s;
    s.id = j.get_str("id");
    s.name = j.get_str("name");
    s.workflow_file = j.get_str("workflow_file");
    s.kind = j.get_str("kind", "interval");
    s.interval_ms = static_cast<uint64_t>(j.get_int("interval_ms", 0));
    s.daily_hhmm = j.get_str("daily_hhmm");
    s.cron_expr = j.get_str("cron_expr");  // absent on pre-cron records: ""
    s.created_at = static_cast<uint64_t>(j.get_int("created_at", 0));
    s.next_due_at = static_cast<uint64_t>(j.get_int("next_due_at", 0));
    s.last_run_at = static_cast<uint64_t>(j.get_int("last_run_at", 0));
    s.last_run_id = j.get_str("last_run_id");
    s.last_status = j.get_str("last_status");
    s.last_error = j.get_str("last_error");
    s.run_count = static_cast<uint64_t>(j.get_int("run_count", 0));
    return s;
}

std::filesystem::path workflow_runs_dir() {
    return home_dir() / "workflow-runs";
}

std::filesystem::path workflow_schedules_dir() {
    return home_dir() / "workflow-schedules";
}

Result<uint64_t> parse_interval_ms(const std::string& text) {
    const std::string s = strip_copy(text);
    size_t i = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    uint64_t value = 0;
    if (!parse_uint_digits(s.substr(0, i), value) || value == 0) {
        return Result<uint64_t>::failure("invalid interval '" + text +
                                         "' (expected a positive duration like 500ms, 30s, 5m, 2h, 1d)");
    }
    const std::string unit = lower_copy(strip_copy(s.substr(i)));
    uint64_t mult = 0;
    if (unit.empty() || unit == "s" || unit == "sec" || unit == "secs" || unit == "second" || unit == "seconds") {
        mult = 1000;
    } else if (unit == "ms" || unit == "msec" || unit == "millisecond" || unit == "milliseconds") {
        mult = 1;
    } else if (unit == "m" || unit == "min" || unit == "mins" || unit == "minute" || unit == "minutes") {
        mult = 60ull * 1000ull;
    } else if (unit == "h" || unit == "hr" || unit == "hrs" || unit == "hour" || unit == "hours") {
        mult = 3600ull * 1000ull;
    } else if (unit == "d" || unit == "day" || unit == "days") {
        mult = 86400ull * 1000ull;
    } else {
        return Result<uint64_t>::failure("unknown interval unit in '" + text + "' (use ms, s, m, h or d)");
    }
    if (value > UINT64_MAX / mult) return Result<uint64_t>::failure("interval too large: '" + text + "'");
    return Result<uint64_t>::success(value * mult);
}

Result<std::pair<int, int>> parse_daily_hhmm(const std::string& text) {
    const std::string s = strip_copy(text);
    const size_t colon = s.find(':');
    uint64_t hour = 0;
    uint64_t minute = 0;
    if (colon == std::string::npos || s.find(':', colon + 1) != std::string::npos ||
        !parse_uint_digits(s.substr(0, colon), hour) ||
        !parse_uint_digits(s.substr(colon + 1), minute) || hour > 23 || minute > 59) {
        return Result<std::pair<int, int>>::failure("invalid daily time '" + text +
                                                    "' (expected HH:MM 24h local, e.g. 09:30)");
    }
    return Result<std::pair<int, int>>::success({static_cast<int>(hour), static_cast<int>(minute)});
}

uint64_t next_daily_occurrence_ms(int hour, int minute, uint64_t now_ms) {
    const std::time_t now_sec = static_cast<std::time_t>(now_ms / 1000);
    std::tm base {};
    localtime_r(&now_sec, &base);
    auto at_local = [&](int day_offset) -> uint64_t {
        std::tm cand = base;
        cand.tm_hour = hour;
        cand.tm_min = minute;
        cand.tm_sec = 0;
        cand.tm_mday += day_offset;
        cand.tm_isdst = -1;  // let mktime resolve DST for the target day
        const std::time_t t = std::mktime(&cand);
        if (t == static_cast<std::time_t>(-1)) return 0;
        return static_cast<uint64_t>(t) * 1000;
    };
    const uint64_t today = at_local(0);
    if (today != 0 && today > now_ms) return today;
    const uint64_t tomorrow = at_local(1);
    if (tomorrow != 0) return tomorrow;
    return now_ms + 86400ull * 1000ull;  // mktime failure fallback: retry in 24h
}

namespace {

// ---------------------------------------------------------------------------
// Standard 5-field cron expressions (see workflow.hpp).
// ---------------------------------------------------------------------------

// One cron field's parsing rule.
struct CronFieldSpec {
    const char* name;               // used in error messages
    int min_value;
    int max_value;
    const char* const* names;       // nullptr = numeric only
    int name_count;
    int name_base;                  // value of names[0]
    bool dow_sunday_7;              // day-of-week: value 7 normalizes to 0 (Sunday)
};

const char* const kCronMonthNames[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                       "jul", "aug", "sep", "oct", "nov", "dec"};
const char* const kCronDowNames[] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};

// Largest step accepted after '/': far beyond any field range, but rejects
// absurd values (and keeps the int cast safe).
constexpr uint64_t kCronMaxStep = 100000;

// Search cap for next_cron_occurrence_ms, in days. Four years covers the
// longest gap between two real occurrences (Feb 29 -> Feb 29 is at most 1461
// days outside century years); impossible dates (Feb 30) exhaust the cap and
// yield 0 ("never due").
constexpr uint64_t kCronSearchCapDays = 4 * 366;

// Error for a known unsupported cron modifier, or nullopt when `c` is not
// one. Only uppercase L/W count as modifiers: names are matched first (and
// case-insensitively), so "jul"/"wed" never reach this check, while a bare
// lowercase letter reports as a generic bad character instead.
std::optional<std::string> cron_unsupported_modifier(char c, const char* field_name) {
    const char* what = nullptr;
    switch (c) {
        case 'L': what = "'L' (last)"; break;
        case 'W': what = "'W' (nearest weekday)"; break;
        case '#': what = "'#' (nth weekday)"; break;
        case '?': what = "'?' (no specific value)"; break;
        default: return std::nullopt;
    }
    return std::string("unsupported modifier ") + what + " in the " + field_name +
           " field; standard 5-field cron supports only '*', steps, lists, ranges and names";
}

// Matches a 3-letter field name (case-insensitive) at `pos`. The name must be
// exactly three letters: a longer alphabetic run is not a valid name. Returns
// the field value or -1; sets `consumed` on success.
int match_cron_name(const std::string& text, size_t pos, const CronFieldSpec& spec, size_t& consumed) {
    if (spec.names == nullptr || pos + 3 > text.size()) return -1;
    for (size_t i = 0; i < 3; ++i) {
        const char c = text[pos + i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return -1;
    }
    if (pos + 3 < text.size()) {
        const char n = text[pos + 3];
        if ((n >= 'a' && n <= 'z') || (n >= 'A' && n <= 'Z')) return -1;  // longer alpha run
    }
    const std::string name = lower_copy(text.substr(pos, 3));
    for (int i = 0; i < spec.name_count; ++i) {
        if (name == spec.names[i]) {
            consumed = 3;
            return spec.name_base + i;
        }
    }
    return -1;
}

// Parses one value (number or name) at `pos`; advances pos past it.
bool parse_cron_value(const std::string& text, size_t& pos, const CronFieldSpec& spec,
                      int& value_out, std::string& error) {
    if (pos >= text.size()) {
        error = std::string("missing value in the ") + spec.name + " field";
        return false;
    }
    const char c = text[pos];
    if (c >= '0' && c <= '9') {
        uint64_t v = 0;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            const uint64_t d = static_cast<uint64_t>(text[pos] - '0');
            if (v > (UINT64_MAX - d) / 10) {
                error = std::string("value too large in the ") + spec.name + " field";
                return false;
            }
            v = v * 10 + d;
            ++pos;
        }
        if (v < static_cast<uint64_t>(spec.min_value) || v > static_cast<uint64_t>(spec.max_value)) {
            error = std::string("value ") + std::to_string(v) + " out of range " +
                    std::to_string(spec.min_value) + "-" + std::to_string(spec.max_value) + " in the " +
                    spec.name + " field";
            return false;
        }
        value_out = static_cast<int>(v);
        return true;
    }
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
        size_t consumed = 0;
        const int named = match_cron_name(text, pos, spec, consumed);
        if (named >= 0) {
            pos += consumed;
            value_out = named;
            return true;
        }
        if (const auto mod = cron_unsupported_modifier(c, spec.name)) {
            error = *mod;
            return false;
        }
        if (spec.names != nullptr) {
            error = std::string("unknown name in the ") + spec.name +
                    " field (expected a 3-letter abbreviation)";
        } else {
            error = std::string("unexpected character '") + c + "' in the " + spec.name +
                    " field (numeric values only)";
        }
        return false;
    }
    if (const auto mod = cron_unsupported_modifier(c, spec.name)) {
        error = *mod;
        return false;
    }
    error = std::string("unexpected character '") + c + "' in the " + spec.name + " field";
    return false;
}

// Parses a step number after '/' at `pos`; advances pos past it.
bool parse_cron_step(const std::string& text, size_t& pos, const CronFieldSpec& spec,
                     int& step_out, std::string& error) {
    if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') {
        error = std::string("expected a step number after '/' in the ") + spec.name + " field";
        return false;
    }
    uint64_t v = 0;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        const uint64_t d = static_cast<uint64_t>(text[pos] - '0');
        if (v > (UINT64_MAX - d) / 10) {
            error = std::string("step too large in the ") + spec.name + " field";
            return false;
        }
        v = v * 10 + d;
        ++pos;
    }
    if (v == 0) {
        error = std::string("step must be at least 1 in the ") + spec.name + " field";
        return false;
    }
    if (v > kCronMaxStep) {
        error = std::string("step ") + std::to_string(v) + " too large in the " + spec.name +
                " field (max " + std::to_string(kCronMaxStep) + ")";
        return false;
    }
    step_out = static_cast<int>(v);
    return true;
}

void set_cron_bit(uint64_t& bits, const CronFieldSpec& spec, int value) {
    int v = value;
    if (spec.dow_sunday_7 && v == 7) v = 0;  // day-of-week: 7 = Sunday = 0
    bits |= (1ull << v);
}

// Parses one field (comma-separated items) into a bitmap. `star_out` receives
// whether the field text begins with '*' (the standard DOM_STAR/DOW_STAR
// convention behind the day-of-month/day-of-week matching rule).
bool parse_cron_field(const std::string& text, const CronFieldSpec& spec,
                      uint64_t& bits_out, bool& star_out, std::string& error) {
    star_out = !text.empty() && text[0] == '*';
    uint64_t bits = 0;
    size_t pos = 0;
    while (pos < text.size()) {
        if (text[pos] == '*') {
            ++pos;
            int step = 1;
            if (pos < text.size() && text[pos] == '/') {
                ++pos;
                if (!parse_cron_step(text, pos, spec, step, error)) return false;
            }
            for (int v = spec.min_value; v <= spec.max_value; v += step) set_cron_bit(bits, spec, v);
        } else {
            int low = 0;
            if (!parse_cron_value(text, pos, spec, low, error)) return false;
            int high = low;
            bool ranged = false;
            if (pos < text.size() && text[pos] == '-') {
                ++pos;
                ranged = true;
                if (!parse_cron_value(text, pos, spec, high, error)) return false;
                if (high < low) {
                    error = std::string("range ") + std::to_string(low) + "-" + std::to_string(high) +
                            " is reversed in the " + spec.name + " field";
                    return false;
                }
            }
            int step = 1;
            if (pos < text.size() && text[pos] == '/') {
                ++pos;
                if (!parse_cron_step(text, pos, spec, step, error)) return false;
                if (!ranged) high = spec.max_value;  // "a/n" means "a-max/n"
            }
            for (int v = low; v <= high; v += step) set_cron_bit(bits, spec, v);
        }
        if (pos >= text.size()) break;
        if (text[pos] == ',') {
            ++pos;
            if (pos >= text.size()) {
                error = std::string("empty list item in the ") + spec.name + " field (trailing ',')";
                return false;
            }
            continue;
        }
        if (const auto mod = cron_unsupported_modifier(text[pos], spec.name)) {
            error = *mod;
            return false;
        }
        error = std::string("unexpected character '") + text[pos] + "' in the " + spec.name + " field";
        return false;
    }
    if (bits == 0) {
        error = std::string("empty ") + spec.name + " field";
        return false;
    }
    bits_out = bits;
    return true;
}

// True when the day-of-month/day-of-week of `tm` match the expression under
// the standard cron rule: when BOTH fields are restricted (neither begins
// with '*') a day matches when EITHER field matches; when one field is '*',
// both must match.
bool cron_day_matches(const CronExpression& cron, const std::tm& tm) {
    const bool dom_match = ((cron.days_of_month >> tm.tm_mday) & 1ull) != 0;
    const bool dow_match = ((cron.days_of_week >> tm.tm_wday) & 1ull) != 0;
    if (cron.dom_star || cron.dow_star) return dom_match && dow_match;
    return dom_match || dow_match;
}

bool cron_matches(const CronExpression& cron, const std::tm& tm) {
    if (((cron.minutes >> tm.tm_min) & 1ull) == 0) return false;
    if (((cron.hours >> tm.tm_hour) & 1ull) == 0) return false;
    if (((cron.months >> (tm.tm_mon + 1)) & 1ull) == 0) return false;  // tm_mon is 0-based
    return cron_day_matches(cron, tm);
}

}  // namespace

Result<CronExpression> parse_cron_expression(const std::string& text) {
    const std::string trimmed = strip_copy(text);
    if (trimmed.empty()) {
        return Result<CronExpression>::failure(
            "empty cron expression (expected 5 fields: minute hour day-of-month month day-of-week)");
    }
    if (trimmed[0] == '@') {
        return Result<CronExpression>::failure(
            "cron macros like '" + trimmed + "' are not supported; pass a standard 5-field expression "
            "(minute hour day-of-month month day-of-week)");
    }
    const auto is_space = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
    };
    std::vector<std::string> fields;
    size_t i = 0;
    while (i < trimmed.size()) {
        while (i < trimmed.size() && is_space(trimmed[i])) ++i;
        if (i >= trimmed.size()) break;
        const size_t start = i;
        while (i < trimmed.size() && !is_space(trimmed[i])) ++i;
        fields.push_back(trimmed.substr(start, i - start));
    }
    if (fields.size() != 5) {
        return Result<CronExpression>::failure(
            "expected 5 cron fields (minute hour day-of-month month day-of-week), got " +
            std::to_string(fields.size()) + " in '" + trimmed + "'");
    }
    static const CronFieldSpec kSpecs[5] = {
        {"minute", 0, 59, nullptr, 0, 0, false},
        {"hour", 0, 23, nullptr, 0, 0, false},
        {"day-of-month", 1, 31, nullptr, 0, 0, false},
        {"month", 1, 12, kCronMonthNames, 12, 1, false},
        {"day-of-week", 0, 7, kCronDowNames, 7, 0, true},
    };
    CronExpression out;
    uint64_t bits[5] = {0, 0, 0, 0, 0};
    bool stars[5] = {false, false, false, false, false};
    for (int f = 0; f < 5; ++f) {
        std::string error;
        if (!parse_cron_field(fields[f], kSpecs[f], bits[f], stars[f], error)) {
            return Result<CronExpression>::failure("invalid cron " + std::string(kSpecs[f].name) +
                                                   " field '" + fields[f] + "': " + error);
        }
    }
    out.minutes = bits[0];
    out.hours = bits[1];
    out.days_of_month = bits[2];
    out.months = bits[3];
    out.days_of_week = bits[4];
    out.dom_star = stars[2];
    out.dow_star = stars[4];
    std::string source;
    for (const auto& field : fields) {
        if (!source.empty()) source += ' ';
        source += field;
    }
    out.source = std::move(source);
    return Result<CronExpression>::success(std::move(out));
}

uint64_t next_cron_occurrence_ms(const CronExpression& cron, uint64_t now_ms) {
    // First candidate: the next whole minute strictly after now_ms (same
    // strictly-after semantics as next_daily_occurrence_ms).
    uint64_t t = (now_ms / 60000ull + 1ull) * 60000ull;
    const uint64_t cap = t + kCronSearchCapDays * 86400ull * 1000ull;
    while (t <= cap) {
        const std::time_t sec = static_cast<std::time_t>(t / 1000ull);
        std::tm tm {};
        localtime_r(&sec, &tm);
        const bool day_ok = ((cron.months >> (tm.tm_mon + 1)) & 1ull) != 0 && cron_day_matches(cron, tm);
        if (day_ok) {
            if (cron_matches(cron, tm)) return t;
            t += 60000ull;  // minute-step within a day that can match
            continue;
        }
        // This day cannot match: skip to the next local midnight (mktime
        // resolves DST and month/year rollover, mirroring
        // next_daily_occurrence_ms).
        std::tm next = tm;
        next.tm_hour = 0;
        next.tm_min = 0;
        next.tm_sec = 0;
        next.tm_mday += 1;
        next.tm_isdst = -1;
        const std::time_t nt = std::mktime(&next);
        if (nt == static_cast<std::time_t>(-1)) return 0;
        const uint64_t nt_ms = static_cast<uint64_t>(nt) * 1000ull;
        t = nt_ms > t ? nt_ms : t + 60000ull;  // always make progress
    }
    return 0;
}

uint64_t schedule_next_due_after(const WorkflowSchedule& sched, uint64_t now_ms) {
    if (sched.kind == "daily") {
        const auto hm = parse_daily_hhmm(sched.daily_hhmm);
        if (hm.ok) return next_daily_occurrence_ms(hm.value().first, hm.value().second, now_ms);
        return now_ms + 86400ull * 1000ull;  // corrupt record: retry tomorrow
    }
    if (sched.kind == "cron") {
        const auto parsed = parse_cron_expression(sched.cron_expr);
        if (!parsed.ok) return now_ms + 86400ull * 1000ull;  // corrupt record: retry tomorrow
        // 0 = no occurrence within the search cap: the sweep reads
        // next_due_at == 0 as "never due".
        return next_cron_occurrence_ms(parsed.value(), now_ms);
    }
    const uint64_t interval = sched.interval_ms;
    if (interval == 0) return now_ms + 60000;  // corrupt record: retry in a minute
    if (sched.next_due_at == 0 || sched.next_due_at > now_ms) return now_ms + interval;
    // Keep the original phase; skip occurrences missed while no sweep ran.
    const uint64_t missed = (now_ms - sched.next_due_at) / interval;
    const uint64_t steps = missed + 1;
    if (steps > (UINT64_MAX - sched.next_due_at) / interval) return now_ms + interval;
    return sched.next_due_at + steps * interval;
}

Result<void> save_workflow_run(const WorkflowRunRecord& rec) {
    if (rec.run_id.empty()) return Result<void>::failure("cannot save a workflow run with an empty run_id");
    return write_json_atomic(workflow_runs_dir() / (rec.run_id + ".json"), rec.to_json());
}

Result<std::vector<WorkflowRunRecord>> list_workflow_runs() {
    std::vector<WorkflowRunRecord> out;
    std::error_code ec;
    const fsx::path dir = workflow_runs_dir();
    if (!std::filesystem::exists(dir, ec)) {
        return Result<std::vector<WorkflowRunRecord>>::success(std::move(out));
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (entry.path().extension() != ".json") continue;
        const auto parsed = read_json_file(entry.path());
        if (!parsed.has_value()) continue;
        WorkflowRunRecord rec = WorkflowRunRecord::from_json(*parsed);
        if (rec.run_id.empty()) continue;
        // A record still "running" belongs to a process that no longer exists.
        // "waiting_for_approval" is a durable pause with no live owner, so it
        // reads back as-is (answered via answer_workflow_approval).
        if (rec.status == WorkflowRunStatus::Running) {
            rec.status = WorkflowRunStatus::Cancelled;
            if (rec.error.empty()) rec.error = "process exited mid-run";
            if (rec.finished_at == 0) rec.finished_at = rec.started_at;
        }
        out.push_back(std::move(rec));
    }
    std::sort(out.begin(), out.end(), [](const WorkflowRunRecord& a, const WorkflowRunRecord& b) {
        if (a.created_at != b.created_at) return a.created_at > b.created_at;
        return a.run_id > b.run_id;
    });
    return Result<std::vector<WorkflowRunRecord>>::success(std::move(out));
}

Result<WorkflowRunRecord> load_workflow_run(const std::string& id_or_prefix) {
    const auto all = list_workflow_runs();
    if (!all.ok) return Result<WorkflowRunRecord>::failure(all.err);
    std::vector<std::string> ids;
    ids.reserve(all.value().size());
    for (const auto& r : all.value()) ids.push_back(r.run_id);
    const auto matched = match_id_prefix(id_or_prefix, ids);
    if (!matched.ok) return Result<WorkflowRunRecord>::failure(matched.err);
    if (!matched.value().has_value()) {
        return Result<WorkflowRunRecord>::failure("no workflow run matches '" + id_or_prefix + "'");
    }
    for (const auto& r : all.value()) {
        if (r.run_id == *matched.value()) return Result<WorkflowRunRecord>::success(r);
    }
    return Result<WorkflowRunRecord>::failure("no workflow run matches '" + id_or_prefix + "'");
}

Result<void> save_workflow_schedule(const WorkflowSchedule& sched) {
    if (sched.id.empty()) return Result<void>::failure("cannot save a schedule with an empty id");
    return write_json_atomic(workflow_schedules_dir() / (sched.id + ".json"), sched.to_json());
}

Result<std::vector<WorkflowSchedule>> list_workflow_schedules() {
    std::vector<WorkflowSchedule> out;
    std::error_code ec;
    const fsx::path dir = workflow_schedules_dir();
    if (!std::filesystem::exists(dir, ec)) {
        return Result<std::vector<WorkflowSchedule>>::success(std::move(out));
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (entry.path().extension() != ".json") continue;
        const auto parsed = read_json_file(entry.path());
        if (!parsed.has_value()) continue;
        WorkflowSchedule sched = WorkflowSchedule::from_json(*parsed);
        if (sched.id.empty()) continue;
        out.push_back(std::move(sched));
    }
    std::sort(out.begin(), out.end(), [](const WorkflowSchedule& a, const WorkflowSchedule& b) {
        if (a.next_due_at != b.next_due_at) return a.next_due_at < b.next_due_at;
        return a.id < b.id;
    });
    return Result<std::vector<WorkflowSchedule>>::success(std::move(out));
}

Result<WorkflowSchedule> load_workflow_schedule(const std::string& id_or_prefix) {
    const auto all = list_workflow_schedules();
    if (!all.ok) return Result<WorkflowSchedule>::failure(all.err);
    std::vector<std::string> ids;
    ids.reserve(all.value().size());
    for (const auto& s : all.value()) ids.push_back(s.id);
    const auto matched = match_id_prefix(id_or_prefix, ids);
    if (!matched.ok) return Result<WorkflowSchedule>::failure(matched.err);
    if (!matched.value().has_value()) {
        return Result<WorkflowSchedule>::failure("no schedule matches '" + id_or_prefix + "'");
    }
    for (const auto& s : all.value()) {
        if (s.id == *matched.value()) return Result<WorkflowSchedule>::success(s);
    }
    return Result<WorkflowSchedule>::failure("no schedule matches '" + id_or_prefix + "'");
}

Result<bool> remove_workflow_schedule(const std::string& id_or_prefix) {
    const auto all = list_workflow_schedules();
    if (!all.ok) return Result<bool>::failure(all.err);
    std::vector<std::string> ids;
    ids.reserve(all.value().size());
    for (const auto& s : all.value()) ids.push_back(s.id);
    const auto matched = match_id_prefix(id_or_prefix, ids);
    if (!matched.ok) return Result<bool>::failure(matched.err);
    if (!matched.value().has_value()) return Result<bool>::success(false);
    std::error_code ec;
    std::filesystem::remove(workflow_schedules_dir() / (*matched.value() + ".json"), ec);
    if (ec) return Result<bool>::failure("cannot remove schedule " + *matched.value() + ": " + ec.message());
    return Result<bool>::success(true);
}

Result<WorkflowSchedule> add_workflow_schedule(const std::string& workflow_file_abs,
                                               const std::string& name,
                                               const std::string& kind,
                                               uint64_t interval_ms,
                                               const std::string& daily_hhmm,
                                               const std::string& cron_expr) {
    WorkflowSchedule s;
    s.id = make_workflow_id("wfsched");
    s.name = name;
    s.workflow_file = workflow_file_abs;
    s.kind = kind;
    s.created_at = unix_time_ms();
    const uint64_t now = s.created_at;
    if (kind == "interval") {
        if (interval_ms == 0) {
            return Result<WorkflowSchedule>::failure("an interval schedule requires a positive interval");
        }
        s.interval_ms = interval_ms;
        s.next_due_at = now + interval_ms;
    } else if (kind == "daily") {
        const auto hm = parse_daily_hhmm(daily_hhmm);
        if (!hm.ok) return Result<WorkflowSchedule>::failure(hm.err);
        char buf[8];
        std::snprintf(buf, sizeof buf, "%02d:%02d", hm.value().first, hm.value().second);
        s.daily_hhmm = buf;
        s.next_due_at = next_daily_occurrence_ms(hm.value().first, hm.value().second, now);
    } else if (kind == "cron") {
        const auto parsed = parse_cron_expression(cron_expr);
        if (!parsed.ok) return Result<WorkflowSchedule>::failure(parsed.err);
        s.cron_expr = parsed.value().source;
        const uint64_t next = next_cron_occurrence_ms(parsed.value(), now);
        if (next == 0) {
            return Result<WorkflowSchedule>::failure(
                "cron expression '" + s.cron_expr + "' has no occurrence within the next " +
                std::to_string(kCronSearchCapDays) +
                " days (impossible date, e.g. February 30)");
        }
        s.next_due_at = next;
    } else {
        return Result<WorkflowSchedule>::failure("unknown schedule kind '" + kind +
                                                 "' (expected interval, daily or cron)");
    }
    const auto saved = save_workflow_schedule(s);
    if (!saved.ok) return Result<WorkflowSchedule>::failure(saved.err);
    return Result<WorkflowSchedule>::success(std::move(s));
}

namespace {

// Loads the approval gates declared in a workflow file. Fail closed: an
// approval gate must never be silently dropped because the file could not be
// re-read. An empty workflow_file means "no gates" (legacy escape hatch).
Result<std::vector<WorkflowApprovalGate>> load_gates_for(const std::string& workflow_file) {
    if (workflow_file.empty()) return Result<std::vector<WorkflowApprovalGate>>::success({});
    const auto ex = load_workflow_file_ex(workflow_file);
    if (!ex.ok) return Result<std::vector<WorkflowApprovalGate>>::failure(ex.err);
    return Result<std::vector<WorkflowApprovalGate>>::success(ex.value().gates);
}

// Shared persisted-run driver: runs the engine (with approval gates and an
// optional resume skip-set) and folds the outcome into the run record, then
// persists it. The caller has already saved `rec` as Running.
Result<WorkflowRunRecord> run_persisted(WorkflowRunRecord rec,
                                        const WorkflowDef& wf,
                                        const std::vector<WorkflowApprovalGate>& gates,
                                        const std::map<std::string, std::string>& seed_outputs,
                                        const std::set<std::string>& approved_gates,
                                        const Config& cfg,
                                        EventQueue* events,
                                        const std::atomic<bool>* cancel_flag) {
    EngineOptions options;
    options.seed_outputs = seed_outputs;
    options.approved = approved_gates;
    for (const auto& gate : gates) options.gates.insert(gate.step_id);

    EngineOutcome out = run_workflow_engine(wf, cfg, events, cancel_flag, options);

    const uint64_t now = unix_time_ms();
    rec.step_outputs = std::move(out.outputs);
    rec.pending_approval_step.clear();
    rec.pending_approval_question.clear();
    rec.pending_approval_choices.clear();
    rec.pending_approval_timeout_ms = 0;
    rec.approval_requested_at = 0;
    rec.error.clear();
    if (out.waiting_for_approval) {
        rec.status = WorkflowRunStatus::WaitingForApproval;
        rec.pending_approval_step = out.pending_gate;
        for (const auto& gate : gates) {
            if (gate.step_id == out.pending_gate) {
                rec.pending_approval_question = gate.question;
                rec.pending_approval_choices = gate.choices;
                rec.pending_approval_timeout_ms = gate.timeout_ms;
                break;
            }
        }
        if (rec.pending_approval_question.empty()) {
            for (const auto& step : wf.steps) {
                if (step.id == out.pending_gate) {
                    rec.pending_approval_question = step.prompt;
                    break;
                }
            }
        }
        rec.approval_requested_at = now;
        rec.finished_at = 0;
    } else if (out.ok) {
        rec.status = WorkflowRunStatus::Completed;
        rec.finished_at = now;
    } else if (out.cancelled) {
        rec.status = WorkflowRunStatus::Cancelled;
        rec.error = out.error;
        rec.finished_at = now;
    } else {
        rec.status = WorkflowRunStatus::Failed;
        rec.error = out.error;
        rec.finished_at = now;
    }
    const auto saved = save_workflow_run(rec);
    if (!saved.ok) {
        return Result<WorkflowRunRecord>::failure("cannot persist workflow run record: " + saved.err);
    }
    return Result<WorkflowRunRecord>::success(std::move(rec));
}

}  // namespace

Result<WorkflowRunRecord> execute_workflow_persisted(const WorkflowDef& wf,
                                                     const std::string& workflow_file,
                                                     const Config& cfg,
                                                     EventQueue* events,
                                                     const std::atomic<bool>* cancel_flag,
                                                     const std::string& trigger,
                                                     const std::string& schedule_id) {
    const auto gates = load_gates_for(workflow_file);
    if (!gates.ok) {
        return Result<WorkflowRunRecord>::failure("cannot load workflow approval gates from '" +
                                                  workflow_file + "': " + gates.err);
    }
    WorkflowRunRecord rec;
    rec.run_id = make_workflow_id("wfrun");
    rec.workflow_name = wf.name;
    rec.workflow_file = workflow_file;
    rec.schedule_id = schedule_id;
    rec.trigger = trigger.empty() ? "manual" : trigger;
    rec.status = WorkflowRunStatus::Running;
    rec.created_at = unix_time_ms();
    rec.started_at = rec.created_at;
    const auto begun = save_workflow_run(rec);
    if (!begun.ok) {
        return Result<WorkflowRunRecord>::failure("cannot persist workflow run record: " + begun.err);
    }
    return run_persisted(std::move(rec), wf, gates.value(), {}, {}, cfg, events, cancel_flag);
}

Result<std::vector<WorkflowRunRecord>> list_pending_approvals() {
    const auto all = list_workflow_runs();
    if (!all.ok) return Result<std::vector<WorkflowRunRecord>>::failure(all.err);
    std::vector<WorkflowRunRecord> out;
    for (const auto& rec : all.value()) {
        if (rec.status == WorkflowRunStatus::WaitingForApproval) out.push_back(rec);
    }
    // Longest-waiting first, like t3code's "Needs you" list.
    std::sort(out.begin(), out.end(), [](const WorkflowRunRecord& a, const WorkflowRunRecord& b) {
        if (a.approval_requested_at != b.approval_requested_at) {
            return a.approval_requested_at < b.approval_requested_at;
        }
        return a.run_id < b.run_id;
    });
    return Result<std::vector<WorkflowRunRecord>>::success(std::move(out));
}

namespace {

// Shared implementation behind answer_workflow_approval (binary --yes/--no)
// and answer_workflow_approval_choice (--choice <value>). `value` is the
// decision to record; when validate_choice is true it must be one of the
// gate's declared choices (a binary yes/no gate accepts "yes"/"no"). A
// declared choice with requireReason refuses an empty reason. Fail-closed
// throughout: any problem leaves the run waiting_for_approval.
Result<WorkflowRunRecord> answer_workflow_approval_impl(const std::string& run_id_or_prefix,
                                                        const std::string& value,
                                                        const std::string& reason,
                                                        bool validate_choice,
                                                        const Config& cfg,
                                                        EventQueue* events) {
    const auto loaded = load_workflow_run(run_id_or_prefix);
    if (!loaded.ok) return Result<WorkflowRunRecord>::failure(loaded.err);
    WorkflowRunRecord rec = loaded.value();
    if (rec.status != WorkflowRunStatus::WaitingForApproval) {
        return Result<WorkflowRunRecord>::failure("workflow run '" + rec.run_id +
                                                  "' is not waiting for approval (status: " +
                                                  workflow_run_status_to_str(rec.status) + ")");
    }
    const std::string gate_step = rec.pending_approval_step;

    // Re-read the workflow file; fail closed if it changed incompatibly so a
    // gate can never be bypassed by an edit or a read failure.
    const auto ex = load_workflow_file_ex(rec.workflow_file);
    if (!ex.ok) {
        return Result<WorkflowRunRecord>::failure("cannot reload workflow file '" + rec.workflow_file +
                                                  "': " + ex.err + " (run stays waiting_for_approval)");
    }
    const WorkflowApprovalGate* gate = nullptr;
    for (const auto& g : ex.value().gates) {
        if (g.step_id == gate_step) {
            gate = &g;
            break;
        }
    }
    if (gate == nullptr) {
        return Result<WorkflowRunRecord>::failure("workflow file no longer gates step '" + gate_step +
                                                  "'; refusing to answer (run stays waiting_for_approval; "
                                                  "cancel it with 'workflow cancel')");
    }
    for (const auto& entry : rec.step_outputs) {
        bool found = false;
        for (const auto& step : ex.value().def.steps) {
            if (step.id == entry.first) {
                found = true;
                break;
            }
        }
        if (!found) {
            return Result<WorkflowRunRecord>::failure("workflow file changed since the run paused: completed step '" +
                                                      entry.first + "' is gone (run stays waiting_for_approval)");
        }
    }

    // Validate a --choice value against the gate's declared choices.
    if (validate_choice) {
        if (gate->choices.empty()) {
            std::string v;
            v.reserve(value.size());
            for (const char c : value) {
                v.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
            }
            if (v != "yes" && v != "no") {
                return Result<WorkflowRunRecord>::failure("workflow run '" + rec.run_id + "' gate '" + gate_step +
                                                          "' is a binary yes/no gate; answer with --yes or --no");
            }
        } else {
            bool found = false;
            for (const auto& c : gate->choices) {
                if (c.value == value) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                std::string allowed;
                for (const auto& c : gate->choices) {
                    if (!allowed.empty()) allowed += ", ";
                    allowed += c.value;
                }
                return Result<WorkflowRunRecord>::failure("'" + value + "' is not a choice for gate '" + gate_step +
                                                          "' (choose one of: " + allowed + ")");
            }
        }
    }
    // A declared choice with requireReason refuses an empty reason.
    for (const auto& c : gate->choices) {
        if (c.value == value && c.require_reason && strip_copy(reason).empty()) {
            return Result<WorkflowRunRecord>::failure("choice '" + value + "' for gate '" + gate_step +
                                                      "' requires a reason (pass --reason <text>)");
        }
    }

    const bool proceeds = workflow_approval_value_proceeds(value);
    rec.approvals[gate_step] = value;
    if (!reason.empty()) rec.approval_reasons[gate_step] = reason;

    if (!proceeds) {
        // Reject: record the decision and cancel the run.
        rec.status = WorkflowRunStatus::Cancelled;
        rec.error = "approval rejected for step '" + gate_step + "'";
        if (!reason.empty()) rec.error += ": " + reason;
        rec.finished_at = unix_time_ms();
        rec.pending_approval_step.clear();
        rec.pending_approval_question.clear();
        rec.pending_approval_choices.clear();
        rec.pending_approval_timeout_ms = 0;
        rec.approval_requested_at = 0;
        const auto saved = save_workflow_run(rec);
        if (!saved.ok) {
            return Result<WorkflowRunRecord>::failure("cannot persist workflow run record: " + saved.err);
        }
        return Result<WorkflowRunRecord>::success(std::move(rec));
    }

    // Proceed: persist the decision and the running transition first, then
    // resume from the gated step with the completed steps skipped.
    rec.status = WorkflowRunStatus::Running;
    rec.error.clear();
    rec.finished_at = 0;
    rec.pending_approval_step.clear();
    rec.pending_approval_question.clear();
    rec.pending_approval_choices.clear();
    rec.pending_approval_timeout_ms = 0;
    rec.approval_requested_at = 0;
    const auto decision_saved = save_workflow_run(rec);
    if (!decision_saved.ok) {
        return Result<WorkflowRunRecord>::failure("cannot persist workflow run record: " + decision_saved.err);
    }
    std::set<std::string> approved;
    for (const auto& entry : rec.approvals) {
        if (workflow_approval_value_proceeds(entry.second)) approved.insert(entry.first);
    }
    const std::map<std::string, std::string> seeds = rec.step_outputs;
    return run_persisted(std::move(rec), ex.value().def, ex.value().gates, seeds, approved, cfg, events, nullptr);
}

}  // namespace

Result<WorkflowRunRecord> answer_workflow_approval(const std::string& run_id_or_prefix,
                                                   bool approve,
                                                   const std::string& reason,
                                                   const Config& cfg,
                                                   EventQueue* events) {
    return answer_workflow_approval_impl(run_id_or_prefix, approve ? "yes" : "no", reason,
                                         /*validate_choice=*/false, cfg, events);
}

Result<WorkflowRunRecord> answer_workflow_approval_choice(const std::string& run_id_or_prefix,
                                                          const std::string& choice,
                                                          const std::string& reason,
                                                          const Config& cfg,
                                                          EventQueue* events) {
    return answer_workflow_approval_impl(run_id_or_prefix, choice, reason,
                                         /*validate_choice=*/true, cfg, events);
}

Result<WorkflowRunRecord> cancel_workflow_run(const std::string& run_id_or_prefix,
                                              const std::string& reason) {
    const auto loaded = load_workflow_run(run_id_or_prefix);
    if (!loaded.ok) return Result<WorkflowRunRecord>::failure(loaded.err);
    WorkflowRunRecord rec = loaded.value();
    if (rec.status != WorkflowRunStatus::WaitingForApproval) {
        return Result<WorkflowRunRecord>::failure("workflow run '" + rec.run_id +
                                                  "' is not waiting for approval (status: " +
                                                  workflow_run_status_to_str(rec.status) +
                                                  "); only waiting runs can be cancelled here");
    }
    rec.status = WorkflowRunStatus::Cancelled;
    rec.error = "cancelled while waiting for approval of step '" + rec.pending_approval_step + "'";
    if (!reason.empty()) rec.error += ": " + reason;
    rec.finished_at = unix_time_ms();
    rec.pending_approval_step.clear();
    rec.pending_approval_question.clear();
    rec.pending_approval_choices.clear();
    rec.pending_approval_timeout_ms = 0;
    rec.approval_requested_at = 0;
    const auto saved = save_workflow_run(rec);
    if (!saved.ok) {
        return Result<WorkflowRunRecord>::failure("cannot persist workflow run record: " + saved.err);
    }
    return Result<WorkflowRunRecord>::success(std::move(rec));
}

Result<std::vector<WorkflowRunRecord>> sweep_timed_out_approvals(uint64_t now_ms) {
    const auto all = list_workflow_runs();
    if (!all.ok) return Result<std::vector<WorkflowRunRecord>>::failure(all.err);
    std::vector<WorkflowRunRecord> timed_out;
    for (WorkflowRunRecord rec : all.value()) {
        if (rec.status != WorkflowRunStatus::WaitingForApproval) continue;
        if (rec.pending_approval_timeout_ms == 0) continue;  // no timeout: never auto-answer
        if (rec.approval_requested_at == 0) continue;        // corrupt record: leave waiting
        if (rec.approval_requested_at > now_ms) continue;    // clock skew: not due
        // Overflow-safe elapsed check: due when now - requested >= timeout.
        if (now_ms - rec.approval_requested_at < rec.pending_approval_timeout_ms) continue;

        // Auto-answer as a timeout: record the decision and cancel the run.
        // (t3code returns None here; GreenCode's binary flow cancels — see
        // workflow.hpp for the documented deviation.)
        const std::string gate_step = rec.pending_approval_step;
        rec.approvals[gate_step] = "<timeout>";
        rec.status = WorkflowRunStatus::Cancelled;
        rec.error = "timed out waiting for approval of step '" + gate_step + "'";
        rec.finished_at = now_ms;
        rec.pending_approval_step.clear();
        rec.pending_approval_question.clear();
        rec.pending_approval_choices.clear();
        rec.pending_approval_timeout_ms = 0;
        rec.approval_requested_at = 0;
        const auto saved = save_workflow_run(rec);
        if (!saved.ok) {
            return Result<std::vector<WorkflowRunRecord>>::failure(
                "cannot persist workflow run record: " + saved.err);
        }
        timed_out.push_back(std::move(rec));
    }
    return Result<std::vector<WorkflowRunRecord>>::success(std::move(timed_out));
}

Result<std::vector<ScheduleSweepOutcome>> run_due_workflow_schedules(const Config& cfg,
                                                                     EventQueue* events,
                                                                     uint64_t now_ms) {
    // Auto-answer waiting runs whose approval timeout has elapsed before
    // firing schedules (fail closed on persistence errors). The timed-out
    // records are persisted as cancelled; they are not part of the returned
    // per-schedule vector — callers report them via sweep_timed_out_approvals.
    const auto timed_out = sweep_timed_out_approvals(now_ms);
    if (!timed_out.ok) return Result<std::vector<ScheduleSweepOutcome>>::failure(timed_out.err);

    const auto scheds = list_workflow_schedules();
    if (!scheds.ok) return Result<std::vector<ScheduleSweepOutcome>>::failure(scheds.err);
    std::vector<ScheduleSweepOutcome> outcomes;
    for (const WorkflowSchedule& sched : scheds.value()) {
        ScheduleSweepOutcome outcome;
        outcome.schedule_id = sched.id;
        outcome.schedule_name = sched.name;
        if (sched.next_due_at == 0 || sched.next_due_at > now_ms) {
            outcomes.push_back(std::move(outcome));  // not due
            continue;
        }
        outcome.fired = true;

        WorkflowSchedule updated = sched;
        updated.run_count = sched.run_count + 1;
        updated.next_due_at = schedule_next_due_after(sched, now_ms);

        const auto wf = load_workflow_file_ex(sched.workflow_file);
        if (!wf.ok) {
            // Persist a failed run record so the transition stays visible even
            // when the workflow file itself is broken or missing.
            WorkflowRunRecord rec;
            rec.run_id = make_workflow_id("wfrun");
            rec.workflow_name = sched.name;
            rec.workflow_file = sched.workflow_file;
            rec.schedule_id = sched.id;
            rec.trigger = "schedule";
            rec.status = WorkflowRunStatus::Failed;
            rec.created_at = now_ms;
            rec.started_at = now_ms;
            rec.finished_at = unix_time_ms();
            rec.error = "cannot load workflow file: " + wf.err;
            const auto saved = save_workflow_run(rec);
            if (!saved.ok) rec.error += " (additionally could not persist run record: " + saved.err + ")";
            outcome.record = std::move(rec);
        } else {
            // execute_workflow_persisted re-reads the file's approval gates
            // (fail closed), so scheduled runs pause on gates like manual ones.
            auto rec = execute_workflow_persisted(wf.value().def, sched.workflow_file, cfg, events,
                                                  nullptr, "schedule", sched.id);
            if (rec.ok) {
                outcome.record = std::move(rec.value());
            } else {
                WorkflowRunRecord failed;
                failed.workflow_name = sched.name;
                failed.workflow_file = sched.workflow_file;
                failed.schedule_id = sched.id;
                failed.trigger = "schedule";
                failed.status = WorkflowRunStatus::Failed;
                failed.created_at = now_ms;
                failed.finished_at = unix_time_ms();
                failed.error = rec.err;
                outcome.record = std::move(failed);
            }
        }
        updated.last_run_at = outcome.record.created_at != 0 ? outcome.record.created_at : now_ms;
        updated.last_run_id = outcome.record.run_id;
        updated.last_status = workflow_run_status_to_str(outcome.record.status);
        updated.last_error = outcome.record.error;
        const auto saved_sched = save_workflow_schedule(updated);
        if (!saved_sched.ok) outcome.schedule_error = saved_sched.err;
        outcomes.push_back(std::move(outcome));
    }
    return Result<std::vector<ScheduleSweepOutcome>>::success(std::move(outcomes));
}

}  // namespace greencode
