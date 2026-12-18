#include <atomic>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/auth.hpp"
#include "greencode/core/provider.hpp"
#include "internal.hpp"

namespace greencode::provider::detail {
namespace {

constexpr const char* kDefaultBaseUrl = "https://api.openai.com/v1";

std::string openai_base(const std::string& base) {
    std::string b = base.empty() ? kDefaultBaseUrl : base;
    while (!b.empty() && b.back() == '/') b.pop_back();
    return b;
}

Json build_chat_message(const Message& msg) {
    Json j = Json::object();
    const bool is_assistant = (msg.role == Role::Assistant);

    std::string text_part;
    Json tool_calls = Json::array();
    bool has_tool_result = false;

    for (const auto& blk : msg.content) {
        switch (blk.kind) {
            case Block::Kind::Text:
                if (!text_part.empty()) text_part += "\n";
                text_part += blk.text;
                break;
            case Block::Kind::Thinking:
                break;
            case Block::Kind::ToolUse: {
                Json tc = Json::object();
                tc["id"] = blk.id;
                tc["type"] = "function";
                Json fn = Json::object();
                fn["name"] = blk.name;
                fn["arguments"] = blk.input.dump();
                tc["function"] = std::move(fn);
                tool_calls.push_back(std::move(tc));
                break;
            }
            case Block::Kind::ToolResult:
                has_tool_result = true;
                break;
            default:
                break;
        }
    }

    if (has_tool_result && !is_assistant) {
        j["role"] = "user";
        j["content"] = text_part;
        return j;
    }

    j["role"] = is_assistant ? "assistant" : "user";
    if (!text_part.empty() || tool_calls.empty()) {
        j["content"] = text_part;
    } else {
        j["content"] = Json(nullptr);
    }
    if (!tool_calls.empty()) {
        j["tool_calls"] = std::move(tool_calls);
    }
    return j;
}

namespace {

// True when a user turn carries attached images (composer paste / attach).
bool user_message_has_images(const Message& msg) {
    if (msg.role != Role::User) return false;
    for (const auto& blk : msg.content) {
        if (blk.kind == Block::Kind::Image) return true;
    }
    return false;
}

// Serializes a user turn with attached images as OpenAI multimodal content
// parts (text part first, then one image_url part per image).
Json build_user_image_message(const Message& msg) {
    Json parts = Json::array();
    std::string text_part;
    for (const auto& blk : msg.content) {
        if (blk.kind != Block::Kind::Text) continue;
        if (!text_part.empty()) text_part += "\n";
        text_part += blk.text;
    }
    if (!text_part.empty()) {
        Json tp = Json::object();
        tp["type"] = "text";
        tp["text"] = std::move(text_part);
        parts.push_back(std::move(tp));
    }
    for (const auto& blk : msg.content) {
        if (blk.kind != Block::Kind::Image) continue;
        Json part = Json::object();
        part["type"] = "image_url";
        Json url_obj = Json::object();
        url_obj["url"] = "data:" + (blk.mime_type.empty() ? std::string("image/png") : blk.mime_type) +
                         ";base64," + blk.data_base64;
        part["image_url"] = std::move(url_obj);
        parts.push_back(std::move(part));
    }
    Json jm = Json::object();
    jm["role"] = "user";
    jm["content"] = std::move(parts);
    return jm;
}

}  // namespace

void append_message_to_chat(Json& msgs, const Message& msg) {
    bool has_tool_result = false;
    for (const auto& blk : msg.content) {
        if (blk.kind == Block::Kind::ToolResult) {
            has_tool_result = true;
            break;
        }
    }

    if (has_tool_result && msg.role == Role::User) {
        std::string text_part;
        for (const auto& blk : msg.content) {
            if (blk.kind == Block::Kind::Text) {
                if (!text_part.empty()) text_part += "\n";
                text_part += blk.text;
            }
        }
        if (!text_part.empty()) {
            Json jm = Json::object();
            jm["role"] = "user";
            jm["content"] = text_part;
            msgs.push_back(std::move(jm));
        }
        // Collect images from tool results to send as a follow-up user message
        // (OpenAI chat tool messages are text-only).
        Json image_parts = Json::array();
        for (const auto& blk : msg.content) {
            if (blk.kind == Block::Kind::ToolResult) {
                Json jt = Json::object();
                jt["role"] = "tool";
                jt["tool_call_id"] = blk.tool_use_id;
                jt["content"] = blk.text;
                msgs.push_back(std::move(jt));
                for (const auto& [mime, data] : blk.images) {
                    Json part = Json::object();
                    part["type"] = "image_url";
                    Json url_obj = Json::object();
                    url_obj["url"] = "data:" + (mime.empty() ? std::string("image/jpeg") : mime) +
                                     ";base64," + data;
                    part["image_url"] = std::move(url_obj);
                    image_parts.push_back(std::move(part));
                }
            } else if (blk.kind == Block::Kind::Image) {
                Json part = Json::object();
                part["type"] = "image_url";
                Json url_obj = Json::object();
                url_obj["url"] = "data:" + (blk.mime_type.empty() ? std::string("image/png") : blk.mime_type) +
                                 ";base64," + blk.data_base64;
                part["image_url"] = std::move(url_obj);
                image_parts.push_back(std::move(part));
            }
        }
        if (!image_parts.empty()) {
            Json jm = Json::object();
            jm["role"] = "user";
            jm["content"] = std::move(image_parts);
            msgs.push_back(std::move(jm));
        }
    } else if (user_message_has_images(msg)) {
        msgs.push_back(build_user_image_message(msg));
    } else {
        msgs.push_back(build_chat_message(msg));
    }
}

Json build_chat_request_body(const CompletionRequest& req) {
    Json body = Json::object();
    body["model"] = req.model;
    body["stream"] = true;
    body["max_tokens"] = static_cast<int64_t>(req.max_tokens);

    Json stream_opts = Json::object();
    stream_opts["include_usage"] = true;
    body["stream_options"] = std::move(stream_opts);

    Json msgs = Json::array();

    if (!req.system.empty()) {
        Json sys = Json::object();
        sys["role"] = "system";
        sys["content"] = req.system;
        msgs.push_back(std::move(sys));
    }

    for (const auto& m : req.messages) {
        append_message_to_chat(msgs, m);
    }
    body["messages"] = std::move(msgs);

    if (!req.tools.empty()) {
        Json tools = Json::array();
        for (const auto& t : req.tools) {
            Json tj = Json::object();
            tj["type"] = "function";
            Json fn = Json::object();
            fn["name"] = t.name;
            fn["description"] = t.description;
            fn["parameters"] = t.schema;
            tj["function"] = std::move(fn);
            tools.push_back(std::move(tj));
        }
        body["tools"] = std::move(tools);
    }

    if (req.effort.has_value() && !req.effort->empty()) {
        body["reasoning_effort"] = *req.effort;
    }

    return body;
}

Json build_responses_input(const CompletionRequest& req) {
    Json input = Json::array();

    for (const auto& m : req.messages) {
        for (const auto& blk : m.content) {
            Json item = Json::object();
            switch (blk.kind) {
                case Block::Kind::Text: {
                    item["type"] = "message";
                    item["role"] = role_to_str(m.role);
                    Json content = Json::array();
                    Json part = Json::object();
                    if (m.role == Role::Assistant) {
                        part["type"] = "output_text";
                    } else {
                        part["type"] = "input_text";
                    }
                    part["text"] = blk.text;
                    content.push_back(std::move(part));
                    item["content"] = std::move(content);
                    break;
                }
                case Block::Kind::ToolUse: {
                    item["type"] = "function_call";
                    item["call_id"] = blk.id;
                    item["name"] = blk.name;
                    item["arguments"] = blk.input.dump();
                    break;
                }
                case Block::Kind::ToolResult: {
                    item["type"] = "function_call_output";
                    item["call_id"] = blk.tool_use_id;
                    item["output"] = blk.text;
                    input.push_back(std::move(item));
                    // Images from the tool result go as a follow-up message with
                    // input_image content parts (Responses API).
                    if (!blk.images.empty()) {
                        Json img_msg = Json::object();
                        img_msg["type"] = "message";
                        img_msg["role"] = "user";
                        Json content = Json::array();
                        for (const auto& [mime, data] : blk.images) {
                            Json part = Json::object();
                            part["type"] = "input_image";
                            part["image_url"] = "data:" + (mime.empty() ? std::string("image/jpeg") : mime) +
                                                ";base64," + data;
                            content.push_back(std::move(part));
                        }
                        img_msg["content"] = std::move(content);
                        input.push_back(std::move(img_msg));
                    }
                    continue;
                }
                case Block::Kind::Image: {
                    item["type"] = "message";
                    item["role"] = role_to_str(m.role);
                    Json content = Json::array();
                    Json part = Json::object();
                    part["type"] = "input_image";
                    part["image_url"] = "data:" + (blk.mime_type.empty() ? std::string("image/png") : blk.mime_type) +
                                        ";base64," + blk.data_base64;
                    content.push_back(std::move(part));
                    item["content"] = std::move(content);
                    break;
                }
                default:
                    continue;
            }
            input.push_back(std::move(item));
        }
    }
    return input;
}

Json build_responses_request_body(const CompletionRequest& req) {
    Json body = Json::object();
    body["model"] = req.model;
    body["stream"] = true;
    body["instructions"] = req.system;
    body["input"] = build_responses_input(req);

    if (req.max_tokens > 0) {
        body["max_output_tokens"] = static_cast<int64_t>(req.max_tokens);
    }

    if (!req.tools.empty()) {
        Json tools = Json::array();
        for (const auto& t : req.tools) {
            Json tj = Json::object();
            tj["type"] = "function";
            tj["name"] = t.name;
            tj["description"] = t.description;
            tj["parameters"] = t.schema;
            tools.push_back(std::move(tj));
        }
        body["tools"] = std::move(tools);
    }

    if (req.effort.has_value() && !req.effort->empty()) {
        Json reasoning = Json::object();
        reasoning["effort"] = *req.effort;
        body["reasoning"] = std::move(reasoning);
    }

    return body;
}

struct OpenAIStreamState {
    CompletionReply reply;
    std::string error_message;

