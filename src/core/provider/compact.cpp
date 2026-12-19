#include <algorithm>
#include <atomic>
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

std::vector<size_t> identity_message_sources(size_t count) {
    std::vector<size_t> sources;
    sources.reserve(count);
    for (size_t i = 0; i < count; ++i) sources.push_back(i);
    return sources;
}

bool cancellation_requested(const std::atomic<bool>* cancel_flag) {
    return cancel_flag != nullptr && cancel_flag->load(std::memory_order_acquire);
}

}  // namespace

Result<std::vector<Message>> ContextCompactor::compact(
    IProvider* provider,
    std::string_view model,
    const std::vector<Message>& messages,
    std::string_view method,
    CompactionReport* report,
    const std::atomic<bool>* cancel_flag) {
    if (report) *report = CompactionReport{};
    auto cancellation = [&]() -> Result<std::vector<Message>> {
        if (report) report->cancelled = true;
        return Result<std::vector<Message>>::failure("cancelled");
    };
    if (cancellation_requested(cancel_flag)) return cancellation();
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
            if (cancellation_requested(cancel_flag)) return cancellation();
            if (report) report->message_sources = identity_message_sources(messages.size());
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

        if (cancellation_requested(cancel_flag)) return cancellation();
        auto result = provider->complete(
            req,
            [](std::string_view) {},  // on_text: ignore streaming
            [](std::string_view) {},  // on_thinking: ignore streaming
            cancel_flag);

        if (cancellation_requested(cancel_flag) ||
            (!result.ok && result.err.find("cancelled") != std::string::npos)) {
            return cancellation();
        }
        if (!result.ok) {
            // Preserve the legacy snap fallback, but make it visible to
            // budgeted callers through CompactionReport.
            if (report) {
                report->snap_fallback = true;
                report->summary_error = result.err;
            }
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
                if (report) {
                    report->snap_fallback = true;
                    report->summary_error = "provider returned an empty summary";
                }
                method = "snap";
            } else {
                // Build compacted message list and its source mapping.
                std::vector<Message> compacted;
                std::vector<size_t> sources;

                // Add summary as a user message
                Message summary_msg;
                summary_msg.role = Role::User;
                summary_msg.timestamp_ms = old_messages.front().timestamp_ms;
                std::string summary_content = "[Conversation summary]\n";
                summary_content += summary_text;
                summary_msg.content.push_back(Block::make_text(std::move(summary_content)));
                compacted.push_back(std::move(summary_msg));
                sources.push_back(0);  // summarizes old_messages [0, cut_at)

                // Add a small acknowledgment assistant message
                Message ack_msg;
                ack_msg.role = Role::Assistant;
                ack_msg.timestamp_ms = old_messages.back().timestamp_ms;
                ack_msg.content.push_back(
                    Block::make_text("I have the context from our previous conversation."));
                compacted.push_back(std::move(ack_msg));
                sources.push_back(cut_at - 1);  // end of the summarized range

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
                            if (report) report->content_truncated = true;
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
                for (size_t i = 0; i < recent_messages.size(); ++i) {
                    compacted.push_back(std::move(recent_messages[i]));
                    sources.push_back(cut_at + i);
                }

                if (cancellation_requested(cancel_flag)) return cancellation();
                if (report) {
                    report->summary_used = true;
                    report->message_sources = std::move(sources);
                }
                return Result<std::vector<Message>>::success(std::move(compacted));
            }
        }
    }

    // Snap compaction: truncate old tool outputs, preserve recent turns
    if (method == "snap" || method.empty()) {
        if (report) report->snap_used = true;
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
        std::vector<size_t> sources;
        compacted.reserve(messages.size());
        sources.reserve(messages.size());

        for (size_t i = 0; i < messages.size(); ++i) {
            if (cancellation_requested(cancel_flag)) return cancellation();
            Message msg = messages[i];

            if (i < keep_from) {
                // Older message: truncate tool results
                for (auto& blk : msg.content) {
                    if (blk.kind == Block::Kind::ToolResult &&
                        blk.text.size() > kMaxToolOutputChars) {
                        blk.text = truncate_tool_output(blk.text, kMaxToolOutputChars);
                        if (report) report->content_truncated = true;
                    }
                    // Also truncate very long text blocks in old messages
                    if (blk.kind == Block::Kind::Text && blk.text.size() > 4000) {
                        blk.text = truncate_tool_output(blk.text, 4000);
                        if (report) report->content_truncated = true;
                    }
                }
            }

            // Drop old screenshots to save context.
            if (drop_image[i]) {
                if (report) report->content_truncated = true;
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
            sources.push_back(i);
        }

        if (cancellation_requested(cancel_flag)) return cancellation();
        if (report) report->message_sources = std::move(sources);
        return Result<std::vector<Message>>::success(std::move(compacted));
    }

    // Unknown method: return unchanged
    if (cancellation_requested(cancel_flag)) return cancellation();
    if (report) report->message_sources = identity_message_sources(messages.size());
    return Result<std::vector<Message>>::success(messages);
}

