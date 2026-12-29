//! What the adapter needs from Linux and macOS: a Unix socket for each launch and the producer's process group.

use std::io::{Read, Write};
use std::os::fd::AsRawFd;
use std::os::unix::fs::{DirBuilderExt, PermissionsExt};
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::PathBuf;
use std::sync::{Mutex, OnceLock};
use std::time::{Duration, Instant};

/// The producer's process: its id, which is also its process group's.
pub struct Handle(pub i32);

/// A socket path for one launch: in `$XDG_RUNTIME_DIR`, else in a private folder (mode 0700)
/// under the temporary folder. A socket path is limited to 104 bytes on macOS (108 on Linux).
pub fn pipe_name(pid: u32, launch: u64, random: u64) -> String {
    let tag = format!("hvp-{pid}-{launch:x}-{:x}", random & 0xffff_ffff);
    pipe_name_in(
        std::env::var_os("XDG_RUNTIME_DIR").map(PathBuf::from).filter(|d| d.is_dir()),
        std::env::temp_dir(),
        &tag,
    )
}

fn pipe_name_in(runtime: Option<PathBuf>, tmp: PathBuf, tag: &str) -> String {
    // The producer gets the path as text.
    let usable = |p: PathBuf| p.into_os_string().into_string().ok().filter(|p| p.len() < 100);
    let in_runtime = runtime.and_then(|d| usable(d.join(format!("{tag}.sock"))));
    in_runtime.or_else(|| usable(tmp.join(tag).join("s"))).unwrap_or_else(|| format!("/tmp/{tag}/s"))
}

/// Server end of a per-launch Unix socket. One reader thread; writes are serialised.
pub struct PipeServer {
    path: PathBuf,
    /// The private folder `pipe_name` made for the socket, removed with it.
    dir: Option<PathBuf>,
    listener: UnixListener,
    stream: OnceLock<UnixStream>,
    write_lock: Mutex<()>,
}

impl PipeServer {
    pub fn create(name: &str) -> Result<Self, String> {
        let path = PathBuf::from(name);
        let mut dir = None;
        if path.file_name().is_some_and(|f| f == "s") {
            let d = path.parent().ok_or("bad socket path")?;
            std::fs::DirBuilder::new()
                .mode(0o700)
                .create(d)
                .map_err(|e| format!("cannot create {}: {e}", d.display()))?;
            dir = Some(d.to_path_buf());
        }
        let _ = std::fs::remove_file(&path);
        let listener = UnixListener::bind(&path).map_err(|e| format!("cannot listen on {}: {e}", path.display()))?;
        let _ = std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o600));
        listener.set_nonblocking(true).map_err(|e| e.to_string())?;
        Ok(Self { path, dir, listener, stream: OnceLock::new(), write_lock: Mutex::new(()) })
    }

    /// Waits for the producer to connect; `alive` is polled so a dead child ends the wait. Its process id needs no
    /// check: only this user can open the socket.
    pub fn connect(&self, _pid: u32, timeout: Duration, alive: impl Fn() -> bool) -> bool {
        let end = Instant::now() + timeout;
        loop {
            match self.listener.accept() {
                Ok((s, _)) => {
                    if s.set_nonblocking(false).is_err() {
                        return false;
                    }
                    let _ = self.stream.set(s);
                    self.remove_path();
                    return true;
                }
                Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {}
                Err(_) => return false,
            }
            if Instant::now() > end || !alive() {
                return false;
            }
            std::thread::sleep(Duration::from_millis(20));
        }
    }

    /// Only one reader thread calls this.
    pub fn read_exact(&self, buf: &mut [u8]) -> bool {
        self.stream.get().is_some_and(|mut s| s.read_exact(buf).is_ok())
    }

    /// The connection, once there is one.
    pub fn stream(&self) -> Option<&UnixStream> {
        self.stream.get()
    }

    /// Whether the other end of the connection belongs to this process, of this process's user.
    pub fn is_of(&self, pid: u32) -> bool {
        // SAFETY: the call takes nothing.
        let user = unsafe { libc::geteuid() };
        self.stream.get().and_then(peer) == Some((pid, user))
    }

    pub fn write_all(&self, data: &[u8]) -> bool {
        let _g = self.write_lock.lock().unwrap_or_else(|e| e.into_inner());
        self.stream.get().is_some_and(|mut s| s.write_all(data).is_ok())
    }

    /// Ends the connection; a blocked read returns.
    pub fn close(&self) {
        if let Some(s) = self.stream.get() {
            let _ = s.shutdown(std::net::Shutdown::Both);
        }
    }

    fn remove_path(&self) {
        let _ = std::fs::remove_file(&self.path);
        if let Some(d) = &self.dir {
            let _ = std::fs::remove_dir(d);
        }
    }
}

