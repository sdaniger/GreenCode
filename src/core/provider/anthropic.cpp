#include <atomic>
#include <cstring>
#include <string>
#include <string_view>

#include "greencode/core/auth.hpp"
#include "greencode/core/provider.hpp"
#include "internal.hpp"

namespace greencode::provider::detail {

std::string anthropic_root(const std::string& base) {
    std::string b = base.empty() ? "https://api.anthropic.com" : base;
    while (!b.empty() && b.back() == '/') b.pop_back();
    if (b.ends_with("/v1")) b.resize(b.size() - 3);
    return b;
}

void add_anthropic_auth(std::map<std::string, std::string>& headers, const std::string& key) {
    headers["anthropic-version"] = "2023-06-01";
    if (key.rfind("sk-ant-oat", 0) == 0) {
        headers["Authorization"] = "Bearer " + key;
        headers["anthropic-beta"] = "oauth-2025-04-20";
    } else {
        headers["x-api-key"] = key;
    }
}

namespace {

std::string anthropic_url(const std::string& base) {
    return anthropic_root(base) + "/v1/messages";
}

Json build_content_blocks(const Message& msg, bool is_last) {
    Json content = Json::array();
    const auto& blocks = msg.content;
    for (size_t i = 0; i < blocks.size(); ++i) {
        const Block& blk = blocks[i];
        const bool last_block = is_last && (i + 1 == blocks.size());
        Json j = Json::object();
        switch (blk.kind) {
            case Block::Kind::Text: {
                j["type"] = "text";
                j["text"] = blk.text;
                if (last_block) {
                    j["cache_control"] = Json::object();
                    j["cache_control"]["type"] = "ephemeral";
                }
                break;
            }
            case Block::Kind::Thinking:
                // shortcut: replaying needs the block's signature, which is not stored; store it to keep
                // reasoning across tool rounds.
                continue;
            case Block::Kind::ToolUse: {
                j["type"] = "tool_use";
                j["id"] = blk.id;
                j["name"] = blk.name;
                j["input"] = blk.input;
                break;
            }
            case Block::Kind::ToolResult: {
                j["type"] = "tool_result";
                j["tool_use_id"] = blk.tool_use_id;
                if (!blk.images.empty()) {
                    // Content as array: text block first, then image blocks.
                    Json content_arr = Json::array();
                    Json text_block = Json::object();
                    text_block["type"] = "text";
                    text_block["text"] = blk.text;
                    content_arr.push_back(std::move(text_block));
                    for (const auto& [mime, data] : blk.images) {
                        Json img = Json::object();
                        img["type"] = "image";
                        Json src = Json::object();
                        src["type"] = "base64";
                        src["media_type"] = mime.empty() ? "image/jpeg" : mime;
                        src["data"] = data;
                        img["source"] = std::move(src);
                        content_arr.push_back(std::move(img));
                    }
                    j["content"] = std::move(content_arr);
                } else {
                    j["content"] = blk.text;
                }
                if (blk.is_error) j["is_error"] = true;
                if (last_block) {
                    j["cache_control"] = Json::object();
                    j["cache_control"]["type"] = "ephemeral";
                }
                break;
            }
            case Block::Kind::Image: {
                j["type"] = "image";
                Json src = Json::object();
                src["type"] = "base64";
                src["media_type"] = blk.mime_type.empty() ? "image/png" : blk.mime_type;
                src["data"] = blk.data_base64;
                j["source"] = std::move(src);
                break;
            }
            case Block::Kind::Other: {
                j = blk.raw;
                break;
            }
        }
        content.push_back(std::move(j));
    }
    if (content.empty()) {
        Json j = Json::object();
        j["type"] = "text";
        j["text"] = "";
        content.push_back(std::move(j));
    }
    return content;
}

}  // namespace

Json build_anthropic_request_body(const CompletionRequest& req) {
    Json body = Json::object();
    body["model"] = req.model;
    body["max_tokens"] = static_cast<int64_t>(req.max_tokens);
    body["stream"] = true;

    if (!req.system.empty()) {
        Json sys = Json::object();
        sys["type"] = "text";
        sys["text"] = req.system;
        sys["cache_control"] = Json::object();
        sys["cache_control"]["type"] = "ephemeral";
        body["system"] = Json::array();
        body["system"].push_back(std::move(sys));
    }

    Json msgs = Json::array();
    for (size_t i = 0; i < req.messages.size(); ++i) {
        const Message& m = req.messages[i];
        const bool is_last = (i + 1 == req.messages.size());
        Json jm = Json::object();
        jm["role"] = role_to_str(m.role);
        jm["content"] = build_content_blocks(m, is_last);
        msgs.push_back(std::move(jm));
    }
    body["messages"] = std::move(msgs);

    if (req.effort.has_value() && !req.effort->empty()) {
        const uint32_t budget = anthropic_thinking_budget(*req.effort, req.max_tokens);
        if (anthropic_adaptive_thinking(req.model)) {
            // These models reject budget_tokens; effort is the only depth control.
            std::vector<std::string> levels = {"low", "medium", "high", "xhigh", "max"};
            if (req.model.find("-4-6") != std::string::npos) std::erase(levels, "xhigh");
            const std::string effort = nearest_effort(levels, *req.effort);
            if (!effort.empty()) {
                body["thinking"] = Json::object();
                body["thinking"]["type"] = "adaptive";
                body["thinking"]["display"] = "summarized";
                body["output_config"] = Json::object();
                body["output_config"]["effort"] = effort;
            }
        } else if (budget > 0) {
            Json thinking = Json::object();
            thinking["type"] = "enabled";
            thinking["budget_tokens"] = static_cast<int64_t>(budget);
            body["thinking"] = std::move(thinking);
        }
    }

    if (!req.tools.empty()) {
        Json tools = Json::array();
        for (size_t i = 0; i < req.tools.size(); ++i) {
            const auto& t = req.tools[i];
            Json tj = Json::object();
            tj["name"] = t.name;
            tj["description"] = t.description;
            tj["input_schema"] = t.schema;
            if (i + 1 == req.tools.size()) {
                // Cache breakpoint on the final tool keeps tool schemas cached across system/turn edits.
                Json cc = Json::object();
                cc["type"] = "ephemeral";
                tj["cache_control"] = std::move(cc);
            }
            tools.push_back(std::move(tj));
        }
        body["tools"] = std::move(tools);
    }

    return body;
}

namespace {

struct AnthropicStreamState {
    CompletionReply reply;
    std::string error_message;

