use std::path::PathBuf;

use thiserror::Error;

/// Top-level error type across `netscope-core` modules.
#[derive(Error, Debug)]
pub enum CoreError {
    #[error("IPC codec error: {0}")]
    Codec(#[from] CodecError),

    #[error("storage error: {0}")]
    Storage(#[from] StorageError),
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
}

/// Errors produced when opening or querying `netscope.db`.
///
/// Notice `PartialEq` is omitted because `rusqlite::Error` does not implement `PartialEq`.
#[derive(Debug, Error)]
pub enum StorageError {
    #[error("database file not found: {0}")]
    DatabaseNotFound(PathBuf),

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
