/// Formats a byte count matching `netscope::ByteFormatter::Format(bytes, 2)`.
pub fn format_bytes(bytes: u64) -> String {
    const UNITS: [&str; 5] = ["B", "KB", "MB", "GB", "TB"];

    let mut value = bytes as f64;
    let mut unit_idx = 0;

    while value >= 1024.0 && unit_idx < UNITS.len() - 1 {
        value /= 1024.0;
        unit_idx += 1;
    }

    if unit_idx == 0 {
        format!("{bytes} {}", UNITS[0])
    } else {
        format!("{value:.2} {}", UNITS[unit_idx])
    }
}

/// Formats throughput in bytes/second (e.g. `"4.17 MB/s"`).
pub fn format_rate(bytes_per_sec: u64) -> String {
    format!("{}/s", format_bytes(bytes_per_sec))
}

/// Formats milliseconds as `HH:MM:SS` (or `Xd HH:MM:SS` for >= 24 hours).
pub fn format_duration_ms(ms: u64) -> String {
    let total_secs = ms / 1000;
    let days = total_secs / 86_400;
    let hours = (total_secs % 86_400) / 3_600;
    let mins = (total_secs % 3_600) / 60;
    let secs = total_secs % 60;

    if days > 0 {
        format!("{days}d {hours:02}:{mins:02}:{secs:02}")
    } else {
        format!("{hours:02}:{mins:02}:{secs:02}")
    }
}

/// Truncates `text` to at most `max_chars` Unicode scalar values, appending `...` when shortened.
///
/// Always slices on `.chars()` boundaries so multibyte UTF-8 text never panics.
pub fn truncate_ellipsis(text: &str, max_chars: usize) -> String {
    if max_chars == 0 {
        return String::new();
    }

    let char_count = text.chars().count();
    if char_count <= max_chars {
        return text.to_string();
    }

    if max_chars <= 3 {
        return text.chars().take(max_chars).collect();
    }

    let mut out: String = text.chars().take(max_chars - 3).collect();
    out.push_str("...");
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn bytes_match_daemon_formatter() {
        assert_eq!(format_bytes(0), "0 B");
        assert_eq!(format_bytes(512), "512 B");
        assert_eq!(format_bytes(1024), "1.00 KB");
        assert_eq!(format_bytes(4_372_562), "4.17 MB");
        assert_eq!(format_rate(5_683), "5.55 KB/s");
    }

    #[test]
    fn duration_formats_with_and_without_days() {
        assert_eq!(format_duration_ms(94_000), "00:01:34");
        assert_eq!(format_duration_ms(86_400_000 + 3_661_000), "1d 01:01:01");
    }

    #[test]
    fn truncate_is_utf8_safe() {
        assert_eq!(truncate_ellipsis("firefox", 10), "firefox");
        assert_eq!(truncate_ellipsis("firefox", 7), "firefox");
        assert_eq!(truncate_ellipsis("systemd-resolved", 10), "systemd...");
        assert_eq!(truncate_ellipsis("abcdef", 3), "abc");
        assert_eq!(truncate_ellipsis("abcdef", 0), "");
        // Multibyte UTF-8 check: would panic with naive `&text[..max]`
        assert_eq!(truncate_ellipsis("net🚀scope", 7), "net🚀...");
    }
}
