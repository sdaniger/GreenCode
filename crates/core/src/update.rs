//! Public release feeds for tagged releases and builds from main.

use anyhow::{bail, Context, Result};
use reqwest::Client;
use serde::Deserialize;
use sha2::{Digest, Sha256};
use std::{fs, path::{Path, PathBuf}, process::{Command, Stdio}, time::Duration};

const CURRENT_VERSION: &str = env!("CARGO_PKG_VERSION");
const DEFAULT_REPO: &str = "sdaniger/GreenCode";
const MAX_ASSET_BYTES: usize = 128 * 1024 * 1024;
// shortcut: the manifest lists every ancestor; revisit encoding before the repo reaches 24,000 commits.
const MAX_FEED_BYTES: usize = 1024 * 1024;

#[derive(serde::Serialize, serde::Deserialize, Clone, Copy, Debug, PartialEq, Eq)]
#[serde(rename_all = "lowercase")]
pub enum Channel {
    Stable,
    Main,
    /// Build the latest `main` commit from a managed clone, without waiting for release CI.
    Source,
}

impl Default for Channel {
    fn default() -> Self {
        if main_commit().is_some() { Self::Main } else { Self::Stable }
    }
}

impl std::str::FromStr for Channel {
    type Err = anyhow::Error;

    fn from_str(value: &str) -> Result<Self> {
        match value {
            "stable" => Ok(Self::Stable),
            "main" => Ok(Self::Main),
            "source" => Ok(Self::Source),
            _ => bail!("update channel must be stable, main, or source"),
        }
    }
}

#[derive(Clone, Debug)]
pub struct UpdateResult {
    pub current: String,
    pub latest: String,
    pub url: String,
    pub available: bool,
    pub installed: bool,
    /// Why a published build was not offered, when the running build cannot be placed on its history.
    pub note: Option<String>,
    archive: Option<Payload>,
}

#[derive(Clone, Debug)]
enum Payload {
    /// Release archive URL and its SHA-256.
    Archive(String, String),
    /// Managed clone and the commit to build there.
    Source(PathBuf, String),
}

impl UpdateResult {
    /// Installs the exact release returned by a check, even on a rolling channel.
    pub async fn install(self, executable: &Path) -> Result<Self> {
        self.install_with(&release_client()?, executable).await
    }

    async fn install_with(mut self, client: &Client, executable: &Path) -> Result<Self> {
        let archive = match self.archive.take() {
            None => return Ok(self),
            Some(Payload::Archive(url, digest)) => {
                let archive = download(client, &url, MAX_ASSET_BYTES).await
                    .context("could not download the update archive")?;
                let actual = format!("{:x}", Sha256::digest(&archive));
                anyhow::ensure!(actual == digest, "update checksum mismatch; retry after the release finishes publishing");
                archive
            }
            Some(Payload::Source(dir, sha)) => tokio::task::spawn_blocking(move || build_source(&dir, &sha)).await??,
        };
        let executable = executable.to_owned();
        tokio::task::spawn_blocking(move || replace_binary(&executable, &archive)).await?
            .context("could not replace the installed GreenCode app")?;
        self.installed = true;
        Ok(self)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Standing {
    Current,
    Newer,
    Unrelated,
    Unknown,
}

fn standing(commit: Option<&str>, latest: &str, ancestors: &[String]) -> Standing {
    match commit {
        Some(current) if latest.eq_ignore_ascii_case(current) => Standing::Current,
        Some(current) if ancestors.iter().any(|ancestor| ancestor.eq_ignore_ascii_case(current)) => Standing::Newer,
        Some(_) => Standing::Unrelated,
        None => Standing::Unknown,
    }
}

#[derive(Deserialize)]
struct ReleaseFeed {
    commit: String,
    // Older manifests have no ancestry proof and cannot authorize an update.
    #[serde(default)]
    ancestors: Vec<String>,
    sha256: std::collections::BTreeMap<String, String>,
}

fn valid_commit(sha: &str) -> bool {
    sha.len() == 40 && sha.bytes().all(|b| b.is_ascii_hexdigit())
}

fn main_commit() -> Option<&'static str> {
    option_env!("GREENCODE_MAIN_COMMIT").filter(|sha| valid_commit(sha))
}

/// The commit this binary was built from. CI records the channel commit explicitly;
/// a source checkout records its HEAD through `build.rs`.
fn build_commit() -> Option<&'static str> {
    main_commit()
        .or_else(|| option_env!("GREENCODE_RELEASE_COMMIT").filter(|sha| valid_commit(sha)))
        .or_else(|| option_env!("GREENCODE_BUILD_COMMIT").filter(|sha| valid_commit(sha)))
}

