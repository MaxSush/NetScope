use std::fmt;
use std::net::IpAddr;
use std::str::FromStr;

use super::process::{ProcessKey, TrafficCounters};

/// Transport/network protocol numbers matching `netscope::flow::Protocol`.
#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Protocol {
    Unknown = 0,
    Icmp = 1,
    Tcp = 6,
    Udp = 17,
    IcmpV6 = 58,
}

impl From<u8> for Protocol {
    fn from(value: u8) -> Self {
        match value {
            1 => Self::Icmp,
            6 => Self::Tcp,
            17 => Self::Udp,
            58 => Self::IcmpV6,
            _ => Self::Unknown,
        }
    }
}

impl Protocol {
    pub fn from_db_int(value: i64) -> Self {
        u8::try_from(value).map(Self::from).unwrap_or(Self::Unknown)
    }
}

impl fmt::Display for Protocol {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let label = match self {
            Self::Unknown => "UNKNOWN",
            Self::Icmp => "ICMP",
            Self::Tcp => "TCP",
            Self::Udp => "UDP",
            Self::IcmpV6 => "ICMPv6",
        };
        f.write_str(label)
    }
}

/// Flow lifecycle states matching `netscope::flow::FlowState` (`0=ACTIVE, 1=IDLE, 2=CLOSED`).
#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum FlowState {
    Active = 0,
    Idle = 1,
    Closed = 2,
}

impl TryFrom<u8> for FlowState {
    type Error = u8;

    fn try_from(value: u8) -> Result<Self, Self::Error> {
        match value {
            0 => Ok(Self::Active),
            1 => Ok(Self::Idle),
            2 => Ok(Self::Closed),
            other => Err(other),
        }
    }
}

impl FromStr for FlowState {
    type Err = String;

    fn from_str(s: &str) -> Result<Self, Self::Err> {
        match s {
            "ACTIVE" => Ok(Self::Active),
            "IDLE" => Ok(Self::Idle),
            "CLOSED" => Ok(Self::Closed),
            other => Err(format!("unknown FlowState: {other}")),
        }
    }
}

impl fmt::Display for FlowState {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let label = match self {
            Self::Active => "ACTIVE",
            Self::Idle => "IDLE",
            Self::Closed => "CLOSED",
        };
        f.write_str(label)
    }
}

/// Flow termination reasons matching `netscope::CloseReason` (`0..=10`).
#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum CloseReason {
    NotClosed = 0,
    TcpFin = 1,
    TcpReset = 2,
    ConnectionRefused = 3,
    TcpTimeout = 4,
    ProcessExited = 5,
    IdleTimeout = 6,
    KernelError = 7,
    CaptureStopped = 8,
    Unknown = 9,
    DaemonRestarted = 10,
}

impl From<u8> for CloseReason {
    fn from(value: u8) -> Self {
        match value {
            0 => Self::NotClosed,
            1 => Self::TcpFin,
            2 => Self::TcpReset,
            3 => Self::ConnectionRefused,
            4 => Self::TcpTimeout,
            5 => Self::ProcessExited,
            6 => Self::IdleTimeout,
            7 => Self::KernelError,
            8 => Self::CaptureStopped,
            9 => Self::Unknown,
            10 => Self::DaemonRestarted,
            _ => Self::Unknown,
        }
    }
}

impl FromStr for CloseReason {
    type Err = String;

    fn from_str(s: &str) -> Result<Self, Self::Err> {
        match s {
            "NOT_CLOSED" => Ok(Self::NotClosed),
            "TCP_FIN" => Ok(Self::TcpFin),
            "TCP_RESET" => Ok(Self::TcpReset),
            "CONNECTION_REFUSED" => Ok(Self::ConnectionRefused),
            "TCP_TIMEOUT" => Ok(Self::TcpTimeout),
            "PROCESS_EXITED" => Ok(Self::ProcessExited),
            "IDLE_TIMEOUT" => Ok(Self::IdleTimeout),
            "KERNEL_ERROR" => Ok(Self::KernelError),
            "CAPTURE_STOPPED" => Ok(Self::CaptureStopped),
            "UNKNOWN" => Ok(Self::Unknown),
            "DAEMON_RESTARTED" => Ok(Self::DaemonRestarted),
            other => Err(format!("unknown CloseReason: {other}")),
        }
    }
}

impl fmt::Display for CloseReason {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let label = match self {
            Self::NotClosed => "NOT_CLOSED",
            Self::TcpFin => "TCP_FIN",
            Self::TcpReset => "TCP_RESET",
            Self::ConnectionRefused => "CONNECTION_REFUSED",
            Self::TcpTimeout => "TCP_TIMEOUT",
            Self::ProcessExited => "PROCESS_EXITED",
            Self::IdleTimeout => "IDLE_TIMEOUT",
            Self::KernelError => "KERNEL_ERROR",
            Self::CaptureStopped => "CAPTURE_STOPPED",
            Self::Unknown => "UNKNOWN",
            Self::DaemonRestarted => "DAEMON_RESTARTED",
        };
        f.write_str(label)
    }
}

/// IP address + port pair using standard library `IpAddr` (IPv4 or IPv6).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct Endpoint {
    pub addr: IpAddr,
    pub port: u16,
}

impl Endpoint {
    pub const fn new(addr: IpAddr, port: u16) -> Self {
        Self { addr, port }
    }
}

