//! What the adapter needs from Windows: a named pipe for each launch, and handles that two processes share.

use std::sync::Mutex;
use std::time::{Duration, Instant};
use windows_sys::Win32::Foundation::*;
use windows_sys::Win32::Storage::FileSystem::*;
use windows_sys::Win32::System::IO::*;
use windows_sys::Win32::System::Pipes::*;
use windows_sys::Win32::System::Threading::*;

fn wide(s: &str) -> Vec<u16> {
    s.encode_utf16().chain(std::iter::once(0)).collect()
}

/// A raw handle that is closed on drop.
pub struct Handle(pub HANDLE);
// SAFETY: kernel handles belong to the process: any of its threads may use them, also at the same time.
unsafe impl Send for Handle {}
unsafe impl Sync for Handle {}
impl Drop for Handle {
    fn drop(&mut self) {
        if !self.0.is_null() && self.0 != INVALID_HANDLE_VALUE {
            // SAFETY: the handle is this value's own, and nothing uses it after it.
            unsafe { CloseHandle(self.0) };
        }
    }
}

fn last_error(call: &str) -> String {
    format!("{call} failed: {}", std::io::Error::last_os_error())
}

/// An event that stays signalled until it is reset.
fn event() -> Result<Handle, String> {
    // SAFETY: null stands for the default security and no name.
    let h = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
    if h.is_null() { Err(last_error("CreateEvent")) } else { Ok(Handle(h)) }
}

/// The pipe of one launch. Other users can see the names of pipes: with a random one, nobody can make it first.
pub fn pipe_name(pid: u32, launch: u64, random: u64) -> String {
    format!(r"\\.\pipe\hvp-rs-{pid}-{launch:x}-{random:x}")
}

/// Server end of a per-launch pipe. Overlapped, so a read and a write never serialise. Each operation has ended when
/// its function returns: the system writes to the `OVERLAPPED` and the buffer until then.
pub struct PipeServer {
    h: Handle,
    read_ev: Handle,
    write_ev: Handle,
    write_lock: Mutex<()>,
}

impl PipeServer {
    pub fn create(name: &str) -> Result<Self, String> {
        let n = wide(name);
        // SAFETY: the name ends with a zero and outlives the call.
        let h = unsafe {
            CreateNamedPipeW(
                n.as_ptr(),
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                1,
                1 << 20,
                1 << 20,
                0,
                std::ptr::null(),
            )
        };
        if h == INVALID_HANDLE_VALUE {
            return Err(last_error("CreateNamedPipe"));
        }
        Ok(Self { h: Handle(h), read_ev: event()?, write_ev: event()?, write_lock: Mutex::new(()) })
    }

    /// Waits for the process `pid` to connect; `alive` is polled so a dead child ends the wait. Other users can see
    /// the pipe's name: a program that connects in the producer's place is not taken.
    pub fn connect(&self, pid: u32, timeout: Duration, alive: impl Fn() -> bool) -> bool {
        let mut client = 0u32;
        // SAFETY: the id goes to a local.
        self.wait_for_client(timeout, alive)
            && unsafe { GetNamedPipeClientProcessId(self.h.0, &mut client) } != 0
            && client == pid
    }

    fn wait_for_client(&self, timeout: Duration, alive: impl Fn() -> bool) -> bool {
        let mut n = 0u32;
        // SAFETY: a structure of numbers and null handles, for which zero is a value.
        let mut ov: OVERLAPPED = unsafe { std::mem::zeroed() };
        ov.hEvent = self.read_ev.0;
        // SAFETY: `ov` stays in place until the connection was made or cancelled, on each way out of here.
        unsafe {
            ResetEvent(self.read_ev.0);
            if ConnectNamedPipe(self.h.0, &mut ov) == 0 {
                match GetLastError() {
                    ERROR_PIPE_CONNECTED => return true,
                    ERROR_IO_PENDING => {}
                    _ => return false,
                }
            }
            let end = Instant::now() + timeout;
            while WaitForSingleObject(self.read_ev.0, 50) != WAIT_OBJECT_0 {
                if Instant::now() > end || !alive() {
                    CancelIoEx(self.h.0, &ov);
                    GetOverlappedResult(self.h.0, &ov, &mut n, 1);
                    return false;
                }
            }
            GetOverlappedResult(self.h.0, &ov, &mut n, 0) != 0
        }
    }

