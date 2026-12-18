#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/provider.hpp"

namespace greencode {

// ---------------------------------------------------------------------------
// Token estimation
// ---------------------------------------------------------------------------

uint64_t ContextCompactor::estimate_tokens(
    const std::string& system,
    const std::vector<Message>& messages) {
    // Fast heuristic: ~3.5 characters per token for English/code mix,
    // plus ~1600 tokens per image attachment (instead of raw base64 length).
    constexpr double kCharsPerToken = 3.5;
    constexpr uint64_t kTokensPerImage = 1600;

    uint64_t total_chars = system.size();
    uint64_t image_tokens = 0;

    for (const auto& msg : messages) {
        // Role overhead (~4 tokens per message for role markers, etc.)
        total_chars += 16;
        for (const auto& blk : msg.content) {
            total_chars += blk.text.size();
            // Tool use input JSON
            if (blk.kind == Block::Kind::ToolUse && !blk.input.is_null()) {
                total_chars += blk.input.dump().size();
            }
            // Count standalone and embedded tool-result images accurately
            if (blk.kind == Block::Kind::Image && !blk.data_base64.empty()) {
                image_tokens += kTokensPerImage;
            }
            if (!blk.images.empty()) {
                image_tokens += static_cast<uint64_t>(blk.images.size()) * kTokensPerImage;
            }
            // Block overhead
            total_chars += 8;
        }
    }

    return static_cast<uint64_t>(static_cast<double>(total_chars) / kCharsPerToken) + image_tokens;
}

// ---------------------------------------------------------------------------
// Compaction
// ---------------------------------------------------------------------------

namespace {

size_t utf8_floor_boundary(std::string_view s, size_t idx) {
    if (idx >= s.size()) return s.size();
    while (idx > 0 && (static_cast<unsigned char>(s[idx]) & 0xC0) == 0x80) {
        --idx;
    }
    return idx;
}

size_t utf8_ceil_boundary(std::string_view s, size_t idx) {
    if (idx >= s.size()) return s.size();
    while (idx < s.size() && (static_cast<unsigned char>(s[idx]) & 0xC0) == 0x80) {
        ++idx;
    }
    return idx;
}

// Truncate a tool result to a preview, keeping head and tail on UTF-8 boundaries
std::string truncate_tool_output(const std::string& content, size_t max_chars) {
    if (content.size() <= max_chars) return content;
    if (max_chars <= 96) {
        return content.substr(0, utf8_floor_boundary(content, max_chars));
    }

    const size_t raw_head = max_chars * 2 / 3;
    const size_t raw_tail = (max_chars > raw_head + 64) ? (max_chars - raw_head - 64) : 0;
    const size_t head_size = utf8_floor_boundary(content, raw_head);
    const size_t tail_start = (raw_tail > 0 && raw_tail < content.size())
                                  ? utf8_ceil_boundary(content, content.size() - raw_tail)
                                  : content.size();
    if (tail_start <= head_size) {
        return content.substr(0, head_size);
    }

    const size_t omitted = tail_start - head_size;
    std::string result;
    result.reserve(max_chars + 128);
    result = content.substr(0, head_size);
    result += "\n... [" + std::to_string(omitted) + " chars truncated] ...\n";
    result += content.substr(tail_start);
    return result;
}

bool is_tool_result_message(const Message& msg) {
    for (const auto& blk : msg.content) {
        if (blk.kind == Block::Kind::ToolResult) return true;
    }
    return false;
}

// Build a summary prompt from messages
std::string build_summary_prompt(const std::vector<Message>& messages) {
    std::string prompt;
    prompt += "Summarize the following conversation history concisely, preserving:\n";
    prompt += "- All user requirements and constraints\n";
    prompt += "- Key decisions made and their rationale\n";
    prompt += "- File paths, function names, and code identifiers mentioned\n";
    prompt += "- Any errors encountered and how they were resolved\n";
    prompt += "- The current state of work (what's done, what's pending)\n\n";
    prompt += "Be thorough but concise. The summary will replace this history in the context.\n\n";
    prompt += "--- Conversation ---\n\n";

    for (const auto& msg : messages) {
        prompt += "## ";
        prompt += role_to_str(msg.role);
        prompt += ":\n";
        for (const auto& blk : msg.content) {
            switch (blk.kind) {
                case Block::Kind::Text:
                    prompt += blk.text;
                    prompt += "\n";
                    break;
                case Block::Kind::Thinking:
                    prompt += "[thinking] ";
                    prompt += blk.text;
                    prompt += "\n";
                    break;
                case Block::Kind::ToolUse:
                    prompt += "[tool: ";
                    prompt += blk.name;
                    prompt += "] ";
                    prompt += blk.input.dump();
                    prompt += "\n";
                    break;
                case Block::Kind::ToolResult: {
                    std::string content = blk.text;
                    if (content.size() > 2000) {
                        content = truncate_tool_output(content, 2000);
                    }
                    prompt += "[result] ";
                    prompt += content;
                    prompt += "\n";
                    break;
                }
                default:
                    break;
            }
        }
        prompt += "\n";
    }

    return prompt;
}

}  // namespace

Result<std::vector<Message>> ContextCompactor::compact(
    IProvider* provider,
    std::string_view model,
    const std::vector<Message>& messages,
    std::string_view method) {
    if (messages.empty()) {
        return Result<std::vector<Message>>::success(messages);
    }

    if (method == "summary" && provider != nullptr) {
        // Summary compaction: call the provider to summarize older turns
        // while preserving recent turns verbatim.

        // Keep the most recent messages (at least the last user message and
        // any following assistant response) verbatim
        constexpr size_t kRecentTurnsToKeep = 4;
        const size_t keep_from =
            messages.size() > kRecentTurnsToKeep ? messages.size() - kRecentTurnsToKeep : 0;

        // Find a clean cut point: cut before a real user prompt (never before a
        // ToolResult message, which would orphan tool_result without tool_use).
        size_t cut_at = 0;
        for (size_t i = keep_from; i < messages.size(); ++i) {
            if (messages[i].role == Role::User && !is_tool_result_message(messages[i])) {
                cut_at = i;
                break;
            }
        }
        if (cut_at == 0) {
            for (size_t i = keep_from; i-- > 1;) {
                if (messages[i].role == Role::User && !is_tool_result_message(messages[i])) {
                    cut_at = i;
                    break;
                }
            }
        }

        if (cut_at == 0) {
            // Nothing to compact
            return Result<std::vector<Message>>::success(messages);
        }

        std::vector<Message> old_messages(messages.begin(), messages.begin() + cut_at);
        std::vector<Message> recent_messages(messages.begin() + cut_at, messages.end());

        // Build the summarization request
        const std::string summary_prompt = build_summary_prompt(old_messages);

        CompletionRequest req;
        req.model = std::string(model);
        req.system =
            "You are a helpful assistant that summarizes conversation history accurately "
            "and concisely. Preserve all critical information including user requirements, "
            "decisions, file paths, code identifiers, and current work state.";
        req.messages.push_back(Message::user(summary_prompt));
        req.max_tokens = 4096;

        auto result = provider->complete(
            req,
            [](std::string_view) {},  // on_text: ignore streaming
            [](std::string_view) {},  // on_thinking: ignore streaming
            nullptr);                  // no cancel flag

        if (!result.ok) {
            // Fall back to snap truncation on summarization failure
            method = "snap";
        } else {
            // Extract the summary text
            std::string summary_text;
            for (const auto& blk : result.value().blocks) {
                if (blk.kind == Block::Kind::Text) {
                    if (!summary_text.empty()) summary_text += "\n";
                    summary_text += blk.text;
                }
            }

            if (summary_text.empty()) {
                method = "snap";
            } else {
                // Build compacted message list
                std::vector<Message> compacted;

                // Add summary as a user message
                Message summary_msg;
                summary_msg.role = Role::User;
                summary_msg.timestamp_ms = old_messages.front().timestamp_ms;
                std::string summary_content = "[Conversation summary]\n";
                summary_content += summary_text;
                summary_msg.content.push_back(Block::make_text(std::move(summary_content)));
                compacted.push_back(std::move(summary_msg));

                // Add a small acknowledgment assistant message
                Message ack_msg;
                ack_msg.role = Role::Assistant;
                ack_msg.timestamp_ms = old_messages.back().timestamp_ms;
                ack_msg.content.push_back(
                    Block::make_text("I have the context from our previous conversation."));
                compacted.push_back(std::move(ack_msg));

                // Append recent messages verbatim, but drop old screenshots
                // beyond the most recent 3 to save context.
                {
                    constexpr size_t kMaxRecentImages = 3;
                    size_t images_seen = 0;
                    for (size_t i = recent_messages.size(); i-- > 0;) {
                        auto& m = recent_messages[i];
                        size_t msg_images = 0;
                        for (const auto& blk : m.content) {
                            if (blk.kind == Block::Kind::Image && !blk.data_base64.empty()) ++msg_images;
                            msg_images += blk.images.size();
                        }
                        if (msg_images == 0) continue;
                        if (images_seen + msg_images > kMaxRecentImages) {
                            for (auto& blk : m.content) {
                                if (blk.kind == Block::Kind::Image && !blk.data_base64.empty()) {
                                    blk.data_base64.clear();
                                    blk.text = "[screenshot omitted]";
                                    blk.kind = Block::Kind::Text;
                                    blk.mime_type.clear();
                                }
                                if (!blk.images.empty()) {
                                    blk.images.clear();
                                    if (blk.text.empty()) blk.text = "[screenshot omitted]";
                                    else blk.text += "\n[screenshot omitted]";
                                }
                            }
                        } else {
                            images_seen += msg_images;
                        }
                    }
                }
                for (auto& m : recent_messages) {
                    compacted.push_back(std::move(m));
                }

                return Result<std::vector<Message>>::success(std::move(compacted));
            }
        }
    }

    // Snap compaction: truncate old tool outputs, preserve recent turns
    if (method == "snap" || method.empty()) {
        constexpr size_t kRecentTurnsToKeep = 6;
        constexpr size_t kMaxToolOutputChars = 500;
        constexpr size_t kMaxRecentImages = 3;

        const size_t keep_from =
            messages.size() > kRecentTurnsToKeep ? messages.size() - kRecentTurnsToKeep : 0;

        // Count images from the most recent messages backwards; drop older ones.
        // Images live inside ToolResult blocks (blk.images) and standalone
        // Image blocks (blk.kind == Image with data_base64).
        size_t images_seen = 0;
        std::vector<bool> drop_image(messages.size(), false);
        for (size_t i = messages.size(); i-- > 0;) {
            size_t msg_images = 0;
            for (const auto& blk : messages[i].content) {
                if (blk.kind == Block::Kind::Image && !blk.data_base64.empty()) ++msg_images;
                msg_images += blk.images.size();
            }
            if (msg_images == 0) continue;
            if (images_seen + msg_images > kMaxRecentImages) {
                drop_image[i] = true;
            } else {
                images_seen += msg_images;
            }
        }

        std::vector<Message> compacted;
        compacted.reserve(messages.size());

        for (size_t i = 0; i < messages.size(); ++i) {
            Message msg = messages[i];

            if (i < keep_from) {
                // Older message: truncate tool results
                for (auto& blk : msg.content) {
                    if (blk.kind == Block::Kind::ToolResult &&
                        blk.text.size() > kMaxToolOutputChars) {
                        blk.text = truncate_tool_output(blk.text, kMaxToolOutputChars);
                    }
                    // Also truncate very long text blocks in old messages
                    if (blk.kind == Block::Kind::Text && blk.text.size() > 4000) {
                        blk.text = truncate_tool_output(blk.text, 4000);
                    }
                }
            }

            // Drop old screenshots to save context.
            if (drop_image[i]) {
                for (auto& blk : msg.content) {
                    if (blk.kind == Block::Kind::Image && !blk.data_base64.empty()) {
                        blk.data_base64.clear();
                        blk.text = "[screenshot omitted]";
                        blk.kind = Block::Kind::Text;
                        blk.mime_type.clear();
                    }
                    if (!blk.images.empty()) {
                        blk.images.clear();
                        if (blk.text.empty()) blk.text = "[screenshot omitted]";
                        else blk.text += "\n[screenshot omitted]";
                    }
                }
            }

            compacted.push_back(std::move(msg));
        }

        return Result<std::vector<Message>>::success(std::move(compacted));
    }

    // Unknown method: return unchanged
    return Result<std::vector<Message>>::success(messages);
}

}  // namespace greencode
