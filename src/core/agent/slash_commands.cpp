#include "greencode/core/agent.hpp"

#include <fstream>
#include <sstream>

#include "greencode/core/crypto.hpp"
#include "greencode/core/provider.hpp"

namespace fs = std::filesystem;

namespace greencode {
namespace {

void emit_notify(EventQueue& events, const std::string& text) {
    Event event;
    event.kind = Event::Kind::Notify;
    event.text = text;
    events.push(std::move(event));
}

void emit_error(EventQueue& events, const std::string& text) {
    Event event;
    event.kind = Event::Kind::Error;
    event.text = text;
    event.is_error = true;
    events.push(std::move(event));
}

std::string trim_copy(std::string_view text) {
    size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    size_t end = text.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return std::string(text.substr(begin, end - begin));
}

std::optional<PermissionMode> parse_mode_strict(std::string_view s) {
    if (s == "ask") return PermissionMode::Ask;
    if (s == "full" || s == "full-access" || s == "auto-approve" || s == "yolo") return PermissionMode::Full;
    if (s == "plan") return PermissionMode::Plan;
    if (s == "readonly" || s == "read-only") return PermissionMode::ReadOnly;
    return std::nullopt;
}

std::string short_id(const std::string& id) {
    return id.size() > 8 ? id.substr(0, 8) : id;
}

// Markdown rendering of a stored transcript for /export. Text blocks are kept
// verbatim; tool calls and results are fenced so the export stays readable.
std::string transcript_markdown(const SessionMeta& meta, const std::vector<Message>& messages) {    std::ostringstream out;
    out << "# " << (meta.title.empty() ? "GreenCode thread" : meta.title) << "\n\n";
    out << "- Session: `" << meta.id << "`\n";
    out << "- Model: `" << meta.model << "`\n";
    out << "- Mode: " << permission_mode_to_str(meta.mode) << "\n";
    out << "- Messages: " << messages.size() << "\n\n---\n\n";
    for (const Message& m : messages) {
        out << (m.role == Role::User ? "## User" : "## Assistant") << "\n\n";
        for (const Block& b : m.content) {
            switch (b.kind) {
                case Block::Kind::Text:
                    out << b.text << "\n\n";
                    break;
                case Block::Kind::ToolUse: {
                    out << "**Tool call:** `" << b.name << "`\n\n```json\n"
                        << b.input.dump(2) << "\n```\n\n";
                    break;
                }
                case Block::Kind::ToolResult: {
                    out << (b.is_error ? "**Tool error:**\n\n```\n" : "**Tool result:**\n\n```\n")
                        << b.text << "\n```\n\n";
                    break;
                }
                case Block::Kind::Image:
                    out << "[image: " << b.mime_type << "]\n\n";
                    break;
                default:
                    break;
            }
        }
        out << "---\n\n";
    }
    return out.str();
}

std::string html_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (char c : text) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out += c; break;
        }
    }
    return out;
}

