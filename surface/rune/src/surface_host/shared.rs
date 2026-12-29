//! Linux and macOS: what the adapter needs from the platform to show a producer's pictures without a copy.

use crate::proto::ImportTarget;
use rune::NativeSurface;
use rune::native_surface::{Format, Orient};
use std::os::fd::OwnedFd;
use std::process::{Child, Command};

/// Opens the pictures of a producer's pools in this process.
pub trait Importer: Send + Sync {
    /// The way it takes them, `proto::CAP_IOSURFACE` or `CAP_DMABUF`; 0 while it cannot take any.
    fn cap(&self) -> u32;

    /// For dma-bufs: the graphics card, and what it can import. The host adds the path.
    fn target(&self) -> ImportTarget {
        ImportTarget::default()
    }

    /// Starts the producer, with what its pictures need to find their way here.
    fn spawn(&self, cmd: &mut Command) -> std::io::Result<Child> {
        cmd.spawn()
    }

    /// Lets go of the pictures that came and that nobody will open: those of a pool that is dropped, or of a producer that
    /// is gone. Does not wait.
    fn forget(&self) {}

    /// The pictures of a pool from the producer with this process id (that of its hello), one for each of `pool.slots`. It may wait for them,
    /// but not for long: nothing else is read from the producer meanwhile.
    fn import(&self, pool: Pictures, producer: u32) -> Result<Vec<Box<dyn Picture>>, String>;
}

/// A picture that Rune can draw, again and again.
pub trait Picture: Send + Sync {
    /// Hands it to Rune. `done` goes along, and is dropped when Rune's graphics card reads the picture no more; an error
    /// that shows only when Rune draws goes to `Done::failed`.
    fn push(&self, surface: &NativeSurface, frame: SharedFrame, done: Done) -> Result<(), String>;
}

/// A pool, as its message describes it.
#[cfg_attr(not(test), allow(dead_code))]
pub struct Pictures {
    pub gen_: u32,
    pub w: u32,
    pub h: u32,
    pub format: Format,
    /// The DRM format of dma-bufs, the pixel format of IOSurfaces.
    pub fourcc: u32,
    /// Of the DRM format.
    pub modifier: u64,
    pub slots: Vec<Plane>,
    /// Those of dma-bufs, one for each slot.
    pub descriptors: Vec<OwnedFd>,
}

/// Where the rows of a slot lie, in bytes.
#[cfg_attr(not(test), allow(dead_code))]
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Plane {
    pub stride: u32,
    pub offset: u32,
}

#[cfg_attr(not(test), allow(dead_code))]
pub struct SharedFrame {
    pub seq: u64,
    pub orient: Orient,
    /// A sync_file: the picture is finished once it is signalled. Without one it is finished.
    pub fence: Option<OwnedFd>,
}

/// Gives a slot back to the producer when it is dropped, whether Rune drew the frame, replaced it or refused it.
pub struct Done(Option<Box<dyn FnOnce(Option<String>) + Send>>);

impl Done {
    pub fn new(f: impl FnOnce(Option<String>) + Send + 'static) -> Self {
        Self(Some(Box::new(f)))
    }

    /// The picture cannot be drawn: the frames come as pixels from now on.
    #[cfg_attr(not(test), allow(dead_code))]
    pub fn failed(mut self, why: String) {
        if let Some(f) = self.0.take() {
            f(Some(why));
        }
    }
}

impl Drop for Done {
    fn drop(&mut self) {
        if let Some(f) = self.0.take() {
            f(None);
        }
    }
}

/// The importer of this platform.
pub fn importer() -> Option<Box<dyn Importer>> {
    #[cfg(target_os = "macos")]
    return super::surfaces::Surfaces::new().map(|s| Box::new(s) as _);
    #[cfg(target_os = "linux")]
    return Some(Box::new(super::dmabuf::Dmabufs));
    #[cfg(not(any(target_os = "macos", target_os = "linux")))]
    None
}
