#include "side_chat.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "internal.hpp"
#include "greencode/core/side_chat.hpp"

namespace greencode::cli {
namespace {

struct ParsedArguments {
    std::vector<std::string> args;
    bool json = false;
    bool valid = true;
    std::string error;
    uint64_t timeout_ms = 0;
    bool has_timeout = false;
    uint64_t cancel_after_ms = 0;
    bool has_cancel_after = false;
};

bool parse_milliseconds(const std::string& text, uint64_t& value) {
    if (text.empty()) return false;
    uint64_t parsed = 0;
    for (const unsigned char c : text) {
        if (c < '0' || c > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (parsed > (std::numeric_limits<uint64_t>::max() - digit) / 10) return false;
        parsed = parsed * 10 + digit;
    }
    value = parsed;
    return true;
}

bool take_option(const std::vector<std::string>& raw, size_t& index, ParsedArguments& parsed) {
    const std::string& arg = raw[index];
    if (arg == "--json") {
        parsed.json = true;
        ++index;
        return true;
    }
    if (arg == "--timeout-ms" || arg == "--timeout" || arg == "--cancel-after-ms") {
        const bool cancel = arg == "--cancel-after-ms";
        if (index + 1 >= raw.size()) {
            parsed.valid = false;
            parsed.error = arg + " requires a non-negative integer millisecond value";
            return true;
        }
        uint64_t value = 0;
        if (!parse_milliseconds(raw[index + 1], value)) {
            parsed.valid = false;
            parsed.error = "invalid millisecond value for " + arg + ": " + raw[index + 1];
            return true;
        }
        if (cancel) {
            parsed.cancel_after_ms = value;
            parsed.has_cancel_after = true;
        } else {
            parsed.timeout_ms = value;
            parsed.has_timeout = true;
        }
        index += 2;
        return true;
    }
    return false;
}

ParsedArguments parse_arguments(const std::vector<std::string>& raw, const CliOptions& opts) {
    ParsedArguments parsed;
    parsed.json = opts.json;
    size_t index = 0;
    bool options = true;
    // Options before the action are accepted for compatibility with parents
    // that prepend their own flags.
    while (index < raw.size() && options) {
        if (raw[index] == "--") {
            options = false;
            ++index;
            break;
        }
        if (take_option(raw, index, parsed)) {
            if (!parsed.valid) return parsed;
            continue;
        }
        break;
    }
    if (index >= raw.size()) return parsed;

    const std::string action = raw[index++];
    const bool prompt_command = action == "run" || action == "ask" ||
        (action != "list" && action != "show" && action != "bring-back" &&
         action != "bring_back" && action != "bring" && action != "help" &&
         action != "--help" && action != "-h");
    if (!prompt_command) {
        parsed.args.push_back(action);
        // These commands have no free-form prompt, so options may appear on
        // either side of their ID.  -- still terminates option processing.
        options = true;
        while (index < raw.size()) {
            if (options && raw[index] == "--") {
                options = false;
                ++index;
                continue;
            }
            if (options && take_option(raw, index, parsed)) {
                if (!parsed.valid) return parsed;
                continue;
            }
            parsed.args.push_back(raw[index++]);
        }
        return parsed;
    }

    // For run/ask, options end at the parent ID.  For shorthand, the action
    // itself is the parent ID.  Everything after that point is literal prompt
    // text, including the strings --json and --timeout-ms.
    if (action == "run" || action == "ask") {
        parsed.args.push_back(action);
        options = true;
        while (index < raw.size()) {
            if (options && raw[index] == "--") {
                options = false;
                ++index;
                break;
            }
            if (options && take_option(raw, index, parsed)) {
                if (!parsed.valid) return parsed;
                continue;
            }
            break;
        }
        if (index >= raw.size()) {
            parsed.args.shrink_to_fit();
            return parsed;
        }
        parsed.args.push_back(raw[index++]);  // parent id
    } else {
        parsed.args.push_back(action);       // shorthand parent id
    }
    if (index < raw.size() && raw[index] == "--") ++index;  // prompt delimiter
    while (index < raw.size()) parsed.args.push_back(raw[index++]);
    return parsed;
}

std::string join_prompt(const std::vector<std::string>& args, size_t begin) {
    std::string prompt;
    for (size_t i = begin; i < args.size(); ++i) {
        if (i != begin) prompt.push_back(' ');
        prompt += args[i];
    }
    return prompt;
}

std::string one_line(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (const unsigned char c : text) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20 || c == 0x7f) {
                    char buffer[7];
                    std::snprintf(buffer, sizeof buffer, "\\x%02x", static_cast<unsigned>(c));
                    out += buffer;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

int side_chat_usage() {
    std::fprintf(stderr,
                 "usage: greencode-cli side-chat run [--json] [--timeout-ms N] [--cancel-after-ms N] <parent-id> <prompt...>\n"
                 "       greencode-cli side-chat [--json] [--timeout-ms N] <parent-id> <prompt...>\n"
                 "       greencode-cli side-chat list [--json]\n"
                 "       greencode-cli side-chat show <side-chat-id> [--json]\n"
                 "       greencode-cli side-chat bring-back <side-chat-id> [--json]\n"
                 "options precede the parent id; after it, all words are literal prompt text (use -- to separate)\n"
                 "ids may be unambiguous prefixes; cancellation is cooperative; bring-back prints composer quote data\n");
    return 2;
}

int side_chat_fail(const std::string& operation, const std::string& error) {
    std::fprintf(stderr, "greencode-cli: side-chat %s: %s\n", operation.c_str(), error.c_str());
    return 1;
}

class CancelTimer {
public:
    ~CancelTimer() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_ = true;
        }
        cv_.notify_one();
        if (worker_.joinable()) worker_.join();
    }

    void start(uint64_t milliseconds) {
        worker_ = std::thread([this, milliseconds]() {
            std::unique_lock<std::mutex> lock(mu_);
            if (cv_.wait_for(lock, std::chrono::milliseconds(milliseconds), [this] { return stop_; })) {
                return;
            }
            cancel_.store(true, std::memory_order_release);
        });
    }

    const std::atomic<bool>* flag() const noexcept { return &cancel_; }

private:
    std::atomic<bool> cancel_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread worker_;
};

int side_chat_run_prompt(const std::string& parent_id, const std::string& prompt,
                         const CliOptions& opts, const Config& cfg,
                         const ParsedArguments& parsed) {
    auto store = std::make_shared<SessionStore>();
    SideChatRunOptions options;
    if (parsed.has_timeout) options.timeout_ms = parsed.timeout_ms;
    CancelTimer timer;
    if (parsed.has_cancel_after) {
        options.cancel_flag = timer.flag();
        timer.start(parsed.cancel_after_ms);
    }
    auto result = greencode::run_side_chat_with_options(store, cfg, parent_id, prompt, options);
    if (!result) return side_chat_fail("run", result.err);
    if (parsed.json || opts.json) {
        rpc_send(result.value().to_json());
    } else {
        std::printf("%s\n", one_line(result.value().side_chat_id).c_str());
        std::printf("%s\n", result.value().answer.c_str());
    }
    return 0;
}

}  // namespace

int run_side_chat_command(
    const std::vector<std::string>& args,
    const CliOptions& opts,
    const Config& cfg) {
    ParsedArguments parsed = parse_arguments(args, opts);
    if (!parsed.valid) {
        std::fprintf(stderr, "greencode-cli: side-chat: %s\n", parsed.error.c_str());
        return 2;
    }

    // A parent that already parsed /side can supply --resume and --prompt
    // instead of an argument vector.
    if (parsed.args.empty() && opts.resume_id.has_value() && opts.prompt.has_value()) {
        return side_chat_run_prompt(*opts.resume_id, *opts.prompt, opts, cfg, parsed);
    }
    if (parsed.args.empty()) return side_chat_usage();

    const std::string& action = parsed.args.front();
    if (action == "help" || action == "--help" || action == "-h") return side_chat_usage();
    const bool has_run_options = parsed.has_timeout || parsed.has_cancel_after;

    if (action == "list") {
        if (parsed.args.size() != 1 || has_run_options) return side_chat_usage();
        auto records = list_side_chats();
        if (!records) return side_chat_fail("list", records.err);
        if (parsed.json) {
            Json array = Json::array();
            for (const SideChatRecord& record : records.value()) array.push_back(record.to_json());
            rpc_send(array);
        } else {
            for (const SideChatRecord& record : records.value()) {
                // One physical line per record, even for multiline answers.
                std::printf("%s\t%s\t%s\t%s\n", one_line(record.id).c_str(),
                            one_line(record.parent_id).c_str(), one_line(record.status).c_str(),
                            one_line(record.answer).c_str());
            }
        }
        return 0;
    }

    if (action == "show") {
        if (parsed.args.size() != 2 || has_run_options) return side_chat_usage();
        auto record = load_side_chat(parsed.args[1]);
        if (!record) return side_chat_fail("show", record.err);
        if (parsed.json) {
            rpc_send(record.value().to_json());
        } else {
            std::printf("side chat: %s\nparent: %s\nstatus: %s\nanswer: %s\nerror: %s\n",
                        one_line(record.value().id).c_str(), one_line(record.value().parent_id).c_str(),
                        one_line(record.value().status).c_str(), one_line(record.value().answer).c_str(),
                        one_line(record.value().error).c_str());
        }
        return 0;
    }

    if (action == "bring-back" || action == "bring_back" || action == "bring") {
        if (parsed.args.size() != 2 || has_run_options) return side_chat_usage();
        auto store = std::make_shared<SessionStore>();
        auto result = bring_back_side_chat(store, parsed.args[1]);
        if (!result) return side_chat_fail("bring-back", result.err);
        if (parsed.json) rpc_send(result.value().to_json());
        else std::printf("%s\n", result.value().composer_text.c_str());
        return 0;
    }

    if (action == "run" || action == "ask") {
        if (parsed.args.size() < 3) return side_chat_usage();
        return side_chat_run_prompt(parsed.args[1], join_prompt(parsed.args, 2), opts, cfg, parsed);
    }

    // Shorthand: side-chat [options] <parent-id> <prompt...>.
    if (parsed.args.size() < 2) return side_chat_usage();
    return side_chat_run_prompt(action, join_prompt(parsed.args, 1), opts, cfg, parsed);
}

int run_side_chat(const CliOptions& opts, const Config& cfg) {
    return run_side_chat_command(opts.sub_args, opts, cfg);
}

}  // namespace greencode::cli