impl fmt::Display for Endpoint {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self.addr {
            IpAddr::V4(v4) => write!(f, "{v4}:{}", self.port),
            IpAddr::V6(v6) => write!(f, "[{v6}]:{}", self.port),
        }
    }
}

/// Natural identity reconciling SQLite `flows` rows with IPC `FLOW_DELTA` frames.
///
/// Matches SQLite's `UNIQUE(process_id, protocol, local_address, local_port,
/// remote_address, remote_port)` constraint regardless of differing `flow_id` sequences.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct CanonicalFlowKey {
    pub process: ProcessKey,
    pub protocol: Protocol,
    pub local: Endpoint,
    pub remote: Endpoint,
}

/// Complete tracked network flow record stored in `NetscopeState`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FlowRecord {
    pub key: CanonicalFlowKey,
    /// Owning effective UID of the process (when known); `None` means unknown (admin-only).
    pub uid: Option<u32>,
    /// SQLite `flows.flow_id` (`AUTOINCREMENT`), when loaded from DB.
    pub db_flow_id: Option<i64>,
    /// Daemon runtime `FlowTable` `flow_id` (`FLOW_DELTA.flow_id`), when seen via IPC.
    pub ipc_flow_id: Option<u64>,
    pub hostname: Option<String>,
    pub ifindex: u32,
    pub interface_name: Option<String>,
    pub stats: TrafficCounters,
    pub first_seen_ms: u64,
    pub last_seen_ms: u64,
    pub state: FlowState,
    pub close_reason: CloseReason,
}

impl FlowRecord {
    /// Formats destination preferring resolved DNS/SNI hostname over raw IP.
    pub fn display_destination(&self) -> String {
        match self.hostname.as_deref() {
            Some(host) if !host.is_empty() => format!("{host}:{}", self.key.remote.port),
            _ => self.key.remote.to_string(),
        }
    }

    /// Orders flows for Live Monitor display: `Active -> Idle -> Closed`, then highest
    /// total traffic (`upload + download`), then newest `last_seen_ms`.
    pub fn cmp_live_priority(&self, other: &Self) -> std::cmp::Ordering {
        self.state
            .cmp(&other.state)
            .then_with(|| other.stats.total_bytes().cmp(&self.stats.total_bytes()))
            .then_with(|| other.last_seen_ms.cmp(&self.last_seen_ms))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::net::{Ipv4Addr, Ipv6Addr};

    #[test]
    fn protocol_conversions() {
        assert_eq!(Protocol::from(6), Protocol::Tcp);
        assert_eq!(Protocol::from(17), Protocol::Udp);
        assert_eq!(Protocol::from(255), Protocol::Unknown);
        assert_eq!(Protocol::from_db_int(6), Protocol::Tcp);
        assert_eq!(Protocol::Tcp.to_string(), "TCP");
        assert_eq!(Protocol::IcmpV6.to_string(), "ICMPv6");
    }

    #[test]
    fn flow_state_wire_and_sql_round_trips() {
        assert_eq!(FlowState::try_from(0), Ok(FlowState::Active));
        assert_eq!(FlowState::try_from(1), Ok(FlowState::Idle));
        assert_eq!(FlowState::try_from(2), Ok(FlowState::Closed));
        assert_eq!(FlowState::try_from(99), Err(99));

        assert_eq!("ACTIVE".parse::<FlowState>(), Ok(FlowState::Active));
        assert_eq!("IDLE".parse::<FlowState>(), Ok(FlowState::Idle));
        assert_eq!("CLOSED".parse::<FlowState>(), Ok(FlowState::Closed));
        assert!("BOGUS".parse::<FlowState>().is_err());
    }

    #[test]
    fn close_reason_round_trips() {
        assert_eq!(CloseReason::from(10), CloseReason::DaemonRestarted);
        assert_eq!(CloseReason::from(200), CloseReason::Unknown);
        assert_eq!(
            "DAEMON_RESTARTED".parse::<CloseReason>(),
            Ok(CloseReason::DaemonRestarted)
        );
        assert_eq!(CloseReason::CaptureStopped.to_string(), "CAPTURE_STOPPED");
    }

    #[test]
    fn endpoint_and_destination_display() {
        let v4 = Endpoint::new(IpAddr::V4(Ipv4Addr::new(142, 251, 155, 4)), 443);
        let v6 = Endpoint::new(IpAddr::V6(Ipv6Addr::LOCALHOST), 8080);
        assert_eq!(v4.to_string(), "142.251.155.4:443");
        assert_eq!(v6.to_string(), "[::1]:8080");

        let mut flow = FlowRecord {
            key: CanonicalFlowKey {
                process: ProcessKey::new(1000, 50000),
                protocol: Protocol::Tcp,
                local: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 51234),
                remote: v4,
            },
            db_flow_id: Some(1),
            uid: Some(1000),
            ipc_flow_id: Some(7),
            hostname: None,
            ifindex: 2,
            interface_name: Some(String::from("enp0s3")),
            stats: TrafficCounters::default(),
            first_seen_ms: 100,
            last_seen_ms: 200,
            state: FlowState::Active,
            close_reason: CloseReason::NotClosed,
        };
        assert_eq!(flow.display_destination(), "142.251.155.4:443");

        flow.hostname = Some(String::from("i.ytimg.com"));
        assert_eq!(flow.display_destination(), "i.ytimg.com:443");
    }
}
