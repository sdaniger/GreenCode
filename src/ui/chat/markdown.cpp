#include "internal.hpp"
#include "../routes/settings_logic.hpp"

#include <cctype>
#include <cstdio>
#include <unordered_set>

namespace greencode::ui::chat {
namespace {

// ---------------------------------------------------------------------------
// Formatting helpers
// ---------------------------------------------------------------------------

bool is_blank_line(std::string_view s) {
    for (char c : s) {
        if (c != ' ' && c != '\t' && c != '\r') return false;
    }
    return true;
}

std::string_view strip_cr(std::string_view s) {
    if (!s.empty() && s.back() == '\r') s.remove_suffix(1);
    return s;
}

std::string_view trim_view(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
    return s.substr(b, e - b);
}

std::string lower_copy(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Matches a fence opening line: ```lang or ~~~lang. Returns falsy optional-like.
struct FenceOpen {
    bool ok = false;
    char ch = '`';
    size_t len = 3;
    std::string_view rest;
};

FenceOpen match_fence_open(std::string_view line) {
    std::string_view t = trim_view(line);
    if (t.size() < 3) return {};
    char ch = t[0];
    if (ch != '`' && ch != '~') return {};
    size_t n = 0;
    while (n < t.size() && t[n] == ch) ++n;
    if (n < 3) return {};
    FenceOpen f;
    f.ok = true;
    f.ch = ch;
    f.len = n;
    f.rest = trim_view(t.substr(n));
    return f;
}

bool is_fence_close(std::string_view line, char ch, size_t min_len) {
    std::string_view t = trim_view(line);
    size_t n = 0;
    while (n < t.size() && t[n] == ch) ++n;
    if (n < min_len) return false;
    for (size_t i = n; i < t.size(); ++i) {
        if (t[i] != ' ') return false;
    }
    return true;
}

bool is_hr_line(std::string_view line) {
    std::string_view t = trim_view(line);
    if (t.size() < 3) return false;
    char ch = t[0];
    if (ch != '-' && ch != '*' && ch != '_') return false;
    size_t count = 0;
    for (char c : t) {
        if (c == ch) ++count;
        else if (c != ' ') return false;
    }
    return count >= 3;
}

int heading_level(std::string_view line, std::string_view& rest) {
    size_t n = 0;
    while (n < line.size() && line[n] == '#') ++n;
    if (n == 0 || n > 6) return 0;
    if (n < line.size() && line[n] != ' ') return 0;
    rest = trim_view(line.substr(n));
    return static_cast<int>(n);
}

// Matches "- item", "* item", "+ item", "1. item", "2) item" with indent.
struct ListMatch {
    bool ok = false;
    bool numbered = false;
    int number = 0;
    int indent = 0;  // indent level (2 spaces each)
    std::string_view rest;
};

ListMatch match_list_item(std::string_view line) {
    size_t spaces = 0;
    while (spaces < line.size() && line[spaces] == ' ') ++spaces;
    if (spaces >= line.size()) return {};
    std::string_view t = line.substr(spaces);
    ListMatch m;
    m.indent = static_cast<int>(spaces / 2);
    if (t[0] == '-' || t[0] == '*' || t[0] == '+') {
        if (t.size() > 1 && t[1] != ' ') return {};
        m.ok = true;
        m.rest = t.size() > 1 ? trim_view(t.substr(1)) : std::string_view{};
        return m;
    }
    if (std::isdigit(static_cast<unsigned char>(t[0]))) {
        size_t i = 0;
        int num = 0;
        while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) {
            num = num * 10 + (t[i] - '0');
            ++i;
        }
        if (i < t.size() && (t[i] == '.' || t[i] == ')') && i + 1 < t.size() && t[i + 1] == ' ') {
            m.ok = true;
            m.numbered = true;
            m.number = num;
            m.rest = trim_view(t.substr(i + 1));
            return m;
        }
    }
    return {};
}

// ---------------------------------------------------------------------------
// Inline span parser: **bold**, *italic*, _italic_, `code`, [label](url), bare URLs
// ---------------------------------------------------------------------------

// Length of the http(s) URL starting at s[i], or 0. Stops at non-ASCII so that
// Japanese text following a URL without a space stays out of it.
size_t bare_url_len(std::string_view s, size_t i) {
    const std::string_view rest = s.substr(i);
    const size_t scheme = rest.rfind("https://", 0) == 0 ? 8 : rest.rfind("http://", 0) == 0 ? 7 : 0;
    if (scheme == 0 || (i > 0 && std::isalnum(static_cast<unsigned char>(s[i - 1])))) return 0;
    size_t n = scheme;
    while (n < rest.size() && static_cast<unsigned char>(rest[n]) > ' ' &&
           static_cast<unsigned char>(rest[n]) < 0x7F &&
           std::string_view("<>\"`|").find(rest[n]) == std::string_view::npos) {
        ++n;
    }
    while (n > scheme) {
        const char last = rest[n - 1];
        const bool open_paren = rest.substr(0, n).find('(') != std::string_view::npos;
        if (std::string_view(".,;:!?'*_]").find(last) == std::string_view::npos &&
            !(last == ')' && !open_paren)) {
            break;
        }
        --n;
    }
    return n > scheme ? n : 0;
}

// Closing `mark` for emphasis opened at s[i], or npos. '_' never opens or
// closes inside a word, so identifiers like read_file keep their underscores.
size_t emphasis_close(std::string_view s, size_t i, std::string_view mark) {
    auto word = [&](size_t k) { return k < s.size() && std::isalnum(static_cast<unsigned char>(s[k])); };
    auto space = [&](size_t k) { return k >= s.size() || s[k] == ' '; };
    const size_t start = i + mark.size();
    const bool under = mark[0] == '_';
    if (space(start) || (under && i > 0 && word(i - 1))) return std::string_view::npos;
    for (size_t c = s.find(mark, start + 1); c != std::string_view::npos; c = s.find(mark, c + 1)) {
        if (space(c - 1) || (under && word(c + mark.size()))) continue;
        if (mark.size() == 1 && c + 1 < s.size() && s[c + 1] == mark[0]) {
            ++c;  // a doubled marker belongs to bold text
            continue;
        }
        return c;
    }
    return std::string_view::npos;
}

// Emphasised text; `code` inside it, as in **`file.py`**, stays code.
void push_emphasis(MdSpanKind kind, std::string_view s, std::vector<MdSpan>& out) {
    while (!s.empty()) {
        const size_t open = s.find('`');
        const size_t close = open == std::string_view::npos ? open : s.find('`', open + 1);
        if (close == std::string_view::npos) break;
        if (open > 0) out.push_back(MdSpan{kind, std::string(s.substr(0, open)), {}});
        out.push_back(MdSpan{MdSpanKind::InlineCode, std::string(s.substr(open + 1, close - open - 1)), {}});
        s.remove_prefix(close + 1);
    }
    if (!s.empty()) out.push_back(MdSpan{kind, std::string(s), {}});
}

void parse_inline_into(std::string_view s, std::vector<MdSpan>& out) {
    std::string plain;
    auto flush_plain = [&]() {
        if (!plain.empty()) {
            out.push_back(MdSpan{MdSpanKind::Plain, std::move(plain), {}});
            plain.clear();
        }
    };
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        char c = s[i];
        if (c == '\\' && i + 1 < n && std::ispunct(static_cast<unsigned char>(s[i + 1]))) {
            plain += s[i + 1];
            i += 2;
            continue;
        }
        if (c == '`') {
            size_t close = s.find('`', i + 1);
            if (close != std::string_view::npos) {
                flush_plain();
                out.push_back(MdSpan{MdSpanKind::InlineCode, std::string(s.substr(i + 1, close - i - 1)), {}});
                i = close + 1;
                continue;
            }
            plain += c;
            ++i;
            continue;
        }
        if (c == '*' || c == '_') {
            // Bold: **text** or __text__
            if (i + 1 < n && s[i + 1] == c) {
                size_t close = emphasis_close(s, i, s.substr(i, 2));
                if (close != std::string_view::npos) {
                    flush_plain();
                    push_emphasis(MdSpanKind::Bold, s.substr(i + 2, close - i - 2), out);
                    i = close + 2;
                    continue;
                }
            }
            // Italic: *text* or _text_
            size_t close = emphasis_close(s, i, s.substr(i, 1));
            if (close != std::string_view::npos) {
                flush_plain();
                push_emphasis(MdSpanKind::Italic, s.substr(i + 1, close - i - 1), out);
                i = close + 1;
                continue;
            }
            plain += c;
            ++i;
            continue;
        }
        if (c == '!' && i + 1 < n && s[i + 1] == '[') {
            size_t mid = s.find("](", i + 2);
            if (mid != std::string_view::npos) {
                size_t close = s.find(')', mid + 2);
                if (close != std::string_view::npos) {
                    flush_plain();
                    MdSpan sp;
                    sp.kind = MdSpanKind::Link;
                    sp.text = std::string(s.substr(i + 2, mid - i - 2));
                    if (sp.text.empty()) sp.text = "image";
                    sp.url = "gc-missing-img://" + std::string(s.substr(mid + 2, close - mid - 2));
                    out.push_back(std::move(sp));
                    i = close + 1;
                    continue;
                }
            }
        }
        if (c == '[') {
            size_t mid = s.find("](", i + 1);
            if (mid != std::string_view::npos) {
                size_t close = s.find(')', mid + 2);
                if (close != std::string_view::npos) {
                    flush_plain();
                    MdSpan sp;
                    sp.kind = MdSpanKind::Link;
                    sp.text = std::string(s.substr(i + 1, mid - i - 1));
                    sp.url = std::string(s.substr(mid + 2, close - mid - 2));
                    out.push_back(std::move(sp));
                    i = close + 1;
                    continue;
                }
            }
            plain += c;
            ++i;
            continue;
        }
        if (c == 'h' || (c == '<' && i + 1 < n)) {
            const size_t at = c == '<' ? i + 1 : i;
            const size_t len = bare_url_len(s, at);
            const bool closed = c != '<' || (at + len < n && s[at + len] == '>');
            if (len > 0 && closed) {
                flush_plain();
                const std::string url(s.substr(at, len));
                out.push_back(MdSpan{MdSpanKind::Link, url, url});
                i = at + len + (c == '<' ? 1 : 0);
                continue;
            }
        }
        plain += c;
        ++i;
    }
    flush_plain();
}

