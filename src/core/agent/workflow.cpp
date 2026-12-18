#include "greencode/core/agent.hpp"

#include "greencode/core/toml.hpp"

#include <chrono>
#include <fstream>
#include <future>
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

void forward_event(EventQueue* events, Event event, const std::string& step_id, bool& had_error) {
    if (event.kind == Event::Kind::Done) return;
    if (event.kind == Event::Kind::Error) had_error = true;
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
    AgentSession agent(step_cfg, meta, store);
    auto started = agent.send_prompt(step.prompt);
    if (!started) {
        outcome.error = started.err;
        return outcome;
    }

    bool had_error = false;
    while (agent.is_running()) {
        for (Event& event : agent.events().drain()) forward_event(events, std::move(event), step.id, had_error);
        if (cancelled(cancel_flag)) agent.cancel();
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    agent.wait_idle();
    for (Event& event : agent.events().drain()) forward_event(events, std::move(event), step.id, had_error);
    if (cancelled(cancel_flag)) {
        outcome.error = "Workflow cancelled";
        return outcome;
    }
    if (had_error) {
        outcome.error = "Agent step '" + step.id + "' reported an error";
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

}  // namespace

Result<WorkflowDef> load_workflow_file(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return Result<WorkflowDef>::failure("Unable to open workflow file: " + path.string());
    std::ostringstream contents;
    contents << stream.rdbuf();
    const std::string text = contents.str();

    std::string json_error;
    std::optional<Json> root = Json::parse(text, &json_error);
    std::string toml_error;
    if (!root) root = toml::parse(text, &toml_error);
    if (!root) {
        return Result<WorkflowDef>::failure("Unable to parse workflow as JSON or TOML: " +
            (json_error.empty() ? toml_error : json_error + "; " + toml_error));
    }

    const Json* definition = &root.value();
    if (definition->is_object() && (*definition)["workflow"].is_object()) definition = &(*definition)["workflow"];
    WorkflowDef workflow;
    workflow.name = path.stem().string();
    if (definition->is_object()) {
        const std::string name = first_text(*definition, {"name"});
        if (!name.empty()) workflow.name = name;
    }

    fs::path parent = path.parent_path();
    if (parent.empty()) parent = ".";
    workflow.cwd = parent;
    if (definition->is_object()) {
        const std::string cwd = first_text(*definition, {"cwd", "directory"});
        if (!cwd.empty()) {
            workflow.cwd = fs::path(cwd);
            if (workflow.cwd.is_relative()) workflow.cwd = parent / workflow.cwd;
        }
    }
    workflow.cwd = workflow.cwd.lexically_normal();

    const Json* steps = nullptr;
    if (definition->is_array()) steps = definition;
    else if ((*definition)["steps"].is_array() || (*definition)["steps"].is_object()) steps = &(*definition)["steps"];
    else if ((*definition)["step"].is_array() || (*definition)["step"].is_object()) steps = &(*definition)["step"];
    if (steps == nullptr) return Result<WorkflowDef>::failure("Workflow has no steps array");

    std::string parse_error;
    if (steps->is_array()) {
        for (const auto& value : steps->as_array()) {
            WorkflowStep step;
            if (!parse_step(value, std::nullopt, step, parse_error))
                return Result<WorkflowDef>::failure(parse_error);
            workflow.steps.push_back(std::move(step));
        }
    } else {
        for (const auto& entry : steps->as_object()) {
            WorkflowStep step;
            if (!parse_step(entry.second, entry.first, step, parse_error))
                return Result<WorkflowDef>::failure(parse_error);
            workflow.steps.push_back(std::move(step));
        }
    }
    if (workflow.steps.empty()) return Result<WorkflowDef>::failure("Workflow has no steps");
    std::string validation_error;
    if (!validate_workflow(workflow, validation_error)) return Result<WorkflowDef>::failure(validation_error);
    return Result<WorkflowDef>::success(std::move(workflow));
}

Result<std::map<std::string, std::string>> run_workflow(
    const WorkflowDef& wf,
    const Config& cfg,
    EventQueue* events,
    const std::atomic<bool>* cancel_flag) {
    std::string validation_error;
    if (!validate_workflow(wf, validation_error))
        return Result<std::map<std::string, std::string>>::failure(validation_error);

    std::map<std::string, const WorkflowStep*> by_id;
    std::set<std::string> pending;
    for (const auto& step : wf.steps) {
        by_id.emplace(step.id, &step);
        pending.insert(step.id);
    }
    std::map<std::string, std::string> results;
    std::set<std::string> completed;
    auto store = std::make_shared<SessionStore>();

    while (!pending.empty()) {
        if (cancelled(cancel_flag))
            return Result<std::map<std::string, std::string>>::failure("Workflow cancelled");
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
        if (ready.empty())
            return Result<std::map<std::string, std::string>>::failure("Workflow dependency graph contains a cycle");

        std::vector<std::future<StepOutcome>> futures;
        futures.reserve(ready.size());
        for (const WorkflowStep* step : ready) {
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
        if (cancelled(cancel_flag))
            return Result<std::map<std::string, std::string>>::failure("Workflow cancelled");
        if (!step_error.empty())
            return Result<std::map<std::string, std::string>>::failure(step_error);
        for (const WorkflowStep* step : ready) pending.erase(step->id);
    }
    return Result<std::map<std::string, std::string>>::success(std::move(results));
}

}  // namespace greencode
