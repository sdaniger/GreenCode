#include <atomic>
#include <map>
#include <string>
#include <string_view>

#include "greencode/core/auth.hpp"
#include "greencode/core/provider.hpp"
#include "internal.hpp"

namespace greencode::provider::detail {
namespace {

constexpr const char* kDefaultBaseUrl = "https://generativelanguage.googleapis.com/v1beta";

std::string gemini_base(const std::string& base) {
    std::string b = base.empty() ? kDefaultBaseUrl : base;
    while (!b.empty() && b.back() == '/') b.pop_back();
    return b;
}

Json build_gemini_part(const Block& blk) {
    Json part = Json::object();
    switch (blk.kind) {
        case Block::Kind::Text:
            part["text"] = blk.text;
            break;
        case Block::Kind::Thinking:
            part["text"] = blk.text;
            part["thought"] = true;
            break;
        case Block::Kind::ToolUse: {
            Json fc = Json::object();
            fc["name"] = blk.name;
            fc["args"] = blk.input;
            part["functionCall"] = std::move(fc);
            break;
        }
        case Block::Kind::ToolResult: {
            Json fr = Json::object();
            fr["name"] = blk.name;
            Json response = Json::object();
            response["result"] = blk.text;
            if (blk.is_error) response["error"] = blk.text;
            fr["response"] = std::move(response);
            part["functionResponse"] = std::move(fr);
            break;
        }
        case Block::Kind::Image: {
            Json inline_data = Json::object();
            inline_data["mime_type"] = blk.mime_type.empty() ? "image/png" : blk.mime_type;
            inline_data["data"] = blk.data_base64;
            part["inlineData"] = std::move(inline_data);
            break;
        }
        default:
            part["text"] = blk.text;
            break;
    }
    return part;
}

Json build_gemini_content(const Message& msg) {
    Json content = Json::object();
    content["role"] = (msg.role == Role::Assistant) ? "model" : "user";
    Json parts = Json::array();
    for (const auto& blk : msg.content) {
        parts.push_back(build_gemini_part(blk));
        // Tool results carrying images: emit inlineData parts after the
        // functionResponse part (Gemini accepts mixed parts in one content).
        if (blk.kind == Block::Kind::ToolResult && !blk.images.empty()) {
            for (const auto& [mime, data] : blk.images) {
                Json img_part = Json::object();
                Json inline_data = Json::object();
                inline_data["mime_type"] = mime.empty() ? "image/jpeg" : mime;
                inline_data["data"] = data;
                img_part["inlineData"] = std::move(inline_data);
                parts.push_back(std::move(img_part));
            }
        }
    }
    if (parts.empty()) {
        Json p = Json::object();
        p["text"] = "";
        parts.push_back(std::move(p));
    }
    content["parts"] = std::move(parts);
    return content;
}

Json build_gemini_request_body(const CompletionRequest& req) {
    Json body = Json::object();

    if (!req.system.empty()) {
        Json sys = Json::object();
        Json parts = Json::array();
        Json p = Json::object();
        p["text"] = req.system;
        parts.push_back(std::move(p));
        sys["parts"] = std::move(parts);
        body["systemInstruction"] = std::move(sys);
    }

    Json contents = Json::array();
    for (const auto& m : req.messages) {
        contents.push_back(build_gemini_content(m));
    }
    body["contents"] = std::move(contents);

    if (!req.tools.empty()) {
        Json tools = Json::array();
        Json tool = Json::object();
        Json decls = Json::array();
        for (const auto& t : req.tools) {
            Json decl = Json::object();
            decl["name"] = t.name;
            decl["description"] = t.description;
            decl["parameters"] = t.schema;
            decls.push_back(std::move(decl));
        }
        tool["functionDeclarations"] = std::move(decls);
        tools.push_back(std::move(tool));
        body["tools"] = std::move(tools);
    }

    Json gen_cfg = Json::object();
    if (req.max_tokens > 0) {
        gen_cfg["maxOutputTokens"] = static_cast<int64_t>(req.max_tokens);
    }
    if (req.effort.has_value() && !req.effort->empty()) {
        Json thinking = Json::object();
        if (*req.effort == "low") {
            thinking["thinkingBudget"] = 1024;
        } else if (*req.effort == "medium") {
            thinking["thinkingBudget"] = 8192;
        } else if (*req.effort == "high" || *req.effort == "xhigh" || *req.effort == "max") {
            thinking["thinkingBudget"] = 24576;
        }
        if (thinking.size() > 0) {
            gen_cfg["thinkingConfig"] = std::move(thinking);
        }
    }
    if (gen_cfg.size() > 0) {
        body["generationConfig"] = std::move(gen_cfg);
    }

    return body;
}

struct GeminiStreamState {
    CompletionReply reply;
    std::string error_message;

    const std::function<void(std::string_view)>* on_text = nullptr;
    const std::function<void(std::string_view)>* on_thinking = nullptr;

    void append_text(const std::string& text) {
        if (text.empty()) return;
        if (on_text) (*on_text)(text);
        if (!reply.blocks.empty() && reply.blocks.back().kind == Block::Kind::Text) {
            reply.blocks.back().text += text;
        } else {
            reply.blocks.push_back(Block::make_text(text));
        }
    }