Result<ContextTransferReport> ContextCompactor::transfer(
    IProvider* provider,
    std::string_view model,
    const std::string& system,
    const std::vector<Message>& messages,
    uint64_t token_budget,
    std::string_view method,
    const std::atomic<bool>* cancel_flag,
    ContextTransferReport* failure_report) {
    ContextTransferReport out;
    out.token_budget = token_budget;
    out.before_messages = messages.size();
    out.after_messages = messages.size();
    out.before_tokens = estimate_tokens(system, messages);
    out.after_tokens = out.before_tokens;
    out.message_sources = identity_message_sources(messages.size());

    auto failure = [&](const std::string& message) -> Result<ContextTransferReport> {
        if (cancellation_requested(cancel_flag)) out.cancelled = true;
        if (failure_report) *failure_report = out;
        std::string full = message;
        for (const auto& warning : out.warnings) full += "\nwarning: " + warning;
        return Result<ContextTransferReport>::failure(std::move(full));
    };
    auto apply_detail = [&](const CompactionReport& detail) {
        out.cancelled = out.cancelled || detail.cancelled;
        if (detail.snap_fallback) {
            std::string warning = "summary compaction failed";
            if (!detail.summary_error.empty()) warning += ": " + detail.summary_error;
            warning += "; marked snap fallback was used";
            out.warnings.push_back(std::move(warning));
        } else if (!detail.summary_error.empty()) {
            out.warnings.push_back(detail.summary_error);
        }
        if (detail.content_truncated) {
            out.truncated = true;
            out.warnings.push_back(
                "compaction truncated or omitted content; explicit omission markers are used");
        }
    };

    if (cancellation_requested(cancel_flag)) return failure("context transfer cancelled");
    if (token_budget == 0) return failure("context transfer token budget must be greater than zero");
    if (out.before_tokens <= token_budget) {
        out.messages = messages;
        return Result<ContextTransferReport>::success(std::move(out));
    }
    if (method != "summary" && method != "snap" && !method.empty()) {
        return failure("unknown compaction method for context transfer: " + std::string(method));
    }

    out.method = method.empty() ? "snap" : std::string(method);
    CompactionReport first_detail;
    auto first = compact(provider, model, messages, method, &first_detail, cancel_flag);
    if (!first) {
        apply_detail(first_detail);
        return failure("context compaction failed: " + first.err);
    }
    if (first_detail.message_sources.size() != first.value().size())
        return failure("compaction returned an invalid source map");

    std::vector<Message> candidate = std::move(first.value());
    uint64_t candidate_tokens = estimate_tokens(system, candidate);
    out.after_tokens = candidate_tokens;
    out.after_messages = candidate.size();
    out.message_sources = first_detail.message_sources;
    out.method = "none";
    if (first_detail.summary_used) out.method = "summary";
    else if (first_detail.snap_used) out.method = "snap";
    apply_detail(first_detail);
    if (cancellation_requested(cancel_flag)) return failure("context transfer cancelled");

    // A summary keeps recent turns verbatim and can therefore remain over a
    // small handoff budget. Reuse snap compaction as a second, explicitly
    // reported pass. If summary compaction was a no-op (or unavailable), snap
    // starts from the original messages instead.
    if (candidate_tokens > token_budget && method == "summary" && !first_detail.snap_used) {
        if (!first_detail.summary_used) {
            out.warnings.push_back(provider == nullptr
                ? "summary compaction is unavailable without a provider; attempting marked snap compaction"
                : "summary compaction made no progress; attempting marked snap compaction");
        }
        const std::vector<Message>& snap_input = first_detail.summary_used ? candidate : messages;
        CompactionReport snap_detail;
        auto snapped = compact(nullptr, model, snap_input, "snap", &snap_detail, cancel_flag);
        if (!snapped) {
            apply_detail(snap_detail);
            return failure("snap compaction after summary failed: " + snapped.err);
        }
        if (snap_detail.message_sources.size() != snapped.value().size())
            return failure("snap compaction returned an invalid source map");
        const uint64_t snapped_tokens = estimate_tokens(system, snapped.value());
        if (snapped_tokens < candidate_tokens) {
            std::vector<size_t> composed_sources;
            composed_sources.reserve(snap_detail.message_sources.size());
            for (const size_t source : snap_detail.message_sources) {
                if (source >= out.message_sources.size())
                    return failure("snap compaction returned an out-of-range source map");
                composed_sources.push_back(out.message_sources[source]);
            }
            const bool had_summary = first_detail.summary_used;
            candidate = std::move(snapped.value());
            candidate_tokens = snapped_tokens;
            out.after_tokens = candidate_tokens;
            out.after_messages = candidate.size();
            out.message_sources = std::move(composed_sources);
            out.method = had_summary ? "summary+snap" : "snap";
            apply_detail(snap_detail);
        }
    }

    out.after_tokens = candidate_tokens;
    out.after_messages = candidate.size();
    if (cancellation_requested(cancel_flag)) return failure("context transfer cancelled");
    if (candidate_tokens > token_budget) {
        return failure(
            "context transfer remains over budget after " +
            (out.method == "none" ? std::string("compaction") : out.method) + ": ~" +
            std::to_string(candidate_tokens) + " tokens > " + std::to_string(token_budget) +
            " budget (before ~" + std::to_string(out.before_tokens) +
            " tokens); no context was changed");
    }

    out.messages = std::move(candidate);
    return Result<ContextTransferReport>::success(std::move(out));
}

}  // namespace greencode
