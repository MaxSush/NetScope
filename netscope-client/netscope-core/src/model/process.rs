use std::fmt;

// Mirrors `netscope::process::ProcessInfo`'s `(pid, start_time)` composite key.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct ProcessKey {
    pub pid: u32,
    pub start_time: u64,
}

impl ProcessKey {
    /// Creates a new `ProcessKey`
    pub const fn new(pid: u32, start_time: u64) -> Self {
        Self { pid, start_time }
    }

    /// Converts a `(parent_pid, parent_start_time)` pair from IPC/SQLite into `Option<ProcessKey>`
    pub const fn from_optional_parent(parent_pid: u32, parent_start_time: u64) -> Option<Self> {
        if parent_pid != 0 && parent_start_time != 0 {
            Some(Self {
                pid: parent_pid,
                start_time: parent_start_time,
            })
        } else {
            None
        }
    }
}

impl fmt::Display for ProcessKey {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}@{}", self.pid, self.start_time)
    }
}

/// Process metadata and lifecycle state
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProcessInfo {
    pub key: ProcessKey,
    pub parent: Option<ProcessKey>,
    pub name: String,
    pub exe_path: String,
    pub end_time: Option<u64>,
    pub uid: Option<u32>,
}

impl ProcessInfo {
    pub const fn is_running(&self) -> bool {
        self.end_time.is_none()
    }

    pub fn display_name(&self) -> &str {
        if self.name.is_empty() {
            "<unknown>"
        } else {
            &self.name
        }
    }
}

/// Cumulative byte and packet counters matching `netscope::flow::FlowStatistics`.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct TrafficCounters {
    pub upload_bytes: u64,
    pub download_bytes: u64,
    pub upload_packets: u64,
    pub download_packets: u64,
}

impl TrafficCounters {
    pub const fn total_bytes(&self) -> u64 {
        self.upload_bytes.saturating_add(self.download_bytes)
    }

    pub const fn total_packets(&self) -> u64 {
        self.upload_packets.saturating_add(self.download_packets)
    }

    /// Adds another counter snapshot into `self` using saturating arithmetic.
    pub fn accumulate(&mut self, other: &Self) {
        self.upload_bytes = self.upload_bytes.saturating_add(other.upload_bytes);
        self.download_bytes = self.download_bytes.saturating_add(other.download_bytes);
        self.upload_packets = self.upload_packets.saturating_add(other.upload_packets);
        self.download_packets = self.download_packets.saturating_add(other.download_packets);
    }

    /// Computes non-negative counter increments (`self - previous`), clamping resets to `0`.
    pub const fn saturating_delta(&self, previous: &Self) -> Self {
        Self {
            upload_bytes: self.upload_bytes.saturating_sub(previous.upload_bytes),
            download_bytes: self.download_bytes.saturating_sub(previous.download_bytes),
            upload_packets: self.upload_packets.saturating_sub(previous.upload_packets),
            download_packets: self
                .download_packets
                .saturating_sub(previous.download_packets),
        }
    }
}

/// Instantaneous throughput in bytes per second.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct TrafficRates {
    pub upload_bps: u64,
    pub download_bps: u64,
}

impl TrafficRates {
    pub const fn total_bps(&self) -> u64 {
        self.upload_bps.saturating_add(self.download_bps)
    }

    /// Converts byte deltas over `elapsed_ms` into bytes/second without overflow or divide-by-zero.
    pub fn from_delta(delta: &TrafficCounters, elapsed_ms: u64) -> Self {
        if elapsed_ms == 0 {
            return Self::default();
        }
        let elapsed = elapsed_ms as u128;
        let up = ((delta.upload_bytes as u128) * 1000) / elapsed;
        let down = ((delta.download_bytes as u128) * 1000) / elapsed;

        Self {
            upload_bps: u64::try_from(up).unwrap_or(u64::MAX),
            download_bps: u64::try_from(down).unwrap_or(u64::MAX),
        }
    }
}

/// Aggregated process view combining direct (`self_*`) and descendant (`subtree_*`) metrics.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProcessSummary {
    pub info: ProcessInfo,
    pub self_stats: TrafficCounters,
    pub subtree_stats: TrafficCounters,
    pub self_rates: TrafficRates,
    pub subtree_rates: TrafficRates,
    pub active_flows: usize,
    pub idle_flows: usize,
    pub closed_flows: usize,
    pub primary_interface: Option<String>,
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn optional_parent_requires_both_non_zero() {
        assert_eq!(ProcessKey::from_optional_parent(0, 0), None);
        assert_eq!(ProcessKey::from_optional_parent(42, 0), None);
        assert_eq!(ProcessKey::from_optional_parent(0, 999), None);
        assert_eq!(
            ProcessKey::from_optional_parent(42, 999),
            Some(ProcessKey::new(42, 999))
        );
    }

    #[test]
    fn process_running_and_display_name() {
        let mut proc_info = ProcessInfo {
            key: ProcessKey::new(100, 5000),
            parent: None,
            name: String::new(),
            exe_path: String::from("/usr/bin/curl"),
            end_time: None,
            uid: Some(1000),
        };
        assert!(proc_info.is_running());
        assert_eq!(proc_info.display_name(), "<unknown>");

        proc_info.name = String::from("curl");
        proc_info.end_time = Some(6000);
        assert!(!proc_info.is_running());
        assert_eq!(proc_info.display_name(), "curl");
    }

    #[test]
    fn counters_delta_and_rates() {
        let prev = TrafficCounters {
            upload_bytes: 1_000,
            download_bytes: 2_000,
            upload_packets: 10,
            download_packets: 20,
        };
        let curr = TrafficCounters {
            upload_bytes: 3_500,
            download_bytes: 1_500, // simulates reset: saturates to 0
            upload_packets: 25,
            download_packets: 20,
        };

        let delta = curr.saturating_delta(&prev);
        assert_eq!(delta.upload_bytes, 2_500);
        assert_eq!(delta.download_bytes, 0);
        assert_eq!(delta.upload_packets, 15);
        assert_eq!(delta.download_packets, 0);

        let rates = TrafficRates::from_delta(&delta, 500);
        assert_eq!(rates.upload_bps, 5_000);
        assert_eq!(rates.download_bps, 0);
        assert_eq!(TrafficRates::from_delta(&delta, 0), TrafficRates::default());
    }
}
