#include "internal.hpp"
#include "computer.hpp"

namespace greencode {
namespace {

std::atomic<bool> never_cancelled{false};

bool enabled_by_config(std::string_view name, const Config* cfg) {
    if (cfg == nullptr) return true;
    if (cfg->no_tools) return false;
    if (cfg->tools.empty()) return true;
    for (const auto& allowed : cfg->tools) {
        if (allowed == "*" || allowed == name) return true;
        // Config files produced by earlier GreenCode versions used these
        // names for the same capabilities. Treat them as aliases, not as a
        // broadening of the allowlist.
        if ((name == "read" && allowed == "read_file") ||
            (name == "write" && allowed == "write_file") ||
            ((name == "grep" || name == "glob") && allowed == "search") ||
            (name == "multi_edit" && allowed == "edit") ||
            (name == "todo_write" && allowed == "todo") ||
            ((name == "delegate_task" || name == "spawn_subagent" || name == "spawn_subagents") &&
             (allowed == "task" || allowed == "subagent"))) return true;
    }
    return false;
}

}  // namespace

ToolRegistry::ToolRegistry() = default;
ToolRegistry::~ToolRegistry() = default;

void ToolRegistry::register_tool(std::unique_ptr<ITool> tool) {
    if (!tool) return;
    ToolDef definition = tool->definition();
    if (definition.name.empty()) return;
    tools_[std::move(definition.name)] = std::move(tool);
}

std::vector<ToolDef> ToolRegistry::definitions(const Config& cfg) const {
    std::vector<ToolDef> result;
    if (cfg.no_tools) return result;
    result.reserve(tools_.size());
    for (const auto& entry : tools_) {
        if (!enabled_by_config(entry.first, &cfg)) continue;
        result.push_back(entry.second->definition());
    }
    return result;
}

ITool* ToolRegistry::find(std::string_view name) const {
    const auto it = tools_.find(name);
    return it == tools_.end() ? nullptr : it->second.get();
}

ToolOutput ToolRegistry::invoke(std::string_view name, const Json& input, ToolContext& ctx) {
    ITool* tool = find(name);
    if (tool == nullptr) return tools_internal::tool_error("Unknown tool: " + std::string(name));
    if (!enabled_by_config(name, ctx.config))
        return tools_internal::tool_error("Tool is disabled by configuration: " + std::string(name));
    if (tools_internal::cancelled(ctx)) return tools_internal::tool_error("Tool cancelled: " + std::string(name));

    try {
        const std::string validation_error = tool->validation_error(input);
        if (!validation_error.empty()) return tools_internal::tool_error(validation_error);
        if (ctx.permissions != nullptr) {
            const bool mutating = tool->is_mutating_call(input);
            if (ctx.events == nullptr && ctx.permissions->mode() == PermissionMode::Ask && mutating)
                return tools_internal::tool_error("Permission request for " + std::string(name) + " has no event queue");
            EventQueue local_events;
            EventQueue& events = ctx.events != nullptr ? *ctx.events : local_events;
            const std::string permission_key = tool->permission_key(input);
            const Decision decision = ctx.permissions->authorize(
                name, tool->summarize_call(input), mutating, events,
                ctx.cancel_flag != nullptr ? *ctx.cancel_flag : never_cancelled,
                permission_key);
            if (decision == Decision::Deny)
                return tools_internal::tool_error("Permission denied for tool: " + std::string(name));
        }
        if (tools_internal::cancelled(ctx)) return tools_internal::tool_error("Tool cancelled: " + std::string(name));
        ToolOutput output = tool->execute(input, ctx);
        output.content = SecretRedactor::redact(output.content);
        if (tools_internal::cancelled(ctx)) {
            output.content = SecretRedactor::redact("Tool cancelled: " + std::string(name));
            output.is_error = true;
        }
        return output;
    } catch (const std::exception& exception) {
        return tools_internal::tool_error("Tool " + std::string(name) + " failed: " + exception.what());
    } catch (...) {
        return tools_internal::tool_error("Tool " + std::string(name) + " failed with an unknown error");
    }
}

std::unique_ptr<ToolRegistry> ToolRegistry::create_default(const Config& cfg) {
    auto registry = std::make_unique<ToolRegistry>();
    registry->register_tool(tools_internal::make_read_tool());
    registry->register_tool(tools_internal::make_write_tool());
    registry->register_tool(tools_internal::make_edit_tool());
    registry->register_tool(tools_internal::make_multi_edit_tool());
    registry->register_tool(tools_internal::make_ls_tool());
    registry->register_tool(tools_internal::make_bash_tool());
    registry->register_tool(tools_internal::make_glob_tool());
    registry->register_tool(tools_internal::make_grep_tool());
    registry->register_tool(tools_internal::make_git_status_tool());
    registry->register_tool(tools_internal::make_git_diff_tool());
    registry->register_tool(tools_internal::make_todo_write_tool());
    registry->register_tool(tools_internal::make_ask_user_tool());
    registry->register_tool(tools_internal::make_web_fetch_tool());
#ifdef __APPLE__
    if (cfg.computer_use) {
        registry->register_tool(computer::make_computer_tool());
    }
#endif
    return registry;
}

}  // namespace greencode