/// The process at the other end and its user.
fn peer(s: &UnixStream) -> Option<(u32, u32)> {
    #[cfg(target_os = "linux")]
    let (level, name, mut data) =
        (libc::SOL_SOCKET, libc::SO_PEERCRED, libc::ucred { pid: 0, uid: u32::MAX, gid: u32::MAX });
    #[cfg(not(target_os = "linux"))]
    let (level, name, mut data) = (libc::SOL_LOCAL, libc::LOCAL_PEERPID, 0i32);
    let mut size = size_of_val(&data) as libc::socklen_t;
    // SAFETY: `data` is writable for `size` bytes.
    let r = unsafe { libc::getsockopt(s.as_raw_fd(), level, name, (&raw mut data).cast(), &mut size) };
    if r != 0 {
        return None;
    }
    #[cfg(target_os = "linux")]
    return Some((data.pid as u32, data.uid));
    #[cfg(not(target_os = "linux"))]
    {
        let (mut user, mut group) = (u32::MAX, u32::MAX);
        // SAFETY: both pointers are to writable numbers.
        (unsafe { libc::getpeereid(s.as_raw_fd(), &mut user, &mut group) } == 0).then_some((data as u32, user))
    }
}

impl Drop for PipeServer {
    fn drop(&mut self) {
        self.remove_path();
    }
}

/// Puts the producer in its own process group, so it and its children are signalled together. When the app goes
/// away it sees its connection close and shuts down by itself.
pub fn own_group(cmd: &mut std::process::Command) {
    std::os::unix::process::CommandExt::process_group(cmd, 0);
}

/// The program with this name on the `PATH` of an environment.
#[cfg(target_os = "macos")]
pub fn on_path(name: &std::path::Path, env: &[(String, String)]) -> Option<PathBuf> {
    // The last one counts, as for the child.
    let (_, folders) = env.iter().rfind(|(k, _)| k == "PATH")?;
    let runs = |p: &PathBuf| p.metadata().is_ok_and(|m| m.is_file() && m.permissions().mode() & 0o111 != 0);
    std::env::split_paths(folders).filter(|d| d.is_absolute()).map(|d| d.join(name)).find(runs)
}

/// SIGTERM to the producer's process group, then SIGKILL if it is still there after 1.5 s.
pub fn terminate(pgid: i32) {
    if pgid <= 0 {
        return;
    }
    // SAFETY: the call takes no pointers.
    let signal = |s: i32| unsafe { libc::killpg(pgid, s) } == 0;
    signal(libc::SIGTERM);
    let t0 = Instant::now();
    while t0.elapsed() < Duration::from_millis(1500) {
        // Signal 0 sends nothing: it only says whether the group is still there.
        if !signal(0) {
            return;
        }
        std::thread::sleep(Duration::from_millis(20));
    }
    signal(libc::SIGKILL);
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::ffi::OsStrExt;

    #[test]
    fn a_folder_that_cannot_hold_the_socket_is_passed_over() {
        let name =
            |runtime: Option<&str>, tmp: &str| pipe_name_in(runtime.map(PathBuf::from), tmp.into(), "hvp-7-0-ff");
        assert_eq!(name(Some("/run/user/1"), "/var/tmp"), "/run/user/1/hvp-7-0-ff.sock");
        let long = format!("/{}", "x".repeat(90));
        assert_eq!(name(Some(&long), "/var/tmp"), "/var/tmp/hvp-7-0-ff/s");
        assert_eq!(name(None, &long), "/tmp/hvp-7-0-ff/s");
        // Not Unicode.
        let odd = PathBuf::from(std::ffi::OsStr::from_bytes(b"/tmp/caf\xe9"));
        assert_eq!(pipe_name_in(Some(odd.clone()), odd, "hvp-7-0-ff"), "/tmp/hvp-7-0-ff/s");
    }
}