// Cells of a "| a | b |" row; '|' inside `code` or escaped as \| is content.
std::vector<std::string> split_table_row(std::string_view line) {
    line = trim_view(line);
    if (!line.empty() && line.front() == '|') line.remove_prefix(1);
    std::vector<std::string> cells;
    std::string cur;
    bool code = false;
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\\' && i + 1 < line.size() && line[i + 1] == '|') {
            cur += line[++i];
        } else if (line[i] == '|' && !code) {
            cells.emplace_back(trim_view(cur));
            cur.clear();
        } else {
            if (line[i] == '`') code = !code;
            cur += line[i];
        }
    }
    if (!trim_view(cur).empty()) cells.emplace_back(trim_view(cur));
    return cells;
}

// The "|---|:--:|" line under a table header.
bool is_table_rule(std::string_view line) {
    return line.find('|') != std::string_view::npos && line.find("--") != std::string_view::npos &&
           line.find_first_not_of(" \t|:-") == std::string_view::npos;
}

// ---------------------------------------------------------------------------
// Syntax highlighting
// ---------------------------------------------------------------------------

struct SynState {
    bool in_block_comment = false;
};

const std::unordered_set<std::string_view>& keyword_set_for(std::string_view lang) {
    static const std::unordered_set<std::string_view> kCxx = {
        "alignas", "alignof", "auto", "bool", "break", "case", "catch", "char", "class",
        "concept", "const", "constexpr", "consteval", "continue", "decltype", "default",
        "delete", "do", "double", "else", "enum", "explicit", "extern", "false", "float",
        "for", "friend", "goto", "if", "inline", "int", "long", "namespace", "new",
        "noexcept", "nullptr", "operator", "private", "protected", "public", "register",
        "requires", "return", "short", "signed", "sizeof", "static", "static_assert",
        "struct", "switch", "template", "this", "throw", "true", "try", "typedef",
        "typeid", "typename", "union", "unsigned", "using", "virtual", "void", "volatile",
        "while", "char8_t", "char16_t", "char32_t", "wchar_t", "int64_t", "uint64_t",
        "int32_t", "uint32_t", "size_t", "ssize_t", "include", "define", "ifdef", "ifndef",
        "endif", "pragma", "std", "string", "vector", "map", "optional", "move", "forward",
    };
    static const std::unordered_set<std::string_view> kRust = {
        "as", "async", "await", "break", "const", "continue", "crate", "dyn", "else",
        "enum", "extern", "false", "fn", "for", "if", "impl", "in", "let", "loop", "match",
        "mod", "move", "mut", "pub", "ref", "return", "self", "Self", "static", "struct",
        "super", "trait", "true", "type", "unsafe", "use", "where", "while", "Some",
        "None", "Ok", "Err", "Vec", "String", "Option", "Result", "Box", "macro_rules",
    };
    static const std::unordered_set<std::string_view> kPy = {
        "and", "as", "assert", "async", "await", "break", "class", "continue", "def",
        "del", "elif", "else", "except", "False", "finally", "for", "from", "global",
        "if", "import", "in", "is", "lambda", "None", "nonlocal", "not", "or", "pass",
        "raise", "return", "True", "try", "while", "with", "yield", "self", "print",
        "len", "range", "str", "int", "float", "list", "dict", "set", "tuple", "open",
    };
    static const std::unordered_set<std::string_view> kJs = {
        "abstract", "any", "as", "async", "await", "boolean", "break", "case", "catch",
        "class", "const", "continue", "declare", "default", "delete", "do", "else",
        "enum", "export", "extends", "false", "finally", "for", "from", "function",
        "get", "if", "implements", "import", "in", "instanceof", "interface", "let",
        "new", "null", "number", "of", "private", "protected", "public", "readonly",
        "return", "set", "static", "string", "switch", "this", "throw", "true", "try",
        "type", "typeof", "undefined", "var", "void", "while", "yield", "console",
        "require", "module", "Promise", "Array", "Object", "JSON", "Math",
    };
    static const std::unordered_set<std::string_view> kJson = {
        "true", "false", "null",
    };
    static const std::unordered_set<std::string_view> kShell = {
        "if", "then", "else", "elif", "fi", "for", "in", "do", "done", "while", "until",
        "case", "esac", "function", "echo", "printf", "cd", "pwd", "ls", "cp", "mv",
        "rm", "mkdir", "cat", "grep", "sed", "awk", "find", "xargs", "export", "local",
        "return", "exit", "set", "unset", "shift", "source", "alias", "read", "test",
        "sudo", "git", "cmake", "make", "cargo", "npm", "pip", "python", "python3",
        "clang", "clang++", "gcc", "g++", "rustc", "curl", "jq", "true", "false",
    };
    static const std::unordered_set<std::string_view> kNone = {};

    if (lang == "c" || lang == "h" || lang == "cpp" || lang == "cxx" || lang == "cc" ||
        lang == "hpp" || lang == "hh" || lang == "c++" || lang == "hxx" || lang == "objc" ||
        lang == "m" || lang == "mm")
        return kCxx;
    if (lang == "rust" || lang == "rs") return kRust;
    if (lang == "py" || lang == "python" || lang == "pyw") return kPy;
    if (lang == "js" || lang == "jsx" || lang == "mjs" || lang == "cjs" || lang == "ts" ||
        lang == "tsx" || lang == "typescript" || lang == "javascript")
        return kJs;
    if (lang == "json" || lang == "jsonc") return kJson;
    if (lang == "sh" || lang == "bash" || lang == "shell" || lang == "zsh" || lang == "console" ||
        lang == "shellscript")
        return kShell;
    return kNone;
}

bool lang_uses_hash_comment(std::string_view lang) {
    return lang == "py" || lang == "python" || lang == "pyw" || lang == "sh" || lang == "bash" ||
           lang == "shell" || lang == "zsh" || lang == "console" || lang == "shellscript" ||
           lang == "toml" || lang == "yaml" || lang == "yml" || lang == "rb" || lang == "ruby";
}

bool lang_uses_slash_comment(std::string_view lang) {
    return lang == "c" || lang == "h" || lang == "cpp" || lang == "cxx" || lang == "cc" ||
           lang == "hpp" || lang == "hh" || lang == "c++" || lang == "hxx" || lang == "objc" ||
           lang == "m" || lang == "mm" || lang == "rust" || lang == "rs" || lang == "js" ||
           lang == "jsx" || lang == "mjs" || lang == "cjs" || lang == "ts" || lang == "tsx" ||
           lang == "typescript" || lang == "javascript" || lang == "go" || lang == "java" ||
           lang == "kt" || lang == "swift" || lang == "css" || lang == "scss";
}

bool is_ident_start(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}

bool is_ident_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
}

