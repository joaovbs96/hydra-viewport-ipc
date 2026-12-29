//! macOS: IOSurfaces, which the producer sends to a Mach port that it inherits. The message and its rules are in
//! `surface/producer/src/surface_port.h`.

use super::shared::{Done, Importer, Picture, Pictures, SharedFrame};
use crate::proto::{self, MAX_SLOTS};
use rune::NativeSurface;
use rune::native_surface::ColorInfo;
use rune::native_surface::macos::PixelBuffer;
use std::ffi::c_void;
use std::process::{Child, Command};
use std::sync::Mutex;
use std::time::{Duration, Instant};

/// The producer sends the surfaces before the message that is being read, so they are there already.
const WAIT: Duration = Duration::from_secs(2);

const SURFACE_MESSAGE: i32 = 0x6876_7031;

/// The declarations of `<mach/mach.h>`, `<bsm/libbsm.h>` and `<IOSurface/IOSurfaceRef.h>`.
mod sys {
    use super::{MAX_SLOTS, c_void};

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct Header {
        pub bits: u32,
        pub size: u32,
        pub remote: u32,
        pub local: u32,
        pub voucher: u32,
        pub id: i32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct PortDescriptor {
        pub name: u32,
        pad: u32,
        /// The disposition in the third byte, the type in the fourth.
        pub kind: u32,
    }

    /// `SurfaceMessage`
    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct Message {
        pub header: Header,
        pub descriptors: u32,
        pub ports: [PortDescriptor; MAX_SLOTS],
        pub gen_: u32,
        pub count: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct AuditToken([u32; 8]);

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct Received {
        pub message: Message,
        /// Type, size, sequence number and the sender's token of two words.
        trailer: [u32; 5],
        pub sender: AuditToken,
    }

    pub const RIGHT_RECEIVE: u32 = 1;
    pub const MAKE_SEND: u32 = 20;
    pub const LIMITS_INFO: i32 = 1;
    pub const COMPLEX: u32 = 0x8000_0000;
    /// MACH_RCV_MSG, MACH_RCV_TIMEOUT, and a trailer with the audit token.
    pub const RECEIVE: i32 = 0x2 | 0x100 | (3 << 24);
    pub const TOO_LARGE: i32 = 0x1000_4004;

    unsafe extern "C" {
        pub static mach_task_self_: u32;
        pub fn mach_port_allocate(task: u32, right: u32, name: *mut u32) -> i32;
        pub fn mach_port_insert_right(task: u32, name: u32, right: u32, kind: u32) -> i32;
        pub fn mach_port_set_attributes(task: u32, name: u32, flavor: i32, info: *const i32, count: u32) -> i32;
        pub fn mach_port_deallocate(task: u32, name: u32) -> i32;
        pub fn mach_port_mod_refs(task: u32, name: u32, right: u32, delta: i32) -> i32;
        #[cfg(test)]
        pub fn mach_port_get_attributes(task: u32, name: u32, flavor: i32, info: *mut u32, count: *mut u32) -> i32;
        pub fn mach_ports_lookup(task: u32, ports: *mut *mut u32, count: *mut u32) -> i32;
        pub fn mach_ports_register(task: u32, ports: *const u32, count: u32) -> i32;
        pub fn vm_deallocate(task: u32, address: usize, size: usize) -> i32;
        pub fn mach_msg(
            message: *mut Header,
            option: i32,
            send: u32,
            receive: u32,
            name: u32,
            timeout: u32,
            notify: u32,
        ) -> i32;
        pub fn mach_msg_destroy(message: *mut Header);
    }

    #[link(name = "bsm")]
    unsafe extern "C" {
        pub fn audit_token_to_pid(token: AuditToken) -> i32;
        pub fn audit_token_to_euid(token: AuditToken) -> u32;
    }

    #[link(name = "IOSurface", kind = "framework")]
    unsafe extern "C" {
        pub fn IOSurfaceLookupFromMachPort(port: u32) -> *mut c_void;
        pub fn IOSurfaceGetWidth(surface: *mut c_void) -> usize;
        pub fn IOSurfaceGetHeight(surface: *mut c_void) -> usize;
        pub fn IOSurfaceGetPixelFormat(surface: *mut c_void) -> u32;
        #[cfg(test)]
        pub fn IOSurfaceGetBytesPerRow(surface: *mut c_void) -> usize;
        #[cfg(test)]
        pub fn IOSurfaceGetBaseAddress(surface: *mut c_void) -> *mut c_void;
        #[cfg(test)]
        pub fn IOSurfaceLock(surface: *mut c_void, options: u32, seed: *mut u32) -> i32;
        #[cfg(test)]
        pub fn IOSurfaceUnlock(surface: *mut c_void, options: u32, seed: *mut u32) -> i32;
    }

    #[link(name = "CoreFoundation", kind = "framework")]
    unsafe extern "C" {
        pub fn CFRelease(object: *const c_void);
    }
}

fn task() -> u32 {
    // SAFETY: the system sets it before the program starts, and nothing changes it.
    unsafe { sys::mach_task_self_ }
}

/// An IOSurface of the producer, which this process keeps.
struct Surface(*mut c_void);

// SAFETY: an IOSurface can be kept, asked and released from every thread.
unsafe impl Send for Surface {}
// SAFETY: as above.
unsafe impl Sync for Surface {}

impl Surface {
    /// Its width, height and pixel format.
    fn shape(&self) -> (u32, u32, u32) {
        // SAFETY: the surface is alive as long as `self`.
        unsafe {
            (
                sys::IOSurfaceGetWidth(self.0) as u32,
                sys::IOSurfaceGetHeight(self.0) as u32,
                sys::IOSurfaceGetPixelFormat(self.0),
            )
        }
    }
}

impl Drop for Surface {
    fn drop(&mut self) {
        // SAFETY: the reference is this value's own.
        unsafe { sys::CFRelease(self.0) }
    }
}

/// The private port to which the producers of one host send their surfaces.
struct Port(u32);

impl Port {
    fn new() -> Option<Self> {
        let mut name = 0;
        // SAFETY: `name` is writable.
        if unsafe { sys::mach_port_allocate(task(), sys::RIGHT_RECEIVE, &mut name) } != 0 {
            return None;
        }
        // Room for pools that follow each other while this process is busy.
        let limit = 64;
        // SAFETY: the port is this process's own, and `limit` is the one number of this kind of attributes.
        unsafe {
            sys::mach_port_insert_right(task(), name, name, sys::MAKE_SEND);
            sys::mach_port_set_attributes(task(), name, sys::LIMITS_INFO, &limit, 1);
        }
        Some(Self(name))
    }

    /// Runs `start` while a new process inherits the port.
    fn offer<T>(&self, start: impl FnOnce() -> T) -> T {
        // The registered ports are the whole process's: one start at a time.
        static ONE: Mutex<()> = Mutex::new(());
        let _one = ONE.lock().unwrap_or_else(|e| e.into_inner());
        let (mut before, mut count) = (std::ptr::null_mut(), 0);
        // SAFETY: both are writable. The list that comes is this process's own, and is given back below.
        unsafe {
            if sys::mach_ports_lookup(task(), &mut before, &mut count) != 0 {
                return start();
            }
            sys::mach_ports_register(task(), &self.0, 1);
        }
        let result = start();
        // SAFETY: `before` has `count` ports, each with a reference that came with it.
        unsafe {
            sys::mach_ports_register(task(), before, count);
            for i in 0..count as usize {
                let port = *before.add(i);
                if port != 0 && port != u32::MAX {
                    sys::mach_port_deallocate(task(), port);
                }
            }
            sys::vm_deallocate(task(), before as usize, count as usize * size_of::<u32>());
        }
        result
    }

    /// The next message within this time; an error is Mach's.
    fn receive(&self, wait: Duration) -> Result<sys::Received, i32> {
        let mut r = sys::Received::default();
        let (size, wait) = (size_of_val(&r) as u32, wait.as_millis() as u32);
        // SAFETY: `r` is writable for the size that the call gets.
        match unsafe { sys::mach_msg(&mut r.message.header, sys::RECEIVE, 0, size, self.0, wait, 0) } {
            0 => Ok(r),
            e => Err(e),
        }
    }

    /// Lets go of every message that waits.
    fn clear(&self) {
        loop {
            match self.receive(Duration::ZERO) {
                // SAFETY: a message that came, with the rights in it.
                Ok(mut r) => unsafe { sys::mach_msg_destroy(&mut r.message.header) },
                Err(sys::TOO_LARGE) => {} // the system has destroyed it
                Err(_) => return,
            }
        }
    }

    /// The surfaces of a pool. Those of older pools and of other processes are let go.
    fn take(&self, producer: u32, gen_: u32, count: usize) -> Result<Vec<Surface>, String> {
        let end = Instant::now() + WAIT;
        loop {
            let left = end.saturating_duration_since(Instant::now());
            let mut r = match self.receive(left) {
                Ok(r) => r,
                Err(sys::TOO_LARGE) if !left.is_zero() => continue, // the system has destroyed it
                Err(e) => return Err(format!("the pictures did not come: Mach error {e:#x}")),
            };
            let taken = open(&r, producer, gen_, count);
            // SAFETY: a message that came, with the rights in it. The surfaces need their ports no more.
            unsafe { sys::mach_msg_destroy(&mut r.message.header) };
            if let Some(taken) = taken {
                return taken;
            }
        }
    }
}

impl Drop for Port {
    fn drop(&mut self) {
        // SAFETY: both rights are this value's own.
        unsafe {
            sys::mach_port_deallocate(task(), self.0);
            sys::mach_port_mod_refs(task(), self.0, sys::RIGHT_RECEIVE, -1);
        }
    }
}

/// The surfaces in a message; None when it is to be passed over.
fn open(r: &sys::Received, producer: u32, gen_: u32, count: usize) -> Option<Result<Vec<Surface>, String>> {
    let m = &r.message;
    // SAFETY: the calls only read the token; geteuid takes nothing.
    let ours = unsafe {
        sys::audit_token_to_pid(r.sender) as u32 == producer && sys::audit_token_to_euid(r.sender) == libc::geteuid()
    };
    let whole = m.header.id == SURFACE_MESSAGE
        && m.header.bits & sys::COMPLEX != 0
        && m.header.size as usize == size_of_val(m)
        && m.descriptors as usize == MAX_SLOTS
        && m.ports.iter().all(|p| p.kind >> 24 == 0);
    if !ours || !whole || m.gen_ < gen_ {
        return None;
    }
    if m.gen_ > gen_ {
        return Some(Err("the pictures of a later pool came".into()));
    }
    if m.count as usize != count || count > MAX_SLOTS {
        return Some(Err(format!("{} pictures, not {count}", m.count)));
    }
    let surfaces = m.ports[..count].iter().map(|p| {
        // SAFETY: the call checks the port; what it gives has a reference for the caller.
        let surface = unsafe { sys::IOSurfaceLookupFromMachPort(p.name) };
        (!surface.is_null()).then_some(Surface(surface)).ok_or_else(|| "a picture is no IOSurface".to_string())
    });
    Some(surfaces.collect())
}

/// Takes the pictures of producers that share IOSurfaces. Each graphics card of the computer can read them, so it needs to
/// know nothing of the one that Rune draws on.
pub struct Surfaces(Port);

impl Surfaces {
    /// None without a port: then the frames come as pixels.
    pub fn new() -> Option<Self> {
        Port::new().map(Self)
    }

    fn open(&self, pool: &Pictures, producer: u32) -> Result<Vec<Shown>, String> {
        let surfaces = self.0.take(producer, pool.gen_, pool.slots.len())?;
        surfaces
            .into_iter()
            .map(|surface| {
                if surface.shape() != (pool.w, pool.h, pool.fourcc) {
                    return Err(format!("a picture of {:?}, not {}x{}", surface.shape(), pool.w, pool.h));
                }
                // SAFETY: the surface is alive. The producer draws into it only while Rune does not hold it: `push` gives
                // the slot back from Rune's release.
                let buffer = unsafe { PixelBuffer::from_iosurface(surface.0, ColorInfo::default()) }?;
                if buffer.format()? != pool.format {
                    return Err("a picture in another format than its pool".into());
                }
                Ok(Shown { buffer, _surface: surface })
            })
            .collect()
    }
}

impl Importer for Surfaces {
    fn cap(&self) -> u32 {
        proto::CAP_IOSURFACE
    }

    fn spawn(&self, cmd: &mut Command) -> std::io::Result<Child> {
        self.0.offer(|| cmd.spawn())
    }

    fn forget(&self) {
        self.0.clear();
    }

    fn import(&self, pool: Pictures, producer: u32) -> Result<Vec<Box<dyn Picture>>, String> {
        Ok(self.open(&pool, producer)?.into_iter().map(|s| Box::new(s) as Box<dyn Picture>).collect())
    }
}

struct Shown {
    buffer: PixelBuffer,
    _surface: Surface,
}

impl Picture for Shown {
    fn push(&self, surface: &NativeSurface, frame: SharedFrame, done: Done) -> Result<(), String> {
        // The callback runs in every case, also when this push fails.
        surface.push_oriented(self.buffer.clone().on_release(move || drop(done)), frame.seq, frame.orient)
    }
}

#[cfg(test)]
#[path = "surfaces_tests.rs"]
mod tests;
