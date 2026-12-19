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
        self.load_snapshot_for_uid(None)
    }

    /// Loads a consistent point-in-time snapshot optionally scoped to a single UID
    /// (with cross-UID parent references redacted).
    pub fn load_snapshot_for_uid(
        &mut self,
        uid_filter: Option<u32>,
    ) -> Result<DatabaseSnapshot, StorageError> {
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

        let processes = load_active_processes(&tx, uid_filter)?;
        let active_flows = load_active_flows(&tx, uid_filter)?;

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

fn load_active_processes(
    tx: &rusqlite::Transaction<'_>,
    uid_filter: Option<u32>,
) -> Result<Vec<ProcessInfo>, StorageError> {
    let raw_rows = if let Some(uid) = uid_filter {
        const SQL_UID: &str = r#"
            WITH RECURSIVE active_procs(
                process_id, pid, start_time, end_time, name, exe_path,
                parent_pid, parent_start_time, uid, depth
            ) AS (
                SELECT
                    process_id, pid, start_time, end_time, name, exe_path,
                    CASE WHEN EXISTS (
                        SELECT 1 FROM processes par
                        WHERE par.pid = processes.parent_pid
                          AND par.start_time = processes.parent_start_time
                          AND par.uid = ?1
                    ) THEN parent_pid ELSE NULL END,
                    CASE WHEN EXISTS (
                        SELECT 1 FROM processes par
                        WHERE par.pid = processes.parent_pid
                          AND par.start_time = processes.parent_start_time
                          AND par.uid = ?1
                    ) THEN parent_start_time ELSE NULL END,
                    uid, 0
                FROM processes
                WHERE uid = ?1
                  AND (end_time IS NULL
                       OR process_id IN (SELECT DISTINCT process_id FROM flows WHERE state != 'CLOSED'))
                UNION ALL
                SELECT
                    p.process_id, p.pid, p.start_time, p.end_time, p.name, p.exe_path,
                    CASE WHEN EXISTS (
                        SELECT 1 FROM processes par
                        WHERE par.pid = p.parent_pid
                          AND par.start_time = p.parent_start_time
                          AND par.uid = ?1
                    ) THEN p.parent_pid ELSE NULL END,
                    CASE WHEN EXISTS (
                        SELECT 1 FROM processes par
                        WHERE par.pid = p.parent_pid
                          AND par.start_time = p.parent_start_time
                          AND par.uid = ?1
                    ) THEN p.parent_start_time ELSE NULL END,
                    p.uid, a.depth + 1
                FROM processes p
                INNER JOIN active_procs a
                   ON p.pid = a.parent_pid AND p.start_time = a.parent_start_time
                WHERE p.uid = ?1 AND a.depth < 8
            )
            SELECT DISTINCT
                pid, start_time, end_time, name, exe_path, parent_pid, parent_start_time, uid
            FROM active_procs
            ORDER BY start_time ASC, pid ASC;
        "#;
        let mut stmt = tx.prepare(SQL_UID)?;
        stmt.query_map([i64::from(uid)], RawProcessRow::from_row)?
            .collect::<Result<Vec<_>, _>>()?
    } else {
        const SQL_ADMIN: &str = r#"
            WITH RECURSIVE active_procs(
                process_id, pid, start_time, end_time, name, exe_path,
                parent_pid, parent_start_time, uid, depth
            ) AS (
                SELECT
                    process_id, pid, start_time, end_time, name, exe_path,
                    parent_pid, parent_start_time, uid, 0
                FROM processes
                WHERE end_time IS NULL
                   OR process_id IN (SELECT DISTINCT process_id FROM flows WHERE state != 'CLOSED')
                UNION ALL
                SELECT
                    p.process_id, p.pid, p.start_time, p.end_time, p.name, p.exe_path,
                    p.parent_pid, p.parent_start_time, p.uid, a.depth + 1
                FROM processes p
                INNER JOIN active_procs a
                   ON p.pid = a.parent_pid AND p.start_time = a.parent_start_time
                WHERE a.depth < 8
            )
            SELECT DISTINCT
                pid, start_time, end_time, name, exe_path, parent_pid, parent_start_time, uid
            FROM active_procs
            ORDER BY start_time ASC, pid ASC;
        "#;
        let mut stmt = tx.prepare(SQL_ADMIN)?;
        stmt.query_map([], RawProcessRow::from_row)?
            .collect::<Result<Vec<_>, _>>()?
    };

    raw_rows
        .into_iter()
        .map(RawProcessRow::into_process_info)
        .collect()
}

fn load_active_flows(
    tx: &rusqlite::Transaction<'_>,
    uid_filter: Option<u32>,
) -> Result<Vec<FlowRecord>, StorageError> {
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
            f.state, f.close_reason,
            p.uid
        FROM flows f
        INNER JOIN processes p ON f.process_id = p.process_id
        WHERE f.state != 'CLOSED'
          AND (?1 IS NULL OR p.uid = ?1)
        ORDER BY f.last_seen DESC;
    "#;

    let uid_param = uid_filter.map(i64::from);
    let mut stmt = tx.prepare(SQL)?;
    let raw_rows = stmt
        .query_map([uid_param], RawFlowRow::from_row)?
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
    use crate::storage::test_support::create_v5_schema;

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
    fn load_snapshot_reads_hierarchy_uid_and_active_flows_only() {
        let conn = Connection::open_in_memory().unwrap();
        create_v5_schema(&conn);

        conn.execute_batch(
            r#"
            INSERT INTO app_state (key, value) VALUES
                ('instance_id', '987654321'),
                ('committed_watermark', '420'),
                ('daemon_pid', '4120'),
                ('started_at', '1700000000000');

            -- Closed root parent (UID 0)
            INSERT INTO processes (process_id, pid, start_time, end_time, name, exe_path, parent_pid, parent_start_time, uid)
            VALUES (1, 100, 1000, 5000, 'systemd', '/sbin/init', NULL, NULL, 0);

            -- Running child process owned by UID 1000 with an active flow
            INSERT INTO processes (process_id, pid, start_time, end_time, name, exe_path, parent_pid, parent_start_time, uid)
            VALUES (2, 101, 2000, NULL, 'Isolated Web Co', '/usr/lib/firefox/firefox', 100, 1000, 1000);

            -- Another UID (2000) active process and closed process (3)
            INSERT INTO processes (process_id, pid, start_time, end_time, name, exe_path, parent_pid, parent_start_time, uid)
            VALUES (3, 999, 500, 900, 'curl', '/usr/bin/curl', NULL, NULL, 1000),
                   (4, 202, 2500, NULL, 'wget', '/usr/bin/wget', NULL, NULL, 2000);

            INSERT INTO flows (
                process_id, protocol, interface_name, local_address, local_port,
                remote_address, remote_port, remote_hostname,
                upload_bytes, download_bytes, upload_packets, download_packets,
                first_seen, last_seen, state, close_reason
            ) VALUES
            (2, 6, 'enp0s3', '10.0.2.15', 51234, '142.251.155.4', 443, 'i.ytimg.com',
             1024, 4096, 10, 20, 3000, 4000, 'ACTIVE', 'NOT_CLOSED'),
            (3, 6, 'enp0s3', '10.0.2.15', 40000, '93.184.216.34', 80, NULL,
             100, 200, 1, 2, 600, 800, 'CLOSED', 'TCP_FIN'),
            (4, 6, 'enp0s3', '10.0.2.15', 41000, '8.8.8.8', 443, NULL,
             50, 60, 1, 1, 3500, 4100, 'ACTIVE', 'NOT_CLOSED');
            "#,
        )
            .unwrap();

        let mut reader = DatabaseReader::from_connection(conn);
        let snap = reader.load_snapshot().unwrap();

        assert_eq!(snap.schema_version, 5);
        assert_eq!(snap.instance_id, 987_654_321);
        assert_eq!(snap.committed_watermark, 420);
        assert_eq!(snap.daemon_pid, 4120);
        assert_eq!(snap.processes.len(), 3);
        assert_eq!(snap.processes[0].key, ProcessKey::new(100, 1000));
        assert_eq!(snap.processes[0].uid, Some(0));
        assert_eq!(snap.processes[1].parent, Some(ProcessKey::new(100, 1000)));
        assert_eq!(snap.processes[1].uid, Some(1000));
        assert_eq!(snap.processes[2].uid, Some(2000));

        assert_eq!(snap.active_flows.len(), 2);

        // Non-admin snapshot for UID 1000 excludes UID 0 & UID 2000 and redacts cross-UID parent (100, 1000)
        let uid_snap = reader.load_snapshot_for_uid(Some(1000)).unwrap();
        assert_eq!(uid_snap.processes.len(), 1);
        assert_eq!(uid_snap.processes[0].key, ProcessKey::new(101, 2000));
        assert_eq!(uid_snap.processes[0].parent, None);
        assert_eq!(uid_snap.active_flows.len(), 1);
        assert_eq!(uid_snap.active_flows[0].uid, Some(1000));
        assert_eq!(uid_snap.active_flows[0].key.protocol, Protocol::Tcp);
        assert_eq!(uid_snap.active_flows[0].state, FlowState::Active);
        assert_eq!(
            uid_snap.active_flows[0].close_reason,
            CloseReason::NotClosed
        );
    }

    #[test]
    fn reject_unsupported_schema_version() {
        let conn = Connection::open_in_memory().unwrap();
        create_v5_schema(&conn);
        conn.execute("UPDATE schema_version SET version = 4;", [])
            .unwrap();

        let mut reader = DatabaseReader::from_connection(conn);
        let err = reader.load_snapshot().unwrap_err();
        assert!(matches!(
            err,
            StorageError::UnsupportedSchemaVersion {
                found: 4,
                expected: 5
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
            create_v5_schema(&writer);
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

    #[cfg(unix)]
    #[test]
    fn open_read_only_reports_permission_denied() {
        use std::os::unix::fs::PermissionsExt;

        // Skip if running as root inside CI/container where chmod 000 is bypassed.
        if crate::net::current_euid() == 0 {
            return;
        }

        let id = TEMP_COUNTER.fetch_add(1, Ordering::Relaxed);
        let path = std::env::temp_dir().join(format!(
            "netscope_perm_denied_{}_{}.db",
            std::process::id(),
            id
        ));
        std::fs::write(&path, b"").unwrap();
        std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o000)).unwrap();

        let err = DatabaseReader::open_read_only(&path).err().unwrap();
        let _ = std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o600));
        let _ = std::fs::remove_file(&path);
        assert!(matches!(err, StorageError::PermissionDenied(_)));
    }
}
