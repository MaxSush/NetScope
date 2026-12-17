pub mod history;
pub mod snapshot;

use std::fmt::Display;
use std::io::ErrorKind;
use std::net::IpAddr;
use std::path::Path;
use std::str::FromStr;
use std::time::Duration;

use crate::error::StorageError;
use crate::model::{
    CanonicalFlowKey, Endpoint, FlowRecord, ProcessInfo, ProcessKey, Protocol, TrafficCounters,
};
use rusqlite::{Connection, OpenFlags};

/// Expected SQLite schema version matching `SchemaManager::CURRENT_DB_SCHEMA_VERSION`.
pub const EXPECTED_DB_SCHEMA_VERSION: u16 = 5;

pub struct DatabaseReader {
    conn: Connection,
}

impl DatabaseReader {
    /// Opens an existing NetScope SQLite database in read-only, thread-safe (`FULL_MUTEX`) mode.
    ///
    /// Probes file accessibility before invoking SQLite because `Path::exists()` masks `EACCES`
    /// as `false` when `/var/lib/netscope` has mode `0700`.
    pub fn open_read_only(path: &Path) -> Result<Self, StorageError> {
        if let Err(err) = std::fs::File::open(path) {
            return match err.kind() {
                ErrorKind::NotFound => Err(StorageError::DatabaseNotFound(path.to_path_buf())),
                ErrorKind::PermissionDenied => {
                    Err(StorageError::PermissionDenied(path.to_path_buf()))
                }
                _ => Err(StorageError::Io {
                    path: path.to_path_buf(),
                    source: err,
                }),
            };
        }

        let flags = OpenFlags::SQLITE_OPEN_READ_ONLY | OpenFlags::SQLITE_OPEN_FULL_MUTEX;
        let conn = Connection::open_with_flags(path, flags)?;
        conn.busy_timeout(Duration::from_millis(5000))?;

        Ok(Self { conn })
    }

    #[cfg(test)]
    pub(crate) fn from_connection(conn: Connection) -> Self {
        Self { conn }
    }
}

// ── Shared column parsing helpers used by both `snapshot` and `history` ──

pub(crate) fn to_u64(column: &'static str, val: i64) -> Result<u64, StorageError> {
    u64::try_from(val).map_err(|_| StorageError::InvalidColumn {
        column,
        details: format!("negative integer {val}"),
    })
}

pub(crate) fn to_u32(column: &'static str, val: i64) -> Result<u32, StorageError> {
    u32::try_from(val).map_err(|_| StorageError::InvalidColumn {
        column,
        details: format!("out-of-range integer {val} for u32"),
    })
}

pub(crate) fn to_u16(column: &'static str, val: i64) -> Result<u16, StorageError> {
    u16::try_from(val).map_err(|_| StorageError::InvalidColumn {
        column,
        details: format!("out-of-range integer {val} for u16"),
    })
}

pub(crate) fn parse_ip(column: &'static str, text: &str) -> Result<IpAddr, StorageError> {
    text.parse::<IpAddr>()
        .map_err(|err| StorageError::InvalidColumn {
            column,
            details: format!("invalid IP '{text}': {err}"),
        })
}

