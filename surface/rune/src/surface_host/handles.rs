//! Linux: the second socket, by which the descriptors of the shared pictures come. The rules are in `protocol.h`.

use crate::ipc::PipeServer;
use crate::proto::{FENCE_HANDLE, MAX_SLOTS, POOL_HANDLES};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::os::unix::net::UnixStream;
use std::time::{Duration, Instant};

/// The producer sends the descriptors before the message that is being read, so they are there already.
const WAIT: Duration = Duration::from_secs(2);

/// What a message of descriptors belongs to: the pool with this number, or the frame `seq` of it.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub enum Owner {
    Pool,
    Frame(u64),
}

pub struct Handles {
    server: PipeServer,
    /// The process that the producer's hello names.
    producer: u32,
}

impl Handles {
    pub fn create(name: &str, producer: u32) -> Result<Self, String> {
        Ok(Self { server: PipeServer::create(name)?, producer })
    }

    /// The `count` descriptors of a pool or a frame. Those of earlier ones are closed. After an error nothing more can be
    /// taken: the socket is out of step with the connection.
    pub fn take(
        &self,
        gen_: u32,
        owner: Owner,
        count: usize,
        alive: impl Fn() -> bool,
    ) -> Result<Vec<OwnedFd>, String> {
        let end = Instant::now() + WAIT;
        if self.server.stream().is_none() && !self.server.connect(self.producer, WAIT, alive) {
            return Err("the producer did not connect to the socket for the pictures".into());
        }
        let stream = self.server.stream().ok_or("no socket for the pictures")?;
        if !self.server.is_of(self.producer) {
            return Err("the socket for the pictures is another process's".into());
        }
        loop {
            let left = end.saturating_duration_since(Instant::now()).max(Duration::from_millis(1));
            stream.set_read_timeout(Some(left)).map_err(|e| e.to_string())?;
            let (head, descriptors) = receive(stream).map_err(|e| format!("the descriptors did not come: {e}"))?;
            let (theirs, number) = parse(&head)?;
            match theirs.cmp(&(gen_, owner)) {
                std::cmp::Ordering::Less if Instant::now() < end => {}
                std::cmp::Ordering::Less => return Err("the descriptors did not come in time".into()),
                std::cmp::Ordering::Greater => return Err("the descriptors of a later message came".into()),
                std::cmp::Ordering::Equal => {
                    let said = if owner == Owner::Pool { number } else { 1 };
                    if said != count as u64 {
                        return Err(format!("descriptors for {said} pictures, not {count}"));
                    }
                    if descriptors.len() != count {
                        return Err(format!("{} descriptors, not {count}", descriptors.len()));
                    }
                    return Ok(descriptors);
                }
            }
        }
    }
}

/// A `HandleHeader`: what it belongs to, and its `number`.
fn parse(head: &[u8; 16]) -> Result<((u32, Owner), u64), String> {
    let word = |at: usize| u32::from_le_bytes(head[at..at + 4].try_into().unwrap());
    let number = u64::from_le_bytes(head[8..].try_into().unwrap());
    let owner = match word(0) {
        POOL_HANDLES => Owner::Pool,
        FENCE_HANDLE => Owner::Frame(number),
        kind => return Err(format!("descriptors of an unknown kind, {kind}")),
    };
    Ok(((word(4), owner), number))
}