// Emits only non-plain spans; the renderer fills gaps with the plain color.
std::vector<SynSpan> highlight_code_line(std::string_view lang, std::string_view line, SynState& st) {
    std::vector<SynSpan> out;
    if (line.empty()) return out;

    const bool is_json = (lang == "json" || lang == "jsonc");
    const bool hash_comment = lang_uses_hash_comment(lang);
    const bool slash_comment = lang_uses_slash_comment(lang);
    const bool template_string = (lang == "js" || lang == "jsx" || lang == "mjs" || lang == "cjs" ||
                                  lang == "ts" || lang == "tsx" || lang == "typescript" ||
                                  lang == "javascript");
    const auto& keywords = keyword_set_for(lang);
    const bool highlight = !keywords.empty() || hash_comment || slash_comment || is_json;

    size_t i = 0;
    const size_t n = line.size();
    while (i < n) {
        if (st.in_block_comment) {
            size_t close = line.find("*/", i);
            if (close == std::string_view::npos) {
                out.push_back(SynSpan{i, n, SynKind::Comment});
                return out;
            }
            out.push_back(SynSpan{i, close + 2, SynKind::Comment});
            i = close + 2;
            st.in_block_comment = false;
            continue;
        }
        char c = line[i];
        // Comments
        if (slash_comment && c == '/' && i + 1 < n && line[i + 1] == '/') {
            out.push_back(SynSpan{i, n, SynKind::Comment});
            return out;
        }
        if (slash_comment && c == '/' && i + 1 < n && line[i + 1] == '*') {
            size_t close = line.find("*/", i + 2);
            if (close == std::string_view::npos) {
                out.push_back(SynSpan{i, n, SynKind::Comment});
                st.in_block_comment = true;
                return out;
            }
            out.push_back(SynSpan{i, close + 2, SynKind::Comment});
            i = close + 2;
            continue;
        }
        if (hash_comment && c == '#') {
            out.push_back(SynSpan{i, n, SynKind::Comment});
            return out;
        }
        // Strings
        if (c == '"' || c == '\'' || (c == '`' && template_string)) {
            char quote = c;
            size_t j = i + 1;
            while (j < n) {
                if (line[j] == '\\') { j += 2; continue; }
                if (line[j] == quote) break;
                ++j;
            }
            size_t end = (j < n) ? j + 1 : n;
            SynKind kind = SynKind::String;
            if (is_json && quote == '"') {
                // JSON object key: string followed by ':'
                size_t k = end;
                while (k < n && line[k] == ' ') ++k;
                if (k < n && line[k] == ':') kind = SynKind::Type;
            }
            out.push_back(SynSpan{i, end, kind});
            i = end;
            continue;
        }
        // Shell variables
        if ((lang == "sh" || lang == "bash" || lang == "shell" || lang == "zsh") && c == '$') {
            size_t j = i + 1;
            if (j < n && line[j] == '{') {
                size_t close = line.find('}', j + 1);
                j = (close == std::string_view::npos) ? n : close + 1;
            } else {
                while (j < n && (is_ident_char(line[j]) || line[j] == '?')) ++j;
            }
            if (j > i + 1) {
                out.push_back(SynSpan{i, j, SynKind::Type});
                i = j;
                continue;
            }
        }
        // Numbers
        if (std::isdigit(static_cast<unsigned char>(c))) {
            size_t j = i + 1;
            while (j < n) {
                char d = line[j];
                if (std::isalnum(static_cast<unsigned char>(d)) || d == '.' || d == '_' || d == '\'')
                    ++j;
                else
                    break;
            }
            out.push_back(SynSpan{i, j, SynKind::Number});
            i = j;
            continue;
        }
        // Identifiers / keywords
        if (is_ident_start(c)) {
            size_t j = i + 1;
            while (j < n && is_ident_char(line[j])) ++j;
            if (highlight) {
                std::string_view word = line.substr(i, j - i);
                if (keywords.count(word) != 0) {
                    out.push_back(SynSpan{i, j, SynKind::Keyword});
                } else if (word.size() > 1 && std::isupper(static_cast<unsigned char>(word[0]))) {
                    out.push_back(SynSpan{i, j, SynKind::Type});
                }
            }
            i = j;
            continue;
        }
        ++i;
    }
    return out;
}

// Diff lines are classified whole-line by their first column.
SynKind diff_line_kind(std::string_view line) {
    if (line.empty()) return SynKind::Comment;  // unused; caller special-cases
    switch (line[0]) {
        case '+': return SynKind::String;   // mapped to green by renderer
        case '-': return SynKind::Keyword;  // mapped to red by renderer
        case '@': return SynKind::Type;     // hunk header
        default: break;
    }
    return SynKind::Comment;
}

// ---------------------------------------------------------------------------
// Style mapping for inline spans and syntax kinds
// ---------------------------------------------------------------------------

// Type scale and spacing follow Synara's .chat-markdown rules; rem values are 16px.
constexpr float kProseLeading = 1.625f;
constexpr float kHeadingLeading = 1.25f;
constexpr float kListIndent = 20.f;
constexpr float kQuoteIndent = 14.8f;  // 2px bar + 0.8rem
constexpr float kCodePadX = 9.6f;
constexpr float kCodePadY = 8.f;
constexpr float kCodeHeaderH = 27.f;
constexpr float kCodeLineH = 18.f;
constexpr float kCodeRadius = 10.4f;
constexpr float kCodeActionSize = 24.f;
constexpr float kInlineCodePadX = 5.6f;
constexpr float kCellPadX = 16.f;
constexpr float kCellPadY = 7.2f;

float heading_size(int level) {
    static constexpr float kEm[] = {1.75f, 1.55f, 1.35f, 1.2f, 1.1f, 1.f};
    return metrics::TEXT_CHAT * kEm[std::clamp(level, 1, 6) - 1];
}

constexpr float kFileChipIconSize = 11.5f;
constexpr float kFileChipIconAdvance = 15.f;

bool looks_like_file_path(std::string_view s) {
    if (s.size() < 3) return false;
    if (s.front() == '-') return false;
    if (s.find("://") != std::string_view::npos) return false;
    if (s.find('/') == std::string_view::npos) return false;
    for (char c : s) {
        if (std::isspace(static_cast<unsigned char>(c)) || c == '"' || c == '\'' ||
            c == '<' || c == '>') {
            return false;
        }
    }
    if (s.front() == '/' || s.rfind("./", 0) == 0 || s.rfind("../", 0) == 0 ||
        s.rfind("~/", 0) == 0) {
        return true;
    }
    // Strip optional trailing :line[:col] before checking file extension.
    std::string_view core = s;
    for (int pass = 0; pass < 2; ++pass) {
        const size_t colon = core.rfind(':');
        if (colon == std::string_view::npos || colon == 0) break;
        bool all_digits = colon + 1 < core.size();
        for (size_t i = colon + 1; i < core.size() && all_digits; ++i) {
            all_digits = std::isdigit(static_cast<unsigned char>(core[i])) != 0;
        }
        if (!all_digits) break;
        core = core.substr(0, colon);
    }
    const size_t slash = core.rfind('/');
    const std::string_view tail = (slash == std::string_view::npos) ? core : core.substr(slash + 1);
    const size_t dot = tail.rfind('.');
    if (dot == std::string_view::npos || dot + 1 >= tail.size()) return false;
    const std::string_view ext = tail.substr(dot + 1);
    if (ext.empty() || ext.size() > 8) return false;
    for (char c : ext) {
        if (!std::isalnum(static_cast<unsigned char>(c))) return false;
    }
    return true;
}

bool is_file_chip_span(const MdSpan& sp, std::string& out_target) {
    if (sp.kind == MdSpanKind::Link) {
        if (sp.url.rfind("gc-missing-img://", 0) == 0) return false;
        const bool is_local = (sp.url.rfind("file://", 0) == 0) ||
                              (!sp.url.empty() && sp.url.find("://") == std::string::npos &&
                               (sp.url.front() == '/' || sp.url.find('/') != std::string::npos));
        if (!is_local) return false;
        out_target = sp.url;
        return true;
    }
    if (sp.kind == MdSpanKind::InlineCode && looks_like_file_path(sp.text)) {
        out_target = sp.text;
        return true;
    }
    return false;
}

Color syn_color(const Theme& tk, SynKind k) {
    switch (k) {
        case SynKind::Keyword: return tk.purple;
        case SynKind::String: return Color::mix(tk.success, tk.foreground, 0.30f);
        case SynKind::Comment: return tk.text_tertiary;
        case SynKind::Number: return Color::mix(tk.warning, tk.foreground, 0.25f);
        case SynKind::Type: return Color::mix(tk.blue, tk.foreground, 0.15f);
    }
    return tk.foreground;
}

}  // namespace

// ---------------------------------------------------------------------------
// Public formatting helpers
// ---------------------------------------------------------------------------