    struct ToolCallAccum {
        std::string id;
        std::string name;
        std::string arguments;
    };
    std::map<size_t, ToolCallAccum> tool_calls;

    const std::function<void(std::string_view)>* on_text = nullptr;
    const std::function<void(std::string_view)>* on_thinking = nullptr;

    void flush_tool_calls() {
        for (auto& [idx, tc] : tool_calls) {
            if (tc.id.empty() && tc.name.empty()) continue;
            auto parsed = Json::parse(tc.arguments);
            Json input = parsed.has_value() ? *parsed : Json::object();
            reply.blocks.push_back(Block::make_tool_use(tc.id, tc.name, std::move(input)));
        }
        tool_calls.clear();
    }
};

bool parse_chat_chunk(OpenAIStreamState& st, const Json& chunk) {
    const auto& choices = chunk["choices"].as_array();
    if (!choices.empty()) {
        const Json& choice = choices[0];
        const Json& delta = choice["delta"];
        const std::string finish = choice.get_str("finish_reason");

        if (delta.is_object()) {
            if (delta.contains("content") && !delta["content"].is_null()) {
                const Json& content = delta["content"];
                if (content.is_string()) {
                    const std::string& text = content.as_string();
                    if (!text.empty()) {
                        if (st.on_text) (*st.on_text)(text);
                        if (!st.reply.blocks.empty() &&
                            st.reply.blocks.back().kind == Block::Kind::Text) {
                            st.reply.blocks.back().text += text;
                        } else {
                            st.reply.blocks.push_back(Block::make_text(text));
                        }
                    }
                }
            }
            if (delta.contains("reasoning_content") && !delta["reasoning_content"].is_null()) {
                const std::string& thinking = delta["reasoning_content"].as_string();
                if (!thinking.empty()) {
                    if (st.on_thinking) (*st.on_thinking)(thinking);
                    if (!st.reply.blocks.empty() &&
                        st.reply.blocks.back().kind == Block::Kind::Thinking) {
                        st.reply.blocks.back().text += thinking;
                    } else {
                        st.reply.blocks.push_back(Block::make_thinking(thinking));
                    }
                }
            }
            if (delta.contains("tool_calls")) {
                for (const auto& tc_delta : delta["tool_calls"].as_array()) {
                    const size_t idx = static_cast<size_t>(tc_delta.get_int("index", 0));
                    auto& accum = st.tool_calls[idx];
                    if (tc_delta.contains("id")) {
                        accum.id += tc_delta.get_str("id");
                    }
                    if (tc_delta.contains("function")) {
                        const Json& fn = tc_delta["function"];
                        if (fn.contains("name")) {
                            accum.name += fn.get_str("name");
                        }
                        if (fn.contains("arguments")) {
                            accum.arguments += fn.get_str("arguments");
                        }
                    }
                }
            }
        }

        if (!finish.empty()) {
            if (finish == "tool_calls") {
                st.reply.stop_reason = "tool_use";
            } else if (finish == "length") {
                st.reply.stop_reason = "max_tokens";
            } else if (finish == "stop") {
                st.reply.stop_reason = "end_turn";
            }
        }
    }

    if (chunk.contains("usage") && !chunk["usage"].is_null()) {
        const Json& usage = chunk["usage"];
        st.reply.usage.input = usage.get_int("prompt_tokens", 0);
        st.reply.usage.output = usage.get_int("completion_tokens", 0);
        if (usage.contains("prompt_tokens_details")) {
            const Json& details = usage["prompt_tokens_details"];
            st.reply.usage.cache_read = details.get_int("cached_tokens", 0);
        }
    }

    if (chunk.contains("error") && !chunk["error"].is_null()) {
        const Json& err = chunk["error"];
        st.error_message = err.get_str("message", "unknown OpenAI API error");
    }

    return true;
}

bool parse_responses_chunk(OpenAIStreamState& st, const Json& chunk) {
    const std::string type = chunk.get_str("type");

    if (type == "response.output_text.delta") {
        const std::string delta = chunk.get_str("delta");
        if (!delta.empty()) {
            if (st.on_text) (*st.on_text)(delta);
            if (!st.reply.blocks.empty() &&
                st.reply.blocks.back().kind == Block::Kind::Text) {
                st.reply.blocks.back().text += delta;
            } else {
                st.reply.blocks.push_back(Block::make_text(delta));
            }
        }
    } else if (type == "response.reasoning_text.delta" ||
               type == "response.reasoning_summary_text.delta") {
        const std::string delta = chunk.get_str("delta");
        if (!delta.empty()) {
            if (st.on_thinking) (*st.on_thinking)(delta);
            if (!st.reply.blocks.empty() &&
                st.reply.blocks.back().kind == Block::Kind::Thinking) {
                st.reply.blocks.back().text += delta;
            } else {
                st.reply.blocks.push_back(Block::make_thinking(delta));
            }
        }
    } else if (type == "response.output_item.done") {
        const Json& item = chunk["item"];
        const std::string item_type = item.get_str("type");
        if (item_type == "function_call") {
            const std::string call_id = item.get_str("call_id");
            const std::string name = item.get_str("name");
            const std::string arguments = item.get_str("arguments");
            size_t key = std::hash<std::string>{}(call_id);
            auto& accum = st.tool_calls[key];
            accum.id = call_id;
            accum.name = name;
            accum.arguments = arguments;
        }
    } else if (type == "response.completed") {
        const Json& resp = chunk["response"];
        const std::string status = resp.get_str("status");
        if (status == "completed") {
            st.reply.stop_reason = "end_turn";
        } else if (status == "incomplete") {
            const Json& details = resp["incomplete_details"];
            const std::string reason = details.get_str("reason");
            if (reason == "max_output_tokens") {
                st.reply.stop_reason = "max_tokens";
            }
        }
        for (const auto& item : resp["output"].as_array()) {
            if (item.get_str("type") == "function_call") {
                st.reply.stop_reason = "tool_use";
                break;
            }
        }
        if (resp.contains("usage")) {
            const Json& usage = resp["usage"];
            st.reply.usage.input = usage.get_int("input_tokens", 0);
            st.reply.usage.output = usage.get_int("output_tokens", 0);
            if (usage.contains("input_tokens_details")) {
                st.reply.usage.cache_read =
                    usage["input_tokens_details"].get_int("cached_tokens", 0);
            }
        }
    } else if (type == "response.failed") {
        const Json& resp = chunk["response"];
        const Json& err = resp["error"];
        st.error_message = err.get_str("message", "OpenAI Responses API request failed");
    } else if (type == "error") {
        const Json& err = chunk["error"];
        st.error_message = err.get_str("message", "unknown OpenAI API error");
    }

    return true;
}

}  // namespace

class OpenAIProvider final : public IProvider {
public:
    explicit OpenAIProvider(ProviderCfg cfg) : cfg_(std::move(cfg)) {}

