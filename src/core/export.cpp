#include "greencode/core/session.hpp"

#include <fstream>
#include <sstream>

namespace greencode {
namespace {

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

}  // namespace

// Markdown rendering of a stored transcript. Text blocks are kept verbatim;
// tool calls and results are fenced so the export stays readable.
std::string transcript_markdown(const SessionMeta& meta, const std::vector<Message>& messages) {
    std::ostringstream out;
    out << "# " << (meta.title.empty() ? "GreenCode thread" : meta.title) << "\n\n";
    out << "- Session: `" << meta.id << "`\n";
    out << "- Model: `" << meta.model << "`\n";
    out << "- Mode: " << permission_mode_to_str(meta.mode) << "\n";
    out << "- Messages: " << messages.size() << "\n\n---\n\n";
    for (const Message& m : messages) {
        // Persisted failed-turn annotation: an assistant message with empty content
        // carrying only an error string. Render it as an error note instead of a
        // mysterious empty assistant reply.
        if (m.content.empty() && !m.error.empty()) {
            out << "## Error\n\n" << m.error << "\n\n---\n\n";
            continue;
        }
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
        if (!m.error.empty()) out << "**Error:** " << m.error << "\n\n";
        out << "---\n\n";
    }
    return out.str();
}

// Self-contained HTML rendering of a stored transcript. Everything is
// escaped; no scripts, no external resources.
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
        << ".error pre,pre.error{background:#fdecea;color:#8c1d18}\n"
        << "details{margin:.4rem 0} summary{cursor:pointer;color:#6e6e73}\n"
        << "img{max-width:100%;border-radius:8px}\n"
        << "</style>\n</head>\n<body>\n"
        << "<h1>" << html_escape(meta.title.empty() ? "GreenCode thread" : meta.title) << "</h1>\n"
        << "<p class=\"meta\">Session <code>" << html_escape(meta.id) << "</code> · Model <code>"
        << html_escape(meta.model) << "</code> · Mode " << permission_mode_to_str(meta.mode) << " · "
        << messages.size() << " messages</p>\n";
    for (const Message& m : messages) {
        const bool user = m.role == Role::User;
        // Persisted failed-turn annotation: empty content + error string. Render it
        // as a distinct error block instead of an empty assistant section.
        if (m.content.empty() && !m.error.empty()) {
            out << "<section class=\"error\">\n<h2>Error</h2>\n<pre>" << html_escape(m.error)
                << "</pre>\n</section>\n";
            continue;
        }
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
        if (!m.error.empty()) out << "<pre class=\"error\">" << html_escape(m.error) << "</pre>\n";
        out << "</section>\n";
    }
    out << "</body>\n</html>\n";
    return out.str();
}

Result<void> export_transcript_file(const SessionMeta& meta, const std::vector<Message>& messages,
                                    const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const bool as_html = ext == ".html" || ext == ".htm";

    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        return Result<void>::failure("file exists (no overwrite): " + path.string());
    }
    const auto parent = path.parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) return Result<void>::failure("cannot write " + path.string());
    file << (as_html ? transcript_html(meta, messages) : transcript_markdown(meta, messages));
    file.close();
    if (!file) return Result<void>::failure("write error on " + path.string());
    return Result<void>::success();
}

}  // namespace greencode
