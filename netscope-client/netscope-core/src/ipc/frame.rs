use crate::error::CodecError;
use crate::model::{
    CloseReason, Endpoint, FlowState, ProcessInfo, ProcessKey, Protocol, TrafficCounters,
};

pub mod frame_type {
    pub const DAEMON_HELLO: u8 = 0x01;
    pub const CLIENT_HELLO: u8 = 0x02;
    pub const ACK: u8 = 0x03;
    pub const ERR_VERSION: u8 = 0x04;
    pub const ERR_SEQ_TOO_OLD: u8 = 0x05;
    pub const FLOW_DELTA: u8 = 0x10;
    pub const PROCESS_EVENT: u8 = 0x11;
    pub const HEARTBEAT: u8 = 0x20;
    pub const RESYNC_REQUIRED: u8 = 0x21;
    pub const SHUTDOWN_FRAME: u8 = 0xFE;
}

#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FlowChangeType {
    Created = 1,
    Updated = 2,
    Closed = 3,
}

impl TryFrom<u8> for FlowChangeType {
    type Error = CodecError;

    fn try_from(value: u8) -> Result<Self, Self::Error> {
        match value {
            1 => Ok(Self::Created),
            2 => Ok(Self::Updated),
            3 => Ok(Self::Closed),
            other => Err(CodecError::InvalidFlowChangeType(other)),
        }
    }
}

#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ProcessChangeType {
    Created = 1,
    Closed = 2,
}

impl TryFrom<u8> for ProcessChangeType {
    type Error = CodecError;

    fn try_from(value: u8) -> Result<Self, Self::Error> {
        match value {
            1 => Ok(Self::Created),
            2 => Ok(Self::Closed),
            other => Err(CodecError::InvalidProcessChangeType(other)),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ResyncReason {
    QueueOverflow,
    GapDetected,
    Unknown(u8),
}

impl From<u8> for ResyncReason {
    fn from(value: u8) -> Self {
        match value {
            1 => Self::QueueOverflow,
            2 => Self::GapDetected,
            other => Self::Unknown(other),
        }
    }
}

impl From<ResyncReason> for u8 {
    fn from(reason: ResyncReason) -> Self {
        match reason {
            ResyncReason::QueueOverflow => 1,
            ResyncReason::GapDetected => 2,
            ResyncReason::Unknown(code) => code,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ShutdownReason {
    Normal,
    Error,
    Unknown(u8),
}

impl From<u8> for ShutdownReason {
    fn from(value: u8) -> Self {
        match value {
            0 => Self::Normal,
            1 => Self::Error,
            other => Self::Unknown(other),
        }
    }
}

impl From<ShutdownReason> for u8 {
    fn from(reason: ShutdownReason) -> Self {
        match reason {
            ShutdownReason::Normal => 0,
            ShutdownReason::Error => 1,
            ShutdownReason::Unknown(code) => code,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DaemonHelloFrame {
    pub instance_id: u64,
    pub protocol_version: u16,
    pub schema_version: u16,
    pub daemon_pid: u32,
    pub uptime_ms: u64,
    pub current_seq: u64,
    pub active_flow_count: u32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ClientHelloFrame {
    pub protocol_version: u16,
    pub from_seq: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AckFrame {
    pub replay_start_seq: u64,
    pub replay_count: u32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ErrVersionFrame {
    pub server_protocol_version: u16,
    pub server_schema_version: u16,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FlowDeltaFrame {
    pub seq: u64,
    pub change_type: FlowChangeType,
    pub flow_id: u64,
    pub pid: u32,
    /// Non-zero on `Created`; `0` on `Updated` and `Closed` (see `IpcMapper.cpp`).
    pub process_start_time: u64,
    pub source: Endpoint,
    pub destination: Endpoint,
    pub protocol: Protocol,
    pub stats: TrafficCounters,
    pub first_seen_ms: u64,
    pub last_seen_ms: u64,
    pub state: FlowState,
    pub close_reason: CloseReason,
    pub hostname: String,
    pub ifindex: u32,
}

impl FlowDeltaFrame {
    /// Returns `Some(ProcessKey)` only when the daemon sent a non-zero `start_time` (`Created`).
    pub const fn process_key(&self) -> Option<ProcessKey> {
        if self.process_start_time != 0 {
            Some(ProcessKey::new(self.pid, self.process_start_time))
        } else {
            None
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProcessEventFrame {
    pub seq: u64,
    pub change_type: ProcessChangeType,
    pub key: ProcessKey,
    pub end_time: Option<u64>,
    pub parent: Option<ProcessKey>,
    pub name: String,
    pub exe_path: String,
}

impl ProcessEventFrame {
    /// Converts a wire `PROCESS_EVENT` into a domain `ProcessInfo`.
    pub fn into_process_info(self) -> ProcessInfo {
        ProcessInfo {
            key: self.key,
            parent: self.parent,
            name: self.name,
            exe_path: self.exe_path,
            end_time: self.end_time,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HeartbeatFrame {
    pub current_seq: u64,
    pub active_flow_count: u32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum WireFrame {
    DaemonHello(DaemonHelloFrame),
    ClientHello(ClientHelloFrame),
    Ack(AckFrame),
    ErrVersion(ErrVersionFrame),
    ErrSeqTooOld {
        oldest_available_seq: u64,
    },
    FlowDelta(FlowDeltaFrame),
    ProcessEvent(ProcessEventFrame),
    Heartbeat(HeartbeatFrame),
    ResyncRequired(ResyncReason),
    Shutdown(ShutdownReason),
    /// Preserved for forward compatibility so unknown frame types skip safely.
    Unknown {
        frame_type: u8,
        payload: Vec<u8>,
    },
}