    std::string name() const override { return cfg_.name.empty() ? "openai" : cfg_.name; }

    Result<CompletionReply> complete(
        const CompletionRequest& req,
        const std::function<void(std::string_view)>& on_text,
        const std::function<void(std::string_view)>& on_thinking,
        const std::atomic<bool>* cancel_flag) override {
        const std::string api_key = resolve_api_key(cfg_);

        const bool use_responses = (cfg_.wire == WireKind::Responses);
        const std::string base = openai_base(cfg_.base_url);
        const std::string url =
            use_responses ? (base + "/responses") : (base + "/chat/completions");

        const Json body = use_responses ? build_responses_request_body(req)
                                        : build_chat_request_body(req);
        const std::string body_str = body.dump();

        std::map<std::string, std::string> headers = base_headers(cfg_);
        headers["content-type"] = "application/json";
        if (!api_key.empty()) {
            headers["Authorization"] = "Bearer " + api_key;
        }

        OpenAIStreamState st;
        st.on_text = &on_text;
        st.on_thinking = &on_thinking;

        auto on_line = [&st, use_responses](std::string_view line) -> bool {
            constexpr std::string_view kData = "data: ";
            if (line.substr(0, kData.size()) != kData) return true;
            const std::string_view payload = line.substr(kData.size());
            if (payload == "[DONE]") return true;

            std::string err;
            auto json = Json::parse(payload, &err);
            if (!json.has_value()) return true;

            if (use_responses) {
                return parse_responses_chunk(st, *json);
            }
            return parse_chat_chunk(st, *json);
        };

        HttpResponse resp = HttpClient::post_sse(url, headers, body_str, on_line, cancel_flag);

        if (!resp.error.empty() && resp.error != "cancelled") {
            return Result<CompletionReply>::failure("OpenAI request failed: " + resp.error);
        }
        if (resp.status >= 400) {
            std::string detail = resp.body;
            if (detail.size() > 500) detail = detail.substr(0, 500) + "...";
            return Result<CompletionReply>::failure(
                "OpenAI API error " + std::to_string(resp.status) + ": " + detail);
        }
        if (!st.error_message.empty()) {
            return Result<CompletionReply>::failure("OpenAI stream error: " + st.error_message);
        }
        if (cancel_flag && cancel_flag->load()) {
            st.reply.stop_reason = "cancelled";
        }

        st.flush_tool_calls();

        if (st.reply.stop_reason == "end_turn") {
            for (const auto& blk : st.reply.blocks) {
                if (blk.kind == Block::Kind::ToolUse) {
                    st.reply.stop_reason = "tool_use";
                    break;
                }
            }
        }
        if (st.reply.stop_reason.empty()) {
            st.reply.stop_reason = "end_turn";
        }

        return Result<CompletionReply>::success(std::move(st.reply));
    }

private:
    ProviderCfg cfg_;
};

std::unique_ptr<IProvider> make_openai_provider(const ProviderCfg& cfg) {
    return std::make_unique<OpenAIProvider>(cfg);
}

}  // namespace greencode::provider::detail
