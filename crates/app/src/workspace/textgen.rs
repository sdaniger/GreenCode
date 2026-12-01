//! Automatic thread names, commit messages, PR descriptions and worktree branch names.
//! All of it is off until a text generation model is chosen; failures fall back to the old behavior.

use super::*;
use std::path::Path;

fn git(cwd: &Path, args: &[&str], stdin: Option<&str>) -> Result<String, String> {
    use std::io::Write;
    let mut child = std::process::Command::new("git")
        // No terminal to answer a credential prompt from the app; fail instead of hanging.
        .env("GIT_TERMINAL_PROMPT", "0")
        .arg("-C")
        .arg(cwd)
        .args(args)
        .stdin(if stdin.is_some() { std::process::Stdio::piped() } else { std::process::Stdio::null() })
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::piped())
        .spawn()
        .map_err(|e| e.to_string())?;
    if let (Some(text), Some(mut pipe)) = (stdin, child.stdin.take()) {
        pipe.write_all(text.as_bytes()).map_err(|e| e.to_string())?;
    }
    let out = child.wait_with_output().map_err(|e| e.to_string())?;
    if !out.status.success() {
        return Err(format!("git {}: {}", args.join(" "), String::from_utf8_lossy(&out.stderr).trim()));
    }
    Ok(String::from_utf8_lossy(&out.stdout).into_owned())
}

/// Commits the staged changes (everything, when nothing is staged) with a generated message; returns `git commit`'s output.
async fn commit(cfg: &Config, model: &str, cwd: &Path) -> Result<String, String> {
    if git(cwd, &["diff", "--cached", "--quiet"], None).is_ok() {
        git(cwd, &["add", "-A"], None)?;
    }
    let diff = git(cwd, &["diff", "--cached"], None)?;
    if diff.trim().is_empty() {
        return Err("コミットする変更がありません".into());
    }
    let message = greencode_core::textgen::commit_message(cfg, model, &diff).await.map_err(|e| format!("{e:#}"))?;
    git(cwd, &["commit", "-F", "-"], Some(&message))
}

/// [`commit`], then `git push -u origin HEAD`; a failed push still reports the commit it made.
async fn commit_push(cfg: &Config, model: &str, cwd: &Path) -> Result<String, String> {
    let out = commit(cfg, model, cwd).await?;
    match git(cwd, &["push", "-u", "origin", "HEAD"], None) {
        Ok(_) => Ok(format!("{}\norigin にプッシュしました", out.trim_end())),
        Err(e) => Err(format!("{}\nコミットしましたが、プッシュに失敗しました: {e}", out.trim_end())),
    }
}

#[derive(Clone, Copy, PartialEq)]
pub(super) enum GitText {
    Commit,
    CommitPush,
    PullRequest,
}

/// Opens a pull request for the current branch with a generated title and body; returns `gh`'s output (the URL).
async fn pull_request(cfg: &Config, model: &str, cwd: &Path) -> Result<String, String> {
    let base = git(cwd, &["symbolic-ref", "--short", "refs/remotes/origin/HEAD"], None)
        .map(|s| s.trim().to_string())
        .unwrap_or_else(|_| "origin/main".into());
    let log = git(cwd, &["log", "--oneline", &format!("{base}..HEAD")], None)?;
    let diff = git(cwd, &["diff", &format!("{base}...HEAD")], None)?;
    if log.trim().is_empty() {
        return Err("ベースブランチとの差分がありません".into());
    }
    let (title, body) = greencode_core::textgen::pr_text(cfg, model, &log, &diff).await.map_err(|e| format!("{e:#}"))?;
    let out = tokio::process::Command::new("gh")
        .args(["pr", "create", "--title", &title, "--body", &body])
        .current_dir(cwd)
        .stdin(std::process::Stdio::null())
        .output()
        .await
        .map_err(|e| e.to_string())?;
    let text = format!("{}{}", String::from_utf8_lossy(&out.stdout), String::from_utf8_lossy(&out.stderr));
    if out.status.success() { Ok(text) } else { Err(text) }
}

/// Renames a worktree thread's `<prefix><id>` branch after its task.
async fn rename_branch(cfg: &Config, model: &str, prefix: &str, id: &str, cwd: &Path, prompt: &str) -> Option<String> {
    let current = git(cwd, &["symbolic-ref", "--short", "HEAD"], None).ok()?;
    if current.trim() != format!("{prefix}{id}") {
        return None;
    }
    let name = greencode_core::textgen::branch_name(cfg, model, prefix, prompt).await.ok()?;
    git(cwd, &["branch", "-m", &name], None).ok()?;
    Some(name)
}

impl Workspace {
    /// The chosen text generation model, when the feature is on.
    pub(super) fn text_model(&self) -> Option<String> {
        self.ui["text_model"].as_str().filter(|m| !m.is_empty()).map(String::from)
    }

