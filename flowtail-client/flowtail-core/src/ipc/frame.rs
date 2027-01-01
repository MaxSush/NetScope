use crate::error::CodecError;
use crate::model::{
    CloseReason, Endpoint, FlowRecord, FlowState, HistoryQuery, InterfaceBandwidthRollup,
    ProcessBandwidthRollup, ProcessInfo, ProcessKey, Protocol, TrafficCounters,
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
    pub const SNAPSHOT_REQ: u8 = 0x30;
    pub const SNAPSHOT_RESP: u8 = 0x31;
    pub const HISTORY_REQ: u8 = 0x32;
    pub const HISTORY_RESP: u8 = 0x33;
    pub const RPC_ERROR: u8 = 0x34;
    pub const SHUTDOWN_FRAME: u8 = 0xFE;
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RpcErrorCode {
    Unavailable,
    QueryFailed,
    InvalidRequest,
    InvalidState,
    Busy,
    RateLimited,
    Unknown(u8),
}

impl From<u8> for RpcErrorCode {
    fn from(value: u8) -> Self {
        match value {
            1 => Self::Unavailable,
            2 => Self::QueryFailed,
            3 => Self::InvalidRequest,
            4 => Self::InvalidState,
            5 => Self::Busy,
            6 => Self::RateLimited,
            other => Self::Unknown(other),
        }
    }
}

impl From<RpcErrorCode> for u8 {
    fn from(code: RpcErrorCode) -> Self {
        match code {
            RpcErrorCode::Unavailable => 1,
            RpcErrorCode::QueryFailed => 2,
            RpcErrorCode::InvalidRequest => 3,
            RpcErrorCode::InvalidState => 4,
            RpcErrorCode::Busy => 5,
            RpcErrorCode::RateLimited => 6,
            RpcErrorCode::Unknown(raw) => raw,
        }
    }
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
    pub is_admin: bool,
    pub client_uid: u32,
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
    /// Global sequence watermark covered by the replay window (advances client cursor even if trailing events were filtered).
    pub replay_end_seq: u64,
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
    /// Process OS start time (`Created`, `Updated`, and `Closed` in IPC v4).
    pub process_start_time: u64,
    pub uid: Option<u32>,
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
    /// Returns `Some(ProcessKey)` when `process_start_time` is non-zero.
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
    pub uid: Option<u32>,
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
            uid: self.uid,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HeartbeatFrame {
    pub current_seq: u64,
    pub active_flow_count: u32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SnapshotReqFrame {
    pub request_id: u64,
    pub flags: u32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SnapshotRespChunk {
    pub request_id: u64,
    pub chunk_index: u32,
    pub is_last: bool,
    pub instance_id: u64,
    pub committed_watermark: u64,
    pub daemon_pid: u32,
    pub started_at_ms: u64,
    pub is_admin: bool,
    pub client_uid: u32,
    pub processes: Vec<ProcessInfo>,
    pub active_flows: Vec<FlowRecord>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HistoryReqFrame {
    pub request_id: u64,
    pub query: HistoryQuery,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HistoryRespChunk {
    pub request_id: u64,
    pub chunk_index: u32,
    pub is_last: bool,
    pub is_admin: bool,
    pub interface_rollups_restricted: bool,
    pub closed_flows: Vec<FlowRecord>,
    pub process_hourly: Vec<ProcessBandwidthRollup>,
    pub process_daily: Vec<ProcessBandwidthRollup>,
    pub interface_hourly: Vec<InterfaceBandwidthRollup>,
    pub interface_daily: Vec<InterfaceBandwidthRollup>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RpcErrorFrame {
    pub request_id: u64,
    pub code: RpcErrorCode,
    pub message: String,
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
    SnapshotReq(SnapshotReqFrame),
    SnapshotResp(SnapshotRespChunk),
    HistoryReq(HistoryReqFrame),
    HistoryResp(HistoryRespChunk),
    RpcError(RpcErrorFrame),
    Shutdown(ShutdownReason),
    /// Preserved for forward compatibility so unknown frame types skip safely.
    Unknown {
        frame_type: u8,
        payload: Vec<u8>,
    },
}
