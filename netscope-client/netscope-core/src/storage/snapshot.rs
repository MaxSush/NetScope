use std::collections::HashMap;

use rusqlite::TransactionBehavior;

use crate::error::StorageError;
use crate::model::{FlowRecord, ProcessInfo};
use crate::storage::{DatabaseReader, EXPECTED_DB_SCHEMA_VERSION, RawFlowRow, RawProcessRow};

/// Consistent point-in-time snapshot read from SQLite WAL inside one transaction.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DatabaseSnapshot {
    pub schema_version: u16,
    pub instance_id: u64,
    pub committed_watermark: u64,
    pub daemon_pid: u32,
    pub started_at_ms: u64,
    pub processes: Vec<ProcessInfo>,
    pub active_flows: Vec<FlowRecord>,
}

impl DatabaseReader {
    /// Loads `app_state`, active/ancestor `processes`, and non-closed `flows`
    /// inside a single `BEGIN DEFERRED` read transaction so `committed_watermark`
    /// matches the exact rows returned.
    pub fn load_snapshot(&mut self) -> Result<DatabaseSnapshot, StorageError> {
        let tx = self
            .conn
            .transaction_with_behavior(TransactionBehavior::Deferred)?;

        let version: i64 = tx.query_row(
            "SELECT COALESCE(MAX(version), 0) FROM schema_version;",
            [],
            |row| row.get(0),
        )?;
        if version != i64::from(EXPECTED_DB_SCHEMA_VERSION) {
            return Err(StorageError::UnsupportedSchemaVersion {
                found: version,
                expected: EXPECTED_DB_SCHEMA_VERSION,
            });
        }

        let state_map = load_app_state(&tx)?;
        let instance_id = parse_required_state::<u64>(&state_map, "instance_id")?;
        let committed_watermark =
            parse_optional_state::<u64>(&state_map, "committed_watermark")?.unwrap_or(0);
        let daemon_pid = parse_optional_state::<u32>(&state_map, "daemon_pid")?.unwrap_or(0);
        let started_at_ms = parse_optional_state::<u64>(&state_map, "started_at")?.unwrap_or(0);

        let processes = load_active_processes(&tx)?;
        let active_flows = load_active_flows(&tx)?;

        tx.commit()?;

        Ok(DatabaseSnapshot {
            schema_version: EXPECTED_DB_SCHEMA_VERSION,
            instance_id,
            committed_watermark,
            daemon_pid,
            started_at_ms,
            processes,
            active_flows,
        })
    }
}

fn load_app_state(tx: &rusqlite::Transaction<'_>) -> Result<HashMap<String, String>, StorageError> {
    let mut stmt = tx.prepare("SELECT key, value FROM app_state;")?;
    let pairs = stmt
        .query_map([], |row| {
            Ok((row.get::<_, String>(0)?, row.get::<_, String>(1)?))
        })?
        .collect::<Result<Vec<_>, _>>()?;
    Ok(pairs.into_iter().collect())
}

fn parse_required_state<T>(
    map: &HashMap<String, String>,
    key: &'static str,
) -> Result<T, StorageError>
where
    T: std::str::FromStr,
    T::Err: std::fmt::Display,
{
    let raw = map.get(key).ok_or(StorageError::MissingAppState(key))?;
    raw.parse::<T>()
        .map_err(|err| StorageError::InvalidAppStateValue {
            key: key.to_string(),
            details: format!("'{raw}': {err}"),
        })
}

fn parse_optional_state<T>(
    map: &HashMap<String, String>,
    key: &'static str,
) -> Result<Option<T>, StorageError>
where
    T: std::str::FromStr,
    T::Err: std::fmt::Display,
{
    let Some(raw) = map.get(key) else {
        return Ok(None);
    };
    let parsed = raw
        .parse::<T>()
        .map_err(|err| StorageError::InvalidAppStateValue {
            key: key.to_string(),
            details: format!("'{raw}': {err}"),
        })?;
    Ok(Some(parsed))
}

