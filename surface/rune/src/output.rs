//! The output of a producer, line by line.

use std::collections::VecDeque;
use std::io::{BufRead, Read};

/// A longer line of the producer's output is taken in pieces.
const LONGEST_LINE: u64 = 64 << 10;

/// Each line of `r` without its end, until the end of the stream. Bytes that are not UTF-8 are replaced:
/// stopping there would close the pipe, and the producer's next write would end it.
pub fn lossy_lines(mut r: impl BufRead, mut line: impl FnMut(String)) {
    let mut b = Vec::new();
    while r.by_ref().take(LONGEST_LINE).read_until(b'\n', &mut b).is_ok_and(|n| n > 0) {
        let s = b.strip_suffix(b"\n").unwrap_or(&b);
        line(String::from_utf8_lossy(s.strip_suffix(b"\r").unwrap_or(s)).into_owned());
        b.clear();
    }
}

/// The start of a producer's error output: it says when one could not load its libraries.
#[derive(Default)]
pub struct FirstLines {
    pub lines: Vec<String>,
    /// The output has ended.
    pub ended: bool,
}

impl FirstLines {
    pub fn take(&mut self, line: &str) {
        if self.lines.len() < 64 {
            self.lines.push(line.into());
        }
    }
}

/// The newest lines of the producer's error output.
#[derive(Default)]
pub struct Tail(VecDeque<String>);

impl Tail {
    const KEEP: usize = 8;
    const WIDTH: usize = 300;

    pub fn push(&mut self, line: &str) {
        let line = line.trim_end();
        if line.is_empty() {
            return;
        }
        if self.0.len() == Self::KEEP {
            self.0.pop_front();
        }
        self.0.push_back(line.chars().take(Self::WIDTH).collect());
    }

    pub fn lines(&self) -> Vec<String> {
        self.0.iter().cloned().collect()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_line_that_is_not_utf8_does_not_end_the_output() {
        let mut got = Vec::new();
        lossy_lines(&b"one\r\n\xc3\n\ntwo"[..], |l| got.push(l));
        assert_eq!(got, ["one", "\u{fffd}", "", "two"]);
    }

    #[test]
    fn output_without_a_line_end_comes_in_pieces() {
        let mut got = Vec::new();
        lossy_lines(&vec![b'x'; 150_000][..], |l| got.push(l.len()));
        assert_eq!(got, [65_536, 65_536, 18_928]);
    }

    #[test]
    fn the_tail_keeps_the_newest_lines() {
        let mut t = Tail::default();
        for i in 0..20 {
            t.push(&format!("line {i}\r"));
            t.push("  ");
        }
        t.push(&"é".repeat(1000));
        let l = t.lines();
        assert_eq!(l.len(), Tail::KEEP);
        assert_eq!(l[0], "line 13");
        assert_eq!(l[7].chars().count(), Tail::WIDTH);
    }
}
