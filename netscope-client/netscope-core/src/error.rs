use std::path::PathBuf;

use thiserror::Error;

use crate::ipc::{ResyncReason, RpcErrorCode, ShutdownReason};

/// Top-level error type across `netscope-core` modules.
#[derive(Error, Debug)]
pub enum CoreError {
    #[error("IPC codec error: {0}")]
    Codec(#[from] CodecError),

    #[error("storage error: {0}")]
    Storage(#[from] StorageError),

    #[error("config error: {0}")]
    Config(#[from] ConfigError),

    #[error("IPC client error: {0}")]
    Ipc(#[from] IpcError),
}

#[derive(Debug, Error, PartialEq)]
pub enum CodecError {
    #[error("unexpected end of frame: needed {needed} bytes, only {available} available")]
    UnexpectedEof { needed: usize, available: usize },

    #[error("invalid frame payload length {len} (expected 1..={max})")]
    InvalidPayloadLength { len: u32, max: usize },

    #[error("frame payload exceeds max size ({size} > {max})")]
    PayloadTooLarge { size: usize, max: usize },

    #[error("frame 0x{frame_type:02x} had {remaining} trailing unread bytes")]
    TrailingBytes { frame_type: u8, remaining: usize },

    #[error("invalid IP address family byte: {0}")]
    InvalidAddressFamily(u8),

    #[error("invalid FLOW_DELTA change_type: {0}")]
    InvalidFlowChangeType(u8),

    #[error("invalid PROCESS_EVENT change_type: {0}")]
    InvalidProcessChangeType(u8),

    #[error("invalid FlowState byte: {0}")]
    InvalidFlowState(u8),

    #[error("invalid boolean flag byte: {0}")]
    InvalidBoolByte(u8),

    #[error("invalid protocol byte: {0}")]
    InvalidProtocol(u8),
}

/// Errors produced when opening or querying `netscope.db`.
///
/// Notice `PartialEq` is omitted because `rusqlite::Error` does not implement `PartialEq`.
#[derive(Debug, Error)]
pub enum StorageError {
    #[error("database file not found: {0}")]
    DatabaseNotFound(PathBuf),

    #[error("permission denied accessing database file: {0}")]
    PermissionDenied(PathBuf),

    #[error("I/O error accessing database '{path}': {source}")]
    Io {
        path: PathBuf,
        #[source]
        source: std::io::Error,
    },

    #[error("sqlite error: {0}")]
    Sqlite(#[from] rusqlite::Error),

    #[error("unsupported database schema version {found} (expected {expected})")]
    UnsupportedSchemaVersion { found: i64, expected: u16 },

    #[error("missing required app_state key '{0}'")]
    MissingAppState(&'static str),

    #[error("invalid app_state value for '{key}': {details}")]
    InvalidAppStateValue { key: String, details: String },

    #[error("invalid value in SQLite column '{column}': {details}")]
    InvalidColumn {
        column: &'static str,
        details: String,
    },
}

/// Errors produced while loading or validating client configuration.
#[derive(Debug, Error)]
pub enum ConfigError {
    #[error("config file not found: {0}")]
    NotFound(PathBuf),

    #[error(
        "no netscoped IPC socket found (start netscoped so /run/netscope/runtime.toml, $XDG_RUNTIME_DIR/netscope/runtime.toml, or ~/.local/state/netscope/runtime.toml is created, or configure [ipc].socket_path in netscope-config.toml)"
    )]
    MissingSocketPath,

    #[error(
        "no netscoped database path found (start netscoped so /run/netscope/runtime.toml, $XDG_RUNTIME_DIR/netscope/runtime.toml, or ~/.local/state/netscope/runtime.toml is created, or configure [general].database_path in netscope-config.toml)"
    )]
    MissingDatabasePath,

    #[error("failed reading config file '{path}': {source}")]
    Io {
        path: PathBuf,
        #[source]
        source: std::io::Error,
    },

    #[error("failed parsing TOML config '{path}': {source}")]
    Parse {
        path: PathBuf,
        #[source]
        source: toml::de::Error,
    },
}

/// Errors produced by the async Unix Domain Socket IPC stream client.
#[derive(Debug, Error)]
pub enum IpcError {
    #[error("socket I/O error: {0}")]
    Io(#[from] std::io::Error),

    #[error("wire codec error: {0}")]
    Codec(#[from] CodecError),

    #[error("storage error during resync: {0}")]
    Storage(#[from] StorageError),

    #[error("background task failed: {0}")]
    TaskJoin(String),

    #[error("unexpected IPC frame: expected {expected}, got {actual}")]
    UnexpectedFrame {
        expected: &'static str,
        actual: String,
    },

    #[error("IPC protocol version mismatch (client={client}, server={server})")]
    ProtocolMismatch { client: u16, server: u16 },

    #[error("IPC schema version mismatch (client={client}, server={server})")]
    SchemaMismatch { client: u16, server: u16 },

    #[error("sequence too old for daemon replay (oldest available seq={oldest_available_seq})")]
    SeqTooOld { oldest_available_seq: u64 },

    #[error("daemon requested full resync: {0:?}")]
    ResyncRequired(ResyncReason),

    #[error("daemon shutting down: {0:?}")]
    DaemonShutdown(ShutdownReason),

    #[error("daemon RPC error ({code:?}) on request {request_id}: {message}")]
    RpcError {
        request_id: u64,
        code: RpcErrorCode,
        message: String,
    },
}