/// One message: its bytes, which come in one piece, and its descriptors.
fn receive(s: &UnixStream) -> std::io::Result<([u8; 16], Vec<OwnedFd>)> {
    let mut head = [0; 16];
    // Aligned for a `cmsghdr`, and room for its head and the descriptors.
    let mut control = [0u64; 4 + MAX_SLOTS];
    let mut whole = libc::iovec { iov_base: head.as_mut_ptr().cast(), iov_len: head.len() };
    // SAFETY: all zeros is a valid `msghdr`.
    let mut m: libc::msghdr = unsafe { std::mem::zeroed() };
    m.msg_iov = &mut whole;
    m.msg_iovlen = 1;
    m.msg_control = control.as_mut_ptr().cast();
    // SAFETY: only computes a size.
    let room = unsafe { libc::CMSG_SPACE((MAX_SLOTS * size_of::<i32>()) as u32) };
    debug_assert!(room as usize <= size_of_val(&control));
    #[cfg(target_os = "linux")]
    let flags = libc::MSG_CMSG_CLOEXEC;
    #[cfg(not(target_os = "linux"))]
    let flags = 0;
    let n = loop {
        m.msg_controllen = room as _;
        // SAFETY: `m` points at `whole` and `control`, which are writable for the lengths it has.
        let n = unsafe { libc::recvmsg(s.as_raw_fd(), &mut m, flags) };
        let error = std::io::Error::last_os_error();
        if n >= 0 {
            break n as usize;
        }
        if error.kind() != std::io::ErrorKind::Interrupted {
            return Err(error);
        }
    };
    let mut descriptors = Vec::new();
    // SAFETY: the system filled `control` with whole control messages, `msg_controllen` bytes of them.
    let mut c = unsafe { libc::CMSG_FIRSTHDR(&m) };
    // SAFETY: CMSG_FIRSTHDR and CMSG_NXTHDR give null or a control message inside `control`.
    while let Some(part) = unsafe { c.as_ref() } {
        if (part.cmsg_level, part.cmsg_type) == (libc::SOL_SOCKET, libc::SCM_RIGHTS) {
            // SAFETY: an SCM_RIGHTS message holds `cmsg_len` bytes, its head included.
            let (data, size) = unsafe { (libc::CMSG_DATA(c), part.cmsg_len as usize - libc::CMSG_LEN(0) as usize) };
            for i in 0..size / size_of::<i32>() {
                // SAFETY: inside the message; each descriptor is new and this process's own.
                let fd = unsafe { OwnedFd::from_raw_fd(data.cast::<i32>().add(i).read_unaligned()) };
                #[cfg(not(target_os = "linux"))]
                // SAFETY: the call takes no pointers.
                unsafe {
                    libc::fcntl(fd.as_raw_fd(), libc::F_SETFD, libc::FD_CLOEXEC);
                }
                descriptors.push(fd);
            }
        }
        // SAFETY: as above.
        c = unsafe { libc::CMSG_NXTHDR(&m, c) };
    }
    let bad = |what: &str| Err(std::io::Error::new(std::io::ErrorKind::InvalidData, what));
    match n {
        0 => bad("the producer closed the socket"),
        16 if m.msg_flags & libc::MSG_CTRUNC != 0 => bad("too many of them"),
        16 => Ok((head, descriptors)),
        _ => bad("a message was cut short"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn header_bytes() {
        // The bytes that the producer's own test checks.
        let fence = [2, 0, 0, 0, 7, 0, 0, 0, 8, 7, 6, 5, 4, 3, 2, 1];
        assert_eq!(parse(&fence), Ok(((7, Owner::Frame(0x0102_0304_0506_0708)), 0x0102_0304_0506_0708)));
        let pool = [1, 0, 0, 0, 7, 0, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0];
        assert_eq!(parse(&pool), Ok(((7, Owner::Pool), 3)));
        assert!(parse(&[0; 16]).is_err());
    }

    #[test]
    fn descriptors_from_another_process_are_not_taken() {
        let name = super::super::supervisor::launch_name();
        let handles = Handles::create(&name, 1).unwrap();
        let _other = UnixStream::connect(&name).unwrap();
        let taken = handles.take(1, Owner::Pool, 1, || true);
        assert_eq!(taken.unwrap_err(), "the socket for the pictures is another process's");
    }

    #[test]
    fn a_pool_comes_before_its_frames_and_after_those_of_the_one_before() {
        let order =
            [(1, Owner::Pool), (1, Owner::Frame(1)), (1, Owner::Frame(9)), (2, Owner::Pool), (2, Owner::Frame(3))];
        assert!(order.is_sorted());
    }
}
