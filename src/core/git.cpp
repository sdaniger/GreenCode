#include "greencode/core/git.hpp"

#include <array>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace greencode::git {

namespace {

struct SubprocessResult {
    int exit_code = -1;
    std::string stdout_str;
    std::string stderr_str;
};

// Safe subprocess execution using pipe + fork + execvp (NO shell, NO injection)
SubprocessResult run_command(const std::filesystem::path& cwd,
                             const std::vector<std::string>& args) {
    SubprocessResult result;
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
        // Child process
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
    close(stdout_pipe[1]);
    close(stderr_pipe[1]);

    // Read stdout and stderr
    std::array<char, 4096> buf;
    ssize_t n;

    // Set pipes to non-blocking to avoid deadlock
    fcntl(stdout_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(stderr_pipe[0], F_SETFL, O_NONBLOCK);

    bool stdout_open = true;
    bool stderr_open = true;

    while (stdout_open || stderr_open) {
        bool any_read = false;

        if (stdout_open) {
            n = read(stdout_pipe[0], buf.data(), buf.size());
            if (n > 0) {
                result.stdout_str.append(buf.data(), static_cast<size_t>(n));
                any_read = true;
            } else if (n == 0) {
                stdout_open = false;
                close(stdout_pipe[0]);
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                stdout_open = false;
                close(stdout_pipe[0]);
            }
        }

        if (stderr_open) {
            n = read(stderr_pipe[0], buf.data(), buf.size());
            if (n > 0) {
                result.stderr_str.append(buf.data(), static_cast<size_t>(n));
                any_read = true;
            } else if (n == 0) {
                stderr_open = false;
                close(stderr_pipe[0]);
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                stderr_open = false;
                close(stderr_pipe[0]);
            }
        }

        if (!any_read && (stdout_open || stderr_open)) {
            // Check if child has exited
            int status;
            pid_t ret = waitpid(pid, &status, WNOHANG);
            if (ret == pid) {
                // Child exited; drain remaining data
                while (stdout_open) {
                    n = read(stdout_pipe[0], buf.data(), buf.size());
                    if (n > 0) result.stdout_str.append(buf.data(), static_cast<size_t>(n));
                    else { stdout_open = false; close(stdout_pipe[0]); }
                }
                while (stderr_open) {
                    n = read(stderr_pipe[0], buf.data(), buf.size());
                    if (n > 0) result.stderr_str.append(buf.data(), static_cast<size_t>(n));
                    else { stderr_open = false; close(stderr_pipe[0]); }
                }
                if (WIFEXITED(status)) {
                    result.exit_code = WEXITSTATUS(status);
                } else if (WIFSIGNALED(status)) {
                    result.exit_code = 128 + WTERMSIG(status);
                }
                return result;
            }
            // Small sleep to avoid busy-waiting
            usleep(1000);
        }
    }

    // Both pipes closed; wait for child
    int status;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status)) {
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
    auto result = run_command(dir, {"git", "push"});
    if (result.exit_code != 0) {
        return Result<std::string>::failure("git push failed: " + result.stderr_str);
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

}  // namespace greencode::git
