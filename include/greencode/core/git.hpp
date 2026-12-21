#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/types.hpp"

namespace greencode::git {

// Small injectable process boundary shared by git and features that drive other
// CLIs (for example `gh` for PR watches). The default implementation uses
// fork+execvp directly, never a shell. Tests can supply a CommandRunner to the
// feature API instead of putting a fake executable on PATH.
struct CommandResult {
    int exit_code = -1;
    std::string stdout_str;
    std::string stderr_str;
};

using CommandRunner = std::function<CommandResult(const std::filesystem::path& cwd,
                                                  const std::vector<std::string>& args,
                                                  int timeout_sec)>;

CommandResult run_command(const std::filesystem::path& cwd,
                          const std::vector<std::string>& args,
                          int timeout_sec = 60);

struct GitFileChange {
    std::string path;
    char index_status = ' ';
    char worktree_status = ' ';
    int additions = 0;
    int deletions = 0;
    bool untracked = false;
};

struct GitStatus {
    bool is_repo = false;
    std::filesystem::path root;
    std::string branch;
    std::string upstream;
    int ahead = 0;
    int behind = 0;
    std::vector<GitFileChange> files;
};

struct PullRequest {
    int number = 0;
    std::string url;
    std::string title;
};

struct GitCommitInfo {
    std::string hash;
    std::string short_hash;
    std::string author;
    std::string relative_time;
    std::string subject;
};

struct WorktreeInfo {
    std::filesystem::path path;
    std::string branch;
    std::string head;
    bool bare = false;
    bool detached = false;
};

bool is_repo(const std::filesystem::path& dir);
std::optional<std::filesystem::path> repo_root(const std::filesystem::path& dir);
std::string current_branch(const std::filesystem::path& dir);

Result<GitStatus> status(const std::filesystem::path& dir);
Result<std::string> diff(const std::filesystem::path& dir, std::optional<std::string_view> file_path = std::nullopt, bool staged = false);
Result<std::vector<GitCommitInfo>> log(const std::filesystem::path& dir, size_t limit = 30);
Result<std::vector<std::string>> branches(const std::filesystem::path& dir);

Result<void> stage_all(const std::filesystem::path& dir);
Result<void> stage_file(const std::filesystem::path& dir, std::string_view file_path);
Result<void> unstage_file(const std::filesystem::path& dir, std::string_view file_path);
Result<std::string> commit(const std::filesystem::path& dir, std::string_view message);
// Pushes the current branch, setting an upstream of the same name when it has none.
Result<std::string> push(const std::filesystem::path& dir);
bool has_remote(const std::filesystem::path& dir);
// Branch that pull requests go to: the remote's HEAD, else main or master.
std::string default_branch(const std::filesystem::path& dir);
// Unused branch name made from a commit message.
std::string branch_name_for(const std::filesystem::path& dir, std::string_view message);
// Open pull request of `branch`, if there is one. `runner` runs `gh`.
Result<std::optional<PullRequest>> find_pull_request(const std::filesystem::path& dir, const std::string& branch,
                                                     const CommandRunner& runner = {});
// Pushes the current branch and returns its open pull request, creating it if needed.
Result<PullRequest> open_pull_request(const std::filesystem::path& dir, const CommandRunner& runner = {});
Result<std::string> pull(const std::filesystem::path& dir);
Result<void> checkout(const std::filesystem::path& dir, std::string_view branch, bool create = false);
Result<int> restore_files(const std::filesystem::path& dir, const std::vector<std::string>& paths);

struct WorktreeCreateOptions {
    std::string branch;
    std::string base_ref = "HEAD";
    std::filesystem::path base_dir;
    bool create_branch = true;
};

struct MergeResult {
    bool merged = false;
    bool had_conflicts = false;
    std::string commit_hash;
    std::string output;
};

Result<std::vector<WorktreeInfo>> list_worktrees(const std::filesystem::path& repo);
Result<WorktreeInfo> create_worktree(const std::filesystem::path& repo, const std::string& name, const std::filesystem::path& base_dir = {});
Result<WorktreeInfo> create_worktree_ex(const std::filesystem::path& repo, const WorktreeCreateOptions& opts);
Result<void> remove_worktree(const std::filesystem::path& repo, const std::filesystem::path& worktree_path, bool force = false);
Result<void> prune_worktrees(const std::filesystem::path& repo);

Result<std::string> diff_range(const std::filesystem::path& dir, std::string_view base_ref, std::string_view head_ref = "HEAD");
Result<MergeResult> merge_branch(const std::filesystem::path& dir, std::string_view source_branch, bool squash = false, std::string_view message = {});
Result<void> delete_branch(const std::filesystem::path& dir, std::string_view branch, bool force = false);

}  // namespace greencode::git