// Self-contained HTML rendering of a stored transcript for /export *.html.
// Everything is escaped; no scripts, no external resources.
std::string transcript_html(const SessionMeta& meta, const std::vector<Message>& messages) {
    std::ostringstream out;
    out << "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
        << "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
        << "<title>" << html_escape(meta.title.empty() ? "GreenCode thread" : meta.title)
        << "</title>\n<style>\n"
        << "body{font-family:-apple-system,system-ui,sans-serif;max-width:52rem;margin:2rem auto;"
        << "padding:0 1rem;color:#1c1c1e;line-height:1.55}\n"
        << "h1{font-size:1.4rem} h2{font-size:.8rem;text-transform:uppercase;letter-spacing:.05em;"
        << "color:#6e6e73;margin:1.6rem 0 .4rem}\n"
        << ".meta{color:#6e6e73;font-size:.85rem}\n"
        << "pre{background:#f5f5f7;border-radius:8px;padding:.8rem;overflow-x:auto;"
        << "white-space:pre-wrap;word-break:break-word}\n"
        << ".user pre{background:#e8f0fe}\n"
        << "details{margin:.4rem 0} summary{cursor:pointer;color:#6e6e73}\n"
        << "img{max-width:100%;border-radius:8px}\n"
        << "</style>\n</head>\n<body>\n"
        << "<h1>" << html_escape(meta.title.empty() ? "GreenCode thread" : meta.title) << "</h1>\n"
        << "<p class=\"meta\">Session <code>" << html_escape(meta.id) << "</code> · Model <code>"
        << html_escape(meta.model) << "</code> · Mode " << permission_mode_to_str(meta.mode) << " · "
        << messages.size() << " messages</p>\n";
    for (const Message& m : messages) {
        const bool user = m.role == Role::User;
        out << "<section class=\"" << (user ? "user" : "assistant") << "\">\n<h2>"
            << (user ? "User" : "Assistant") << "</h2>\n";
        for (const Block& b : m.content) {
            switch (b.kind) {
                case Block::Kind::Text:
                    out << "<pre>" << html_escape(b.text) << "</pre>\n";
                    break;
                case Block::Kind::ToolUse:
                    out << "<details><summary>Tool call: <code>" << html_escape(b.name)
                        << "</code></summary><pre>" << html_escape(b.input.dump(2)) << "</pre></details>\n";
                    break;
                case Block::Kind::ToolResult:
                    out << "<details><summary>" << (b.is_error ? "Tool error" : "Tool result")
                        << "</summary><pre>" << html_escape(b.text) << "</pre></details>\n";
                    for (const auto& img : b.images) {
                        out << "<img alt=\"tool image\" src=\"data:" << html_escape(img.first)
                            << ";base64," << img.second << "\">\n";
                    }
                    break;
                case Block::Kind::Image:
                    if (!b.data_base64.empty()) {
                        out << "<img alt=\"attachment\" src=\"data:" << html_escape(b.mime_type)
                            << ";base64," << b.data_base64 << "\">\n";
                    }
                    break;
                default:
                    break;
            }
        }
        out << "</section>\n";
    }
    out << "</body>\n</html>\n";
    return out.str();
}

}  // namespace

std::vector<SlashCommandInfo> AgentSession::slash_commands() {
    return {
        {"help", "/help", "list the commands the core handles itself"},
        {"model", "/model [spec]", "show or set the active model (e.g. anthropic/claude-sonnet-5-5)"},
        {"models", "/models", "list the configured models"},
        {"mode", "/mode [ask|full|plan|readonly]", "show or set the permission mode"},
        {"plan", "/plan", "toggle plan mode (restores the previous mode when toggled off)"},
        {"thinking", "/thinking [off|minimal|low|medium|high|max|xhigh]", "show or set the reasoning effort"},
        {"usage", "/usage", "show this session's token usage"},
        {"export", "/export [path]", "export the transcript (Markdown, or HTML for .html paths; no overwrite)"},
        {"compact", "/compact", "compact the context now (native sessions)"},
        {"clear", "/clear", "clear the context; the previous transcript is kept as a fork"},
    };
}

bool AgentSession::is_slash_command(const std::string& text) {
    if (text.size() < 2 || text[0] != '/') return false;
    const size_t sp = text.find(' ');
    const std::string name = text.substr(1, sp == std::string::npos ? std::string::npos : sp - 1);
    if (name.empty()) return false;
    for (const SlashCommandInfo& info : slash_commands()) {
        if (info.name == name) return true;
    }
    return false;
}