float block_gap(const MdBlock& prev, const MdBlock& next, bool compact) {
    const auto is_item = [](const MdBlock& b) {
        return b.kind == MdBlockKind::BulletItem || b.kind == MdBlockKind::NumberedItem;
    };
    if (is_item(prev) && prev.kind == next.kind && prev.level == next.level) return 4.f;
    const float body = compact ? 7.2f : 10.4f;
    float above = body, below = body;
    if (prev.kind == MdBlockKind::HorizontalRule) above = 24.f;
    if (next.kind == MdBlockKind::HorizontalRule) below = 24.f;
    if (prev.kind == MdBlockKind::Heading) above = heading_size(prev.level) * 0.35f;
    if (next.kind == MdBlockKind::Heading) {
        const bool stacked = prev.kind == MdBlockKind::Heading && next.level == prev.level + 1;
        below = heading_size(next.level) * (stacked ? 0.5f : 1.1f);
    }
    return std::max(above, below);  // margins collapse
}

std::string format_duration_ms(uint64_t ms) {
    uint64_t total_s = ms / 1000;
    uint64_t h = total_s / 3600;
    uint64_t m = (total_s % 3600) / 60;
    uint64_t s = total_s % 60;
    char buf[64];
    if (h > 0) {
        std::snprintf(buf, sizeof buf, "%lluh %llum", (unsigned long long)h, (unsigned long long)m);
    } else if (m > 0) {
        std::snprintf(buf, sizeof buf, "%llum %llus", (unsigned long long)m, (unsigned long long)s);
    } else {
        std::snprintf(buf, sizeof buf, "%llus", (unsigned long long)s);
    }
    return buf;
}

std::string format_count(uint64_t n) {
    char buf[32];
    if (n >= 1000000 && (n % 1000000) == 0) {
        std::snprintf(buf, sizeof buf, "%lluM", static_cast<unsigned long long>(n / 1000000));
    } else if (n >= 10000000) {
        std::snprintf(buf, sizeof buf, "%.0fM", static_cast<double>(n) / 1000000.0);
    } else if (n >= 1000000) {
        std::snprintf(buf, sizeof buf, "%.1fM", static_cast<double>(n) / 1000000.0);
    } else if (n >= 100000) {
        std::snprintf(buf, sizeof buf, "%.0fK", static_cast<double>(n) / 1000.0);
    } else if (n >= 1000) {
        std::snprintf(buf, sizeof buf, "%.1fK", static_cast<double>(n) / 1000.0);
    } else {
        std::snprintf(buf, sizeof buf, "%llu", (unsigned long long)n);
    }
    return buf;
}

std::string model_provider(std::string_view spec) {
    size_t slash = spec.find('/');
    if (slash != std::string_view::npos) return std::string(spec.substr(0, slash));
    const std::string low = lower_copy(spec);
    if (low.find("claude") != std::string::npos) return "anthropic";
    if (low.rfind("gpt-", 0) == 0 || low.rfind("o1", 0) == 0 || low.rfind("o3", 0) == 0 ||
        low.rfind("o4", 0) == 0 || low.find("codex") != std::string::npos) {
        return "openai";
    }
    if (low.find("mistral") != std::string::npos || low.find("devstral") != std::string::npos ||
        low.find("codestral") != std::string::npos || low.find("magistral") != std::string::npos ||
        low.find("ministral") != std::string::npos || low.find("pixtral") != std::string::npos) {
        return "mistral";
    }
    if (low.find("gemini") != std::string::npos) return "google";
    if (low.find("grok") != std::string::npos) return "xai";
    return {};
}

std::string humanize_model(std::string_view spec) {
    std::string_view name = spec;
    size_t slash = spec.rfind('/');
    if (slash != std::string_view::npos) name = spec.substr(slash + 1);
    // Split on '-' and '_'; join consecutive digit tokens with '.' (5-5 -> 5.5).
    std::string out;
    size_t i = 0;
    bool prev_digit = false;
    while (i < name.size()) {
        size_t j = i;
        while (j < name.size() && name[j] != '-' && name[j] != '_' && name[j] != '.') ++j;
        std::string_view tok = name.substr(i, j - i);
        bool digit = !tok.empty() &&
                     std::all_of(tok.begin(), tok.end(), [](char c) {
                         return std::isdigit(static_cast<unsigned char>(c));
                     });
        if (!out.empty()) {
            if (digit && prev_digit)
                out += '.';
            else
                out += ' ';
        }
        if (digit) {
            out.append(tok);
        } else {
            std::string w(tok);
            std::string low = lower_copy(w);
            if (low == "gpt" || low == "llm" || low == "ai" || low == "api" || low == "ui") {
                for (char& c : w) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            } else if (!w.empty()) {
                w[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(w[0])));
            }
            out += w;
        }
        prev_digit = digit;
        i = (j < name.size()) ? j + 1 : j;
    }
    return out.empty() ? std::string(spec) : out;
}

std::string effort_label(const std::optional<std::string>& effort) {
    if (!effort || effort->empty()) return {};
    return settings::effort_display_name(lower_copy(*effort));
}

