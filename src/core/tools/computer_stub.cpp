#include "computer.hpp"

#include "internal.hpp"

namespace greencode::computer {

Permissions computer_permissions() {
    return Permissions{false, false};
}

void open_privacy_settings(std::string_view kind) {
    (void)kind;
}

std::vector<LiveDisplayInfo> ui_list_displays() { return {}; }
Result<uint32_t> ui_create_virtual_display(int, int) {
    return Result<uint32_t>::failure("computer use is only supported on macOS");
}
Result<void> ui_end_virtual_display(uint32_t) {
    return Result<void>::failure("computer use is only supported on macOS");
}
Result<void> ui_refresh_screen(uint32_t) {
    return Result<void>::failure("computer use is only supported on macOS");
}

namespace {

class StubComputerTool final : public ITool {
public:
    explicit StubComputerTool(ToolDef def) : def_(std::move(def)) {}

    ToolDef definition() const override { return def_; }
    bool is_mutating() const noexcept override { return true; }
    bool is_mutating_call(const Json& input) const override {
        const Action action = action_from_string(input.get_str("action"));
        return action == Action::Unknown || action_is_mutating(action);
    }
    std::string permission_key(const Json& input) const override {
        return std::string("computer:") +
               action_to_string(action_from_string(input.get_str("action")));
    }
    std::string validation_error(const Json& input) const override {
        return parse_args(input).error;
    }
    std::string summarize_call(const Json& input) const override {
        const std::string action = input.get_str("action");
        return action.empty() ? std::string("computer") : "computer " + action;
    }
    ToolOutput execute(const Json&, ToolContext&) override {
        return tools_internal::tool_error("computer use is only supported on macOS");
    }

private:
    ToolDef def_;
};

}  // namespace

std::unique_ptr<ITool> make_computer_tool() {
    ToolDef def = make_tool_definition();
    def.description = "Computer use is only supported on macOS. " + def.description;
    return std::make_unique<StubComputerTool>(std::move(def));
}

}  // namespace greencode::computer