    size_t current_block_index = 0;
    Block::Kind current_kind = Block::Kind::Text;
    std::string current_id;
    std::string current_name;
    std::string current_text;
    std::string current_json_buf;
    bool block_open = false;

    const std::function<void(std::string_view)>* on_text = nullptr;
    const std::function<void(std::string_view)>* on_thinking = nullptr;

    void flush_current_block() {
        if (!block_open) return;
        Block blk;
        blk.kind = current_kind;
        blk.id = current_id;
        blk.name = current_name;
        if (current_kind == Block::Kind::ToolUse) {
            blk.text = current_text;
            auto parsed = Json::parse(current_json_buf);
            blk.input = parsed.has_value() ? *parsed : Json::object();
        } else {
            blk.text = current_text;
        }
        reply.blocks.push_back(std::move(blk));
        block_open = false;
        current_text.clear();
        current_json_buf.clear();
        current_id.clear();
        current_name.clear();
    }
};

void handle_content_block_start(AnthropicStreamState& st, const Json& block) {
    st.flush_current_block();
    st.block_open = true;
    st.current_block_index = st.reply.blocks.size();
    st.current_id = block.get_str("id");
    st.current_name = block.get_str("name");
    const std::string type = block.get_str("type");
    if (type == "text") {
        st.current_kind = Block::Kind::Text;
        st.current_text = block.get_str("text");
    } else if (type == "thinking") {
        st.current_kind = Block::Kind::Thinking;
        st.current_text = block.get_str("thinking");
    } else if (type == "tool_use") {
        st.current_kind = Block::Kind::ToolUse;
        st.current_text.clear();
        const Json& inp = block["input"];
        if (inp.is_null() || (inp.is_object() && inp.empty())) {
            st.current_json_buf.clear();
        } else {
            st.current_json_buf = inp.dump();
        }
    } else {
        st.current_kind = Block::Kind::Other;
    }
}

void handle_content_block_delta(AnthropicStreamState& st, const Json& delta) {
    const std::string type = delta.get_str("type");
    if (type == "text_delta") {
        const std::string text = delta.get_str("text");
        st.current_text += text;
        if (st.on_text && !text.empty()) (*st.on_text)(text);
    } else if (type == "thinking_delta") {
        const std::string thinking = delta.get_str("thinking");
        st.current_text += thinking;
        if (st.on_thinking && !thinking.empty()) (*st.on_thinking)(thinking);
    } else if (type == "input_json_delta") {
        st.current_json_buf += delta.get_str("partial_json");
    }
}

void handle_message_delta(AnthropicStreamState& st, const Json& delta, const Json& usage) {
    const std::string stop = delta.get_str("stop_reason");
    if (!stop.empty()) {
        st.reply.stop_reason = stop;
    }
    if (usage.is_object()) {
        st.reply.usage.output = usage.get_int("output_tokens", 0);
        st.reply.usage.cache_read = usage.get_int("cache_read_input_tokens", 0);
        st.reply.usage.cache_write = usage.get_int("cache_creation_input_tokens", 0);
        const int64_t input = usage.get_int("input_tokens", 0);
        if (input > 0) st.reply.usage.input = static_cast<uint64_t>(input);
    }
}

bool parse_sse_line(AnthropicStreamState& st, std::string_view line) {
    if (line.empty()) return true;
    if (line[0] == ':') return true;

    constexpr std::string_view kData = "data: ";

    if (line.substr(0, kData.size()) == kData) {
        const std::string_view payload = line.substr(kData.size());
        if (payload == "[DONE]") return true;

        std::string err;
        auto json = Json::parse(payload, &err);
        if (!json.has_value()) return true;

        const Json& j = *json;
        const std::string type = j.get_str("type");

        if (type == "message_start") {
            const Json& msg = j["message"];
            const Json& usage = msg["usage"];
            if (usage.is_object()) {
                st.reply.usage.input = usage.get_int("input_tokens", 0);
                st.reply.usage.cache_write = usage.get_int("cache_creation_input_tokens", 0);
                st.reply.usage.cache_read = usage.get_int("cache_read_input_tokens", 0);
            }
        } else if (type == "content_block_start") {
            handle_content_block_start(st, j["content_block"]);
        } else if (type == "content_block_delta") {
            handle_content_block_delta(st, j["delta"]);
        } else if (type == "content_block_stop") {
            st.flush_current_block();
        } else if (type == "message_delta") {
            handle_message_delta(st, j["delta"], j["usage"]);
        } else if (type == "message_stop") {
            st.flush_current_block();
        } else if (type == "error") {
            const Json& err_obj = j["error"];
            st.error_message = err_obj.get_str("message", "unknown Anthropic API error");
        }
    }
    return true;
}

}  // namespace

class AnthropicProvider final : public IProvider {
public:
    explicit AnthropicProvider(ProviderCfg cfg) : cfg_(std::move(cfg)) {}