pub(crate) fn parse_from_str<T>(column: &'static str, text: &str) -> Result<T, StorageError>
where
    T: FromStr,
    T::Err: Display,
{
    text.parse::<T>()
        .map_err(|err| StorageError::InvalidColumn {
            column,
            details: format!("{err}"),
        })
}

pub(crate) struct RawProcessRow {
    pub pid: i64,
    pub start_time: i64,
    pub end_time: Option<i64>,
    pub name: String,
    pub exe_path: String,
    pub parent_pid: Option<i64>,
    pub parent_start_time: Option<i64>,
    pub uid: Option<i64>,
}

impl RawProcessRow {
    pub(crate) fn from_row(row: &rusqlite::Row<'_>) -> rusqlite::Result<Self> {
        Ok(Self {
            pid: row.get(0)?,
            start_time: row.get(1)?,
            end_time: row.get(2)?,
            name: row.get(3)?,
            exe_path: row.get(4)?,
            parent_pid: row.get(5)?,
            parent_start_time: row.get(6)?,
            uid: row.get(7)?,
        })
    }

    pub(crate) fn into_process_info(self) -> Result<ProcessInfo, StorageError> {
        let pid = to_u32("pid", self.pid)?;
        let start_time = to_u64("start_time", self.start_time)?;
        let end_time = self.end_time.map(|v| to_u64("end_time", v)).transpose()?;
        let uid = self.uid.map(|v| to_u32("uid", v)).transpose()?;

        let parent = match (self.parent_pid, self.parent_start_time) {
            (Some(ppid), Some(pstart)) => ProcessKey::from_optional_parent(
                to_u32("parent_pid", ppid)?,
                to_u64("parent_start_time", pstart)?,
            ),
            _ => None,
        };

        Ok(ProcessInfo {
            key: ProcessKey::new(pid, start_time),
            parent,
            name: self.name,
            exe_path: self.exe_path,
            end_time,
            uid,
        })
    }
}

pub(crate) struct RawFlowRow {
    pub db_flow_id: i64,
    pub pid: i64,
    pub start_time: i64,
    pub protocol: i64,
    pub interface_name: Option<String>,
    pub local_address: String,
    pub local_port: i64,
    pub remote_address: String,
    pub remote_port: i64,
    pub remote_hostname: Option<String>,
    pub upload_bytes: i64,
    pub download_bytes: i64,
    pub upload_packets: i64,
    pub download_packets: i64,
    pub first_seen: i64,
    pub last_seen: i64,
    pub state: String,
    pub close_reason: String,
    pub uid: Option<i64>,
}

impl RawFlowRow {
    pub(crate) fn from_row(row: &rusqlite::Row<'_>) -> rusqlite::Result<Self> {
        Ok(Self {
            db_flow_id: row.get(0)?,
            pid: row.get(1)?,
            start_time: row.get(2)?,
            protocol: row.get(3)?,
            interface_name: row.get(4)?,
            local_address: row.get(5)?,
            local_port: row.get(6)?,
            remote_address: row.get(7)?,
            remote_port: row.get(8)?,
            remote_hostname: row.get(9)?,
            upload_bytes: row.get(10)?,
            download_bytes: row.get(11)?,
            upload_packets: row.get(12)?,
            download_packets: row.get(13)?,
            first_seen: row.get(14)?,
            last_seen: row.get(15)?,
            state: row.get(16)?,
            close_reason: row.get(17)?,
            uid: row.get(18)?,
        })
    }

    pub(crate) fn into_flow_record(self) -> Result<FlowRecord, StorageError> {
        let process = ProcessKey::new(
            to_u32("processes.pid", self.pid)?,
            to_u64("processes.start_time", self.start_time)?,
        );
        let uid = self.uid.map(|v| to_u32("processes.uid", v)).transpose()?;
        let local = Endpoint::new(
            parse_ip("local_address", &self.local_address)?,
            to_u16("local_port", self.local_port)?,
        );
        let remote = Endpoint::new(
            parse_ip("remote_address", &self.remote_address)?,
            to_u16("remote_port", self.remote_port)?,
        );

        Ok(FlowRecord {
            key: CanonicalFlowKey {
                process,
                protocol: Protocol::from_db_int(self.protocol),
                local,
                remote,
            },
            uid,
            db_flow_id: Some(self.db_flow_id),
            ipc_flow_id: None,
            hostname: self.remote_hostname.filter(|s| !s.is_empty()),
            ifindex: 0,
            interface_name: self.interface_name.filter(|s| !s.is_empty()),
            stats: TrafficCounters {
                upload_bytes: to_u64("upload_bytes", self.upload_bytes)?,
                download_bytes: to_u64("download_bytes", self.download_bytes)?,
                upload_packets: to_u64("upload_packets", self.upload_packets)?,
                download_packets: to_u64("download_packets", self.download_packets)?,
            },
            first_seen_ms: to_u64("first_seen", self.first_seen)?,
            last_seen_ms: to_u64("last_seen", self.last_seen)?,
            state: parse_from_str("state", &self.state)?,
            close_reason: parse_from_str("close_reason", &self.close_reason)?,
        })
    }
}

#[cfg(test)]
pub(crate) mod test_support {
    use rusqlite::Connection;

    /// Creates an in-memory SQLite database matching `SchemaManager.cpp` v5 DDL.
    pub(crate) fn create_v5_schema(conn: &Connection) {
        conn.execute_batch(
            r#"
            PRAGMA foreign_keys = ON;
            CREATE TABLE schema_version (
                version     INTEGER PRIMARY KEY,
                description TEXT NOT NULL,
                applied_at  INTEGER NOT NULL
            );
            INSERT INTO schema_version (version, description, applied_at)
            VALUES (5, 'test v5 schema', 1700000000000);

            CREATE TABLE app_state (
                key   TEXT PRIMARY KEY,
                value TEXT NOT NULL
            );

            CREATE TABLE processes (
                process_id        INTEGER PRIMARY KEY AUTOINCREMENT,
                pid               INTEGER NOT NULL,
                start_time        INTEGER NOT NULL,
                end_time          INTEGER,
                name              TEXT NOT NULL,
                exe_path          TEXT NOT NULL DEFAULT '',
                parent_pid        INTEGER DEFAULT NULL,
                parent_start_time INTEGER DEFAULT NULL,
                uid               INTEGER DEFAULT NULL,
                UNIQUE(pid, start_time)
            );
            CREATE INDEX idx_processes_parent_identity
                ON processes(parent_pid, parent_start_time);
            CREATE INDEX idx_processes_uid
                ON processes(uid);

            CREATE TABLE flows (
                flow_id          INTEGER PRIMARY KEY AUTOINCREMENT,
                process_id       INTEGER NOT NULL,
                protocol         INTEGER NOT NULL CHECK(protocol IN (6, 17)),
                interface_name   TEXT DEFAULT NULL,
                local_address    TEXT NOT NULL,
                local_port       INTEGER NOT NULL,
                remote_address   TEXT NOT NULL,
                remote_port      INTEGER NOT NULL,
                remote_hostname  TEXT,
                upload_bytes     INTEGER NOT NULL DEFAULT 0,
                download_bytes   INTEGER NOT NULL DEFAULT 0,
                upload_packets   INTEGER NOT NULL DEFAULT 0,
                download_packets INTEGER NOT NULL DEFAULT 0,
                first_seen       INTEGER NOT NULL,
                last_seen        INTEGER NOT NULL,
                state            TEXT NOT NULL DEFAULT 'ACTIVE'
                    CHECK(state IN ('ACTIVE', 'IDLE', 'CLOSED')),
                close_reason     TEXT NOT NULL DEFAULT 'NOT_CLOSED',
                FOREIGN KEY(process_id) REFERENCES processes(process_id),
                UNIQUE(process_id, protocol, local_address, local_port, remote_address, remote_port)
            );
            CREATE INDEX idx_flows_active ON flows(state) WHERE state != 'CLOSED';

            CREATE TABLE bandwidth_hourly (
                id             INTEGER PRIMARY KEY AUTOINCREMENT,
                process_id     INTEGER NOT NULL,
                hour_timestamp INTEGER NOT NULL,
                upload_bytes   INTEGER NOT NULL DEFAULT 0,
                download_bytes INTEGER NOT NULL DEFAULT 0,
                flow_count     INTEGER NOT NULL DEFAULT 0,
                FOREIGN KEY(process_id) REFERENCES processes(process_id),
                UNIQUE(process_id, hour_timestamp)
            );

            CREATE TABLE bandwidth_daily (
                id             INTEGER PRIMARY KEY AUTOINCREMENT,
                process_id     INTEGER NOT NULL,
                day_timestamp  INTEGER NOT NULL,
                upload_bytes   INTEGER NOT NULL DEFAULT 0,
                download_bytes INTEGER NOT NULL DEFAULT 0,
                flow_count     INTEGER NOT NULL DEFAULT 0,
                FOREIGN KEY(process_id) REFERENCES processes(process_id),
                UNIQUE(process_id, day_timestamp)
            );

            CREATE TABLE bandwidth_interface_hourly (
                id             INTEGER PRIMARY KEY AUTOINCREMENT,
                interface_name TEXT NOT NULL,
                hour_timestamp INTEGER NOT NULL,
                tx_bytes       INTEGER NOT NULL DEFAULT 0,
                rx_bytes       INTEGER NOT NULL DEFAULT 0,
                tx_packets     INTEGER NOT NULL DEFAULT 0,
                rx_packets     INTEGER NOT NULL DEFAULT 0,
                UNIQUE(interface_name, hour_timestamp)
            );

            CREATE TABLE bandwidth_interface_daily (
                id             INTEGER PRIMARY KEY AUTOINCREMENT,
                interface_name TEXT NOT NULL,
                day_timestamp  INTEGER NOT NULL,
                tx_bytes       INTEGER NOT NULL DEFAULT 0,
                rx_bytes       INTEGER NOT NULL DEFAULT 0,
                tx_packets     INTEGER NOT NULL DEFAULT 0,
                rx_packets     INTEGER NOT NULL DEFAULT 0,
                UNIQUE(interface_name, day_timestamp)
            );
            "#,
        )
        .expect("v5 test schema should initialize");
    }
}