pub fn repository(configured: Option<&str>, override_repo: Option<&str>) -> Result<String> {
    let env_repo = std::env::var("GREENCODE_UPDATE_REPO").ok();
    normalize_repository(override_repo.or(env_repo.as_deref()).or(configured).unwrap_or(DEFAULT_REPO))
}

fn normalize_repository(raw: &str) -> Result<String> {
    let mut value = raw.trim().trim_end_matches('/').to_string();
    if let Some(rest) = value.strip_prefix("https://github.com/") { value = rest.to_string(); }
    if let Some(rest) = value.strip_prefix("http://github.com/") { value = rest.to_string(); }
    if let Some(rest) = value.strip_prefix("github.com/") { value = rest.to_string(); }
    if let Some(rest) = value.strip_suffix(".git") { value = rest.to_string(); }
    let mut parts = value.split('/');
    let (Some(owner), Some(repo), None) = (parts.next(), parts.next(), parts.next()) else {
        bail!("GitHub repository must be OWNER/REPO")
    };
    let valid = |part: &str| !matches!(part, "" | "." | "..") && part.bytes().all(valid_repo_byte);
    if !valid(owner) || !valid(repo) {
        bail!("GitHub repository must be OWNER/REPO")
    }
    Ok(format!("{owner}/{repo}"))
}

fn valid_repo_byte(byte: u8) -> bool {
    byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'_' | b'.')
}

pub async fn run(repo: &str, channel: Channel, executable: Option<&Path>) -> Result<UpdateResult> {
    let repo = normalize_repository(repo)?;
    let client = release_client()?;
    let main = main_commit();
    let commit = build_commit();
    let current = main.map_or_else(|| CURRENT_VERSION.into(), |sha| format!("main@{}", &sha[..12]));
    if channel == Channel::Source {
        let (remote, dir) = (format!("https://github.com/{repo}.git"), crate::home().join("src"));
        let result = tokio::task::spawn_blocking(move || check_source(&remote, &dir, current, commit)).await??;
        return match executable {
            Some(path) => result.install_with(&client, path).await,
            None => Ok(result),
        };
    }
    let mut attempt = 0;
    loop {
        attempt += 1;
        match update_from(&client, "https://github.com", &repo, channel, current.clone(), commit, executable).await {
            Ok(result) => return Ok(result),
            // The rolling main release replaces its archives one at a time, so a reader can
            // see a manifest and an archive from different runs. Retry that publish race.
            Err(error) if executable.is_some() && attempt < 3 && transient(&error) => {
                tokio::time::sleep(Duration::from_secs(2)).await;
            }
            Err(error) => return Err(error),
        }
    }
}

fn release_client() -> Result<Client> {
    Ok(Client::builder()
        .user_agent(concat!("greencode/", env!("CARGO_PKG_VERSION")))
        .https_only(true)
        .timeout(Duration::from_secs(120))
        .build()?)
}

fn transient(error: &anyhow::Error) -> bool {
    let text = format!("{error:#}");
    ["could not read the update manifest", "could not download the update archive", "checksum mismatch"]
        .iter()
        .any(|message| text.contains(message))
}

