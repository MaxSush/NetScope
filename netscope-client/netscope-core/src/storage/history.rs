use rusqlite::params;

use crate::error::StorageError;
use crate::model::{
    FlowRecord, HistoryBundle, HistoryQuery, InterfaceBandwidthRollup, ProcessBandwidthRollup,
    ProcessKey,
};
use crate::storage::{DatabaseReader, RawFlowRow, to_u32, to_u64};

impl DatabaseReader {
    /// Loads all historical tabs in one consistent bundle, optionally restricted to `uid_filter`.
    pub fn load_history_bundle(
        &self,
        query: &HistoryQuery,
        uid_filter: Option<u32>,
    ) -> Result<HistoryBundle, StorageError> {
        let restricted = uid_filter.is_some();
        Ok(HistoryBundle {
            interface_rollups_restricted: restricted,
            closed_flows: self
                .recent_closed_flows_for_uid(query.closed_flows_limit as usize, uid_filter)?,
            process_hourly: self.process_hourly_bandwidth_for_uid(
                query.process_hourly_since_ms,
                query.process_hourly_limit as usize,
                uid_filter,
            )?,
            process_daily: self.process_daily_bandwidth_for_uid(
                query.process_daily_since_ms,
                query.process_daily_limit as usize,
                uid_filter,
            )?,
            interface_hourly: if restricted {
                Vec::new()
            } else {
                self.interface_hourly_bandwidth(
                    query.interface_hourly_since_ms,
                    query.interface_hourly_limit as usize,
                )?
            },
            interface_daily: if restricted {
                Vec::new()
            } else {
                self.interface_daily_bandwidth(
                    query.interface_daily_since_ms,
                    query.interface_daily_limit as usize,
                )?
            },
        })
    }

    /// Returns the most recently seen closed flows ordered newest first.
    pub fn recent_closed_flows(&self, limit: usize) -> Result<Vec<FlowRecord>, StorageError> {
        self.recent_closed_flows_for_uid(limit, None)
    }

    pub fn recent_closed_flows_for_uid(
        &self,
        limit: usize,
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
            WHERE f.state = 'CLOSED'
              AND (?2 IS NULL OR p.uid = ?2)
            ORDER BY f.last_seen DESC
            LIMIT ?1;
        "#;

        let limit_i64 = i64::try_from(limit).unwrap_or(i64::MAX);
        let uid_param = uid_filter.map(i64::from);
        let mut stmt = self.conn.prepare(SQL)?;
        let raw_rows = stmt
            .query_map(params![limit_i64, uid_param], RawFlowRow::from_row)?
            .collect::<Result<Vec<_>, _>>()?;

        raw_rows
            .into_iter()
            .map(RawFlowRow::into_flow_record)
            .collect()
    }

    /// Queries per-process hourly traffic rollups from `bandwidth_hourly` (`hour_timestamp >= since_ms`).
    pub fn process_hourly_bandwidth(
        &self,
        since_ms: i64,
        limit: usize,
    ) -> Result<Vec<ProcessBandwidthRollup>, StorageError> {
        self.process_hourly_bandwidth_for_uid(since_ms, limit, None)
    }

    pub fn process_hourly_bandwidth_for_uid(
        &self,
        since_ms: i64,
        limit: usize,
        uid_filter: Option<u32>,
    ) -> Result<Vec<ProcessBandwidthRollup>, StorageError> {
        self.query_process_bandwidth(
            r#"
            SELECT
                b.process_id, p.pid, p.start_time, p.name, p.uid,
                b.hour_timestamp, b.upload_bytes, b.download_bytes, b.flow_count
            FROM bandwidth_hourly b
            LEFT JOIN processes p ON b.process_id = p.process_id
            WHERE b.hour_timestamp >= ?1
              AND (?3 IS NULL OR p.uid = ?3)
            ORDER BY b.hour_timestamp DESC, (b.upload_bytes + b.download_bytes) DESC
            LIMIT ?2;
            "#,
            since_ms,
            limit,
            uid_filter,
        )
    }

    pub fn process_daily_bandwidth(
        &self,
        since_ms: i64,
        limit: usize,
    ) -> Result<Vec<ProcessBandwidthRollup>, StorageError> {
        self.process_daily_bandwidth_for_uid(since_ms, limit, None)
    }