fn load_active_processes(tx: &rusqlite::Transaction<'_>) -> Result<Vec<ProcessInfo>, StorageError> {
    const SQL: &str = r#"
        WITH RECURSIVE active_procs(
            process_id, pid, start_time, end_time, name, exe_path,
            parent_pid, parent_start_time, depth
        ) AS (
            SELECT
                process_id, pid, start_time, end_time, name, exe_path,
                parent_pid, parent_start_time, 0
            FROM processes
            WHERE end_time IS NULL
               OR process_id IN (SELECT DISTINCT process_id FROM flows WHERE state != 'CLOSED')
            UNION ALL
            SELECT
                p.process_id, p.pid, p.start_time, p.end_time, p.name, p.exe_path,
                p.parent_pid, p.parent_start_time, a.depth + 1
            FROM processes p
            INNER JOIN active_procs a
               ON p.pid = a.parent_pid AND p.start_time = a.parent_start_time
            WHERE a.depth < 8
        )
        SELECT DISTINCT
            pid, start_time, end_time, name, exe_path, parent_pid, parent_start_time
        FROM active_procs
        ORDER BY start_time ASC, pid ASC;
    "#;

    let mut stmt = tx.prepare(SQL)?;
    let raw_rows = stmt
        .query_map([], RawProcessRow::from_row)?
        .collect::<Result<Vec<_>, _>>()?;

    raw_rows
        .into_iter()
        .map(RawProcessRow::into_process_info)
        .collect()
}

fn load_active_flows(tx: &rusqlite::Transaction<'_>) -> Result<Vec<FlowRecord>, StorageError> {
    const SQL: &str = r#"
        SELECT
            f.flow_id,
            p.pid, p.start_time,
            f.protocol, f.interface_name,
            f.local_address, f.local_port,
            f.remote_address, f.remote_port,
            f.remote_hostname,
            f.upload_bytes, f.download_bytes,
            f.upload_packets, f.download_packets,
            f.first_seen, f.last_seen,
            f.state, f.close_reason
        FROM flows f
        INNER JOIN processes p ON f.process_id = p.process_id
        WHERE f.state != 'CLOSED'
        ORDER BY f.last_seen DESC;
    "#;

    let mut stmt = tx.prepare(SQL)?;
    let raw_rows = stmt
        .query_map([], RawFlowRow::from_row)?
        .collect::<Result<Vec<_>, _>>()?;

    raw_rows
        .into_iter()
        .map(RawFlowRow::into_flow_record)
        .collect()
}

#[cfg(test)]
mod tests {
    use std::path::PathBuf;
    use std::sync::atomic::{AtomicU64, Ordering};

    use rusqlite::{Connection, params};

    use super::*;
    use crate::model::{CloseReason, FlowState, ProcessKey, Protocol};
    use crate::storage::test_support::create_v4_schema;

    static TEMP_COUNTER: AtomicU64 = AtomicU64::new(0);

    struct TempDbFile(PathBuf);

    impl Drop for TempDbFile {
        fn drop(&mut self) {
            let _ = std::fs::remove_file(&self.0);
            let _ = std::fs::remove_file(format!("{}-wal", self.0.display()));
            let _ = std::fs::remove_file(format!("{}-shm", self.0.display()));
        }
    }