async fn update_from(
    client: &Client,
    github: &str,
    repo: &str,
    channel: Channel,
    current: String,
    commit: Option<&str>,
    executable: Option<&Path>,
) -> Result<UpdateResult> {
    let name = asset_name()?;
    let releases = format!("{github}/{repo}/releases");
    let stable = match channel {
        Channel::Stable => {
            let response = client.get(format!("{releases}/latest")).send().await
                .and_then(reqwest::Response::error_for_status)
                .map_err(reqwest::Error::without_url)
                .context("could not find the latest stable release")?;
            let url = response.url().clone();
            let (path, tag) = url.path().rsplit_once('/').context("invalid stable release URL")?;
            anyhow::ensure!(
                url.origin() == reqwest::Url::parse(github)?.origin()
                    && path.eq_ignore_ascii_case(&format!("/{repo}/releases/tag")),
                "no stable release is published yet"
            );
            let version = tag.strip_prefix('v').context("invalid stable release tag")?;
            let newer = semver::Version::parse(version).context("invalid stable release version")?
                .cmp_precedence(&semver::Version::parse(CURRENT_VERSION)?).is_gt();
            if !newer {
                let latest = version.to_owned();
                return Ok(UpdateResult { current, latest, url: url.into(), available: false, installed: false, note: None, archive: None });
            }
            Some((tag.to_owned(), version.to_owned(), url.to_string()))
        }
        Channel::Main | Channel::Source => None,
    };
    let stable_build = stable.is_some();
    let tag = stable.as_ref().map_or("main-build", |(tag, _, _)| tag.as_str());
    let archive_url = format!("{releases}/download/{tag}");
    let bytes = download(client, &format!("{archive_url}/update.json"), MAX_FEED_BYTES).await
        .context("could not read the update manifest; retry once the build is published")?;
    let feed: ReleaseFeed = serde_json::from_slice(&bytes).context("invalid update manifest")?;
    let sha = feed.commit.as_str();
    anyhow::ensure!(valid_commit(sha), "update manifest has no valid commit SHA");
    let (latest, url) = match stable {
        Some((_, version, url)) => (version, url),
        None => (format!("main@{}", &sha[..12]), format!("{github}/{repo}/commit/{sha}")),
    };
    let standing = standing(commit, sha, &feed.ancestors);
    let available = match channel {
        // The version check above is the safety gate for tagged releases. A build from
        // main is not an ancestor of an older tag, so ancestry cannot apply here.
        Channel::Stable => stable_build,
        // A build without a recorded commit (an old archive or a source build) cannot
        // prove ancestry. The user picked this channel explicitly and the archive is
        // checksum-verified, so install the published build instead of dead-ending.
        Channel::Main | Channel::Source => matches!(standing, Standing::Newer | Standing::Unknown),
    };
    let note = (channel == Channel::Main && standing == Standing::Unrelated).then(unrelated_note);
    let digest = available.then(|| {
        feed.sha256.get(&name).and_then(|value| parse_digest(value))
            .with_context(|| format!("update manifest has no checksum for {name}"))
    }).transpose()?;
    let archive = digest.map(|digest| Payload::Archive(format!("{archive_url}/{name}"), digest));
    let result = UpdateResult { current, latest, url, available, installed: false, note, archive };
    match executable {
        Some(path) => result.install_with(client, path).await,
        None => Ok(result),
    }
}

fn unrelated_note() -> String {
    "公開ビルドは現在のビルドの子孫ではないため、更新を保留しました。".to_string()
}

/// Fetches `main` into the managed clone (like `hermes update`) and offers its tip when it descends from this build.
fn check_source(remote: &str, dir: &Path, current: String, commit: Option<&str>) -> Result<UpdateResult> {
    if !dir.join(".git").is_dir() {
        let parent = dir.parent().context("source directory has no parent")?;
        fs::create_dir_all(parent)?;
        git(parent, &["clone", "--quiet", "--no-checkout", remote, &dir.to_string_lossy()])?;
    }
    git(dir, &["fetch", "--quiet", remote, "main"])?;
    let sha = git(dir, &["rev-parse", "FETCH_HEAD"])?;
    anyhow::ensure!(valid_commit(&sha), "fetched main has no valid commit SHA");
    let ancestors: Vec<String> = git(dir, &["rev-list", "--skip=1", &sha])?.lines().map(str::to_owned).collect();
    let standing = standing(commit, &sha, &ancestors);
    let available = matches!(standing, Standing::Newer | Standing::Unknown);
    Ok(UpdateResult {
        current,
        latest: format!("main@{}", &sha[..12]),
        url: format!("{}/commit/{sha}", remote.trim_end_matches(".git")),
        available,
        installed: false,
        note: (standing == Standing::Unrelated).then(unrelated_note),
        archive: available.then(|| Payload::Source(dir.to_owned(), sha)),
    })
}

