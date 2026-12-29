//! Linux: dma-bufs, which Rune's own Vulkan device reads without a copy.

use super::shared::{Done, Importer, Picture, Pictures, SharedFrame};
use crate::proto::{CAP_DMABUF, ImportTarget};
use rune::NativeSurface;
use rune::native_surface::linux::{
    DRM_FORMAT_ABGR16161616F, DRM_FORMAT_ARGB8888, Dmabuf, DmabufBuffer, DmabufPlane, import_formats, import_target,
};
use std::sync::Arc;

pub struct Dmabufs;

impl Importer for Dmabufs {
    /// Rune knows its graphics card once the app's first window is there. A card without a name cannot be compared with
    /// the producer's.
    fn cap(&self) -> u32 {
        let target = self.target();
        if target.node.is_empty() || target.formats.is_empty() { 0 } else { CAP_DMABUF }
    }

    fn target(&self) -> ImportTarget {
        let node = import_target().and_then(|t| t.render_node).unwrap_or_default();
        let mut formats = import_formats();
        formats.retain(|(fourcc, _)| [DRM_FORMAT_ARGB8888, DRM_FORMAT_ABGR16161616F].contains(fourcc));
        ImportTarget { path: String::new(), node, formats }
    }

    fn import(&self, pool: Pictures, _producer: u32) -> Result<Vec<Box<dyn Picture>>, String> {
        let planes = pool.descriptors.into_iter().zip(pool.slots);
        planes
            .map(|(fd, at)| {
                let plane = DmabufPlane { fd, offset: at.offset, stride: at.stride, modifier: pool.modifier };
                let buffer = DmabufBuffer::new(plane, [pool.w, pool.h], pool.fourcc)?;
                Ok(Box::new(Shown(Arc::new(buffer))) as Box<dyn Picture>)
            })
            .collect()
    }
}

/// One picture. Rune opens it when it first draws it, and knows it again by this buffer.
struct Shown(Arc<DmabufBuffer>);

impl Picture for Shown {
    fn push(&self, surface: &NativeSurface, frame: SharedFrame, done: Done) -> Result<(), String> {
        // Rune drops the callback without a call when another frame came first: that drops `done` as well.
        let mut picture = Dmabuf::new(self.0.clone()).on_read(move |read| {
            if let Err(why) = read {
                done.failed(why);
            }
        });
        if let Some(fence) = frame.fence {
            picture = picture.acquire_fence(fence);
        }
        surface.push_dmabuf_oriented(picture, frame.seq, frame.orient)
    }
}
