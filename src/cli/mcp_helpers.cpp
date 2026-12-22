#include "internal.hpp"

#include <cstdio>
#include <cstdlib>
#include <thread>

#include "../core/agent/helper_bridge.hpp"

namespace greencode::cli {
namespace {

Json tool_list() {
    auto text = [](const char* description) {
        return json_obj({{"type", "string"}, {"description", description}});
    };
    Json kinds = Json::array();
    for (const SubagentRole& role : subagent_roles()) kinds.push_back(role.id);
    Json kind = text("What the work is; decides which model does it");
    kind["enum"] = std::move(kinds);
    return json_arr(
        {json_obj({{"name", "spawn_subagent"},
                   {"description", "Hand a piece of work to a subagent and get its report. If it is still working "
                                   "after a while you get its id instead: call wait_subagent with it."},
                   {"inputSchema",
                    json_obj({{"type", "object"},
                              {"properties", json_obj({{"agent", kind},
                                                       {"title", text("A few words shown to the user")},
                                                       {"prompt", text("Everything the subagent needs to know")}})},
                              {"required", json_arr({"agent", "title", "prompt"})}})}}),
         json_obj({{"name", "wait_subagent"},
                   {"description", "Wait for a subagent that was still working. Repeat until you have its report."},
                   {"inputSchema", json_obj({{"type", "object"},
                                             {"properties", json_obj({{"id", text("The id spawn_subagent returned")}})},
                                             {"required", json_arr({"id"})}})}})});
}

}  // namespace

// The stdio MCP server an external agent starts while orchestrating. It holds no state: each
// call goes to the GreenCode session that launched the agent.
int run_mcp_helpers_server() {
    const char* socket = std::getenv("GREENCODE_HELPER_SOCKET");
    if (!socket || !*socket) {
        std::fprintf(stderr, "greencode-cli: mcp-helpers is started by GreenCode itself\n");
        return 1;
    }
    std::mutex out_mu;
    std::vector<std::thread> calls;  // agents call helpers in parallel
    StdinLines lines;
    std::string line;
    while (lines.read_line(line)) {
        const auto msg = Json::parse(line);
        if (!msg || !msg->is_object() || !msg->contains("id")) continue;
        const std::string method = msg->get_str("method");
        const Json id = (*msg)["id"];
        const Json params = (*msg)["params"];
        if (method == "tools/call") {
            calls.emplace_back([id, params, path = std::string(socket), &out_mu] {
                const Json out = call_helper_bridge(path, params.get_str("name"), params["arguments"]);
                std::lock_guard<std::mutex> lk(out_mu);
                rpc_send_response(id, json_obj({{"content", json_arr({json_obj({{"type", "text"},
                                                                                {"text", out.get_str("text")}})})},
                                                {"isError", out.get_bool("error", false)}}));
            });
            continue;
        }
        std::lock_guard<std::mutex> lk(out_mu);
        if (method == "initialize") {
            rpc_send_response(id, json_obj({{"protocolVersion", params.get_str("protocolVersion", "2024-11-05")},
                                            {"capabilities", json_obj({{"tools", Json::object()}})},
                                            {"serverInfo", json_obj({{"name", "greencode"},
                                                                     {"version", GREENCODE_VERSION}})}}));
        } else if (method == "ping") {
            rpc_send_response(id, Json::object());
        } else if (method == "tools/list") {
            rpc_send_response(id, json_obj({{"tools", tool_list()}}));
        } else if (!method.empty()) {
            rpc_send_error(id, -32601, "method not found: " + method);
        }
    }
    for (std::thread& t : calls) t.join();
    return 0;
}

}  // namespace greencode::cli
