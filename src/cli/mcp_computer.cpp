#include "internal.hpp"

#include <cstdio>

#include "../core/tools/computer.hpp"

namespace greencode::cli {
namespace {

// MCP stdio server exposing GreenCode's `computer` tool (virtual displays,
// screenshots, synthesized input) so external harnesses (Claude Code, Codex,
// Vibe) can drive macOS apps the same way they would with Agent Screen.
//
// Transport: newline-delimited JSON-RPC 2.0 on stdin/stdout, same as the
// existing `mcp` subcommand. The single exposed tool is named "computer" and
// takes an `action` enum plus action-specific arguments. Screenshot/zoom
// results carry their JPEG payload as an MCP image content item:
//   {"type":"image","data":"<base64>","mimeType":"image/jpeg"}

struct ComputerMcpServer {
    Config cfg;
    std::unique_ptr<ToolRegistry> registry;
    PermissionEngine permissions;
    EventQueue events;
    std::atomic<bool> cancel{false};
    ToolContext ctx;
    ToolDef computer_def;

    ComputerMcpServer() : permissions(PermissionMode::Full) {}
};

void handle_message(ComputerMcpServer& srv, const std::string& line) {
    auto parsed = Json::parse(line);
    if (!parsed.has_value()) {
        rpc_send_error(Json(), -32700, "parse error");
        return;
    }
    const Json& msg = *parsed;
    if (!msg.is_object()) return;
    const std::string method = msg.get_str("method");
    if (method.empty()) return;             // response to a request we never sent
    if (!msg.contains("id")) return;        // notification (e.g. notifications/initialized)
    const Json id = msg["id"];
    const Json& params = msg["params"];

    if (method == "initialize") {
        const std::string proto = params.get_str("protocolVersion", "2024-11-05");
        rpc_send_response(id, json_obj({
            {"protocolVersion", proto},
            {"capabilities", json_obj({{"tools", json_obj({{"listChanged", false}})}})},
            {"serverInfo", json_obj({{"name", "greencode-computer"}, {"version", GREENCODE_VERSION}})}
        }));
        return;
    }
    if (method == "ping") {
        rpc_send_response(id, Json::object());
        return;
    }
    if (method == "tools/list") {
        Json tools = Json::array();
        Json schema = srv.computer_def.schema;
        if (!schema.is_object()) {
            schema = json_obj({{"type", "object"}, {"properties", Json::object()}});
        }
        tools.push_back(json_obj({
            {"name", srv.computer_def.name},
            {"description", srv.computer_def.description},
            {"inputSchema", schema},
        }));

        auto obj_schema = [](Json::Object props, std::vector<std::string> req = {}) {
            Json req_arr = Json::array();
            for (auto& r : req) req_arr.push_back(r);
            return json_obj({
                {"type", "object"},
                {"properties", Json(std::move(props))},
                {"required", std::move(req_arr)},
            });
        };
        auto str_p = []() { return json_obj({{"type", "string"}}); };
        auto int_p = []() { return json_obj({{"type", "integer"}}); };
        auto bool_p = []() { return json_obj({{"type", "boolean"}}); };
        auto arr_str_p = []() { return json_obj({{"type", "array"}, {"items", json_obj({{"type", "string"}})}}); };
        auto arr_num_p = []() { return json_obj({{"type", "array"}, {"items", json_obj({{"type", "number"}})}}); };
        auto arr_obj_p = []() { return json_obj({{"type", "array"}, {"items", json_obj({{"type", "object"}})}}); };

        auto add_alias = [&](const char* name, const char* desc, Json in_schema) {
            tools.push_back(json_obj({
                {"name", name},
                {"description", desc},
                {"inputSchema", std::move(in_schema)},
            }));
        };
        add_alias("computer_list_apps", "List running macOS GUI applications (name, bundle_id, pid).", obj_schema({}));
        add_alias("computer_list_windows", "List windows on a selected display.",
                  obj_schema({{"display_id", int_p()}}, {"display_id"}));
        add_alias("computer_get_state", "Read an app's Accessibility tree and return ax-N refs.",
                  obj_schema({{"app", str_p()}, {"bundle_id", str_p()}, {"pid", int_p()},
                              {"window_id", int_p()}, {"window_title", str_p()},
                              {"display_id", int_p()}, {"max_nodes", int_p()}, {"max_depth", int_p()}}));
        add_alias("computer_screenshot", "Capture a screenshot of an attached/virtual display.",
                  obj_schema({{"display_id", int_p()}}, {"display_id"}));
        add_alias("computer_click", "Click a semantic AX ref/label or a screenshot coordinate.",
                  obj_schema({{"ref", str_p()}, {"label", str_p()}, {"role", str_p()},
                              {"app", str_p()}, {"bundle_id", str_p()}, {"pid", int_p()},
                              {"display_id", int_p()}, {"coordinate", arr_num_p()},
                              {"button", str_p()}, {"count", int_p()}, {"screenshot", bool_p()}}));
        add_alias("computer_set_value", "Replace the value of an editable AX control by ref or label.",
                  obj_schema({{"ref", str_p()}, {"label", str_p()}, {"role", str_p()},
                              {"app", str_p()}, {"bundle_id", str_p()}, {"pid", int_p()},
                              {"text", str_p()}}, {"text"}));
        add_alias("computer_type_text", "Type Unicode text into the focused target on a display.",
                  obj_schema({{"display_id", int_p()}, {"text", str_p()}, {"screenshot", bool_p()}},
                             {"display_id", "text"}));
        add_alias("computer_press_key", "Press a key or chord (e.g. \"cmd+s\", \"Return\").",
                  obj_schema({{"display_id", int_p()}, {"text", str_p()}, {"screenshot", bool_p()}},
                             {"display_id", "text"}));
        add_alias("computer_scroll", "Scroll on a display (up/down/left/right).",
                  obj_schema({{"display_id", int_p()}, {"coordinate", arr_num_p()},
                              {"scroll_direction", str_p()}, {"scroll_amount", int_p()},
                              {"screenshot", bool_p()}}, {"display_id"}));
        add_alias("computer_launch_app", "Launch a macOS app onto an explicitly selected display.",
                  obj_schema({{"display_id", int_p()}, {"app", str_p()}, {"arguments", str_p()},
                              {"open", str_p()}, {"hidden", bool_p()}, {"screenshot", bool_p()}},
                             {"display_id", "app"}));
        add_alias("computer_invoke_menu", "Invoke a menu bar item path like [\"File\", \"Save\"].",
                  obj_schema({{"app", str_p()}, {"bundle_id", str_p()}, {"pid", int_p()},
                              {"display_id", int_p()}, {"menu_path", arr_str_p()}}, {"menu_path"}));
        add_alias("computer_activate_window", "Raise and focus an application window.",
                  obj_schema({{"app", str_p()}, {"bundle_id", str_p()}, {"pid", int_p()},
                              {"window_id", int_p()}, {"window_title", str_p()}, {"display_id", int_p()}}));
        add_alias("computer_verify_state", "Verify an AX element exists and optionally matches expected_value.",
                  obj_schema({{"app", str_p()}, {"bundle_id", str_p()}, {"pid", int_p()},
                              {"ref", str_p()}, {"label", str_p()}, {"role", str_p()},
                              {"expected_value", str_p()}}));
        add_alias("computer_run", "Execute 1..20 sequential computer actions with one optional final screenshot.",
                  obj_schema({{"display_id", int_p()}, {"app", str_p()}, {"bundle_id", str_p()},
                              {"pid", int_p()}, {"steps", arr_obj_p()}, {"screenshot", bool_p()}},
                             {"steps"}));

        rpc_send_response(id, json_obj({{"tools", std::move(tools)}}));
        return;
    }
    if (method == "tools/call") {
        const std::string name = params.get_str("name");
        Json arguments = params["arguments"];
        if (!arguments.is_object()) arguments = Json::object();

        if (name != "computer") {
            if (name == "computer_list_apps") {
                arguments["action"] = "list_apps";
            } else if (name == "computer_list_windows") {
                arguments["action"] = "list_windows";
            } else if (name == "computer_get_state") {
                arguments["action"] = "get_state";
            } else if (name == "computer_screenshot") {
                arguments["action"] = "screenshot";
            } else if (name == "computer_click") {
                if (!arguments.get_str("ref").empty() || !arguments.get_str("label").empty()) {
                    arguments["action"] = "click_ref";
                } else {
                    const std::string btn = arguments.get_str("button", "left");
                    const int64_t count = arguments.get_int("count", 1);
                    if (btn == "right") arguments["action"] = "right_click";
                    else if (btn == "middle") arguments["action"] = "middle_click";
                    else if (count == 2) arguments["action"] = "double_click";
                    else if (count >= 3) arguments["action"] = "triple_click";
                    else arguments["action"] = "left_click";
                }
            } else if (name == "computer_set_value") {
                arguments["action"] = "set_value";
            } else if (name == "computer_type_text") {
                arguments["action"] = "type";
            } else if (name == "computer_press_key") {
                arguments["action"] = "key";
            } else if (name == "computer_scroll") {
                arguments["action"] = "scroll";
            } else if (name == "computer_launch_app") {
                arguments["action"] = "launch_app";
            } else if (name == "computer_invoke_menu") {
                arguments["action"] = "invoke_menu";
            } else if (name == "computer_activate_window") {
                arguments["action"] = "activate_window";
            } else if (name == "computer_verify_state") {
                arguments["action"] = "verify_state";
            } else if (name == "computer_run") {
                arguments["action"] = "run";
            } else {
                rpc_send_error(id, -32602, "unknown tool: " + name);
                return;
            }
        }

        ToolOutput out;
        if (srv.registry && srv.registry->find("computer") != nullptr) {
            // Use the same registry path as native agent calls so cancellation,
            // configuration checks, validation and redaction are not bypassed.
            // This explicitly launched server uses Full mode; native sessions
            // still apply their own Ask/ReadOnly permission policy.
            out = srv.registry->invoke("computer", arguments, srv.ctx);
        } else {
            out = ToolOutput{"computer tool is not registered (enable computer_use in config)", true, {}};
        }
        srv.events.drain();  // no UI attached; drop tool events

        // Build MCP content array: text first, then one image item per image.
        Json content = Json::array();
        content.push_back(json_obj({{"type", "text"}, {"text", out.content}}));
        for (const auto& img : out.images) {
            content.push_back(json_obj({
                {"type", "image"},
                {"data", img.data_base64},
                {"mimeType", img.mime_type.empty() ? "image/jpeg" : img.mime_type},
            }));
        }
        rpc_send_response(id, json_obj({{"content", content}, {"isError", out.is_error}}));
        return;
    }
    rpc_send_error(id, -32601, "method not found: " + method);
}

}  // namespace

int run_mcp_computer_server(const CliOptions& opts, const Config& cfg) {
    ComputerMcpServer srv;
    srv.cfg = cfg;
    // Force-enable only this explicit server's computer tool. Launching the
    // subcommand is consent to expose it; individual actions still require an
    // explicit display_id and the backend never falls back to the real HID.
    srv.cfg.computer_use = true;
    srv.cfg.no_tools = false;
    srv.cfg.tools = {"computer"};
    srv.registry = ToolRegistry::create_default(srv.cfg);

    ITool* computer = srv.registry ? srv.registry->find("computer") : nullptr;
    if (computer == nullptr) {
        std::fprintf(stderr, "greencode-cli: computer tool is not available on this platform\n");
        return 1;
    }
    srv.computer_def = computer->definition();

    srv.ctx.cwd = opts.cwd.empty() ? std::filesystem::current_path() : opts.cwd;
    srv.ctx.config = &srv.cfg;
    srv.ctx.permissions = &srv.permissions;
    srv.ctx.events = &srv.events;
    srv.ctx.session_id = "mcp-computer";
    srv.ctx.cancel_flag = &srv.cancel;

    StdinLines lines;
    std::string line;
    while (lines.read_line(line)) {
        if (line.empty()) continue;
        handle_message(srv, line);
    }
    return 0;
}

}  // namespace greencode::cli
