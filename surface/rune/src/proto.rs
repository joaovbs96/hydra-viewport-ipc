//! The viewport surface's wire format, versions 1 and 2: the app's side of `surface/producer/src/protocol.h`.
//! Message: [u32 length][u16 type][u16 flags] then payload, little endian.

use crate::{Stop, View};
use serde_json::Value;

/// The newest protocol version that this crate speaks.
pub const PROTOCOL: u32 = 2;
/// The oldest one that it still speaks.
pub const MIN_PROTOCOL: u32 = 1;

/// Frame kinds, as the hello's `capsMask` and the welcome's caps (protocol 2).
pub const CAP_TEXTURE: u32 = 1;
pub const CAP_CPU: u32 = 2;
pub const CAP_IOSURFACE: u32 = 4;
pub const CAP_DMABUF: u32 = 8;
/// Those of them that need no copy through memory.
pub const CAP_SHARED: u32 = CAP_TEXTURE | CAP_IOSURFACE | CAP_DMABUF;

/// The kinds of messages with descriptors.
#[cfg_attr(windows, allow(dead_code))]
pub const POOL_HANDLES: u32 = 1;
#[cfg_attr(windows, allow(dead_code))]
pub const FENCE_HANDLE: u32 = 2;
/// The most slots of a pool.
#[cfg_attr(windows, allow(dead_code))]
pub const MAX_SLOTS: usize = 16;
const MAX_PATH: usize = 107;
const MAX_NODE: usize = 255;
const MAX_FORMATS: usize = 1024;
const MAX_REASON: usize = 200;

/// What this side can import when it takes dma-bufs.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct ImportTarget {
    /// The socket for descriptors, or nothing when none can come.
    pub path: String,
    /// The render node of its graphics card, or nothing when it is not known.
    pub node: String,
    /// DRM formats and modifiers.
    pub formats: Vec<(u32, u64)>,
}

/// A whole number of a message; 0 when it is missing, or too large for 32 bits.
pub fn number(message: &Value, key: &str) -> u32 {
    message[key].as_u64().and_then(|n| n.try_into().ok()).unwrap_or(0)
}

/// The version and caps to use with the producer that sent this hello, or why there is none, on a side that takes the
/// frame kinds `ours`. `v` is the oldest version it speaks and `vmax` the newest; an early producer sends only `v`.
pub fn agree(hello: &Value, ours: u32) -> Result<(u32, u32), Stop> {
    let oldest = number(hello, "v");
    let newest = number(hello, "vmax").max(oldest);
    let version = newest.min(PROTOCOL);
    if version < MIN_PROTOCOL || version < oldest {
        return Err(Stop::Protocol { oldest, newest });
    }
    // A producer before capsMask sends every frame kind.
    let mut caps = ours & hello["capsMask"].as_u64().map_or(CAP_TEXTURE | CAP_CPU, |m| m as u32);
    if version < 2 {
        // Its welcome has no caps: the producer goes by those that every version has.
        caps &= CAP_TEXTURE | CAP_CPU;
    }
    if caps == 0 {
        return Err(Stop::Frames);
    }
    Ok((version, caps))
}

// From the producer.
pub const HELLO: u16 = 1;
pub const POOL: u16 = 2;
pub const FRAME: u16 = 3;
pub const CPU_FRAME: u16 = 4;
pub const APP: u16 = 5;
pub const LOG: u16 = 7;
pub const MODE: u16 = 8;
// To the producer.
pub const WELCOME: u16 = 101;
pub const RELEASE: u16 = 102;
pub const INPUT: u16 = 103;
pub const RESIZE: u16 = 104;
pub const VISIBILITY: u16 = 105;
pub const READY: u16 = 106;
pub const APP_IN: u16 = 107;
pub const SET_MODE: u16 = 108;
pub const QUIT: u16 = 109;

pub const MAX_MESSAGE: u32 = 256 << 20;

pub fn message(kind: u16, payload: &[u8]) -> Vec<u8> {
    let mut m = Vec::with_capacity(8 + payload.len());
    m.extend_from_slice(&(payload.len() as u32).to_le_bytes());
    m.extend_from_slice(&kind.to_le_bytes());
    m.extend_from_slice(&0u16.to_le_bytes());
    m.extend_from_slice(payload);
    m
}

/// The reply to the hello, in the agreed `version`; from protocol 2 it ends with the agreed caps, and for dma-bufs with
/// what this side can import.
pub fn welcome(version: u32, caps: u32, main_pid: u32, cpu: bool, view: &View, target: &ImportTarget) -> Vec<u8> {
    let mut b = Vec::with_capacity(26);
    for v in [version, main_pid, view.w, view.h] {
        b.extend_from_slice(&v.to_le_bytes());
    }
    b.extend_from_slice(&view.dpr.to_le_bytes());
    b.push(cpu as u8);
    b.push(view.visible as u8);
    if version >= 2 {
        b.extend_from_slice(&caps.to_le_bytes());
        if caps & CAP_DMABUF != 0 {
            for (text, most) in [(&target.path, MAX_PATH), (&target.node, MAX_NODE)] {
                // One that is too long is as good as none.
                let text = Some(text.as_bytes()).filter(|t| t.len() <= most).unwrap_or_default();
                b.extend_from_slice(&(text.len() as u16).to_le_bytes());
                b.extend_from_slice(text);
            }
            let formats = &target.formats[..target.formats.len().min(MAX_FORMATS)];
            b.extend_from_slice(&(formats.len() as u16).to_le_bytes());
            for (fourcc, modifier) in formats {
                b.extend_from_slice(&fourcc.to_le_bytes());
                b.extend_from_slice(&modifier.to_le_bytes());
            }
        }
    }
    b
}