std::string trim_copy(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

std::string truncate_to_width(IRenderer& r, std::string_view s, float size, FontStyle st, float max_w) {
    if (max_w <= 0.f) return {};
    if (text_width(r, s, size, st) <= max_w) return std::string(s);
    std::string out;
    size_t i = 0;
    const float ell_w = text_width(r, "...", size, st);
    while (i < s.size()) {
        size_t next = i + utf8_cp_size(static_cast<unsigned char>(s[i]));
        if (next > s.size()) next = s.size();
        std::string_view cp = s.substr(i, next - i);
        if (text_width(r, out, size, st) + text_width(r, cp, size, st) + ell_w > max_w) break;
        out.append(cp);
        i = next;
    }
    out += "...";
    return out;
}

// ---------------------------------------------------------------------------
// Markdown block parser
// ---------------------------------------------------------------------------

std::vector<MdBlock> parse_markdown(std::string_view text, bool hard_breaks) {
    std::vector<MdBlock> out;
    if (text.empty()) return out;

    std::vector<std::string_view> lines;
    size_t i = 0;
    while (i < text.size()) {
        size_t j = text.find('\n', i);
        if (j == std::string_view::npos) {
            lines.push_back(text.substr(i));
            break;
        }
        lines.push_back(text.substr(i, j - i));
        i = j + 1;
    }
    if (lines.empty()) lines.push_back(text);

    const char soft_break = hard_breaks ? '\n' : ' ';
    bool in_fence = false;
    char fence_ch = '`';
    size_t fence_len = 3;
    std::string fence_lang;
    std::string fence_code;
    bool fence_diff = false;

    auto flush_code = [&](bool unclosed) {
        MdBlock b;
        b.kind = MdBlockKind::CodeBlock;
        b.lang = fence_lang;
        b.code = std::move(fence_code);
        b.is_diff = fence_diff;
        b.fence_unclosed = unclosed;
        out.push_back(std::move(b));
        fence_code.clear();
        fence_lang.clear();
        fence_diff = false;
    };

    // Paragraph / quote accumulation.
    std::string para;
    auto flush_para = [&]() {
        if (para.empty()) return;
        MdBlock b;
        b.kind = MdBlockKind::Paragraph;
        parse_inline_into(para, b.spans);
        out.push_back(std::move(b));
        para.clear();
    };

    std::string quote;
    auto flush_quote = [&]() {
        if (quote.empty()) return;
        MdBlock b;
        b.kind = MdBlockKind::BlockQuote;
        parse_inline_into(quote, b.spans);
        out.push_back(std::move(b));
        quote.clear();
    };

    for (size_t li = 0; li < lines.size(); ++li) {
        std::string_view line = strip_cr(lines[li]);

        if (in_fence) {
            if (is_fence_close(line, fence_ch, fence_len)) {
                flush_code(false);
                in_fence = false;
            } else {
                fence_code.append(line);
                fence_code += '\n';
            }
            continue;
        }

        FenceOpen fo = match_fence_open(line);
        if (fo.ok) {
            flush_para();
            flush_quote();
            in_fence = true;
            fence_ch = fo.ch;
            fence_len = fo.len;
            fence_lang = lower_copy(fo.rest);
            // Strip an optional " title" style suffix: keep first token only.
            size_t sp = fence_lang.find(' ');
            if (sp != std::string::npos) fence_lang.resize(sp);
            fence_diff = (fence_lang == "diff");
            fence_code.clear();
            continue;
        }

        if (is_blank_line(line)) {
            flush_para();
            flush_quote();
            continue;
        }

        std::string_view heading_rest;
        int hlevel = heading_level(line, heading_rest);
        if (hlevel > 0) {
            flush_para();
            flush_quote();
            MdBlock b;
            b.kind = MdBlockKind::Heading;
            b.level = hlevel;
            parse_inline_into(heading_rest, b.spans);
            out.push_back(std::move(b));
            continue;
        }

        if (is_hr_line(line)) {
            flush_para();
            flush_quote();
            MdBlock b;
            b.kind = MdBlockKind::HorizontalRule;
            out.push_back(std::move(b));
            continue;
        }

        if (line[0] == '>') {
            flush_para();
            std::string_view q = line.substr(1);
            if (!q.empty() && q[0] == ' ') q.remove_prefix(1);
            if (!quote.empty()) quote += soft_break;
            quote.append(trim_view(q));
            continue;
        }
        flush_quote();

        if (line.find('|') != std::string_view::npos && li + 1 < lines.size() &&
            is_table_rule(strip_cr(lines[li + 1]))) {
            flush_para();
            MdBlock b;
            b.kind = MdBlockKind::Table;
            size_t cols = 0;
            for (size_t row = li; row < lines.size(); ++row) {
                const std::string_view text_row = strip_cr(lines[row]);
                if (row == li + 1) continue;
                if (is_blank_line(text_row) || text_row.find('|') == std::string_view::npos) break;
                auto cells = split_table_row(text_row);
                if (row == li) cols = cells.size();
                cells.resize(cols);
                b.code.append(text_row) += '\n';
                if (row == li) b.code.append(strip_cr(lines[li + 1])) += '\n';
                std::vector<MdBlock> parsed(cols);
                for (size_t k = 0; k < cols; ++k) {
                    parse_inline_into(cells[k], parsed[k].spans);
                    if (row != li) continue;
                    parsed[k].table_head = true;
                    for (MdSpan& sp : parsed[k].spans)
                        if (sp.kind == MdSpanKind::Plain) sp.kind = MdSpanKind::Bold;
                }
                b.rows.push_back(std::move(parsed));
            }
            li += b.rows.size();  // header + rule + body, minus the loop's own ++li
            if (cols > 0) out.push_back(std::move(b));
            continue;
        }

        ListMatch lm = match_list_item(line);
        if (lm.ok) {
            flush_para();
            MdBlock b;
            if (lm.rest.size() >= 3 && lm.rest[0] == '[' && lm.rest[2] == ']' &&
                (lm.rest.size() == 3 || lm.rest[3] == ' ') &&
                (lm.rest[1] == ' ' || lm.rest[1] == 'x' || lm.rest[1] == 'X')) {
                b.task = lm.rest[1] != ' ';
                lm.rest = trim_view(lm.rest.substr(3));
            }
            b.kind = lm.numbered ? MdBlockKind::NumberedItem : MdBlockKind::BulletItem;
            b.level = lm.indent;
            b.number = lm.number;
            parse_inline_into(lm.rest, b.spans);
            out.push_back(std::move(b));
            continue;
        }

        // Indented continuation of the previous block (hard-wrapped lists).
        if ((line[0] == ' ' || line[0] == '\t') && !out.empty()) {
            MdBlock& prev = out.back();
            if (prev.kind == MdBlockKind::BulletItem || prev.kind == MdBlockKind::NumberedItem ||
                prev.kind == MdBlockKind::Paragraph) {
                std::string_view cont = trim_view(line);
                if (!cont.empty()) {
                    if (!prev.spans.empty() && prev.spans.back().kind == MdSpanKind::Plain) {
                        prev.spans.back().text += soft_break;
                        prev.spans.back().text.append(cont);
                    } else {
                        prev.spans.push_back(MdSpan{MdSpanKind::Plain, std::string(cont), {}});
                    }
                }
                continue;
            }
        }

        if (!para.empty()) para += soft_break;
        para.append(trim_view(line));
    }

    flush_para();
    flush_quote();
    if (in_fence) flush_code(true);  // graceful: unclosed fence while streaming
    return out;
}

const std::vector<MdBlock>& parse_markdown_cached(MdParseCache& cache, const std::string& text,
                                                  bool hard_breaks) {
    uint64_t h = fnv1a(text);
    if (h != cache.hash) {
        cache.hash = h;
        cache.blocks = parse_markdown(text, hard_breaks);
    }
    return cache.blocks;
}

// ---------------------------------------------------------------------------
// Block layout
// ---------------------------------------------------------------------------

namespace {

FontStyle text_font(const MdBlock& b) {
    if (b.kind == MdBlockKind::Heading) return FontStyle::UiSemiBold;
    return b.table_head ? FontStyle::UiMedium : FontStyle::Ui;
}

// How one span is drawn. Layout, drawing and hit-testing all go through walk_line.
struct SpanFace {
    FontStyle font = FontStyle::Ui;
    float size = 0.f;
    float lead = 0.f;   // space before the span's first piece (chip padding, file icon)
    float trail = 0.f;  // space after its last piece
    bool file = false;
};

SpanFace span_face(const MdBlock& b, const BlockGeom& g, const MdSpan& sp) {
    SpanFace f{text_font(b), g.font_size};
    std::string target;
    if (is_file_chip_span(sp, target)) {
        f.lead = kFileChipIconAdvance;
        f.file = true;
    } else if (sp.kind == MdSpanKind::InlineCode) {
        f.font = FontStyle::Mono;
        f.size = metrics::TEXT_CHAT_CODE;
        f.lead = f.trail = kInlineCodePadX;
    } else if (b.kind != MdBlockKind::Heading) {
        if (sp.kind == MdSpanKind::Bold) f.font = FontStyle::UiMedium;
        if (sp.kind == MdSpanKind::Italic) f.font = FontStyle::UiItalic;
    }
    return f;
}

// Visits the span pieces on [from, to) left to right as fn(span index, piece start, piece end,
// face, text x, text width); fn returns extra width it used. Returns the drawn width.
template <class Fn>
float walk_line(IRenderer& r, const MdBlock& b, const BlockGeom& g, size_t from, size_t to, Fn&& fn) {
    float x = 0.f;
    for (size_t si = 0; si < b.spans.size() && si < g.span_ranges.size(); ++si) {
        const auto [ss, se] = g.span_ranges[si];
        const size_t ps = std::max(from, ss), pe = std::min(to, se);
        if (ps >= pe) continue;
        const SpanFace face = span_face(b, g, b.spans[si]);
        if (ps == ss) x += face.lead;
        const float w = text_width(r, std::string_view(g.plain).substr(ps, pe - ps), face.size, face.font);
        x += fn(si, ps, pe, face, x, w);
        x += w;
        if (pe == se) x += face.trail;
    }
    return x;
}

float line_width(IRenderer& r, const MdBlock& b, const BlockGeom& g, const LineGeom& ln) {
    return walk_line(r, b, g, ln.start, ln.end,
                     [](size_t, size_t, size_t, const SpanFace&, float, float) { return 0.f; });
}

bool is_numeric_cell(const BlockGeom& g) {
    return g.plain.find_first_of("0123456789") != std::string::npos &&
           g.plain.find_first_not_of("0123456789.,+-%$ ") == std::string::npos;
}

BlockGeom layout_table(IRenderer& r, const MdBlock& b, float col_w) {
    BlockGeom g;
    g.card_w = col_w;
    g.header_h = 24.f;  // room for the copy button that shows on hover
    const size_t cols = b.rows.empty() ? 0 : b.rows[0].size();
    // Natural column widths; when they do not fit, columns narrower than an
    // equal share keep their width and the wide ones split what is left.
    std::vector<float> w(cols, 0.f);
    std::vector<bool> numeric(cols, b.rows.size() > 1);
    float natural = 0.f;
    for (size_t c = 0; c < cols; ++c) {
        const float pad = c > 0 ? kCellPadX : 0.f;
        for (size_t row = 0; row < b.rows.size(); ++row) {
            const BlockGeom one = layout_block(r, b.rows[row][c], 1e6f);
            for (const LineGeom& ln : one.lines) w[c] = std::max(w[c], pad + 1.f + line_width(r, b.rows[row][c], one, ln));
            if (row > 0 && !is_numeric_cell(one)) numeric[c] = false;
        }
        natural += w[c];
    }
    if (natural > 0.f && natural < col_w) {
        for (float& cw : w) cw *= col_w / natural;
    } else {
        std::vector<size_t> order(cols);
        for (size_t c = 0; c < cols; ++c) order[c] = c;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t c) { return w[a] < w[c]; });
        float left = col_w;
        for (size_t k = 0; k < cols; ++k) {
            float& cw = w[order[k]];
            cw = std::min(cw, left / static_cast<float>(cols - k));
            left -= cw;
        }
    }
    g.col_x.push_back(0.f);
    for (float cw : w) g.col_x.push_back(g.col_x.back() + cw);
    g.row_y.push_back(g.header_h);
    g.cell_plain_off.clear();
    g.plain.clear();
    for (size_t row = 0; row < b.rows.size(); ++row) {
        if (row > 0) g.plain.push_back('\n');
        float h = 0.f;
        auto& cells = g.cells.emplace_back();
        auto& offs = g.cell_plain_off.emplace_back();
        for (size_t c = 0; c < cols; ++c) {
            if (c > 0) g.plain.push_back('\t');
            offs.push_back(g.plain.size());
            const float inner = w[c] - (c > 0 ? kCellPadX : 0.f);
            cells.push_back(layout_block(r, b.rows[row][c], inner));
            BlockGeom& cell = cells.back();
            g.plain += cell.plain;
            if (numeric[c] && cell.lines.size() == 1)
                cell.text_x = std::max(0.f, inner - line_width(r, b.rows[row][c], cell, cell.lines[0]));
            h = std::max(h, cell.h);
        }
        g.row_y.push_back(g.row_y.back() + h + (row > 0 ? 2.f : 1.f) * kCellPadY);
    }
    g.h = g.row_y.back();
    return g;
}

}  // namespace