    void append_thinking(const std::string& text) {
        if (text.empty()) return;
        if (on_thinking) (*on_thinking)(text);
        if (!reply.blocks.empty() && reply.blocks.back().kind == Block::Kind::Thinking) {
            reply.blocks.back().text += text;
        } else {
            reply.blocks.push_back(Block::make_thinking(text));
        }
    }
};

bool parse_gemini_chunk(GeminiStreamState& st, const Json& chunk) {
    if (chunk.contains("error")) {
        const Json& err = chunk["error"];
        st.error_message = err.get_str("message", "unknown Gemini API error");
        return true;
    }

    const auto& candidates = chunk["candidates"].as_array();
    for (const auto& cand : candidates) {
        const Json& content = cand["content"];
        if (content.is_object()) {
            for (const auto& part : content["parts"].as_array()) {
                if (part.contains("text")) {
                    const bool is_thought = part.get_bool("thought", false);
                    const std::string text = part.get_str("text");
                    if (is_thought) {
                        st.append_thinking(text);
                    } else {
                        st.append_text(text);
                    }
                }
                if (part.contains("functionCall")) {
                    const Json& fc = part["functionCall"];
                    const std::string name = fc.get_str("name");
                    const Json& args = fc["args"];
                    std::string id = fc.get_str("id");
                    if (id.empty()) {
                        id = "gemini_" + name + "_" + std::to_string(st.reply.blocks.size());
                    }
                    st.reply.blocks.push_back(Block::make_tool_use(id, name, args));
                    st.reply.stop_reason = "tool_use";
                }
            }
        }
        const std::string finish = cand.get_str("finishReason");
        if (!finish.empty()) {
            if (finish == "STOP") {
                if (st.reply.stop_reason != "tool_use") {
                    st.reply.stop_reason = "end_turn";
                }
            } else if (finish == "MAX_TOKENS") {
                st.reply.stop_reason = "max_tokens";
            }
        }
    }

    if (chunk.contains("usageMetadata")) {
        const Json& usage = chunk["usageMetadata"];
        st.reply.usage.input = usage.get_int("promptTokenCount", 0);
        st.reply.usage.output = usage.get_int("candidatesTokenCount", 0);
        st.reply.usage.cache_read = usage.get_int("cachedContentTokenCount", 0);
        const int64_t thoughts = usage.get_int("thoughtsTokenCount", 0);
        if (thoughts > 0) {
            st.reply.usage.output += static_cast<uint64_t>(thoughts);
        }
    }

    return true;
}

}  // namespace

class GeminiProvider final : public IProvider {
public:
    explicit GeminiProvider(ProviderCfg cfg) : cfg_(std::move(cfg)) {}

    std::string name() const override { return cfg_.name.empty() ? "google" : cfg_.name; }

    Result<CompletionReply> complete(
        const CompletionRequest& req,
        const std::function<void(std::string_view)>& on_text,
        const std::function<void(std::string_view)>& on_thinking,
        const std::atomic<bool>* cancel_flag) override {
        const std::string api_key = resolve_api_key(cfg_);
        if (api_key.empty()) {
            return Result<CompletionReply>::failure(
                "Gemini API key not configured (set GEMINI_API_KEY or GOOGLE_API_KEY)");
        }

        std::string url = gemini_base(cfg_.base_url) + "/models/" + req.model +
                          ":streamGenerateContent?alt=sse";

        const Json body = build_gemini_request_body(req);
        const std::string body_str = body.dump();

        std::map<std::string, std::string> headers = base_headers(cfg_);
        headers["content-type"] = "application/json";
        headers["x-goog-api-key"] = api_key;

        GeminiStreamState st;
        st.on_text = &on_text;
        st.on_thinking = &on_thinking;

        auto on_line = [&st](std::string_view line) -> bool {
            constexpr std::string_view kData = "data: ";
            if (line.substr(0, kData.size()) != kData) return true;
            const std::string_view payload = line.substr(kData.size());
            if (payload == "[DONE]") return true;

            std::string err;
            auto json = Json::parse(payload, &err);
            if (!json.has_value()) return true;
            return parse_gemini_chunk(st, *json);
        };

        HttpResponse resp = HttpClient::post_sse(url, headers, body_str, on_line, cancel_flag);

        if (!resp.error.empty() && resp.error != "cancelled") {
            return Result<CompletionReply>::failure("Gemini request failed: " + resp.error);
        }
        if (resp.status >= 400) {
            std::string detail = resp.body;
            if (detail.size() > 500) detail = detail.substr(0, 500) + "...";
            return Result<CompletionReply>::failure(
                "Gemini API error " + std::to_string(resp.status) + ": " + detail);
        }
        if (!st.error_message.empty()) {
            return Result<CompletionReply>::failure("Gemini stream error: " + st.error_message);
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

std::unique_ptr<IProvider> make_gemini_provider(const ProviderCfg& cfg) {
    return std::make_unique<GeminiProvider>(cfg);
}

}  // namespace greencode::provider::detail