/// Asks for CPU frames, or for shared ones, and says why.
pub fn set_mode(cpu: bool, why: &str) -> Vec<u8> {
    let mut b = vec![cpu as u8];
    b.extend_from_slice(&why.as_bytes()[..why.floor_char_boundary(MAX_REASON)]);
    b
}

pub fn release(gen_: u32, slot: u32) -> Vec<u8> {
    let mut b = gen_.to_le_bytes().to_vec();
    b.extend_from_slice(&slot.to_le_bytes());
    b
}

pub fn resize(w: u32, h: u32, dpr: f32) -> Vec<u8> {
    let mut b = w.to_le_bytes().to_vec();
    b.extend_from_slice(&h.to_le_bytes());
    b.extend_from_slice(&dpr.to_le_bytes());
    b
}

/// Splits a producer payload into its JSON head and binary tail.
pub fn split_json(body: &[u8]) -> Option<(Value, &[u8])> {
    if body.len() < 4 {
        return None;
    }
    let jl = u32::from_le_bytes(body[0..4].try_into().ok()?) as usize;
    let json = body.get(4..4 + jl)?;
    let v = serde_json::from_slice(json).ok()?;
    Some((v, &body[4 + jl..]))
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    const VIEW: View = View { w: 1280, h: 720, dpr: 1.25, visible: true };

    // The byte layouts of protocol.h, which the producer's own tests check as well.
    #[test]
    fn welcome_v1_bytes() {
        let b = welcome(1, CAP_TEXTURE | CAP_CPU, 4242, true, &VIEW, &ImportTarget::default());
        assert_eq!(b, [0x01, 0, 0, 0, 0x92, 0x10, 0, 0, 0, 0x05, 0, 0, 0xd0, 0x02, 0, 0, 0, 0, 0xa0, 0x3f, 0x01, 0x01]);
    }

    #[test]
    fn welcome_v2_appends_caps() {
        let b = welcome(2, CAP_TEXTURE | CAP_CPU, 4242, true, &VIEW, &ImportTarget::default());
        assert_eq!(b.len(), 26);
        assert_eq!(b[0..4], [2, 0, 0, 0]);
        assert_eq!(b[4..22], welcome(1, 0, 4242, true, &VIEW, &ImportTarget::default())[4..22]);
        assert_eq!(b[22..26], [0x03, 0, 0, 0]);
    }

    #[test]
    fn a_welcome_for_dma_bufs_ends_with_the_import_target() {
        let mut target = ImportTarget {
            path: "/s".into(),
            node: "card".into(),
            formats: vec![(0x3432_5241, 0), (0x3432_5241, 0x0100_0000_0000_0001)],
        };
        let b = welcome(2, CAP_CPU | CAP_DMABUF, 1, false, &VIEW, &target);
        assert_eq!(b[22..26], [0x0a, 0, 0, 0]);
        // The bytes that the producer's own test reads.
        let mut end = b"\x02\0/s\x04\0card\x02\0".to_vec();
        end.extend_from_slice(b"AR24\0\0\0\0\0\0\0\0AR24\x01\0\0\0\0\0\0\x01");
        assert_eq!(b[26..], end);
        // Never more than the producer takes.
        target = ImportTarget { path: "p".repeat(108), node: "n".repeat(256), formats: vec![(1, 2); 2000] };
        let b = welcome(2, CAP_CPU | CAP_DMABUF, 1, false, &VIEW, &target);
        assert_eq!((b.len(), &b[26..32]), (32 + 1024 * 12, &[0, 0, 0, 0, 0, 4][..]));
    }

    #[test]
    fn the_reason_of_a_mode_is_short() {
        assert_eq!(set_mode(true, "why"), b"\x01why");
        assert_eq!(set_mode(false, ""), [0]);
        assert_eq!(set_mode(true, &"\u{e9}".repeat(150)).len(), 201);
        assert_eq!(set_mode(true, &format!("a{}", "\u{e9}".repeat(150))).len(), 200);
    }

    #[test]
    fn release_bytes() {
        assert_eq!(release(7, 3), [7, 0, 0, 0, 3, 0, 0, 0]);
    }

    #[test]
    fn header_bytes() {
        let m = message(WELCOME, &[0; 22]);
        assert_eq!(m[..8], [0x16, 0, 0, 0, 0x65, 0, 0, 0]);
        assert_eq!(m.len(), 30);
    }

    /// The numbers of the producer's headers, which are in the same repository.
    #[test]
    fn the_numbers_are_those_of_the_producer() {
        let number = |text: &str, name: &str| -> u32 {
            let (_, value) = text.split_once(&format!("{name} = ")).unwrap_or_else(|| panic!("no {name}"));
            value.split(|c: char| !c.is_ascii_digit()).next().unwrap().parse().unwrap()
        };
        let wire = include_str!("../../producer/src/protocol.h");
        for (name, ours) in [
            ("kHello", HELLO),
            ("kPool", POOL),
            ("kFrame", FRAME),
            ("kCpuFrame", CPU_FRAME),
            ("kApp", APP),
            ("kLog", LOG),
            ("kMode", MODE),
            ("kWelcome", WELCOME),
            ("kRelease", RELEASE),
            ("kInput", INPUT),
            ("kResize", RESIZE),
            ("kVisibility", VISIBILITY),
            ("kReady", READY),
            ("kAppIn", APP_IN),
            ("kSetMode", SET_MODE),
            ("kQuit", QUIT),
        ] {
            assert_eq!(number(wire, name), u32::from(ours), "{name}");
        }
        for (name, ours) in [
            ("kCapTexture", CAP_TEXTURE),
            ("kCapCpu", CAP_CPU),
            ("kCapIOSurface", CAP_IOSURFACE),
            ("kCapDmabuf", CAP_DMABUF),
            ("kPoolHandles", POOL_HANDLES),
            ("kFenceHandle", FENCE_HANDLE),
            ("kMaxSlots", MAX_SLOTS as u32),
            ("kMaxPath", MAX_PATH as u32),
            ("kMaxNode", MAX_NODE as u32),
            ("kMaxFormats", MAX_FORMATS as u32),
            ("kMaxReason", MAX_REASON as u32),
        ] {
            assert_eq!(number(wire, name), ours, "{name}");
        }
        let library = include_str!("../../producer/include/hydra_viewport_producer.h");
        assert_eq!(
            (number(library, "kMinProtocolVersion"), number(library, "kProtocolVersion")),
            (MIN_PROTOCOL, PROTOCOL)
        );
    }

    #[test]
    fn hello_versions() {
        let version = |h: Value| agree(&h, CAP_TEXTURE | CAP_CPU).map(|a| a.0);
        assert_eq!(version(json!({ "v": 1 })), Ok(1));
        assert_eq!(version(json!({ "v": 2, "capsMask": 3 })), Ok(2));
        assert_eq!(version(json!({ "v": 1, "vmax": 2, "capsMask": 3 })), Ok(2));
        assert_eq!(version(json!({ "v": 1, "vmax": 9 })), Ok(PROTOCOL));
        for bad in [
            json!({}),
            json!({ "v": 0 }),
            json!({ "v": 3 }),
            json!({ "v": 3, "vmax": 5 }),
            json!({ "v": 4294967297u64 }),
        ] {
            assert!(matches!(version(bad), Err(Stop::Protocol { .. })));
        }
    }

    #[test]
    fn hello_caps() {
        let caps = |hello: Value, ours| agree(&hello, ours).map(|a| a.1);
        let windows = CAP_TEXTURE | CAP_CPU;
        assert_eq!(caps(json!({ "v": 1 }), windows), Ok(windows));
        assert_eq!(caps(json!({ "v": 1, "vmax": 2, "capsMask": CAP_CPU }), windows), Ok(CAP_CPU));
        assert_eq!(caps(json!({ "v": 1, "capsMask": 0 }), windows), Err(Stop::Frames));
        // Dma-bufs need both sides, and a version whose welcome can say so. A producer of before never means them.
        let linux = CAP_CPU | CAP_DMABUF;
        assert_eq!(caps(json!({ "v": 1, "vmax": 2, "capsMask": linux }), linux), Ok(linux));
        assert_eq!(caps(json!({ "v": 1, "vmax": 2, "capsMask": linux }), CAP_CPU), Ok(CAP_CPU));
        assert_eq!(caps(json!({ "v": 1, "vmax": 2, "capsMask": linux }), CAP_CPU | CAP_IOSURFACE), Ok(CAP_CPU));
        assert_eq!(caps(json!({ "v": 1, "capsMask": linux }), linux), Ok(CAP_CPU));
        assert_eq!(caps(json!({ "v": 1 }), linux), Ok(CAP_CPU));
    }

    #[test]
    fn json_payloads() {
        let mut body = 9u32.to_le_bytes().to_vec();
        body.extend_from_slice(br#"{"seq":7}xyz"#);
        let (v, tail) = split_json(&body).unwrap();
        assert_eq!((v["seq"].as_u64(), tail), (Some(7), &b"xyz"[..]));
        // Cut short, a length past the end, and text that is not JSON.
        assert!(split_json(&body[..3]).is_none());
        assert!(split_json(&body[..10]).is_none());
        assert!(split_json(&[0xff, 0xff, 0xff, 0xff, b'{']).is_none());
        assert!(split_json(&[1, 0, 0, 0, b'{']).is_none());
    }
}