    pub fn process_daily_bandwidth_for_uid(
        &self,
        since_ms: i64,
        limit: usize,
        uid_filter: Option<u32>,
    ) -> Result<Vec<ProcessBandwidthRollup>, StorageError> {
        self.query_process_bandwidth(
            r#"
            SELECT
                b.process_id, p.pid, p.start_time, p.name, p.uid,
                b.day_timestamp, b.upload_bytes, b.download_bytes, b.flow_count
            FROM bandwidth_daily b
            LEFT JOIN processes p ON b.process_id = p.process_id
            WHERE b.day_timestamp >= ?1
              AND (?3 IS NULL OR p.uid = ?3)
            ORDER BY b.day_timestamp DESC, (b.upload_bytes + b.download_bytes) DESC
            LIMIT ?2;
            "#,
            since_ms,
            limit,
            uid_filter,
        )
    }

    /// Queries per-interface hourly counters from `bandwidth_interface_hourly`.
    pub fn interface_hourly_bandwidth(
        &self,
        since_ms: i64,
        limit: usize,
    ) -> Result<Vec<InterfaceBandwidthRollup>, StorageError> {
        self.query_interface_bandwidth(
            r#"
            SELECT interface_name, hour_timestamp, tx_bytes, rx_bytes, tx_packets, rx_packets
            FROM bandwidth_interface_hourly
            WHERE hour_timestamp >= ?1
            ORDER BY hour_timestamp DESC, (tx_bytes + rx_bytes) DESC
            LIMIT ?2;
            "#,
            since_ms,
            limit,
        )
    }

    /// Queries per-interface daily counters from `bandwidth_interface_daily`.
    pub fn interface_daily_bandwidth(
        &self,
        since_ms: i64,
        limit: usize,
    ) -> Result<Vec<InterfaceBandwidthRollup>, StorageError> {
        self.query_interface_bandwidth(
            r#"
            SELECT interface_name, day_timestamp, tx_bytes, rx_bytes, tx_packets, rx_packets
            FROM bandwidth_interface_daily
            WHERE day_timestamp >= ?1
            ORDER BY day_timestamp DESC, (tx_bytes + rx_bytes) DESC
            LIMIT ?2;
            "#,
            since_ms,
            limit,
        )
    }

    fn query_process_bandwidth(
        &self,
        sql: &str,
        since_ms: i64,
        limit: usize,
        uid_filter: Option<u32>,
    ) -> Result<Vec<ProcessBandwidthRollup>, StorageError> {
        struct RawRow {
            db_process_id: i64,
            pid: Option<i64>,
            start_time: Option<i64>,
            name: Option<String>,
            uid: Option<i64>,
            bucket_ts: i64,
            up: i64,
            down: i64,
            flows: i64,
        }

        let limit_i64 = i64::try_from(limit).unwrap_or(i64::MAX);
        let uid_param = uid_filter.map(i64::from);
        let mut stmt = self.conn.prepare(sql)?;
        let raw_rows = stmt
            .query_map(params![since_ms, limit_i64, uid_param], |row| {
                Ok(RawRow {
                    db_process_id: row.get(0)?,
                    pid: row.get(1)?,
                    start_time: row.get(2)?,
                    name: row.get(3)?,
                    uid: row.get(4)?,
                    bucket_ts: row.get(5)?,
                    up: row.get(6)?,
                    down: row.get(7)?,
                    flows: row.get(8)?,
                })
            })?
            .collect::<Result<Vec<_>, _>>()?;

        raw_rows
            .into_iter()
            .map(|r| {
                let process_key = match (r.pid, r.start_time) {
                    (Some(pid), Some(st)) => Some(ProcessKey::new(
                        to_u32("processes.pid", pid)?,
                        to_u64("processes.start_time", st)?,
                    )),
                    _ => None,
                };
                let uid = r.uid.map(|v| to_u32("processes.uid", v)).transpose()?;
                Ok(ProcessBandwidthRollup {
                    db_process_id: r.db_process_id,
                    process_key,
                    uid,
                    process_name: r.name,
                    bucket_timestamp_ms: r.bucket_ts,
                    upload_bytes: to_u64("upload_bytes", r.up)?,
                    download_bytes: to_u64("download_bytes", r.down)?,
                    flow_count: to_u64("flow_count", r.flows)?,
                })
            })
            .collect()
    }