    /// Reads into `n` bytes at `buf`, or writes them, and waits for the end of it.
    ///
    /// # Safety
    /// The bytes can be read, for a read also written, and nothing else changes them until this returns.
    unsafe fn io(&self, read: bool, buf: *mut u8, n: u32) -> Option<u32> {
        let ev = if read { &self.read_ev } else { &self.write_ev };
        let mut done = 0u32;
        // SAFETY: as in `wait_for_client`; `ov` and the buffer stay in place because the last call waits.
        unsafe {
            let mut ov: OVERLAPPED = std::mem::zeroed();
            ov.hEvent = ev.0;
            ResetEvent(ev.0);
            let ok = if read {
                ReadFile(self.h.0, buf, n, std::ptr::null_mut(), &mut ov)
            } else {
                WriteFile(self.h.0, buf, n, std::ptr::null_mut(), &mut ov)
            };
            if ok == 0 && GetLastError() != ERROR_IO_PENDING {
                return None;
            }
            (GetOverlappedResult(self.h.0, &ov, &mut done, 1) != 0).then_some(done)
        }
    }

    /// Only one reader thread calls this.
    pub fn read_exact(&self, buf: &mut [u8]) -> bool {
        let mut off = 0;
        while off < buf.len() {
            let left = &mut buf[off..];
            // SAFETY: at most the bytes of `left`, which is borrowed until the call is done.
            match unsafe { self.io(true, left.as_mut_ptr(), left.len().min(1 << 20) as u32) } {
                Some(n) if n > 0 => off += n as usize,
                _ => return false,
            }
        }
        true
    }

    pub fn write_all(&self, data: &[u8]) -> bool {
        let _g = self.write_lock.lock().unwrap_or_else(|e| e.into_inner());
        let mut off = 0;
        while off < data.len() {
            let left = &data[off..];
            // SAFETY: at most the bytes of `left`, which a write only reads.
            match unsafe { self.io(false, left.as_ptr() as *mut u8, left.len().min(1 << 20) as u32) } {
                Some(n) if n > 0 => off += n as usize,
                _ => return false,
            }
        }
        true
    }

    /// Ends the connection; a blocked read returns.
    pub fn close(&self) {
        // SAFETY: the pipe is open as long as `self`; null stands for each of its operations.
        unsafe {
            CancelIoEx(self.h.0, std::ptr::null());
            DisconnectNamedPipe(self.h.0);
        }
    }
}

/// A private duplicate of a handle the producer put into this process (it may close its own copy).
pub fn dup_own(h: usize) -> Option<HANDLE> {
    let mut out: HANDLE = std::ptr::null_mut();
    // SAFETY: the new handle goes to a local; for a value that is no handle the call fails.
    let ok = unsafe {
        let me = GetCurrentProcess();
        DuplicateHandle(me, h as HANDLE, me, &mut out, 0, 0, DUPLICATE_SAME_ACCESS)
    };
    (ok != 0).then_some(out)
}

/// Closes `remote` only while it still names the same kernel object as `mine`, so a value
/// the producer already closed (and the system reused) is never closed twice.
pub fn close_if_same(remote: usize, mine: HANDLE) -> bool {
    // SAFETY: the comparison fails for a value that is no handle, and the producer's own handle has no other user here.
    unsafe { CompareObjectHandles(remote as HANDLE, mine) != 0 && CloseHandle(remote as HANDLE) != 0 }
}

pub fn terminate(process: HANDLE) {
    // SAFETY: the call takes no pointers.
    unsafe { TerminateProcess(process, 9) };
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_the_started_program_may_connect() {
        let me = std::process::id();
        for (pid, taken) in [(me, true), (me + 1, false)] {
            let name = format!(r"\\.\pipe\hvp-test-{me}-{taken}");
            let pipe = PipeServer::create(&name).unwrap();
            let _client = std::fs::OpenOptions::new().read(true).write(true).open(&name).unwrap();
            assert_eq!(pipe.connect(pid, Duration::from_secs(10), || true), taken);
        }
    }
}