    #[test]
    fn load_snapshot_reads_hierarchy_and_active_flows_only() {
        let conn = Connection::open_in_memory().unwrap();
        create_v4_schema(&conn);

        conn.execute_batch(
            r#"
            INSERT INTO app_state (key, value) VALUES
                ('instance_id', '987654321'),
                ('committed_watermark', '420'),
                ('daemon_pid', '4120'),
                ('started_at', '1700000000000');

            -- Closed parent still referenced by open child (must be included!)
            INSERT INTO processes (process_id, pid, start_time, end_time, name, exe_path, parent_pid, parent_start_time)
            VALUES (1, 100, 1000, 5000, 'firefox', '/usr/lib/firefox/firefox', NULL, NULL);

            -- Running child process with an active flow
            INSERT INTO processes (process_id, pid, start_time, end_time, name, exe_path, parent_pid, parent_start_time)
            VALUES (2, 101, 2000, NULL, 'Isolated Web Co', '/usr/lib/firefox/firefox', 100, 1000);

            -- Old closed standalone process with closed flow (must NOT load into active snapshot!)
            INSERT INTO processes (process_id, pid, start_time, end_time, name, exe_path, parent_pid, parent_start_time)
            VALUES (3, 999, 500, 900, 'curl', '/usr/bin/curl', NULL, NULL);

            INSERT INTO flows (
                process_id, protocol, interface_name, local_address, local_port,
                remote_address, remote_port, remote_hostname,
                upload_bytes, download_bytes, upload_packets, download_packets,
                first_seen, last_seen, state, close_reason
            ) VALUES
            (2, 6, 'enp0s3', '10.0.2.15', 51234, '142.251.155.4', 443, 'i.ytimg.com',
             1024, 4096, 10, 20, 3000, 4000, 'ACTIVE', 'NOT_CLOSED'),
            (3, 6, 'enp0s3', '10.0.2.15', 40000, '93.184.216.34', 80, NULL,
             100, 200, 1, 2, 600, 800, 'CLOSED', 'TCP_FIN');
            "#,
        )
            .unwrap();

        let mut reader = DatabaseReader::from_connection(conn);
        let snap = reader.load_snapshot().unwrap();

        assert_eq!(snap.schema_version, 4);
        assert_eq!(snap.instance_id, 987_654_321);
        assert_eq!(snap.committed_watermark, 420);
        assert_eq!(snap.daemon_pid, 4120);
        assert_eq!(snap.processes.len(), 2);
        assert_eq!(snap.processes[0].key, ProcessKey::new(100, 1000));
        assert_eq!(snap.processes[1].parent, Some(ProcessKey::new(100, 1000)));

        assert_eq!(snap.active_flows.len(), 1);
        let flow = &snap.active_flows[0];
        assert_eq!(flow.key.protocol, Protocol::Tcp);
        assert_eq!(flow.hostname.as_deref(), Some("i.ytimg.com"));
        assert_eq!(flow.interface_name.as_deref(), Some("enp0s3"));
        assert_eq!(flow.state, FlowState::Active);
        assert_eq!(flow.close_reason, CloseReason::NotClosed);
    }

    #[test]
    fn reject_unsupported_schema_version() {
        let conn = Connection::open_in_memory().unwrap();
        create_v4_schema(&conn);
        conn.execute("UPDATE schema_version SET version = 3;", [])
            .unwrap();

        let mut reader = DatabaseReader::from_connection(conn);
        let err = reader.load_snapshot().unwrap_err();
        assert!(matches!(
            err,
            StorageError::UnsupportedSchemaVersion {
                found: 3,
                expected: 4
            }
        ));
    }

    #[test]
    fn open_read_only_wal_file_works() {
        let id = TEMP_COUNTER.fetch_add(1, Ordering::Relaxed);
        let path = std::env::temp_dir().join(format!(
            "netscope_phase3_3_{}_{}.db",
            std::process::id(),
            id
        ));
        let _guard = TempDbFile(path.clone());

        {
            let writer = Connection::open(&path).unwrap();
            writer.pragma_update(None, "journal_mode", "WAL").unwrap();
            create_v4_schema(&writer);
            writer
                .execute(
                    "INSERT INTO app_state (key, value) VALUES (?1, ?2);",
                    params!["instance_id", "777"],
                )
                .unwrap();
        }

        let mut reader = DatabaseReader::open_read_only(&path).unwrap();
        let snap = reader.load_snapshot().unwrap();
        assert_eq!(snap.instance_id, 777);
        assert_eq!(snap.committed_watermark, 0);
    }
}
