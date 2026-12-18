#include "computer.hpp"

#include "internal.hpp"

namespace greencode::computer {

Permissions computer_permissions() {
    return Permissions{false, false};
}

void open_privacy_settings(std::string_view kind) {
    (void)kind;
}

std::unique_ptr<ITool> make_computer_tool() {
    ToolDef def;
    def.name = "computer";
    def.description =
        "Control macOS apps via a virtual display (create_display, launch_app, "
        "screenshot, click, type, key, scroll, etc.).";
    def.schema = tools_internal::make_schema({
        {"action", tools_internal::string_schema()},
    });

    return std::make_unique<tools_internal::BasicTool>(
        std::move(def), true,
        [](const Json&, ToolContext&) -> ToolOutput {
            return tools_internal::tool_error(
                "computer use is only supported on macOS");
        },
        [](const Json& input) {
            const std::string action = input.get_str("action");
            return action.empty() ? std::string("computer") : "computer " + action;
        });
}

}  // namespace greencode::computer