    pub(super) fn set_text_model(&mut self, model: Option<String>) {
        self.ui["text_model"] = json!(model.clone().unwrap_or_default());
        self.save_ui();
        self.notice(match model {
            Some(m) => format!("自動作成に使うモデル: {m}"),
            None => "名前と文章の自動作成をオフにしました".to_string(),
        });
    }

    /// Off → each model of the picker in turn → off.
    pub(super) fn cycle_text_model(&mut self) {
        let models = self.models();
        let next = match self.text_model() {
            None => models.first().cloned(),
            Some(m) => models.iter().position(|x| *x == m).and_then(|i| models.get(i + 1).cloned()),
        };
        self.set_text_model(next);
    }

    pub(super) fn set_title_instructions(&mut self, text: &str) {
        self.ui["title_instructions"] = json!(text);
        self.save_ui();
        self.notice(if text.is_empty() { "タイトル生成の追加指示を消しました".to_string() } else { format!("タイトル生成の追加指示: {text}") });
    }

    /// After a thread's turn: writes its title (and names a worktree branch) with the text model.
    /// `force` regenerates from the first exchange even when the title was set before.
    pub(super) fn request_title(&mut self, ix: usize, force: bool, cx: &mut Context<Self>) {
        // No network from UI tests.
        if cfg!(test) {
            return;
        }
        let Some(model) = self.text_model() else {
            if force {
                self.notice("設定 → 入力と会話で、自動作成に使うモデルを選んでください");
            }
            return;
        };
        let t = &self.threads[ix];
        let users = t.items.iter().filter(|i| matches!(i, Item::User(_))).count();
        let first_user = t.items.iter().find_map(|i| if let Item::User(u) = i { Some(u.to_string()) } else { None });
        let answer = t.items.iter().rev().find_map(|i| if let Item::Assistant(a) = i { Some(a.clone()) } else { None });
        let (Some(user), Some(answer)) = (first_user, answer) else {
            return;
        };
        // Automatic: only the first turn, and only over the placeholder title (a `/rename` stays).
        if !force && (users != 1 || t.meta.title != user.chars().take(60).collect::<String>()) {
            return;
        }
        let (id, cwd, worktree) = (t.meta.id.clone(), t.meta.cwd.clone(), t.meta.repo.is_some());
        let previous_title = t.meta.title.clone();
        let tid = id.clone();
        let prefix = greencode_core::git::branch_prefix(self.ui["worktree_prefix"].as_str().unwrap_or("greencode/"));
        let (cfg, instructions) = (self.cfg.clone(), self.ui["title_instructions"].as_str().unwrap_or("").to_string());
        let task = self.rt.spawn(async move {
            let title = greencode_core::textgen::title(&cfg, &model, &instructions, &user, &answer).await;
            let branch = if worktree && !force { rename_branch(&cfg, &model, &prefix, &tid, &cwd, &user).await } else { None };
            (title.map_err(|e| format!("{e:#}")), branch)
        });
        cx.spawn(async move |this, cx| {
            let Ok((title, branch)) = task.await else {
                return;
            };
            let _ = this.update(cx, |this, cx| {
                let Some(t) = this.threads.iter_mut().find(|t| t.meta.id == id) else {
                    return;
                };
                match title {
                    Ok(title) if !title.is_empty() && t.meta.title == previous_title => {
                        t.meta.title = title;
                        let _ = t.save();
                    }
                    Err(e) if force => t.items.push(Item::Error(format!("タイトルを生成できません: {e}").into())),
                    _ => {}
                }
                if let Some(branch) = branch {
                    t.items.push(Item::Notice(format!("ブランチ名: {branch}").into()));
                }
                this.list.reset(this.thread().items.len());
                cx.notify();
            });
        })
        .detach();
    }

