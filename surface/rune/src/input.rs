//! The input that an app passes on to its producer.

/// `hvp::InputKind`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum InputKind {
    PointerDown = 1,
    PointerUp = 2,
    PointerMove = 3,
    Wheel = 4,
    KeyDown = 5,
    KeyUp = 6,
    PointerLeave = 7,
}

/// An event of the pointer or the keyboard, with the web's numbers for buttons and its names for keys.
#[derive(Clone, Debug)]
pub struct Input {
    pub kind: InputKind,
    /// The button that changed: 0 left, 1 middle, 2 right.
    pub button: u8,
    /// The modifier keys that are down: 1 Shift, 2 Ctrl, 4 Alt, 8 Meta.
    pub mods: u16,
    /// The buttons that are down: 1 left, 2 right, 4 middle.
    pub buttons: u32,
    /// The pointer's place, in pixels of the picture.
    pub x: f32,
    pub y: f32,
    /// How far the wheel or the pointer moved.
    pub dx: f32,
    pub dy: f32,
    /// The key, as `KeyboardEvent.key` names it; the producer gets at most 23 bytes.
    pub key: String,
}

impl Input {
    pub fn pointer(kind: InputKind, button: u8, buttons: u32, x: f32, y: f32) -> Self {
        Self { kind, button, mods: 0, buttons, x, y, dx: 0.0, dy: 0.0, key: String::new() }
    }

    pub(crate) fn encode(&self) -> Vec<u8> {
        let mut b = vec![0u8; 48];
        b[0] = self.kind as u8;
        b[1] = self.button;
        b[2..4].copy_from_slice(&self.mods.to_le_bytes());
        b[4..8].copy_from_slice(&self.buttons.to_le_bytes());
        for (v, at) in [self.x, self.y, self.dx, self.dy].into_iter().zip((8..).step_by(4)) {
            b[at..at + 4].copy_from_slice(&v.to_le_bytes());
        }
        let n = self.key.floor_char_boundary(23);
        b[24..24 + n].copy_from_slice(&self.key.as_bytes()[..n]);
        b
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn input_bytes() {
        let mut i = Input {
            kind: InputKind::PointerDown,
            button: 2,
            mods: 5,
            buttons: 4,
            x: 10.5,
            y: 20.25,
            dx: -1.0,
            dy: 0.5,
            key: "Shift".into(),
        };
        let mut want = vec![
            0x01, 0x02, 0x05, 0, 0x04, 0, 0, 0, 0, 0, 0x28, 0x41, 0, 0, 0xa2, 0x41, 0, 0, 0x80, 0xbf, 0, 0, 0, 0x3f,
        ];
        want.extend_from_slice(b"Shift");
        want.resize(48, 0);
        assert_eq!(i.encode(), want);
        // The name ends with a zero, and no letter is cut.
        i.key = "\u{e9}".repeat(20);
        assert_eq!((i.encode().len(), &i.encode()[44..]), (48, &[0xc3, 0xa9, 0, 0][..]));
    }
}