/// Builds `sha` in the managed clone and packs it like a release archive, so installation keeps the same checks.
fn build_source(dir: &Path, sha: &str) -> Result<Vec<u8>> {
    git(dir, &["reset", "--quiet", "--hard", sha])?;
    let log_path = dir.join("update-build.log");
    let log = fs::File::create(&log_path)?;
    // A GUI launched from Finder has a minimal PATH; rustup installs cargo here.
    let path = format!("{}/.cargo/bin:{}", std::env::var("HOME").unwrap_or_default(),
        std::env::var("PATH").unwrap_or_else(|_| "/usr/bin:/bin:/usr/sbin:/sbin".into()));
    // Release CI keeps fat LTO; a local update relinks every commit, and fat LTO with one codegen unit
    // spends most of that time in the final link, so trade a little speed for an incremental build.
    let status = Command::new("make").arg("-C").arg(dir).arg("app")
        .env("PATH", path).env("GREENCODE_MAIN_COMMIT", sha)
        .env("CARGO_PROFILE_RELEASE_LTO", "false")
        .env("CARGO_PROFILE_RELEASE_CODEGEN_UNITS", "16")
        .env("CARGO_PROFILE_RELEASE_INCREMENTAL", "true")
        .stdin(Stdio::null()).stdout(log.try_clone()?).stderr(log).status()
        .context("could not run make; source updates need make, git, and a Rust toolchain")?;
    anyhow::ensure!(status.success(), "source build failed; see {}", log_path.display());
    let output = Command::new("tar").arg("-czf").arg("-")
        .arg("-C").arg(dir.join("target/release")).args(["greencode", "greencode-cli"])
        .arg("-C").arg(dir.join("target")).arg("GreenCode.app")
        .stderr(Stdio::null()).output()?;
    anyhow::ensure!(output.status.success(), "could not package the source build");
    Ok(output.stdout)
}

fn git(dir: &Path, args: &[&str]) -> Result<String> {
    let output = Command::new("git").arg("-C").arg(dir).args(args).stdin(Stdio::null()).output()
        .context("could not run git")?;
    anyhow::ensure!(output.status.success(), "git {} failed: {}", args[0], String::from_utf8_lossy(&output.stderr).trim());
    Ok(String::from_utf8(output.stdout)?.trim().to_owned())
}

async fn download(client: &Client, url: &str, limit: usize) -> Result<Vec<u8>> {
    let mut response = client.get(url).send().await
        .and_then(reqwest::Response::error_for_status)
        .map_err(reqwest::Error::without_url)?;
    let len = response.content_length().unwrap_or(0);
    anyhow::ensure!(len <= limit as u64, "update asset is too large");
    let mut bytes = Vec::with_capacity(len as usize);
    while let Some(chunk) = response.chunk().await.map_err(reqwest::Error::without_url)? {
        anyhow::ensure!(chunk.len() <= limit - bytes.len(), "update asset is too large");
        bytes.extend_from_slice(&chunk);
    }
    Ok(bytes)
}

fn parse_digest(value: &str) -> Option<String> {
    let value = value.strip_prefix("sha256:").unwrap_or(value).trim();
    (value.len() == 64 && value.bytes().all(|b| b.is_ascii_hexdigit())).then(|| value.to_ascii_lowercase())
}

fn asset_name() -> Result<String> {
    let arch = match std::env::consts::ARCH {
        "aarch64" => "arm64",
        "x86_64" => "x86_64",
        other => bail!("updates are not published for macOS {other} yet"),
    };
    match std::env::consts::OS {
        "macos" => Ok(format!("greencode-macos-{arch}.tar.gz")),
        other => bail!("updates are not published for {other} yet"),
    }
}

#[cfg(target_os = "macos")]
fn installed_bundle(executable: &Path) -> Option<&Path> {
    let bin = executable.parent()?;
    let contents = bin.parent()?;
    let bundle = contents.parent()?;
    (matches!(executable.file_name()?.to_str()?, "greencode" | "greencode-cli")
        && bin.file_name()? == "MacOS"
        && contents.file_name()? == "Contents"
        && bundle.extension()? == "app").then_some(bundle)
}