BlockGeom layout_block(IRenderer& r, const MdBlock& b, float col_w, bool soft_wrap) {
    if (b.kind == MdBlockKind::Table) return layout_table(r, b, col_w);
    BlockGeom g;
    g.card_w = col_w;

    if (b.kind == MdBlockKind::HorizontalRule) {
        g.h = 1.f;
        return g;
    }

    if (b.kind == MdBlockKind::CodeBlock) {
        g.header_h = kCodeHeaderH;
        g.font_size = metrics::TEXT_CHAT_CODE;
        g.line_h = kCodeLineH;
        g.text_x = kCodePadX;
        g.soft_wrap = soft_wrap;
        const float inner = std::max(40.f, col_w - 2.f * kCodePadX);
        const std::string& code = b.code;
        SynState st;
        float y = g.header_h + kCodePadY;
        auto add_line = [&](size_t s, size_t e, std::vector<SynSpan> syn) {
            g.code_lines.push_back(LineGeom{y, g.line_h, s, e});
            g.code_syn.push_back(std::move(syn));
            y += g.line_h;
        };
        for (size_t i = 0; i < code.size();) {
            const size_t j = std::min(code.find('\n', i), code.size());
            const std::string_view line = std::string_view(code).substr(i, j - i);
            std::vector<SynSpan> spans;
            if (!b.is_diff) {
                spans = highlight_code_line(b.lang, line, st);
            } else if (!line.empty()) {
                const bool file = line.rfind("+++", 0) == 0 || line.rfind("---", 0) == 0;
                spans.push_back(SynSpan{0, line.size(), file ? SynKind::Type : diff_line_kind(line)});
            }
            const float w = text_width(r, line, g.font_size, FontStyle::Mono);
            if (!soft_wrap || w <= inner) {
                g.content_w = std::max(g.content_w, w);
                add_line(i, j, std::move(spans));
            } else {
                for (const ByteSpan& part : r.wrap_text(line, inner, g.font_size, FontStyle::Mono)) {
                    std::vector<SynSpan> cut;
                    for (const SynSpan& sp : spans) {
                        const size_t s = std::max(sp.start, part.start), e = std::min(sp.end, part.end);
                        if (s < e) cut.push_back(SynSpan{s - part.start, e - part.start, sp.kind});
                    }
                    add_line(i + part.start, i + part.end, std::move(cut));
                }
            }
            i = j + 1;
        }
        if (g.code_lines.empty()) add_line(0, 0, {});
        g.h = y + kCodePadY;
        return g;
    }

    // Text-ish blocks: build the plain string + span ranges.
    for (const MdSpan& sp : b.spans) {
        size_t start = g.plain.size();
        g.plain += sp.text;
        g.span_ranges.emplace_back(start, g.plain.size());
    }

    const FontStyle style = text_font(b);
    const bool heading = b.kind == MdBlockKind::Heading;
    const float size = heading ? heading_size(b.level)
                               : b.table_head ? metrics::TEXT_CHAT_SM : metrics::TEXT_CHAT;
    if (b.kind == MdBlockKind::BulletItem || b.kind == MdBlockKind::NumberedItem)
        g.text_x = static_cast<float>(b.level + 1) * kListIndent;
    if (b.kind == MdBlockKind::BlockQuote) g.text_x = kQuoteIndent;
    g.font_size = size;
    g.line_h = size * (heading ? kHeadingLeading : kProseLeading);

    float text_w = col_w - g.text_x;
    if (text_w < 40.f) text_w = 40.f;
    wrap_text_block(r, g.plain, text_w, size, style, g.line_h, 0.f, g.lines);
    // Code, bold text and file icons are wider than the body font: measure each
    // line as it will be drawn and wrap again, tighter, where it would overflow.
    const bool mixed = std::any_of(b.spans.begin(), b.spans.end(),
                                   [](const MdSpan& sp) { return sp.kind != MdSpanKind::Plain; });
    for (size_t li = 0; mixed && li < g.lines.size(); ++li) {
        for (int tries = 0; tries < 6; ++tries) {
            const LineGeom line = g.lines[li];
            const float w = line_width(r, b, g, line);
            if (w <= text_w) break;
            // Start from the width this line was measured at, so every try drops something.
            const float measured = text_width(r, std::string_view(g.plain).substr(line.start, line.end - line.start), size, style);
            const float limit = std::max(40.f, std::min(measured * text_w / w, measured - 1.f));
            // Only this line gets the tighter limit; the rest of the text wraps normally again.
            std::vector<LineGeom> again;
            wrap_text_block(r, std::string_view(g.plain).substr(line.start), limit, size, style, g.line_h, 0.f, again);
            if (again.size() < 2) break;
            const size_t next = line.start + again[1].start;
            g.lines.resize(li);
            g.lines.push_back(LineGeom{line.y, line.h, line.start, line.start + again[0].end});
            const float y = line.y + g.line_h;
            std::vector<LineGeom> rest;
            wrap_text_block(r, std::string_view(g.plain).substr(next), text_w, size, style, g.line_h, y, rest);
            for (LineGeom& l : rest) {
                l.start += next;
                l.end += next;
                g.lines.push_back(l);
            }
        }
    }
    g.h = g.lines.empty() ? g.line_h : g.lines.back().y + g.line_h;
    return g;
}

// ---------------------------------------------------------------------------
// Block rendering (line-level culling against `view`)
// ---------------------------------------------------------------------------

