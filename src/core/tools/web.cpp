#include "internal.hpp"

#include "greencode/core/provider.hpp"

#include <cctype>

namespace greencode::tools_internal {
namespace {

std::string lowercase(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return result;
}

void append_utf8(std::string& output, uint32_t codepoint) {
    if (codepoint <= 0x7f) {
        output.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7ff) {
        output.push_back(static_cast<char>(0xc0 | (codepoint >> 6)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    } else if (codepoint <= 0xffff) {
        output.push_back(static_cast<char>(0xe0 | (codepoint >> 12)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    } else if (codepoint <= 0x10ffff) {
        output.push_back(static_cast<char>(0xf0 | (codepoint >> 18)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    }
}

std::string decode_entities(std::string_view input) {
    std::string output;
    output.reserve(input.size());
    for (size_t i = 0; i < input.size();) {
        if (input[i] != '&') {
            output.push_back(input[i++]);
            continue;
        }
        const size_t semicolon = input.find(';', i + 1);
        if (semicolon == std::string_view::npos || semicolon - i > 32) {
            output.push_back(input[i++]);
            continue;
        }
        const std::string entity(input.substr(i + 1, semicolon - i - 1));
        const std::string name = lowercase(entity);
        if (name == "amp") output.push_back('&');
        else if (name == "lt") output.push_back('<');
        else if (name == "gt") output.push_back('>');
        else if (name == "quot") output.push_back('"');
        else if (name == "apos" || name == "#39") output.push_back('\'');
        else if (name == "nbsp") output.push_back(' ');
        else if (!name.empty() && name[0] == '#') {
            try {
                size_t consumed = 0;
                const bool hex = name.size() > 2 && (name[1] == 'x' || name[1] == 'X');
                const unsigned long value = std::stoul(name.substr(hex ? 2 : 1), &consumed, hex ? 16 : 10);
                if (consumed == name.size() - (hex ? 2 : 1)) append_utf8(output, static_cast<uint32_t>(value));
                else output.append(input.substr(i, semicolon - i + 1));
            } catch (const std::exception&) {
                output.append(input.substr(i, semicolon - i + 1));
            }
        } else {
            output.append(input.substr(i, semicolon - i + 1));
        }
        i = semicolon + 1;
    }
    return output;
}

std::string normalize_whitespace(std::string_view input) {
    std::string output;
    output.reserve(input.size());
    bool pending_space = false;
    for (const unsigned char c : input) {
        if (std::isspace(c)) {
            pending_space = true;
            continue;
        }
        if (pending_space && !output.empty()) output.push_back(' ');
        pending_space = false;
        output.push_back(static_cast<char>(c));
    }
    return output;
}

std::string html_to_text(std::string_view html) {
    std::string without_comments;
    without_comments.reserve(html.size());
    size_t position = 0;
    while (position < html.size()) {
        if (html.substr(position, 4) == "<!--") {
            const size_t end = html.find("-->", position + 4);
            position = end == std::string_view::npos ? html.size() : end + 3;
        } else {
            without_comments.push_back(html[position++]);
        }
    }

    const std::string source = lowercase(without_comments);
    std::string text;
    text.reserve(without_comments.size());
    size_t i = 0;
    std::string suppressed_tag;
    while (i < without_comments.size()) {
        if (without_comments[i] != '<') {
            if (suppressed_tag.empty()) text.push_back(without_comments[i]);
            ++i;
            continue;
        }
        const size_t close = without_comments.find('>', i + 1);
        if (close == std::string::npos) {
            if (suppressed_tag.empty()) text.append(without_comments.substr(i));
            break;
        }
        std::string tag = without_comments.substr(i + 1, close - i - 1);
        const size_t first = tag.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            i = close + 1;
            continue;
        }
        const bool closing = tag[first] == '/';
        const size_t name_start = tag.find_first_not_of(" \t\r\n", first + (closing ? 1 : 0));
        const size_t name_end = tag.find_first_of(" \t\r\n/>", name_start);
        const std::string name = name_start == std::string::npos ? "" : lowercase(std::string_view(tag).substr(name_start, name_end - name_start));
        if (!suppressed_tag.empty()) {
            if (closing && name == suppressed_tag) suppressed_tag.clear();
        } else if (!closing && (name == "script" || name == "style")) {
            suppressed_tag = name;
        } else if (name == "br" || name == "p" || name == "div" || name == "li" ||
                   name == "tr" || name == "h1" || name == "h2" || name == "h3" ||
                   name == "section" || name == "article") {
            text.push_back('\n');
        }
        (void)source;
        i = close + 1;
    }
    return normalize_whitespace(decode_entities(text));
}

ToolOutput fetch_web(const Json& input, ToolContext& ctx) {
    (void)ctx;
    const auto url = required_string(input, {"url"});
    if (!url) return tool_error("web_fetch requires a non-empty url");
    if (url->rfind("http://", 0) != 0 && url->rfind("https://", 0) != 0)
        return tool_error("web_fetch supports only http:// and https:// URLs");

    const HttpResponse response = HttpClient::get(*url);
    if (!response.error.empty()) return tool_error("web_fetch failed: " + response.error);
    if (response.status >= 400) {
        return tool_error("web_fetch returned HTTP " + std::to_string(response.status) + ": " +
            cap_head_tail(response.body, 2048));
    }

    std::string content_type;
    for (const auto& header : response.headers) {
        if (lowercase(header.first) == "content-type") {
            content_type = lowercase(header.second);
            break;
        }
    }
    std::string body = response.body;
    if (content_type.find("text/html") != std::string::npos ||
        (content_type.empty() && (body.find("<html") != std::string::npos || body.find("<!doctype html") != std::string::npos))) {
        body = html_to_text(body);
    }
    if (body.size() > kOutputCap) body = cap_head_tail(body, kOutputCap);
    return tool_ok(std::move(body));
}

}  // namespace

std::unique_ptr<ITool> make_web_fetch_tool() {
    ToolDef def{"web_fetch", "Fetch an HTTP(S) URL and return its body, reducing HTML to readable text (32 KiB cap).",
        make_schema({{"url", string_schema()}}, {"url"})};
    return std::make_unique<BasicTool>(std::move(def), false, fetch_web, [](const Json& input) {
        return "web_fetch " + input.get_str("url");
    });
}

}  // namespace greencode::tools_internal