bool AgentSession::try_run_slash_command(const std::string& text, SessionMeta& meta,
                                         const std::shared_ptr<SessionStore>& store, const Config& cfg,
                                         const std::shared_ptr<PermissionEngine>& permissions) {
    if (!is_slash_command(text)) return false;
    const size_t sp = text.find(' ');
    const std::string name = text.substr(1, sp == std::string::npos ? std::string::npos : sp - 1);
    const std::string arg = sp == std::string::npos ? "" : trim_copy(text.substr(sp + 1));

    // Persist the current meta_ snapshot (model/mode changes made below).
    auto persist = [this, &store]() {
        SessionMeta snapshot;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            snapshot = meta_;
        }
        if (store && !snapshot.id.empty()) (void)store->save_meta(snapshot);
    };

    if (name == "help") {
        std::string out = "Core commands (handled locally, not sent to the model):";
        for (const SlashCommandInfo& info : slash_commands()) {
            out += "\n  " + info.usage;
            out += " - " + info.description;
        }
        emit_notify(events_, out);
        return true;
    }

    if (name == "model") {
        if (arg.empty()) {
            emit_notify(events_, "model: " + meta.model);
            return true;
        }
        if (arg.find_first_of(" \t\n") != std::string::npos) {
            emit_error(events_, "usage: /model <provider/model> (no spaces)");
            return true;
        }
        const auto parts = ProviderRegistry::split_model_spec(arg);
        if (parts.first.empty() || parts.second.empty()) {
            emit_error(events_, "usage: /model <provider/model>");
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            meta_.model = arg;
            cfg_.model = arg;
        }
        meta.model = arg;
        persist();
        emit_notify(events_, "model: " + arg);
        return true;
    }

    if (name == "models") {
        std::vector<std::string> models = cfg.all_picker_models();
        if (models.empty()) models = cfg.models;
        if (models.empty()) {
            emit_notify(events_, "no models configured");
            return true;
        }
        std::string out = "models:";
        size_t shown = 0;
        for (const std::string& m : models) {
            if (shown >= 50) {
                out += "\n  ...";
                break;
            }
            out += "\n";
            out += (m == meta.model ? "* " : "  ");
            out += m;
            ++shown;
        }
        emit_notify(events_, out);
        return true;
    }

    if (name == "mode") {
        if (arg.empty()) {
            emit_notify(events_, std::string("mode: ") + permission_mode_to_str(permissions->mode()));
            return true;
        }
        const auto parsed = parse_mode_strict(arg);
        if (!parsed.has_value()) {
            emit_error(events_, "usage: /mode ask|full|plan|readonly");
            return true;
        }
        permissions->set_mode(*parsed);
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            meta_.mode = *parsed;
            cfg_.mode = *parsed;
        }
        meta.mode = *parsed;
        persist();
        emit_notify(events_, std::string("mode: ") + permission_mode_to_str(*parsed));
        return true;
    }

    if (name == "plan") {
        PermissionMode next;
        if (permissions->mode() == PermissionMode::Plan) {
            next = pre_plan_mode_;
        } else {
            pre_plan_mode_ = permissions->mode();
            next = PermissionMode::Plan;
        }
        permissions->set_mode(next);
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            meta_.mode = next;
            cfg_.mode = next;
        }
        meta.mode = next;
        persist();
        emit_notify(events_, std::string("mode: ") + permission_mode_to_str(next));
        return true;
    }

    if (name == "thinking") {
        std::optional<std::string> current;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            current = cfg_.effort;
        }
        if (arg.empty()) {
            emit_notify(events_, current.has_value() ? "thinking: " + *current : "thinking: default");
            return true;
        }
        std::optional<std::string> next;
        if (arg == "off" || arg == "none" || arg == "default") {
            next = std::nullopt;
        } else if (arg == "minimal" || arg == "low" || arg == "medium" || arg == "high" ||
                   arg == "max" || arg == "xhigh") {
            next = arg;
        } else {
            emit_error(events_, "usage: /thinking off|minimal|low|medium|high|max|xhigh");
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            cfg_.effort = next;
        }
        emit_notify(events_, next.has_value() ? "thinking: " + *next : "thinking: default");
        return true;
    }

    if (name == "usage") {
        std::ostringstream out;
        out << "session " << short_id(meta.id) << ": " << meta.total_usage.input << " in / "
            << meta.total_usage.output << " out";
        if (meta.total_usage.cache_read > 0 || meta.total_usage.cache_write > 0) {
            out << " (" << meta.total_usage.cache_read << " cache read, "
                << meta.total_usage.cache_write << " cache write)";
        }
        auto loaded = store ? store->load_full(meta.id) : Result<SessionRecord>::failure("no store");
        if (loaded) out << " across " << loaded.value().messages.size() << " messages";
        emit_notify(events_, out.str());
        return true;
    }

    if (name == "export") {
        if (!store) {
            emit_error(events_, "export failed: no session store");
            return true;
        }
        auto loaded = store->load_full(meta.id);
        if (!loaded) {
            emit_error(events_, "export failed: " + loaded.err);
            return true;
        }
        fs::path path;
        if (arg.empty()) {
            path = home_dir() / "exports" / (meta.id + ".md");
        } else {
            path = fs::path(arg);
            if (path.is_relative()) path = meta.cwd / path;
        }
        std::string ext = path.extension().string();
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const bool as_html = ext == ".html" || ext == ".htm";
        std::error_code ec;
        if (fs::exists(path, ec)) {
            emit_error(events_, "export failed: file exists (no overwrite): " + path.string());
            return true;
        }
        fs::create_directories(path.parent_path(), ec);
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        if (!file) {
            emit_error(events_, "export failed: cannot write " + path.string());
            return true;
        }
        file << (as_html ? transcript_html(meta, loaded.value().messages)
                         : transcript_markdown(meta, loaded.value().messages));
        file.close();
        if (!file) {
            emit_error(events_, "export failed: write error on " + path.string());
            return true;
        }
        emit_notify(events_, "exported " + std::to_string(loaded.value().messages.size()) +
                                 " messages to " + path.string());
        return true;
    }

    if (name == "compact") {
        if (meta.backend != "native") {
            emit_error(events_, "compact is only available for native sessions");
            return true;
        }
        if (!store) {
            emit_error(events_, "compact failed: no session store");
            return true;
        }
        auto loaded = store->load_full(meta.id);
        if (!loaded) {
            emit_error(events_, "compact failed: " + loaded.err);
            return true;
        }
        std::vector<Message> history = std::move(loaded.value().messages);
        if (history.size() < 2) {
            emit_notify(events_, "nothing to compact");
            return true;
        }
        const std::string model = meta.model.empty() ? cfg.model : meta.model;
        const std::string api_model = ProviderRegistry::split_model_spec(model).second;
        const std::string system = build_system_prompt(cfg, meta.cwd);
        const uint64_t before = ContextCompactor::estimate_tokens(system, history);

        // "summary" needs a model call; "snap" is local, so no provider is required.
        std::unique_ptr<IProvider> provider;
        if (cfg.compaction_method == "summary") {
            auto created = ProviderRegistry::create_provider(cfg, model);
            if (!created) {
                emit_error(events_, "compact failed: " + created.err);
                return true;
            }
            provider = std::move(created.value());
        }
        auto compacted = ContextCompactor::compact(provider.get(), api_model, history, cfg.compaction_method);
        if (!compacted) {
            emit_error(events_, "compact failed: " + compacted.err);
            return true;
        }
        const uint64_t after = ContextCompactor::estimate_tokens(system, compacted.value());
        // Snap compaction truncates tool outputs in place (same message count),
        // so success is fewer messages or a smaller token estimate.
        const bool changed = compacted.value().size() < history.size() || after < before;
        if (!changed) {
            emit_notify(events_, "context is already compact (" + std::to_string(history.size()) +
                                     " messages, ~" + std::to_string(before) + " tokens)");
            return true;
        }
        auto rewritten = store->rewrite_messages(meta.id, compacted.value());
        if (!rewritten) {
            emit_error(events_, "compact failed: " + rewritten.err);
            return true;
        }
        std::string report;
        if (compacted.value().size() != history.size()) {
            report = "compacted " + std::to_string(history.size()) + " -> " +
                     std::to_string(compacted.value().size()) + " messages";
        } else {
            report = "compacted context (" + std::to_string(history.size()) + " messages)";
        }
        report += " (~" + std::to_string(before) + " -> ~" + std::to_string(after) + " tokens)";
        emit_notify(events_, report);
        return true;
    }

    if (name == "clear") {
        if (!store) {
            emit_error(events_, "clear failed: no session store");
            return true;
        }
        auto loaded = store->load_full(meta.id);
        if (!loaded) {
            emit_error(events_, "clear failed: " + loaded.err);
            return true;
        }
        if (loaded.value().messages.empty()) {
            emit_notify(events_, "context is already empty");
            return true;
        }
        // Keep the transcript reachable: fork first, then empty this session.
        auto forked = store->fork_session(meta.id);
        if (!forked) {
            emit_error(events_, "clear failed: " + forked.err);
            return true;
        }
        auto rewritten = store->rewrite_messages(meta.id, {});
        if (!rewritten) {
            emit_error(events_, "clear failed: " + rewritten.err);
            return true;
        }
        meta.backend_session.clear();
        backend_reset_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            meta_.backend_session.clear();
        }
        persist();
        emit_notify(events_, "context cleared; previous transcript kept as " + short_id(forked.value().id));
        return true;
    }

    return false;  // unreachable: is_slash_command matched the table above
}

}  // namespace greencode
