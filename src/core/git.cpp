#include "greencode/core/git.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstring>
#include <ctime>
#include <sstream>
#include <string>
#include <vector>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "greencode/core/json.hpp"

namespace greencode::git {

namespace {

// Safe subprocess execution using pipe + fork + execvp (NO shell, NO injection)
CommandResult run_command_impl(const std::filesystem::path& cwd,
                               const std::vector<std::string>& args,
                               int timeout_sec) {
    CommandResult result;
    if (args.empty()) return result;

    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};

    if (pipe(stdout_pipe) != 0) return result;
    if (pipe(stderr_pipe) != 0) {
        close(stdout_pipe[0]);
        close(stdout_pipe[1]);
        return result;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(stdout_pipe[0]); close(stdout_pipe[1]);
        close(stderr_pipe[0]); close(stderr_pipe[1]);
        return result;
    }

    if (pid == 0) {
        // Child process: isolate process group so timeout kills all descendants
        setpgid(0, 0);
        // Prevent git from hanging on interactive credential prompts
        setenv("GIT_TERMINAL_PROMPT", "0", 1);

        // Redirect stdout/stderr to pipes
        dup2(stdout_pipe[1], STDOUT_FILENO);
        dup2(stderr_pipe[1], STDERR_FILENO);
        close(stdout_pipe[0]); close(stdout_pipe[1]);
        close(stderr_pipe[0]); close(stderr_pipe[1]);

        // Change to working directory
        if (!cwd.empty()) {
            if (chdir(cwd.c_str()) != 0) {
                _exit(127);
            }
        }

        // Build argv for execvp
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& arg : args) {
            argv.push_back(const_cast<char*>(arg.c_str()));
        }
        argv.push_back(nullptr);

        execvp(argv[0], argv.data());
        _exit(127);  // execvp failed
    }

    // Parent process
    setpgid(pid, pid);
    close(stdout_pipe[1]);
    close(stderr_pipe[1]);

    // Set pipes to non-blocking to avoid deadlock (preserve existing flags)
    auto set_nb = [](int fd) {
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    };
    set_nb(stdout_pipe[0]);
    set_nb(stderr_pipe[0]);