#[cfg(target_os = "macos")]
fn replace_bundle(bundle: &Path, archive: &[u8]) -> Result<()> {
    use std::{ffi::CString, os::unix::{ffi::OsStrExt, fs::PermissionsExt}};

    let plist_key = |bundle: &Path, key: &str, expected: &str| -> Result<()> {
        let plist = bundle.join("Contents/Info.plist");
        anyhow::ensure!(plist.canonicalize()? == plist, "invalid application plist path");
        let value = Command::new("/usr/bin/plutil")
            .args(["-extract", key, "raw", "-o", "-"]).arg(plist).output()?;
        anyhow::ensure!(
            value.status.success() && String::from_utf8_lossy(&value.stdout).trim() == expected,
            "invalid {key} in application bundle"
        );
        Ok(())
    };
    plist_key(bundle, "CFBundleIdentifier", "dev.greencode.app")?;
    let staging = tempfile::tempdir_in(bundle.parent().context("application bundle has no parent directory")?)?;
    let archive_path = staging.path().join("archive.tar.gz");
    fs::write(&archive_path, archive)?;
    let status = Command::new("/usr/bin/tar").arg("-xzf").arg(archive_path)
        .arg("-C").arg(staging.path()).args(["--", "GreenCode.app"]).status()?;
    anyhow::ensure!(status.success(), "could not extract GreenCode.app from the update archive");

    let replacement = staging.path().join("GreenCode.app");
    plist_key(&replacement, "CFBundleIdentifier", "dev.greencode.app")?;
    plist_key(&replacement, "CFBundleExecutable", "greencode")?;
    for name in ["greencode", "greencode-cli"] {
        let path = replacement.join("Contents/MacOS").join(name);
        let meta = path.metadata().with_context(|| format!("missing {name} in application bundle"))?;
        anyhow::ensure!(path.canonicalize()? == path && meta.is_file()
            && meta.len() > 0 && meta.permissions().mode() & 0o111 != 0,
            "invalid {name} in application bundle");
    }

    // Swap on the same volume: a failed swap leaves the installed bundle untouched.
    let source = CString::new(replacement.as_os_str().as_bytes())?;
    let target = CString::new(bundle.as_os_str().as_bytes())?;
    if unsafe { libc::renamex_np(source.as_ptr(), target.as_ptr(), libc::RENAME_SWAP) } != 0 {
        return Err(std::io::Error::last_os_error()).context("could not swap application bundles");
    }
    Ok(())
}