    /// Commits with a generated message (and pushes for `CommitPush`), or opens the pull request with generated text.
    pub(super) fn generate_git(&mut self, kind: GitText, cx: &mut Context<Self>) {
        if kind != GitText::PullRequest && !self.cfg.integration_opts.commit.enabled {
            self.notice("commit.enabled = false のためコミットしません".to_string());
            return;
        }
        let Some(model) = self.text_model() else {
            self.notice("設定 → 入力と会話で、自動作成に使うモデルを選んでください");
            return;
        };
        if self.git_busy {
            return;
        }
        self.git_busy = true;
        let (cfg, cwd, id) = (self.cfg.clone(), self.thread().meta.cwd.clone(), self.thread().meta.id.clone());
        self.notice(match kind {
            GitText::PullRequest => "PR のタイトルと本文を生成しています…",
            GitText::Commit => "コミットメッセージを生成しています…",
            GitText::CommitPush => "コミットメッセージを生成してコミットし、プッシュします…",
        });
        let task = self.rt.spawn(async move {
            match kind {
                GitText::PullRequest => pull_request(&cfg, &model, &cwd).await,
                GitText::Commit => commit(&cfg, &model, &cwd).await,
                GitText::CommitPush => commit_push(&cfg, &model, &cwd).await,
            }
        });
        cx.spawn(async move |this, cx| {
            let result = task.await.unwrap_or_else(|e| Err(e.to_string()));
            let _ = this.update(cx, |this, cx| {
                this.git_busy = false;
                if let Some(t) = this.threads.iter_mut().find(|t| t.meta.id == id) {
                    t.items.push(match result {
                        Ok(out) => Item::Notice(out.chars().take(6000).collect::<String>().into()),
                        Err(e) => Item::Error(e.chars().take(6000).collect::<String>().into()),
                    });
                    this.list.reset(this.threads.iter().find(|t| t.meta.id == id).map_or(0, |t| t.items.len()));
                }
                this.refresh_git(cx);
                this.refresh_diff(cx);
                cx.notify();
            });
        })
        .detach();
    }
}

#[cfg(test)]
mod tests {
    // A glob import would shadow `#[test]` with gpui's test macro.
    use super::{commit_push, git, Config};
    use greencode_core::config::ProviderCfg;
    use std::io::{Read, Write};

    /// Answers every OpenAI-style request on a loopback port with the same streamed commit message.
    fn serve(reply: &'static str) -> String {
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let base = format!("http://{}", listener.local_addr().unwrap());
        std::thread::spawn(move || {
            for mut stream in listener.incoming().flatten() {
                let mut data = Vec::new();
                let mut buf = [0; 4096];
                loop {
                    let n = stream.read(&mut buf).unwrap();
                    if n == 0 { break }
                    data.extend_from_slice(&buf[..n]);
                    let Some(end) = data.windows(4).position(|w| w == b"\r\n\r\n") else { continue };
                    let headers = String::from_utf8_lossy(&data[..end]).to_lowercase();
                    let length: usize = headers.lines().find_map(|l| l.strip_prefix("content-length: ")).unwrap().trim().parse().unwrap();
                    if data.len() >= end + 4 + length { break }
                }
                let chunk = serde_json::json!({"choices": [{"delta": {"content": reply}, "finish_reason": "stop"}]});
                let sse = format!("data: {chunk}\n\ndata: [DONE]\n\n");
                let _ = stream.write_all(format!("HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\ncontent-length: {}\r\nconnection: close\r\n\r\n{sse}", sse.len()).as_bytes());
            }
        });
        base
    }

    #[test]
    fn commit_push_commits_then_pushes_and_reports_a_failed_push() {
        let root = std::env::temp_dir().join(format!("greencode-commit-push-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let (repo, remote) = (root.join("repo"), root.join("remote.git"));
        std::fs::create_dir_all(&repo).unwrap();
        git(&root, &["init", "--bare", "-q", "remote.git"], None).unwrap();
        git(&repo, &["init", "-q", "-b", "main"], None).unwrap();
        git(&repo, &["config", "user.name", "Test"], None).unwrap();
        git(&repo, &["config", "user.email", "test@example.com"], None).unwrap();
        let mut cfg = Config::default();
        cfg.providers.insert("mock".into(), ProviderCfg { kind: "openai".into(), base_url: serve("Add notes"), ..Default::default() });
        let rt = tokio::runtime::Runtime::new().unwrap();

        // No remote yet: the commit stays and the error says so.
        std::fs::write(repo.join("a.txt"), "one\n").unwrap();
        let err = rt.block_on(commit_push(&cfg, "mock/m", &repo)).unwrap_err();
        assert!(err.contains("コミットしましたが、プッシュに失敗しました"), "{err}");
        assert_eq!(git(&repo, &["log", "--format=%s"], None).unwrap().trim(), "Add notes");

        git(&repo, &["remote", "add", "origin", remote.to_str().unwrap()], None).unwrap();
        std::fs::write(repo.join("b.txt"), "two\n").unwrap();
        let out = rt.block_on(commit_push(&cfg, "mock/m", &repo)).unwrap();
        assert!(out.ends_with("origin にプッシュしました"), "{out}");
        assert!(git(&repo, &["status", "--porcelain"], None).unwrap().is_empty());
        assert_eq!(git(&remote, &["rev-parse", "main"], None).unwrap(), git(&repo, &["rev-parse", "HEAD"], None).unwrap());
        // Upstream is set, so later plain `git push` and the branch status work.
        assert_eq!(git(&repo, &["rev-parse", "--abbrev-ref", "@{u}"], None).unwrap().trim(), "origin/main");
        let _ = std::fs::remove_dir_all(&root);
    }
}