    std::string name() const override { return cfg_.name.empty() ? "anthropic" : cfg_.name; }

    Result<CompletionReply> complete(
        const CompletionRequest& req,
        const std::function<void(std::string_view)>& on_text,
        const std::function<void(std::string_view)>& on_thinking,
        const std::atomic<bool>* cancel_flag) override {
        const std::string api_key = resolve_api_key(cfg_);
        if (api_key.empty()) {
            return Result<CompletionReply>::failure(
                "Anthropic API key not configured (set ANTHROPIC_API_KEY or configure auth)");
        }

        const std::string url = anthropic_url(cfg_.base_url);
        const Json body = build_anthropic_request_body(req);
        const std::string body_str = body.dump();

        std::map<std::string, std::string> headers = base_headers(cfg_);
        headers["content-type"] = "application/json";
        add_anthropic_auth(headers, api_key);

        AnthropicStreamState st;
        st.on_text = &on_text;
        st.on_thinking = &on_thinking;

        auto on_line = [&st](std::string_view line) -> bool {
            return parse_sse_line(st, line);
        };

        HttpResponse resp = HttpClient::post_sse(url, headers, body_str, on_line, cancel_flag);

        if (!resp.error.empty() && resp.error != "cancelled") {
            return Result<CompletionReply>::failure("Anthropic request failed: " + resp.error);
        }
        if (resp.status >= 400) {
            std::string detail = resp.body;
            if (detail.size() > 500) detail = detail.substr(0, 500) + "...";
            return Result<CompletionReply>::failure(
                "Anthropic API error " + std::to_string(resp.status) + ": " + detail);
        }
        if (!st.error_message.empty()) {
            return Result<CompletionReply>::failure("Anthropic stream error: " + st.error_message);
        }
        if (cancel_flag && cancel_flag->load()) {
            st.reply.stop_reason = "cancelled";
        }

        if (st.reply.stop_reason.empty()) {
            st.reply.stop_reason = "end_turn";
        }

        return Result<CompletionReply>::success(std::move(st.reply));
    }

private:
    ProviderCfg cfg_;
};

std::unique_ptr<IProvider> make_anthropic_provider(const ProviderCfg& cfg) {
    return std::make_unique<AnthropicProvider>(cfg);
}

bool anthropic_adaptive_thinking(std::string_view model) {
    if (model.rfind("claude-", 0) != 0) return false;  // other vendors on this wire take budget_tokens
    for (std::string_view old : {"claude-3", "claude-2", "-4-5", "-4-1", "-4-0", "-4-2025"})
        if (model.find(old) != std::string_view::npos) return false;
    return true;
}

uint32_t anthropic_thinking_budget(std::string_view effort, uint32_t max_tokens) {
    uint32_t budget = 0;
    if (effort == "low") budget = 2048;
    else if (effort == "medium") budget = 8192;
    else if (effort == "high") budget = 16384;
    else if (effort == "xhigh") budget = 24576;
    else if (effort == "max") budget = 32000;
    // The API wants 1024 <= budget < max_tokens; keep half of a small limit for the answer.
    if (budget >= max_tokens) budget = max_tokens / 2;
    return budget >= 1024 ? budget : 0;
}

}  // namespace greencode::provider::detail
