use anyhow::{bail, Result};
#[cfg(any(target_os = "macos", target_os = "linux"))]
use anyhow::Context;
use std::{ffi::OsStr, path::Path};
use tokio::process::Command;

pub(super) fn command(program: &OsStr, script: &str, cwd: &Path) -> Result<Command> {
    #[cfg(not(any(target_os = "macos", target_os = "linux")))]
    {
        let _ = (program, script, cwd);
        bail!("shell sandbox is unavailable on this platform; no command was run");
    }
    #[cfg(any(target_os = "macos", target_os = "linux"))]
    {
        let cwd = cwd.canonicalize()?;
        let home = crate::user_home();
        let config = crate::home();
        for path in [home, config] {
            let path = path.canonicalize().unwrap_or(path);
            if path.starts_with(&cwd) {
                bail!("shell sandbox needs a workspace that does not contain the user or GreenCode home");
            }
        }
        let (mut cmd, tmp) = isolate(&cwd)?;
        // Do not inherit the user's PATH or credentials.
        cmd.arg(program).arg("-c").arg(script);
        cmd.env_clear()
            .env("PATH", "/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin")
            .env("HOME", &tmp)
            .env("TMPDIR", tmp)
            .env("LC_ALL", "C")
            .current_dir(cwd);
        Ok(cmd)
    }
}

#[cfg(target_os = "macos")]
fn isolate(cwd: &Path) -> Result<(Command, std::path::PathBuf)> {
    use std::{fmt::Write as _, hash::{Hash, Hasher}, os::unix::fs::{DirBuilderExt, MetadataExt}};
    let mut hash = std::hash::DefaultHasher::new();
    cwd.hash(&mut hash);
    let scratch = std::env::temp_dir().canonicalize()?.join(format!("greencode-shell-{:016x}", hash.finish()));
    let made = std::fs::DirBuilder::new().mode(0o700).create(&scratch);
    if let Err(err) = made {
        if err.kind() != std::io::ErrorKind::AlreadyExists { return Err(err.into()); }
    }
    let metadata = scratch.symlink_metadata()?;
    // Do not grant the sandbox a pre-existing symlink or another user's scratch directory.
    anyhow::ensure!(metadata.is_dir() && metadata.uid() == unsafe { libc::geteuid() } && metadata.mode() & 0o077 == 0,
        "unsafe shell sandbox scratch directory: {}", scratch.display());
    let mut profile = String::from("(version 1)(allow default)(deny file-read-data file-read-xattr file-write* network* signal process-info*)(allow file-read-data file-read-xattr file-write*");
    for path in [cwd, scratch.as_path()] {
        let path = path.to_str().context("shell sandbox needs a UTF-8 workspace and temp directory")?;
        anyhow::ensure!(!path.chars().any(char::is_control), "control character in shell sandbox path");
        write!(profile, "(subpath {:?})", path)?;
    }
    // dyld opens the root directory and sh queries its own PID during startup.
    profile.push_str(concat!(") (allow file-read-data file-read-xattr ",
        "(subpath \"/System\")(subpath \"/bin\")(subpath \"/sbin\")(subpath \"/usr\")",
        "(subpath \"/Library/Apple\")(subpath \"/opt/homebrew\")(subpath \"/private/var/db/dyld\")",
        "(literal \"/dev/null\")(literal \"/dev/urandom\")(literal \"/dev/random\"))",
        "(allow file-read-data (literal \"/\"))",
        "(allow process-info-pidinfo (target self))",
        "(allow file-write-data (literal \"/dev/null\"))"));
    let mut cmd = Command::new("/usr/bin/sandbox-exec");
    cmd.arg("-p").arg(profile);
    Ok((cmd, scratch))
}

#[cfg(target_os = "linux")]
fn isolate(cwd: &Path) -> Result<(Command, std::path::PathBuf)> {
    let bwrap = ["/usr/bin/bwrap", "/bin/bwrap"].into_iter().find(|p| Path::new(p).is_file())
        .context("shell sandbox requires Bubblewrap (bwrap); no command was run")?;
    let mut cmd = Command::new(bwrap);
    cmd.args(["--unshare-all", "--die-with-parent", "--new-session", "--proc", "/proc", "--dev", "/dev", "--tmpfs", "/tmp"]);
    for path in ["/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc/ld.so.cache"] {
        cmd.args(["--ro-bind-try", path, path]);
    }
    anyhow::ensure!(!["/proc", "/dev", "/sys"].iter().any(|p| cwd.starts_with(p)), "invalid sandbox workspace");
    cmd.arg("--bind").arg(cwd).arg(cwd).arg("--chdir").arg(cwd).arg("--");
    Ok((cmd, "/tmp".into()))
}