/// Updates the entire macOS app bundle, or the standalone binary and any adjacent GUI/CLI sibling.
fn replace_binary(executable: &Path, archive: &[u8]) -> Result<()> {
    let executable = executable.canonicalize().with_context(|| format!("cannot locate {}", executable.display()))?;
    #[cfg(target_os = "macos")]
    if let Some(bundle) = installed_bundle(&executable) {
        return replace_bundle(bundle, archive);
    }
    let parent = executable.parent().context("installed executable has no parent directory")?;
    let name = executable.file_name().context("installed executable has no file name")?;
    let sibling = if name == "greencode" { "greencode-cli" } else { "greencode" };
    let mut targets = vec![executable.clone()];
    if name == "greencode" || name == "greencode-cli" {
        targets.extend(Some(parent.join(sibling)).filter(|p| p.is_file()));
    }
    let staging = tempfile::tempdir_in(parent)?;
    let archive_path = staging.path().join("archive.tar.gz");
    fs::write(&archive_path, archive)?;
    // Extract every binary before replacing any, so a bad archive leaves the install untouched.
    let mut staged = Vec::new();
    for (i, target) in targets.iter().enumerate() {
        let name = target.file_name().context("installed executable has no file name")?;
        let replacement = staging.path().join(format!("binary-{i}"));
        // Extract only the selected binary to stdout; tar never creates archive paths on disk.
        let status = Command::new("tar")
            .arg("-xOzf").arg(&archive_path).arg("--").arg(name)
            .stdout(Stdio::from(fs::File::create(&replacement)?))
            .stderr(Stdio::null())
            .status()?;
        anyhow::ensure!(status.success() && replacement.metadata()?.len() != 0, "update archive has no {} binary", name.to_string_lossy());
        fs::set_permissions(&replacement, target.metadata()?.permissions())?;
        staged.push((replacement, target));
    }
    for (replacement, target) in staged {
        fs::rename(&replacement, target).with_context(|| format!("cannot replace {}", target.display()))?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn repository_inputs_are_normalized_and_validated() {
        assert_eq!(normalize_repository("https://github.com/acme/green.git").unwrap(), "acme/green");
        assert!(normalize_repository("acme/green/other").is_err());
        assert!(normalize_repository("acme/green?x").is_err());
        assert!(normalize_repository("acme/..").is_err());
    }

    #[cfg(target_os = "macos")]
    #[tokio::test]
    async fn public_release_feeds_verify_downloads_before_replacement() {
        use std::os::unix::fs::PermissionsExt;
        use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};

        let temp = tempfile::tempdir().unwrap();
        let source = temp.path().join("source");
        fs::create_dir(&source).unwrap();
        fs::write(source.join("greencode-cli"), "#!/bin/sh\nprintf updated").unwrap();
        fs::write(source.join("greencode"), "#!/bin/sh\nprintf gui-updated").unwrap();
        let archive = temp.path().join("update.tar.gz");
        assert!(Command::new("tar").arg("-czf").arg(&archive).arg("-C").arg(&source)
            .arg("greencode-cli").arg("greencode").status().unwrap().success());
        let archive = fs::read(archive).unwrap();
        let executable = temp.path().join("greencode-cli");
        let gui = temp.path().join("greencode");
        for (path, text) in [(&executable, "original"), (&gui, "gui-original")] {
            fs::write(path, format!("#!/bin/sh\nprintf {text}")).unwrap();
            fs::set_permissions(path, fs::Permissions::from_mode(0o755)).unwrap();
        }
        let run = |path: &Path| Command::new(path).output().unwrap().stdout;
        let output = || run(&executable);

        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let base = format!("http://{}", listener.local_addr().unwrap());
        let sha = "0123456789abcdef0123456789abcdef01234567";
        let older = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        let unrelated = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
        let name = asset_name().unwrap();
        let digest = format!("{:x}", Sha256::digest(&archive));
        let legacy_feed = serde_json::to_vec(&serde_json::json!({
            "commit": sha, "sha256": { (name.as_str()): digest },
        })).unwrap();
        let stale_feed = serde_json::to_vec(&serde_json::json!({
            "commit": older, "ancestors": [], "sha256": { (name.as_str()): digest },
        })).unwrap();
        let feed = serde_json::to_vec(&serde_json::json!({
            "commit": sha, "ancestors": [older], "sha256": { (name.as_str()): digest },
        })).unwrap();
        let archive_path = format!("/acme/green/releases/download/main-build/{name}");
        let server = tokio::spawn(async move {
            let feed_path = "/acme/green/releases/download/main-build/update.json";
            let stable_path = "/acme/green/releases/tag/v99.0.0";
            let stable_feed_path = "/acme/green/releases/download/v99.0.0/update.json";
            let redirect = format!("302 Found\r\nLocation: {stable_path}");
            let same_version_path = format!("/acme/green/releases/tag/v{CURRENT_VERSION}");
            let same_version = format!("302 Found\r\nLocation: {same_version_path}");
            for (path, status, body) in [
                // Stable with the running version: no feed is read.
                ("/acme/green/releases/latest", same_version.as_str(), b"".as_slice()),
                (same_version_path.as_str(), "200 OK", b"".as_slice()),
                // Stable newer than the running version.
                ("/acme/green/releases/latest", redirect.as_str(), b"".as_slice()),
                (stable_path, "200 OK", b"".as_slice()),
                (stable_feed_path, "200 OK", feed.as_slice()),
                // Main: a manifest without ancestry cannot prove an upgrade.
                (feed_path, "200 OK", legacy_feed.as_slice()),
                // Main: the published build is older than the running build.
                (feed_path, "200 OK", stale_feed.as_slice()),
                // Main: the running commit is unrelated.
                (feed_path, "200 OK", feed.as_slice()),
                // Main: no recorded commit installs the published build (check only).
                (feed_path, "200 OK", feed.as_slice()),
                // Main: already on the published commit.
                (feed_path, "200 OK", feed.as_slice()),
                // Main: the running commit is an ancestor.
                (feed_path, "200 OK", feed.as_slice()),
                // Stable from a main commit: the newer version is offered even though
                // that main commit is not an ancestor of the tag.
                ("/acme/green/releases/latest", redirect.as_str(), b"".as_slice()),
                (stable_path, "200 OK", b"".as_slice()),
                (stable_feed_path, "200 OK", feed.as_slice()),
                // Invalid manifest.
                (feed_path, "200 OK", b"{}"),
                // A half-published archive fails the checksum.
                (feed_path, "200 OK", feed.as_slice()),
                (archive_path.as_str(), "200 OK", b"incomplete upload"),
                // The explicit check and offer installation use the same manifest.
                (feed_path, "200 OK", feed.as_slice()),
                (archive_path.as_str(), "200 OK", archive.as_slice()),
            ] {
                let (mut conn, _) = listener.accept().await.unwrap();
                let mut reader = BufReader::new(&mut conn);
                let mut line = String::new();
                reader.read_line(&mut line).await.unwrap();
                assert_eq!(line.trim_end(), format!("GET {path} HTTP/1.1"));
                loop {
                    line.clear();
                    if reader.read_line(&mut line).await.unwrap() == 0 || line == "\r\n" { break; }
                    assert!(!line.to_ascii_lowercase().starts_with("authorization:"));
                }
                let header = format!("HTTP/1.1 {status}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n", body.len());
                conn.write_all(header.as_bytes()).await.unwrap();
                conn.write_all(body).await.unwrap();
            }
        });

        let client = Client::builder().no_proxy().timeout(Duration::from_secs(5)).build().unwrap();
        let same_version = update_from(&client, &base, "acme/green", Channel::Stable, "main@aaaa".into(), Some(older), Some(&executable)).await.unwrap();
        assert!(!same_version.available && !same_version.installed);
        let stable = update_from(&client, &base, "acme/green", Channel::Stable, CURRENT_VERSION.into(), Some(older), None).await.unwrap();
        assert!(stable.available && !stable.installed);
        assert_eq!(stable.latest, "99.0.0");
        assert_eq!(stable.url, format!("{base}/acme/green/releases/tag/v99.0.0"));

        let check = |commit| update_from(&client, &base, "acme/green", Channel::Main, "main@aaaa".into(), commit, None);
        let legacy = check(Some(older)).await.unwrap();
        assert!(!legacy.available && legacy.note.is_some());
        let stale = check(Some(sha)).await.unwrap();
        assert!(!stale.available && stale.note.is_some());
        let unrelated = check(Some(unrelated)).await.unwrap();
        assert!(!unrelated.available && unrelated.note.is_some());
        let unknown = check(None).await.unwrap();
        assert!(unknown.available && !unknown.installed);
        let unchanged = check(Some(sha)).await.unwrap();
        assert!(!unchanged.available && unchanged.note.is_none());
        let newer = check(Some(older)).await.unwrap();
        assert!(newer.available && !newer.installed);
        assert_eq!(newer.latest, "main@0123456789ab");
        assert_eq!(newer.url, format!("{base}/acme/green/commit/{sha}"));

        // Stable from a main commit: the version gate applies, not main's ancestry.
        let switch = update_from(&client, &base, "acme/green", Channel::Stable, "main@aaaa".into(), Some(sha), None).await.unwrap();
        assert!(switch.available && !switch.installed);
        assert_eq!(switch.latest, "99.0.0");

        let error = update_from(&client, &base, "acme/green", Channel::Main, "main@aaaa".into(), Some(older), Some(&executable)).await.unwrap_err();
        assert!(error.to_string().contains("invalid update manifest"));
        assert_eq!(output(), b"original");
        assert_eq!(run(&gui), b"gui-original");
        let error = update_from(&client, &base, "acme/green", Channel::Main, "main@aaaa".into(), Some(older), Some(&executable)).await.unwrap_err();
        assert!(error.to_string().contains("checksum mismatch"));
        assert_eq!(output(), b"original");
        assert_eq!(run(&gui), b"gui-original");

        let offer = check(Some(older)).await.unwrap();
        assert!(offer.install_with(&client, &executable).await.unwrap().installed);
        assert_eq!(output(), b"updated");
        assert_eq!(run(&gui), b"gui-updated", "the GUI next to the CLI moves to the same build");
        server.await.unwrap();
    }

    #[cfg(target_os = "macos")]
    #[test]
    fn bundle_update_replaces_resources_and_keeps_incomplete_update_out() {
        use std::os::unix::fs::PermissionsExt;

        let temp = tempfile::tempdir().unwrap();
        let installed = temp.path().join("Installed GreenCode.app");
        let staged = temp.path().join("GreenCode.app");
        let plist = include_str!("../../../packaging/macos/Info.plist").replace("@VERSION@", "1.0.0");
        for (bundle, contents) in [(&installed, "old"), (&staged, "new")] {
            let macos = bundle.join("Contents/MacOS");
            let resources = bundle.join("Contents/Resources");
            fs::create_dir_all(&macos).unwrap();
            fs::create_dir_all(&resources).unwrap();
            fs::write(bundle.join("Contents/Info.plist"), &plist).unwrap();
            fs::write(resources.join("AppIcon.icns"), contents).unwrap();
            fs::write(macos.join("greencode"), contents).unwrap();
            fs::set_permissions(macos.join("greencode"), fs::Permissions::from_mode(0o755)).unwrap();
        }
        let archive = temp.path().join("update.tar.gz");
        let pack = || {
            assert!(Command::new("/usr/bin/tar").arg("-czf").arg(&archive).arg("-C").arg(temp.path())
                .arg("GreenCode.app").status().unwrap().success());
            fs::read(&archive).unwrap()
        };
        let executable = installed.join("Contents/MacOS/greencode");
        assert!(replace_binary(&executable, &pack()).unwrap_err().to_string().contains("missing greencode-cli"));
        assert_eq!(fs::read(&executable).unwrap(), b"old");

        let cli = staged.join("Contents/MacOS/greencode-cli");
        fs::write(&cli, "new cli").unwrap();
        fs::set_permissions(&cli, fs::Permissions::from_mode(0o755)).unwrap();
        replace_binary(&executable, &pack()).unwrap();
        assert_eq!(fs::read(&executable).unwrap(), b"new");
        assert_eq!(fs::read(installed.join("Contents/MacOS/greencode-cli")).unwrap(), b"new cli");
        assert_eq!(fs::read(installed.join("Contents/Resources/AppIcon.icns")).unwrap(), b"new");
    }

    #[test]
    fn commit_standing_distinguishes_current_newer_and_unrelated() {
        let older = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa".to_string();
        let sha = "0123456789abcdef0123456789abcdef01234567";
        let unrelated = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
        let ancestors = vec![older];
        assert_eq!(standing(Some(sha), sha, &ancestors), Standing::Current);
        assert_eq!(standing(Some(&ancestors[0]), sha, &ancestors), Standing::Newer);
        assert_eq!(standing(Some(unrelated), sha, &ancestors), Standing::Unrelated);
        assert_eq!(standing(None, sha, &ancestors), Standing::Unknown);
    }

    #[test]
    fn publish_races_are_retried() {
        assert!(transient(&anyhow::anyhow!("could not read the update manifest; retry once the build is published")));
        assert!(transient(&anyhow::anyhow!("could not download the update archive")));
        assert!(transient(&anyhow::anyhow!("update checksum mismatch; retry after the release finishes publishing")));
        assert!(!transient(&anyhow::anyhow!("invalid update manifest")));
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn source_channel_builds_the_fetched_commit_and_refuses_unrelated_builds() {
        let temp = tempfile::tempdir().unwrap();
        let remote = temp.path().join("remote");
        fs::create_dir(&remote).unwrap();
        let commit = |message: &str| {
            git(&remote, &["-c", "user.name=t", "-c", "user.email=t@t", "commit", "--quiet", "--allow-empty", "-m", message]).unwrap();
            git(&remote, &["rev-parse", "HEAD"]).unwrap()
        };
        git(&remote, &["init", "--quiet", "--initial-branch=main"]).unwrap();
        // Stands in for the real `make app`: packs the commit it was asked to build.
        fs::write(remote.join("Makefile"), "app:\n\tmkdir -p target/release target/GreenCode.app\n\tprintf $(GREENCODE_MAIN_COMMIT) > target/release/greencode\n\tprintf cli-$(GREENCODE_MAIN_COMMIT) > target/release/greencode-cli\n").unwrap();
        git(&remote, &["add", "Makefile"]).unwrap();
        let older = commit("older");
        let latest = commit("latest");
        let (url, dir) = (remote.to_string_lossy().into_owned(), temp.path().join("home/src"));

        let current = check_source(&url, &dir, "old".into(), Some(&latest)).unwrap();
        assert!(!current.available && current.note.is_none());
        let unrelated = check_source(&url, &dir, "old".into(), Some("bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb")).unwrap();
        assert!(!unrelated.available && unrelated.note.is_some());

        let offer = check_source(&url, &dir, "old".into(), Some(&older)).unwrap();
        assert_eq!(offer.latest, format!("main@{}", &latest[..12]));
        let bin = temp.path().join("bin");
        fs::create_dir(&bin).unwrap();
        fs::write(bin.join("greencode"), "old").unwrap();
        fs::write(bin.join("greencode-cli"), "old").unwrap();
        assert!(offer.install(&bin.join("greencode-cli")).await.unwrap().installed);
        assert_eq!(fs::read_to_string(bin.join("greencode")).unwrap(), latest);
        assert_eq!(fs::read_to_string(bin.join("greencode-cli")).unwrap(), format!("cli-{latest}"));
    }
}