namespace {

// Marks behind a run of text (selection, find matches), then the text itself.
// `off` is the run's offset in its block; `box` is its x, width and line.
void draw_run(IRenderer& r, const ChatCtx& ctx, std::string_view s, size_t off, Rect box, float size,
              Color col, FontStyle f) {
    const float ty = box.y + (box.h - nat_line_h(r, size, f)) * 0.5f;
    auto x_at = [&](size_t at) { return box.x + text_width(r, s.substr(0, at - off), size, f); };
    size_t hs, he;
    const size_t sel_off = off + ctx.sel_render_offset;
    if (ctx.sel_render_turn != std::string::npos &&
        sel_subrange(ctx, ctx.sel_render_turn, SelSection::Block, ctx.sel_render_block, sel_off,
                     sel_off + s.size(), hs, he)) {
        const float x0 = x_at(hs - ctx.sel_render_offset);
        r.push_quad(Rect{x0, box.y + 1.f, x_at(he - ctx.sel_render_offset) - x0, box.h - 2.f},
                    r.theme().accent.with_alpha(0.25f), 3.f);
    }
    size_t at = off;
    for (const FindMatch& m : find_matches_in(ctx, ctx.sel_render_turn, ctx.sel_render_block, ctx.render_cell)) {
        const size_t s0 = std::max(m.start, at), e0 = std::min(m.end, off + s.size());
        if (s0 >= e0) continue;
        const bool active = &m == ctx.find.current();
        const float x0 = x_at(s0), x1 = x_at(e0);
        draw_text(r, s.substr(at - off, s0 - at), x_at(at), ty, size, col, f);
        r.push_quad(Rect{x0 - 1.5f, box.y + 1.5f, x1 - x0 + 3.f, box.h - 3.f},
                    active ? Color::hex(0xf97316, 0.68f) : Color::hex(0xfbbf24, 0.55f), 5.f);
        draw_text(r, s.substr(s0 - off, e0 - s0), x0, ty, size, Color::hex(active ? 0x0c0a09 : 0x1c1917), f);
        at = e0;
    }
    draw_text(r, s.substr(at - off), at == off ? box.x : x_at(at), ty, size, col, f);
}

// A 24px borderless icon button in the corner of a code block or table.
void corner_action(IRenderer& r, ChatCtx& ctx, Rect btn, Rect view, IconId icon, HitKind kind,
                   const std::string& payload, bool active, float alpha = 1.f) {
    const Theme& tk = r.theme();
    const bool hov = btn.intersect(view).contains(ctx.mouse);
    if (hov) r.push_quad(btn, tk.list_hover.mul_alpha(alpha), 6.f);
    r.draw_icon(icon, btn.inset(6.f), (hov || active ? tk.foreground : tk.text_secondary).mul_alpha(alpha));
    ctx.add_hit_clipped(btn, view, kind, 0, payload);
}

bool copied(IRenderer& r, const ChatCtx& ctx, const std::string& text) {
    const bool is_copied = ctx.anim_t < ctx.copied_until_t && ctx.copied_hash == fnv1a(text);
    if (is_copied) r.request_animation_tick();
    return is_copied;
}

void draw_list_marker(IRenderer& r, const MdBlock& b, float text_x, float cy, float size) {
    const Theme& tk = r.theme();
    if (b.task) {
        const Rect box{text_x - 18.f, cy - 6.f, 12.f, 12.f};
        r.push_quad(box, *b.task ? tk.accent.with_alpha(0.25f) : Color{}, 3.f, 1.f,
                    *b.task ? tk.accent : tk.text_tertiary);
        if (*b.task) r.draw_icon(IconId::Check, box.inset(1.5f), tk.accent);
    } else if (b.kind == MdBlockKind::BulletItem) {
        const Rect dot{text_x - 12.5f, cy - 2.f, 5.f, 5.f};  // disc, circle, square by depth
        r.push_quad(dot, b.level == 1 ? Color{} : tk.foreground, b.level > 1 ? 0.f : 2.5f,
                    b.level == 1 ? 1.f : 0.f, tk.foreground);
    } else {
        const std::string num = std::to_string(b.number) + ".";
        draw_text(r, num, text_x - 4.f - text_width(r, num, size), cy - nat_line_h(r, size) * 0.5f, size,
                  tk.foreground);
    }
}

// Returns the card's width.
float draw_missing_image(IRenderer& r, ChatCtx& ctx, std::string_view label, const std::string& target,
                         float x, float y, float line_h, Rect view) {
    const Theme& tk = r.theme();
    const float card_w = std::min(300.f, std::max(160.f, text_width(r, label, metrics::TEXT_UI_SM, FontStyle::Ui) + 120.f));
    Rect card{x, y, card_w, line_h + 18.f};
    r.push_quad(card, tk.code_block_bg, 8.f, 1.f, tk.border);
    r.draw_icon(IconId::Image, Rect{card.x + 8.f, card.y + 8.f, 14.f, 14.f}, tk.text_tertiary);
    draw_text(r, tr(ctx.state, "Couldn't open this image", "画像を開けませんでした"),
              card.x + 28.f, card.y + 7.f, metrics::TEXT_UI_XS, tk.text_secondary, FontStyle::UiMedium);
    const char* retry_lbl = tr(ctx.state, "Retry", "再試行");
    const char* dl_lbl = tr(ctx.state, "Download", "開く");
    const float rw = text_width(r, retry_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium) + 12.f;
    const float dw = text_width(r, dl_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium) + 12.f;
    Rect rbtn{card.right() - 8.f - rw - 6.f - dw, card.y + 5.f, rw, 18.f};
    Rect dbtn{card.right() - 8.f - dw, card.y + 5.f, dw, 18.f};
    r.push_quad(rbtn, tk.btn_secondary_bg, 5.f);
    draw_text(r, retry_lbl, rbtn.x + 6.f, rbtn.y + 2.f, metrics::TEXT_UI_XS, tk.foreground, FontStyle::UiMedium);
    ctx.add_hit_clipped(rbtn, view, HitKind::MissingImageRetry, 0, target);
    r.push_quad(dbtn, tk.btn_secondary_bg, 5.f);
    draw_text(r, dl_lbl, dbtn.x + 6.f, dbtn.y + 2.f, metrics::TEXT_UI_XS, tk.foreground, FontStyle::UiMedium);
    ctx.add_hit_clipped(dbtn, view, HitKind::MissingImageDownload, 0, target);
    return card_w;
}

void render_text_block(IRenderer& r, ChatCtx& ctx, const MdBlock& b, const BlockGeom& g, Point origin,
                       Rect view) {
    const Theme& tk = r.theme();
    const bool muted = b.kind == MdBlockKind::BlockQuote || b.table_head ||
                       (b.kind == MdBlockKind::Heading && b.level == 6);
    const Color base_color = muted ? tk.text_secondary : tk.foreground;
    if (b.kind == MdBlockKind::BlockQuote) r.push_quad(Rect{origin.x, origin.y, 2.f, g.h}, tk.border);

    const float x0 = origin.x + g.text_x;
    for (size_t li = 0; li < g.lines.size(); ++li) {
        const LineGeom& ln = g.lines[li];
        const float sy = origin.y + ln.y;
        if (sy + ln.h < view.y || sy > view.y + view.h) continue;
        if (li == 0 && (b.kind == MdBlockKind::BulletItem || b.kind == MdBlockKind::NumberedItem))
            draw_list_marker(r, b, x0, sy + ln.h * 0.5f, g.font_size);

        walk_line(r, b, g, ln.start, ln.end, [&](size_t si, size_t ps, size_t pe, const SpanFace& face,
                                                 float rel, float w) {
            const MdSpan& sp = b.spans[si];
            const std::string_view piece = std::string_view(g.plain).substr(ps, pe - ps);
            const float x = x0 + rel;
            if (sp.kind == MdSpanKind::Link && sp.url.rfind("gc-missing-img://", 0) == 0)
                return draw_missing_image(r, ctx, piece, sp.url.substr(17), x, sy, ln.h, view) + 6.f - w;

            Color col = base_color;
            const bool link = !face.file && sp.kind == MdSpanKind::Link;
            const float lead = ps == g.span_ranges[si].first ? face.lead : 0.f;
            if (face.file) {
                col = tk.variant == ThemeVariant::Dark ? tk.claude_accent
                                                       : Color::mix(tk.claude_accent, tk.accent, 0.25f);
                if (lead > 0.f)
                    r.draw_icon(IconId::Code,
                                Rect{x - lead, sy + (ln.h - kFileChipIconSize) * 0.5f, kFileChipIconSize, kFileChipIconSize},
                                Color::mix(col, tk.text_tertiary, 0.35f));
            } else if (link) {
                col = tk.blue;
            } else if (sp.kind == MdSpanKind::InlineCode) {
                col = tk.foreground;
                const float trail = pe == g.span_ranges[si].second ? face.trail : 0.f;
                const float h = nat_line_h(r, face.size, face.font) + 3.2f;
                r.push_quad(Rect{x - lead, sy + (ln.h - h) * 0.5f, lead + w + trail, h},
                            ctx.render_in_bubble ? tk.foreground.with_alpha(0.09f) : tk.user_msg_bg, 6.4f);
            }
            draw_run(r, ctx, piece, ps, Rect{x, sy, w, ln.h}, face.size, col, face.font);
            if (face.file || link) {
                const Rect hit{x - lead, sy, w + lead, ln.h};
                if (hit.intersect(view).contains(ctx.mouse)) {
                    const float uy = sy + (ln.h + nat_line_h(r, face.size, face.font)) * 0.5f - 1.5f;
                    r.push_line(Point{x, uy}, Point{x + w, uy}, 1.f, col.with_alpha(0.85f));
                }
                ctx.add_hit_clipped(hit, view, HitKind::OpenLink, 0, sp.url.empty() ? sp.text : sp.url);
            }
            return 0.f;
        });
    }
}

void render_code_block(IRenderer& r, ChatCtx& ctx, const MdBlock& b, const BlockGeom& g, Point origin,
                       Rect view) {
    const Theme& tk = r.theme();
    const Rect card{origin.x, origin.y, g.card_w, g.h};
    r.push_quad(card, ctx.render_in_bubble ? tk.foreground.with_alpha(0.07f) : tk.user_msg_bg, kCodeRadius);

    // Header: language on the left, soft wrap and copy on the right.
    const float header_cy = origin.y + g.header_h * 0.5f;
    std::string lang_label = b.lang.empty() ? "text" : b.lang;
    if (b.fence_unclosed) lang_label += " \xE2\x80\xA2";  // streaming dot
    const float label_size = 11.5f;
    draw_text(r, lang_label, origin.x + kCodePadX, header_cy - nat_line_h(r, label_size, FontStyle::Mono) * 0.5f,
              label_size, tk.text_secondary, FontStyle::Mono);
    const Rect copy_btn{card.right() - 6.4f - kCodeActionSize, header_cy - kCodeActionSize * 0.5f,
                        kCodeActionSize, kCodeActionSize};
    corner_action(r, ctx, copy_btn, view, copied(r, ctx, b.code) ? IconId::Check : IconId::Copy,
                  HitKind::CopyCode, b.code, false);
    corner_action(r, ctx, Rect{copy_btn.x - 2.f - kCodeActionSize, copy_btn.y, kCodeActionSize, kCodeActionSize},
                  view, IconId::TextWrap, HitKind::CodeWrap, b.code, g.soft_wrap);

    const float max_scroll = code_max_scroll(g);
    const float scroll_x = code_scroll_x(ctx, b.code, max_scroll);
    const Rect body{card.x, origin.y + g.header_h, card.w, g.h - g.header_h};
    if (max_scroll > 0.f) ctx.code_views.push_back({body.intersect(view), fnv1a(b.code), max_scroll});

    r.push_clip(body);
    for (size_t li = 0; li < g.code_lines.size(); ++li) {
        const LineGeom& cl = g.code_lines[li];
        const float sy = origin.y + cl.y;
        if (sy + cl.h < view.y || sy > view.y + view.h) continue;
        const std::string_view line(b.code.data() + cl.start, cl.end - cl.start);

        Color plain_col = tk.foreground.with_alpha(0.92f);
        if (b.is_diff) {
            // A wrapped piece takes its look from the start of its source line.
            const size_t nl = cl.start == 0 ? std::string::npos : b.code.rfind('\n', cl.start - 1);
            const std::string_view source = std::string_view(b.code).substr(nl == std::string::npos ? 0 : nl + 1);
            Color strip;
            if (source.rfind('+', 0) == 0) {
                plain_col = Color::mix(tk.success, tk.foreground, 0.25f);
                if (source.rfind("+++", 0) != 0) strip = tk.diff_added_bg;
            } else if (source.rfind('-', 0) == 0) {
                plain_col = Color::mix(tk.destructive, tk.foreground, 0.25f);
                if (source.rfind("---", 0) != 0) strip = tk.diff_deleted_bg;
            } else if (source.rfind('@', 0) == 0) {
                plain_col = tk.purple;
            }
            if (strip.a > 0.f) r.push_quad(Rect{card.x, sy, card.w, cl.h}, strip);
        }

        // Syntax spans (gaps render in the plain color).
        float x = origin.x + g.text_x - scroll_x;
        size_t cursor = 0;
        auto draw_range = [&](size_t s, size_t e, Color col) {
            if (e <= s) return;
            const std::string_view piece = line.substr(s, e - s);
            const float w = text_width(r, piece, g.font_size, FontStyle::Mono);
            draw_run(r, ctx, piece, cl.start + s, Rect{x, sy, w, cl.h}, g.font_size, col, FontStyle::Mono);
            x += w;
        };
        for (const SynSpan& sp : g.code_syn[li]) {
            draw_range(cursor, sp.start, plain_col);
            Color col = syn_color(tk, sp.kind);
            if (b.is_diff) {
                if (sp.kind == SynKind::String) col = Color::mix(tk.success, tk.foreground, 0.25f);
                else if (sp.kind == SynKind::Keyword) col = Color::mix(tk.destructive, tk.foreground, 0.25f);
                else if (sp.kind == SynKind::Type) col = tk.purple;
            }
            draw_range(sp.start, sp.end, col);
            cursor = sp.end;
        }
        draw_range(cursor, line.size(), plain_col);
    }
    if (max_scroll > 0.f && card.intersect(view).contains(ctx.mouse)) {
        const float track = card.w - 2.f * kCodePadX;
        const float thumb = std::max(24.f, track * card.w / (card.w + max_scroll));
        r.push_quad(Rect{card.x + kCodePadX + (track - thumb) * scroll_x / max_scroll, card.bottom() - 6.f, thumb, 3.f},
                    tk.foreground.with_alpha(0.22f), 1.5f);
    }
    r.pop_clip();
}

void render_table(IRenderer& r, ChatCtx& ctx, const MdBlock& b, const BlockGeom& g, Point origin, Rect view) {
    const Theme& tk = r.theme();
    const Rect card{origin.x, origin.y, g.card_w, g.h};
    const bool is_copied = copied(r, ctx, b.code);
    const float show = r.animate_value(0x7AB1E000ull ^ fnv1a(b.code),
                                       is_copied || card.intersect(view).contains(ctx.mouse) ? 1.f : 0.f, 22.f);
    if (show > 0.01f)
        corner_action(r, ctx, Rect{card.right() - 24.f, card.y, 24.f, 24.f}, view,
                      is_copied ? IconId::Check : IconId::Copy, HitKind::CopyCode, b.code, false, show);
    for (size_t row = 0; row < g.cells.size(); ++row) {
        const float ry = origin.y + g.row_y[row];
        const float row_h = g.row_y[row + 1] - g.row_y[row];
        if (row + 1 < g.cells.size())
            r.push_quad(Rect{card.x, ry + row_h - 1.f, card.w, 1.f}, tk.foreground.with_alpha(row == 0 ? 0.20f : 0.09f));
        for (size_t c = 0; c < g.cells[row].size(); ++c) {
            const float pad = c > 0 ? kCellPadX : 0.f;
            ctx.render_cell = row * g.cells[row].size() + c + 1;
            ctx.sel_render_offset = (row < g.cell_plain_off.size() && c < g.cell_plain_off[row].size())
                                        ? g.cell_plain_off[row][c]
                                        : 0;
            // A long word must not run into the next column.
            r.push_clip(Rect{origin.x + g.col_x[c] + pad - 2.f, ry, g.col_x[c + 1] - g.col_x[c] - pad + 2.f, row_h});
            render_text_block(r, ctx, b.rows[row][c], g.cells[row][c],
                              {origin.x + g.col_x[c] + pad, ry + (row > 0 ? kCellPadY : 0.f)}, view);
            r.pop_clip();
        }
    }
    ctx.render_cell = 0;
    ctx.sel_render_offset = 0;
}

}  // namespace