    fn query_interface_bandwidth(
        &self,
        sql: &str,
        since_ms: i64,
        limit: usize,
    ) -> Result<Vec<InterfaceBandwidthRollup>, StorageError> {
        struct RawRow {
            iface: String,
            bucket_ts: i64,
            tx_bytes: i64,
            rx_bytes: i64,
            tx_packets: i64,
            rx_packets: i64,
        }

        let limit_i64 = i64::try_from(limit).unwrap_or(i64::MAX);
        let mut stmt = self.conn.prepare(sql)?;
        let raw_rows = stmt
            .query_map(params![since_ms, limit_i64], |row| {
                Ok(RawRow {
                    iface: row.get(0)?,
                    bucket_ts: row.get(1)?,
                    tx_bytes: row.get(2)?,
                    rx_bytes: row.get(3)?,
                    tx_packets: row.get(4)?,
                    rx_packets: row.get(5)?,
                })
            })?
            .collect::<Result<Vec<_>, _>>()?;

        raw_rows
            .into_iter()
            .map(|r| {
                Ok(InterfaceBandwidthRollup {
                    interface_name: r.iface,
                    bucket_timestamp_ms: r.bucket_ts,
                    tx_bytes: to_u64("tx_bytes", r.tx_bytes)?,
                    rx_bytes: to_u64("rx_bytes", r.rx_bytes)?,
                    tx_packets: to_u64("tx_packets", r.tx_packets)?,
                    rx_packets: to_u64("rx_packets", r.rx_packets)?,
                })
            })
            .collect()
    }
}

#[cfg(test)]
mod tests {
    use rusqlite::Connection;

    use super::*;
    use crate::model::CloseReason;
    use crate::storage::test_support::create_v5_schema;

    #[test]
    fn history_queries_return_rollups_and_closed_flows() {
        let conn = Connection::open_in_memory().unwrap();
        create_v5_schema(&conn);

        conn.execute_batch(
            r#"
            INSERT INTO processes (process_id, pid, start_time, end_time, name, exe_path, uid)
            VALUES (1, 500, 1000, 2000, 'wget', '/usr/bin/wget', 1000),
                   (2, 600, 1500, 2500, 'rootd', '/sbin/rootd', 0);

            INSERT INTO flows (
                process_id, protocol, interface_name, local_address, local_port,
                remote_address, remote_port, remote_hostname,
                upload_bytes, download_bytes, upload_packets, download_packets,
                first_seen, last_seen, state, close_reason
            ) VALUES
            (1, 6, 'eth0', '10.0.0.5', 45000, '1.1.1.1', 443, 'one.one.one.one',
             120, 4800, 2, 5, 1100, 1900, 'CLOSED', 'TCP_FIN'),
            (2, 6, 'eth0', '10.0.0.5', 46000, '8.8.8.8', 443, 'dns.google',
             50, 900, 1, 2, 1200, 2000, 'CLOSED', 'TCP_FIN');

            INSERT INTO bandwidth_hourly (process_id, hour_timestamp, upload_bytes, download_bytes, flow_count)
            VALUES (1, 3600000, 120, 4800, 1),
                   (2, 3600000, 50, 900, 1);

            INSERT INTO bandwidth_daily (process_id, day_timestamp, upload_bytes, download_bytes, flow_count)
            VALUES (1, 0, 120, 4800, 1),
                   (2, 0, 50, 900, 1);

            INSERT INTO bandwidth_interface_hourly (interface_name, hour_timestamp, tx_bytes, rx_bytes, tx_packets, rx_packets)
            VALUES ('eth0', 3600000, 170, 5700, 3, 7);

            INSERT INTO bandwidth_interface_daily (interface_name, day_timestamp, tx_bytes, rx_bytes, tx_packets, rx_packets)
            VALUES ('eth0', 0, 170, 5700, 3, 7);
            "#,
        )
            .unwrap();

        let reader = DatabaseReader::from_connection(conn);

        let closed = reader.recent_closed_flows(10).unwrap();
        assert_eq!(closed.len(), 2);
        assert_eq!(closed[0].close_reason, CloseReason::TcpFin);

        let uid_bundle = reader
            .load_history_bundle(&HistoryQuery::default(), Some(1000))
            .unwrap();
        assert!(uid_bundle.interface_rollups_restricted);
        assert_eq!(uid_bundle.closed_flows.len(), 1);
        assert_eq!(uid_bundle.closed_flows[0].uid, Some(1000));
        assert_eq!(
            uid_bundle.closed_flows[0].hostname.as_deref(),
            Some("one.one.one.one")
        );
        assert_eq!(uid_bundle.process_hourly.len(), 1);
        assert_eq!(uid_bundle.process_hourly[0].uid, Some(1000));
        assert_eq!(uid_bundle.process_daily.len(), 1);
        assert!(uid_bundle.interface_hourly.is_empty());
        assert!(uid_bundle.interface_daily.is_empty());

        let admin_bundle = reader
            .load_history_bundle(&HistoryQuery::default(), None)
            .unwrap();
        assert!(!admin_bundle.interface_rollups_restricted);
        assert_eq!(admin_bundle.closed_flows.len(), 2);
        assert_eq!(admin_bundle.interface_hourly.len(), 1);
        assert_eq!(admin_bundle.interface_daily.len(), 1);
    }
}
