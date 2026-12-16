use std::fmt;

use super::process::{ProcessKey, TrafficCounters, TrafficRates};

/// Metadata about the active or last-known `netscoped` daemon instance.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DaemonStatus {
    pub instance_id: u64,
    pub daemon_pid: u32,
    pub uptime_ms: u64,
    pub current_seq: u64,
    pub committed_watermark: u64,
    pub active_flow_count: u32,
    pub protocol_version: u16,
    pub schema_version: u16,
}

/// Client-to-daemon stream connection lifecycle state.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ConnectionHealth {
    Connecting,
    Live,
    Replaying { count: u32 },
    Reconnecting { attempt: u32, last_error: String },
    OfflineDbOnly { reason: String },
}

impl fmt::Display for ConnectionHealth {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Connecting => f.write_str("CONNECTING"),
            Self::Live => f.write_str("LIVE"),
            Self::Replaying { count } => write!(f, "REPLAYING ({count})"),
            Self::Reconnecting { attempt, .. } => write!(f, "RECONNECTING (#{attempt})"),
            Self::OfflineDbOnly { .. } => f.write_str("DB-ONLY"),
        }
    }
}

/// Row from SQLite `bandwidth_hourly` or `bandwidth_daily`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProcessBandwidthRollup {
    pub db_process_id: i64,
    pub process_key: Option<ProcessKey>,
    pub process_name: Option<String>,
    pub bucket_timestamp_ms: i64,
    pub upload_bytes: u64,
    pub download_bytes: u64,
    pub flow_count: u64,
}

/// Row from SQLite `bandwidth_interface_hourly` or `bandwidth_interface_daily`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct InterfaceBandwidthRollup {
    pub interface_name: String,
    pub bucket_timestamp_ms: i64,
    pub tx_bytes: u64,
    pub rx_bytes: u64,
    pub tx_packets: u64,
    pub rx_packets: u64,
}

/// Aggregated live and cumulative view for a single network interface.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct InterfaceSummary {
    pub interface_name: String,
    pub active_flows: usize,
    pub idle_flows: usize,
    pub closed_flows: usize,
    pub process_count: usize,
    pub stats: TrafficCounters,
    pub rates: TrafficRates,
}
