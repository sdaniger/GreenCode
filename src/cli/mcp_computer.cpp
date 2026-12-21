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
        Json schema = srv.computer_def.schema;
        if (!schema.is_object()) {
            schema = json_obj({{"type", "object"}, {"properties", Json::object()}});
        }
        Json tools = json_arr({json_obj({
            {"name", srv.computer_def.name},
            {"description", srv.computer_def.description},
            {"inputSchema", schema},
        })});
        rpc_send_response(id, json_obj({{"tools", tools}}));
        return;
    }
    if (method == "tools/call") {
        const std::string name = params.get_str("name");
        if (name != "computer") {
            rpc_send_error(id, -32602, "unknown tool: " + name);
            return;
        }
        Json arguments = params["arguments"];
        if (!arguments.is_object()) arguments = Json::object();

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