    std::array<char, 4096> buf;
    bool stdout_open = true;
    bool stderr_open = true;
    bool timed_out = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);

    while (stdout_open || stderr_open) {
        if (std::chrono::steady_clock::now() >= deadline) {
            timed_out = true;
            kill(-pid, SIGTERM);
            usleep(50000);
            kill(-pid, SIGKILL);
            break;
        }

        struct pollfd pfds[2];
        int nfds = 0;
        int out_idx = -1, err_idx = -1;
        if (stdout_open) {
            out_idx = nfds;
            pfds[nfds++] = {stdout_pipe[0], POLLIN, 0};
        }
        if (stderr_open) {
            err_idx = nfds;
            pfds[nfds++] = {stderr_pipe[0], POLLIN, 0};
        }

        int pr = poll(pfds, nfds, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        auto drain_fd = [&](int fd, bool& open_flag, std::string& dest) {
            while (open_flag) {
                ssize_t n = read(fd, buf.data(), buf.size());
                if (n > 0) {
                    dest.append(buf.data(), static_cast<size_t>(n));
                } else if (n == 0) {
                    open_flag = false;
                    close(fd);
                } else {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    open_flag = false;
                    close(fd);
                }
            }
        };

        if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            drain_fd(stdout_pipe[0], stdout_open, result.stdout_str);
        }
        if (err_idx >= 0 && (pfds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            drain_fd(stderr_pipe[0], stderr_open, result.stderr_str);
        }
    }

    if (stdout_open) close(stdout_pipe[0]);
    if (stderr_open) close(stderr_pipe[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (timed_out) {
        result.exit_code = 124;
        if (!result.stderr_str.empty()) result.stderr_str += "\n";
        result.stderr_str += args.front() + " command timed out";
    } else if (WIFEXITED(status)) {
        result.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        result.exit_code = 128 + WTERMSIG(status);
    }
    return result;
}

// Trim whitespace from both ends
std::string trim(std::string_view s) {
    size_t start = 0;
    size_t end = s.size();
    while (start < end && (s[start] == ' ' || s[start] == '\t' || s[start] == '\n' || s[start] == '\r')) ++start;
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\n' || s[end - 1] == '\r')) --end;
    return std::string(s.substr(start, end - start));
}

std::vector<std::string> split_lines(const std::string& s) {
    std::vector<std::string> lines;
    std::stringstream ss(s);
    std::string line;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

}  // namespace

CommandResult run_command(const std::filesystem::path& cwd,
                          const std::vector<std::string>& args,
                          int timeout_sec) {
    return run_command_impl(cwd, args, timeout_sec);
}

bool is_repo(const std::filesystem::path& dir) {
    auto result = run_command(dir, {"git", "rev-parse", "--is-inside-work-tree"});
    return result.exit_code == 0 && trim(result.stdout_str) == "true";
}

std::optional<std::filesystem::path> repo_root(const std::filesystem::path& dir) {
    auto result = run_command(dir, {"git", "rev-parse", "--show-toplevel"});
    if (result.exit_code != 0) return std::nullopt;
    std::string root = trim(result.stdout_str);
    if (root.empty()) return std::nullopt;
    return std::filesystem::path(root);
}

std::string current_branch(const std::filesystem::path& dir) {
    auto result = run_command(dir, {"git", "rev-parse", "--abbrev-ref", "HEAD"});
    if (result.exit_code != 0) return "";
    return trim(result.stdout_str);
}

Result<GitStatus> status(const std::filesystem::path& dir) {
    GitStatus st;

    auto root = repo_root(dir);
    if (!root) {
        st.is_repo = false;
        return Result<GitStatus>::success(std::move(st));
    }
    st.is_repo = true;
    st.root = *root;

    // Parse git status --porcelain=v1 -b
    auto status_result = run_command(dir, {"git", "status", "--porcelain=v1", "-b"});
    if (status_result.exit_code != 0) {
        return Result<GitStatus>::failure("git status failed: " + status_result.stderr_str);
    }

    auto lines = split_lines(status_result.stdout_str);
    for (const auto& line : lines) {
        if (line.empty()) continue;
        if (line.rfind("## ", 0) == 0) {
            // Branch header: ## branch...upstream [ahead N, behind M]
            std::string header = line.substr(3);
            size_t ellipse = header.find("...");
            if (ellipse != std::string::npos) {
                st.branch = header.substr(0, ellipse);
                std::string rest = header.substr(ellipse + 3);
                size_t bracket = rest.find('[');
                if (bracket != std::string::npos) {
                    st.upstream = rest.substr(0, bracket);
                    std::string ab = rest.substr(bracket + 1);
                    size_t close = ab.find(']');
                    if (close != std::string::npos) ab = ab.substr(0, close);
                    // Parse "ahead N, behind M"
                    size_t ahead_pos = ab.find("ahead ");
                    if (ahead_pos != std::string::npos) {
                        st.ahead = std::atoi(ab.c_str() + ahead_pos + 6);
                    }
                    size_t behind_pos = ab.find("behind ");
                    if (behind_pos != std::string::npos) {
                        st.behind = std::atoi(ab.c_str() + behind_pos + 7);
                    }
                } else {
                    st.upstream = rest;
                }
            } else {
                // No upstream
                size_t bracket = header.find('[');
                if (bracket != std::string::npos) {
                    st.branch = header.substr(0, bracket);
                } else {
                    st.branch = header;
                }
            }
            // Handle "No commits yet on" and "HEAD (no branch)"
            if (st.branch.rfind("No commits yet on ", 0) == 0) {
                st.branch = st.branch.substr(18);
            }
            if (st.branch == "HEAD (no branch)") {
                st.branch = "(detached)";
            }
            continue;
        }

        // File entry: XY path
        if (line.size() < 4) continue;
        GitFileChange change;
        change.index_status = line[0];
        change.worktree_status = line[1];
        change.untracked = (line[0] == '?' && line[1] == '?');
        change.path = line.substr(3);

        // Handle rename: "orig -> new"
        size_t arrow = change.path.find(" -> ");
        if (arrow != std::string::npos) {
            change.path = change.path.substr(arrow + 4);
        }
        st.files.push_back(std::move(change));
    }

    // Parse git diff --numstat for additions/deletions
    auto numstat_result = run_command(dir, {"git", "diff", "--numstat"});
    if (numstat_result.exit_code == 0) {
        for (const auto& line : split_lines(numstat_result.stdout_str)) {
            if (line.empty()) continue;
            std::stringstream ss(line);
            std::string add_str, del_str, path;
            if (std::getline(ss, add_str, '\t') && std::getline(ss, del_str, '\t') && std::getline(ss, path)) {
                int add = (add_str == "-") ? 0 : std::atoi(add_str.c_str());
                int del = (del_str == "-") ? 0 : std::atoi(del_str.c_str());
                for (auto& f : st.files) {
                    if (f.path == path) {
                        f.additions = add;
                        f.deletions = del;
                        break;
                    }
                }
            }
        }
    }

    // Also check staged changes
    auto cached_result = run_command(dir, {"git", "diff", "--cached", "--numstat"});
    if (cached_result.exit_code == 0) {
        for (const auto& line : split_lines(cached_result.stdout_str)) {
            if (line.empty()) continue;
            std::stringstream ss(line);
            std::string add_str, del_str, path;
            if (std::getline(ss, add_str, '\t') && std::getline(ss, del_str, '\t') && std::getline(ss, path)) {
                int add = (add_str == "-") ? 0 : std::atoi(add_str.c_str());
                int del = (del_str == "-") ? 0 : std::atoi(del_str.c_str());
                for (auto& f : st.files) {
                    if (f.path == path) {
                        f.additions += add;
                        f.deletions += del;
                        break;
                    }
                }
            }
        }
    }

    return Result<GitStatus>::success(std::move(st));
}

Result<std::string> diff(const std::filesystem::path& dir,
                         std::optional<std::string_view> file_path,
                         bool staged) {
    std::vector<std::string> args = {"git", "diff"};
    if (staged) args.push_back("--cached");
    if (file_path) {
        args.push_back("--");
        args.push_back(std::string(*file_path));
    }
    auto result = run_command(dir, args);
    if (result.exit_code != 0) {
        return Result<std::string>::failure("git diff failed: " + result.stderr_str);
    }
    return Result<std::string>::success(std::move(result.stdout_str));
}

Result<std::vector<GitCommitInfo>> log(const std::filesystem::path& dir, size_t limit) {
    std::vector<GitCommitInfo> commits;

    // Use a format that's easy to parse: hash|short_hash|author|relative_time|subject
    std::string limit_str = std::to_string(limit);
    auto result = run_command(dir, {
        "git", "log",
        "--format=%H|%h|%an|%ar|%s",
        "-n", limit_str
    });

    if (result.exit_code != 0) {
        return Result<std::vector<GitCommitInfo>>::failure("git log failed: " + result.stderr_str);
    }

    for (const auto& line : split_lines(result.stdout_str)) {
        if (line.empty()) continue;
        GitCommitInfo info;
        size_t p1 = line.find('|');
        if (p1 == std::string::npos) continue;
        size_t p2 = line.find('|', p1 + 1);
        if (p2 == std::string::npos) continue;
        size_t p3 = line.find('|', p2 + 1);
        if (p3 == std::string::npos) continue;
        size_t p4 = line.find('|', p3 + 1);
        if (p4 == std::string::npos) continue;

        info.hash = line.substr(0, p1);
        info.short_hash = line.substr(p1 + 1, p2 - p1 - 1);
        info.author = line.substr(p2 + 1, p3 - p2 - 1);
        info.relative_time = line.substr(p3 + 1, p4 - p3 - 1);
        info.subject = line.substr(p4 + 1);
        commits.push_back(std::move(info));
    }

    return Result<std::vector<GitCommitInfo>>::success(std::move(commits));
}

Result<std::vector<std::string>> branches(const std::filesystem::path& dir) {
    std::vector<std::string> result_branches;
    auto result = run_command(dir, {"git", "branch", "--format=%(refname:short)"});
    if (result.exit_code != 0) {
        return Result<std::vector<std::string>>::failure("git branch failed: " + result.stderr_str);
    }
    for (const auto& line : split_lines(result.stdout_str)) {
        std::string b = trim(line);
        if (!b.empty()) result_branches.push_back(std::move(b));
    }
    return Result<std::vector<std::string>>::success(std::move(result_branches));
}

Result<void> stage_all(const std::filesystem::path& dir) {
    auto result = run_command(dir, {"git", "add", "-A"});
    if (result.exit_code != 0) {
        return Result<void>::failure("git add failed: " + result.stderr_str);
    }
    return Result<void>::success();
}

Result<void> stage_file(const std::filesystem::path& dir, std::string_view file_path) {
    auto result = run_command(dir, {"git", "add", "--", std::string(file_path)});
    if (result.exit_code != 0) {
        return Result<void>::failure("git add failed: " + result.stderr_str);
    }
    return Result<void>::success();
}

Result<void> unstage_file(const std::filesystem::path& dir, std::string_view file_path) {
    auto result = run_command(dir, {"git", "reset", "HEAD", "--", std::string(file_path)});
    if (result.exit_code != 0) {
        // Fallback for unborn HEAD (no commits yet).
        auto fb = run_command(dir, {"git", "rm", "--cached", "--", std::string(file_path)});
        if (fb.exit_code != 0) {
            return Result<void>::failure("git unstage failed: " + result.stderr_str);
        }
    }
    return Result<void>::success();
}

Result<std::string> commit(const std::filesystem::path& dir, std::string_view message) {
    auto result = run_command(dir, {"git", "commit", "-m", std::string(message)});
    if (result.exit_code != 0) {
        return Result<std::string>::failure("git commit failed: " + result.stderr_str);
    }
    // Return the commit hash
    auto hash_result = run_command(dir, {"git", "rev-parse", "HEAD"});
    if (hash_result.exit_code == 0) {
        return Result<std::string>::success(trim(hash_result.stdout_str));
    }
    return Result<std::string>::success(trim(result.stdout_str));
}

Result<std::string> push(const std::filesystem::path& dir) {
    const std::string branch = current_branch(dir);
    if (branch.empty() || branch == "HEAD") {
        return Result<std::string>::failure("git push failed: check out a branch first");
    }
    // A branch cut from origin/main tracks main; plain `git push` refuses that too.
    const std::string merge = trim(run_command(dir, {"git", "config", "branch." + branch + ".merge"}).stdout_str);
    std::vector<std::string> args = {"git", "push"};
    if (merge != "refs/heads/" + branch) {
        std::string remote = trim(run_command(dir, {"git", "config", "branch." + branch + ".remote"}).stdout_str);
        if (remote.empty() || remote == ".") {
            const auto remotes = split_lines(run_command(dir, {"git", "remote"}).stdout_str);
            if (remotes.empty()) return Result<std::string>::failure("git push failed: this repository has no remote");
            remote = std::find(remotes.begin(), remotes.end(), "origin") != remotes.end() ? "origin" : remotes.front();
        }
        args.insert(args.end(), {"-u", remote, "HEAD"});
    }
    auto result = run_command(dir, args, 300);
    if (result.exit_code != 0) {
        return Result<std::string>::failure("git push failed: " + result.stderr_str);
    }
    return Result<std::string>::success(std::move(result.stdout_str));
}

bool has_remote(const std::filesystem::path& dir) {
    return !trim(run_command(dir, {"git", "remote"}).stdout_str).empty();
}

std::string default_branch(const std::filesystem::path& dir) {
    const std::string head = trim(run_command(dir, {"git", "symbolic-ref", "--short", "refs/remotes/origin/HEAD"}).stdout_str);
    if (head.rfind("origin/", 0) == 0) return head.substr(7);
    for (const char* name : {"main", "master"}) {
        if (run_command(dir, {"git", "rev-parse", "--verify", "-q", std::string("refs/heads/") + name}).exit_code == 0) return name;
    }
    return "main";
}

std::string branch_name_for(const std::filesystem::path& dir, std::string_view message) {
    std::string base;
    for (const char c : message.substr(0, message.find('\n'))) {
        if (base.size() >= 40) break;
        if (std::isalnum(static_cast<unsigned char>(c))) base += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        else if (!base.empty() && base.back() != '-') base += '-';
    }
    while (!base.empty() && base.back() == '-') base.pop_back();
    // Japanese titles leave only a stray word or nothing.
    if (base.size() < 6) {
        char stamp[32];
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_r(&now, &local);
        std::strftime(stamp, sizeof stamp, "change-%m%d-%H%M", &local);
        base = stamp;
    }
    std::string name = base;
    for (int n = 2; run_command(dir, {"git", "rev-parse", "--verify", "-q", "refs/heads/" + name}).exit_code == 0; ++n) {
        name = base + "-" + std::to_string(n);
    }
    return name;
}

namespace {
CommandResult run_gh(const std::filesystem::path& dir, std::vector<std::string> args, const CommandRunner& runner) {
    args.insert(args.begin(), "gh");
    auto result = runner ? runner(dir, args, 60) : run_command(dir, args, 60);
    if (result.exit_code == 127 && result.stderr_str.empty()) {
        result.stderr_str = "install the GitHub CLI (gh) and run `gh auth login`";
    }
    return result;
}
}  // namespace

Result<std::optional<PullRequest>> find_pull_request(const std::filesystem::path& dir, const std::string& branch,
                                                     const CommandRunner& runner) {
    using Out = Result<std::optional<PullRequest>>;
    const auto res = run_gh(dir, {"pr", "list", "--head", branch, "--state", "open", "--limit", "1",
                                  "--json", "number,title,url"}, runner);
    if (res.exit_code != 0) return Out::failure("gh pr list failed: " + trim(res.stderr_str));
    const auto list = Json::parse(res.stdout_str);
    if (!list || !list->is_array()) return Out::failure("gh returned an unreadable list");
    if (list->as_array().empty()) return Out::success(std::nullopt);
    const Json& row = list->as_array().front();
    return Out::success(PullRequest{static_cast<int>(row.get_int("number")), row.get_str("url"), row.get_str("title")});
}

Result<PullRequest> open_pull_request(const std::filesystem::path& dir, const CommandRunner& runner) {
    using Out = Result<PullRequest>;
    const std::string branch = current_branch(dir);
    const std::string base = default_branch(dir);
    if (branch == base) return Out::failure("a pull request needs its own branch, not " + base);

    if (auto pushed = push(dir); !pushed.ok) return Out::failure(pushed.err);
    auto existing = find_pull_request(dir, branch, runner);
    if (!existing.ok) return Out::failure(existing.err);
    if (existing.value()) return Out::success(std::move(*existing.value()));

    // One commit names the request by itself; several are listed under the first.
    std::string range = "refs/remotes/origin/" + base;
    if (run_command(dir, {"git", "rev-parse", "--verify", "-q", range}).exit_code != 0) range = "refs/heads/" + base;
    const auto subjects = split_lines(run_command(dir, {"git", "log", "--reverse", "--format=%s", range + "..HEAD"}).stdout_str);
    if (subjects.empty()) return Out::failure("nothing to propose: " + branch + " has no commits that " + base + " lacks");
    std::string body;
    if (subjects.size() == 1) {
        body = trim(run_command(dir, {"git", "log", "-1", "--format=%b"}).stdout_str);
    } else {
        for (const auto& subject : subjects) body += "- " + subject + "\n";
    }
    const auto res = run_gh(dir, {"pr", "create", "--base", base, "--head", branch, "--title", subjects.front(), "--body", body}, runner);
    if (res.exit_code != 0) return Out::failure("gh pr create failed: " + trim(res.stderr_str));
    PullRequest pr;
    pr.title = subjects.front();
    for (const auto& line : split_lines(res.stdout_str)) {
        if (line.rfind("https://", 0) == 0) pr.url = trim(line);
    }
    if (const size_t slash = pr.url.rfind('/'); slash != std::string::npos) pr.number = std::atoi(pr.url.c_str() + slash + 1);
    return Out::success(std::move(pr));
}

Result<std::string> pull(const std::filesystem::path& dir) {
    auto result = run_command(dir, {"git", "pull", "--ff-only"});
    if (result.exit_code != 0) {
        return Result<std::string>::failure("git pull failed: " + result.stderr_str);
    }
    return Result<std::string>::success(std::move(result.stdout_str));
}

Result<void> checkout(const std::filesystem::path& dir, std::string_view branch, bool create) {
    std::vector<std::string> args = {"git", "checkout"};
    if (create) args.push_back("-b");
    args.push_back(std::string(branch));
    auto result = run_command(dir, args);
    if (result.exit_code != 0) {
        return Result<void>::failure("git checkout failed: " + result.stderr_str);
    }
    return Result<void>::success();
}

Result<int> restore_files(const std::filesystem::path& dir, const std::vector<std::string>& paths) {
    if (!is_repo(dir)) {
        return Result<int>::failure("Not a git repository");
    }
    std::vector<std::string> tracked;
    tracked.reserve(paths.size());
    for (const auto& p : paths) {
        if (p.empty()) continue;
        auto check = run_command(dir, {"git", "ls-files", "--error-unmatch", "--", p});
        if (check.exit_code == 0) {
            tracked.push_back(p);
        }
    }
    if (tracked.empty()) {
        return Result<int>::success(0);
    }
    std::vector<std::string> args = {"git", "checkout", "--"};
    for (const auto& p : tracked) args.push_back(p);
    auto result = run_command(dir, args);
    if (result.exit_code != 0) {
        return Result<int>::failure("git checkout failed: " + result.stderr_str);
    }
    return Result<int>::success(static_cast<int>(tracked.size()));
}

Result<std::vector<WorktreeInfo>> list_worktrees(const std::filesystem::path& repo) {
    std::vector<WorktreeInfo> worktrees;
    auto result = run_command(repo, {"git", "worktree", "list", "--porcelain"});
    if (result.exit_code != 0) {
        return Result<std::vector<WorktreeInfo>>::failure("git worktree list failed: " + result.stderr_str);
    }

    WorktreeInfo current;
    bool has_current = false;
    for (const auto& line : split_lines(result.stdout_str)) {
        if (line.empty()) {
            if (has_current) {
                worktrees.push_back(std::move(current));
                current = WorktreeInfo{};
                has_current = false;
            }
            continue;
        }
        has_current = true;
        if (line.rfind("worktree ", 0) == 0) {
            current.path = line.substr(9);
        } else if (line.rfind("HEAD ", 0) == 0) {
            current.head = line.substr(5);
        } else if (line.rfind("branch ", 0) == 0) {
            std::string ref = line.substr(7);
            // refs/heads/main -> main
            if (ref.rfind("refs/heads/", 0) == 0) {
                current.branch = ref.substr(11);
            } else {
                current.branch = ref;
            }
        } else if (line == "bare") {
            current.bare = true;
        } else if (line == "detached") {
            current.detached = true;
        }
    }
    if (has_current) {
        worktrees.push_back(std::move(current));
    }

    return Result<std::vector<WorktreeInfo>>::success(std::move(worktrees));
}

Result<WorktreeInfo> create_worktree(const std::filesystem::path& repo,
                                      const std::string& name,
                                      const std::filesystem::path& base_dir) {
    std::filesystem::path wt_path = base_dir.empty()
        ? repo.parent_path() / name
        : base_dir / name;

    auto result = run_command(repo, {"git", "worktree", "add", "-b", name, wt_path.string()});
    if (result.exit_code != 0) {
        // Try without -b if branch already exists
        result = run_command(repo, {"git", "worktree", "add", wt_path.string(), name});
        if (result.exit_code != 0) {
            return Result<WorktreeInfo>::failure("git worktree add failed: " + result.stderr_str);
        }
    }

    WorktreeInfo info;
    info.path = wt_path;
    info.branch = name;
    // Get the HEAD hash
    auto head_result = run_command(wt_path, {"git", "rev-parse", "HEAD"});
    if (head_result.exit_code == 0) {
        info.head = trim(head_result.stdout_str);
    }
    return Result<WorktreeInfo>::success(std::move(info));
}

Result<WorktreeInfo> create_worktree_ex(const std::filesystem::path& repo,
                                        const WorktreeCreateOptions& opts) {
    if (opts.branch.empty()) {
        return Result<WorktreeInfo>::failure("worktree branch name is required");
    }
    std::string safe_dir = opts.branch;
    for (char& c : safe_dir) {
        if (c == '/' || c == '\\' || c == ' ' || c == ':') c = '-';
    }
    std::filesystem::path root = opts.base_dir.empty()
        ? (repo / ".greencode" / "worktrees")
        : opts.base_dir;
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    std::filesystem::path wt_path = root / safe_dir;

    std::vector<std::string> args = {"git", "worktree", "add"};
    if (opts.create_branch) {
        args.push_back("-b");
        args.push_back(opts.branch);
        args.push_back(wt_path.string());
        if (!opts.base_ref.empty()) args.push_back(opts.base_ref);
    } else {
        args.push_back(wt_path.string());
        args.push_back(opts.branch);
    }
    auto result = run_command(repo, args);
    if (result.exit_code != 0 && opts.create_branch) {
        // Fallback when branch already exists
        result = run_command(repo, {"git", "worktree", "add", wt_path.string(), opts.branch});
    }
    if (result.exit_code != 0) {
        return Result<WorktreeInfo>::failure("git worktree add failed: " + result.stderr_str);
    }

    WorktreeInfo info;
    info.path = wt_path;
    info.branch = opts.branch;
    auto head_result = run_command(wt_path, {"git", "rev-parse", "HEAD"});
    if (head_result.exit_code == 0) info.head = trim(head_result.stdout_str);
    return Result<WorktreeInfo>::success(std::move(info));
}

Result<void> remove_worktree(const std::filesystem::path& repo,
                             const std::filesystem::path& worktree_path,
                             bool force) {
    std::vector<std::string> args = {"git", "worktree", "remove"};
    if (force) args.push_back("--force");
    args.push_back(worktree_path.string());
    auto result = run_command(repo, args);
    if (result.exit_code != 0) {
        return Result<void>::failure("git worktree remove failed: " + result.stderr_str);
    }
    return Result<void>::success();
}

Result<void> prune_worktrees(const std::filesystem::path& repo) {
    auto result = run_command(repo, {"git", "worktree", "prune"});
    if (result.exit_code != 0) {
        return Result<void>::failure("git worktree prune failed: " + result.stderr_str);
    }
    return Result<void>::success();
}

Result<std::string> diff_range(const std::filesystem::path& dir,
                               std::string_view base_ref,
                               std::string_view head_ref) {
    std::string range = std::string(base_ref) + "..." + std::string(head_ref.empty() ? "HEAD" : head_ref);
    auto result = run_command(dir, {"git", "diff", range});
    if (result.exit_code != 0) {
        return Result<std::string>::failure("git diff range failed: " + result.stderr_str);
    }
    return Result<std::string>::success(std::move(result.stdout_str));
}

Result<MergeResult> merge_branch(const std::filesystem::path& dir,
                                 std::string_view source_branch,
                                 bool squash,
                                 std::string_view message) {
    if (source_branch.empty()) {
        return Result<MergeResult>::failure("source_branch is empty");
    }
    std::vector<std::string> args = {"git", "merge"};
    if (squash) {
        args.push_back("--squash");
    } else {
        args.push_back("--no-edit");
        if (!message.empty()) {
            args.push_back("-m");
            args.push_back(std::string(message));
        }
    }
    args.push_back(std::string(source_branch));

    auto res = run_command(dir, args);
    MergeResult out;
    out.output = res.stdout_str + (res.stderr_str.empty() ? "" : ("\n" + res.stderr_str));
    if (res.exit_code != 0) {
        if (out.output.find("CONFLICT") != std::string::npos ||
            out.output.find("Automatic merge failed") != std::string::npos) {
            out.had_conflicts = true;
            // Abort partial merge cleanly so repo stays usable
            (void)run_command(dir, {"git", "merge", "--abort"});
            return Result<MergeResult>::success(std::move(out));
        }
        return Result<MergeResult>::failure("git merge failed: " + out.output);
    }
    if (squash) {
        std::string msg = message.empty() ? ("Merge " + std::string(source_branch)) : std::string(message);
        auto cres = commit(dir, msg);
        if (!cres) return Result<MergeResult>::failure(cres.err);
        out.commit_hash = cres.value();
    } else {
        auto hres = run_command(dir, {"git", "rev-parse", "HEAD"});
        if (hres.exit_code == 0) out.commit_hash = trim(hres.stdout_str);
    }
    out.merged = true;
    return Result<MergeResult>::success(std::move(out));
}

Result<void> delete_branch(const std::filesystem::path& dir, std::string_view branch, bool force) {
    auto res = run_command(dir, {"git", "branch", force ? "-D" : "-d", std::string(branch)});
    if (res.exit_code != 0) {
        return Result<void>::failure("git branch delete failed: " + res.stderr_str);
    }
    return Result<void>::success();
}

}  // namespace greencode::git