void render_block(IRenderer& r, ChatCtx& ctx, const MdBlock& b, const BlockGeom& g, Point origin,
                  Rect view) {
    // Whole-block cull.
    if (origin.y + g.h < view.y || origin.y > view.y + view.h) return;

    switch (b.kind) {
        case MdBlockKind::HorizontalRule:
            r.push_quad(Rect{origin.x, origin.y, g.card_w, 1.f}, r.theme().border);
            break;
        case MdBlockKind::CodeBlock: render_code_block(r, ctx, b, g, origin, view); break;
        case MdBlockKind::Table: render_table(r, ctx, b, g, origin, view); break;
        default: render_text_block(r, ctx, b, g, origin, view); break;
    }
}

float layout_blocks(IRenderer& r, const ChatCtx& ctx, const std::vector<MdBlock>& blocks, float col_w, float y,
                    std::vector<BlockGeom>& out, bool compact) {
    out.clear();
    out.reserve(blocks.size());
    for (size_t bi = 0; bi < blocks.size(); ++bi) {
        const MdBlock& b = blocks[bi];
        if (bi > 0) y += block_gap(blocks[bi - 1], b, compact);
        BlockGeom& g = out.emplace_back(layout_block(
            r, b, col_w, b.kind == MdBlockKind::CodeBlock && ctx.wrapped_code.count(fnv1a(b.code)) != 0));
        g.y = y;
        y += g.h;
    }
    return y;
}

float block_drawn_width(IRenderer& r, const MdBlock& b, const BlockGeom& g) {
    if (b.kind == MdBlockKind::Table || b.kind == MdBlockKind::HorizontalRule || g.soft_wrap) return g.card_w;
    if (b.kind == MdBlockKind::CodeBlock) return std::min(g.card_w, std::max(160.f, g.content_w + 2.f * kCodePadX));
    float w = 0.f;
    for (const LineGeom& ln : g.lines) w = std::max(w, line_width(r, b, g, ln));
    return g.text_x + w;
}

float code_scroll_x(const ChatCtx& ctx, const std::string& code, float max_scroll) {
    const auto it = ctx.code_scroll.find(fnv1a(code));
    return it == ctx.code_scroll.end() ? 0.f : clampf(it->second, 0.f, max_scroll);
}

float code_max_scroll(const BlockGeom& g) {
    return std::max(0.f, g.content_w + 2.f * kCodePadX - g.card_w);
}

size_t text_block_hit_offset(IRenderer& r, const MdBlock& b, const BlockGeom& g, const LineGeom& ln,
                             float x_rel) {
    size_t hit = std::string::npos;
    walk_line(r, b, g, ln.start, ln.end, [&](size_t, size_t ps, size_t pe, const SpanFace& face, float x, float w) {
        if (hit == std::string::npos && x_rel < x + w + face.trail) {
            hit = x_rel <= x ? ps
                             : ps + r.char_offset_at_x(std::string_view(g.plain).substr(ps, pe - ps), face.size,
                                                       face.font, x_rel - x);
        }
        return 0.f;
    });
    return hit == std::string::npos ? ln.end : hit;
}

}  // namespace greencode::ui::chat
