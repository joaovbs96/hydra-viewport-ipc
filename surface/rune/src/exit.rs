//! What the end of a producer means.

use crate::Stop;

/// Whether a producer that was asked to quit did so: with 0, with 4 when its connection was closed, or with 3 when that
/// was before it had its welcome. Its own limit (7), a lost graphics device or a failed step (5) and a crash are
/// errors at any time.
pub fn clean_exit(code: Option<i32>, greeted: bool) -> bool {
    matches!((code, greeted), (Some(0 | 4), _) | (Some(3), false))
}

/// Why a producer that exited before its hello cannot load its libraries, if that is what happened: it was built
/// against others, or a file is missing. Starting it again would fail the same way.
pub fn loader_failure(code: i32, stderr: &[String]) -> Option<Stop> {
    if cfg!(windows) {
        return match code as u32 {
            0xC000_0139 => Some(Stop::LibraryMismatch), // STATUS_ENTRYPOINT_NOT_FOUND
            0xC000_0135 => Some(Stop::LibraryMissing),  // STATUS_DLL_NOT_FOUND
            _ => None,
        };
    }
    let has = |t: &str| stderr.iter().any(|l| l.contains(t));
    if has("undefined symbol") || has("Symbol not found") {
        return Some(Stop::LibraryMismatch);
    }
    (code == 127 || has("Library not loaded")).then_some(Stop::LibraryMissing)
}

/// How the producer ended, for the message.
pub fn exit_text(s: std::process::ExitStatus) -> String {
    match s.code() {
        // hvp::kExitDeviceLost
        Some(5) => "the graphics device was lost, or a step of the shutdown failed".into(),
        // Windows reports a crash as a status such as 0xC0000005.
        Some(c) if c < 0 => format!("it crashed (0x{:08X})", c as u32),
        Some(c) => format!("exit code {c}"),
        None => format!("it crashed ({s})"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_a_clean_exit_is_no_error() {
        for code in [0, 4] {
            assert!(clean_exit(Some(code), true) && clean_exit(Some(code), false));
        }
        assert!(clean_exit(Some(3), false) && !clean_exit(Some(3), true));
        // A lost device, its own limit, an access violation, and a signal.
        for code in [Some(2), Some(5), Some(7), Some(0xC000_0005u32 as i32), None] {
            assert!(!clean_exit(code, true) && !clean_exit(code, false), "{code:?}");
        }
    }

    #[test]
    fn loader_failures_are_told_apart() {
        let lines = |s: &str| vec![s.to_string()];
        if cfg!(windows) {
            assert_eq!(loader_failure(0xC000_0139u32 as i32, &[]), Some(Stop::LibraryMismatch));
            assert_eq!(loader_failure(0xC000_0135u32 as i32, &[]), Some(Stop::LibraryMissing));
        } else {
            assert_eq!(
                loader_failure(127, &lines("symbol lookup error: undefined symbol: x")),
                Some(Stop::LibraryMismatch)
            );
            assert_eq!(loader_failure(127, &[]), Some(Stop::LibraryMissing));
        }
        assert_eq!(loader_failure(2, &lines("ERROR: no renderer")), None);
    }
}
