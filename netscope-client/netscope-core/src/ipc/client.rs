use std::path::PathBuf;
use std::time::Duration;

use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::UnixStream;
use tokio::sync::{mpsc, watch};

use crate::error::{IpcError, StorageError};
use crate::ipc::{
    DaemonHelloFrame, FRAME_HEADER_SIZE, IPC_SCHEMA_VERSION, PROTOCOL_VERSION, RpcErrorCode,
    WireFrame, decode_frame_body, encode_client_hello, encode_history_req, encode_snapshot_req,
    validate_payload_length,
};
use crate::model::{ConnectionHealth, HistoryBundle, HistoryQuery};
use crate::state::StreamEvent;
use crate::storage::snapshot::DatabaseSnapshot;
use crate::storage::{DatabaseReader, EXPECTED_DB_SCHEMA_VERSION};

const INITIAL_BACKOFF: Duration = Duration::from_millis(250);
const MAX_BACKOFF: Duration = Duration::from_secs(5);

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct IpcClientConfig {
    pub socket_path: PathBuf,
    pub database_path: Option<PathBuf>,
}

/// Commands sent from UI / callers to the live `IpcClient` connection.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum IpcCommand {
    FetchHistory(HistoryQuery),
}

#[derive(Debug)]
struct SyncCursor {
    instance_id: Option<u64>,
    last_seq: u64,
    /// Set when replay cannot cover the gap and the client must skip ahead to `current_seq`.
    skip_replay_next_seq: Option<u64>,
    /// Forces a snapshot resync (`SNAPSHOT_REQ` when DB is unavailable/stale) on next connect.
    force_snapshot: bool,
    /// Guards against infinite `SNAPSHOT_REQ -> ERR_SEQ_TOO_OLD -> SNAPSHOT_REQ` loops if DB lags behind replay eviction.
    pending_skip_if_too_old: bool,
    next_request_id: u64,
    attempt: u32,
    backoff: Duration,
}

impl Default for SyncCursor {
    fn default() -> Self {
        Self {
            instance_id: None,
            last_seq: 0,
            skip_replay_next_seq: None,
            force_snapshot: false,
            pending_skip_if_too_old: false,
            next_request_id: 1,
            attempt: 0,
            backoff: INITIAL_BACKOFF,
        }
    }
}

impl SyncCursor {
    fn reset_backoff(&mut self) {
        self.attempt = 0;
        self.backoff = INITIAL_BACKOFF;
    }

    fn alloc_request_id(&mut self) -> u64 {
        let id = self.next_request_id;
        self.next_request_id = self.next_request_id.wrapping_add(1).max(1);
        id
    }
}

/// Async Unix Domain Socket stream client implementing the SQLite + IPC v4 contract.
pub struct IpcClient {
    config: IpcClientConfig,
}

impl IpcClient {
    pub fn new(config: IpcClientConfig) -> Self {
        Self { config }
    }

    /// Runs the connect / handshake / replay / live-stream loop until `shutdown` becomes `true`.
    pub async fn run(&self, tx: mpsc::Sender<StreamEvent>, shutdown: watch::Receiver<bool>) {
        let (_cmd_tx, cmd_rx) = mpsc::channel(1);
        self.run_with_commands(tx, cmd_rx, shutdown).await;
    }

    /// Runs the stream client loop while also accepting live commands (e.g. `FetchHistory`) on `cmd_rx`.
    pub async fn run_with_commands(
        &self,
        tx: mpsc::Sender<StreamEvent>,
        mut cmd_rx: mpsc::Receiver<IpcCommand>,
        mut shutdown: watch::Receiver<bool>,
    ) {
        let mut cursor = SyncCursor::default();

        // Only pre-load DB before DAEMON_HELLO when running as root (admin); unprivileged clients
        // authenticate via SO_PEERCRED on connect and bootstrap via UID-scoped SNAPSHOT_REQ.
        if crate::net::current_euid() == 0
            && let Ok(Some(snap)) =
                load_snapshot_async(self.config.database_path.clone(), None).await
        {
            cursor.instance_id = Some(snap.instance_id);
            cursor.last_seq = snap.committed_watermark;
            let _ = tx.send(StreamEvent::SnapshotLoaded(snap)).await;
        }

        while !*shutdown.borrow() {
            let _ = tx
                .send(StreamEvent::HealthChanged(ConnectionHealth::Connecting))
                .await;

            match self
                .run_single_session(&tx, &mut cmd_rx, &mut cursor, &mut shutdown)
                .await
            {
                Ok(()) => return,
                Err(err) => {
                    cursor.attempt = cursor.attempt.saturating_add(1);
                    let health = ConnectionHealth::Reconnecting {
                        attempt: cursor.attempt,
                        last_error: err.to_string(),
                    };
                    if tx.send(StreamEvent::HealthChanged(health)).await.is_err() {
                        return;
                    }

                    let delay = cursor.backoff;
                    cursor.backoff = (cursor.backoff * 2).min(MAX_BACKOFF);

                    tokio::select! {
                        biased;
                        _ = wait_for_shutdown(&mut shutdown) => return,
                        _ = tokio::time::sleep(delay) => {}
                    }
                }
            }
        }
    }

    async fn run_single_session(
        &self,
        tx: &mpsc::Sender<StreamEvent>,
        cmd_rx: &mut mpsc::Receiver<IpcCommand>,
        cursor: &mut SyncCursor,
        shutdown: &mut watch::Receiver<bool>,
    ) -> Result<(), IpcError> {
        let mut stream = tokio::select! {
            biased;
            _ = wait_for_shutdown(shutdown) => return Ok(()),
            res = UnixStream::connect(&self.config.socket_path) => res?,
        };

        let mut read_buf = Vec::with_capacity(4096);

        // 1. Read DAEMON_HELLO
        let hello = match read_frame_cancellable(&mut stream, &mut read_buf, shutdown).await? {
            Some(WireFrame::DaemonHello(h)) => h,
            Some(other) => {
                return Err(IpcError::UnexpectedFrame {
                    expected: "DAEMON_HELLO",
                    actual: format!("{other:?}"),
                });
            }
            None => return Ok(()),
        };

        if hello.protocol_version != PROTOCOL_VERSION {
            return Err(IpcError::ProtocolMismatch {
                client: PROTOCOL_VERSION,
                server: hello.protocol_version,
            });
        }
        if hello.schema_version != IPC_SCHEMA_VERSION {
            return Err(IpcError::SchemaMismatch {
                client: IPC_SCHEMA_VERSION,
                server: hello.schema_version,
            });
        }

        // 2. Reconcile instance_id & initial snapshot via readable SQLite DB or IPC SNAPSHOT_REQ
        let from_seq = if let Some(jump_seq) = cursor.skip_replay_next_seq.take() {
            cursor.force_snapshot = false;
            cursor.pending_skip_if_too_old = false;
            jump_seq
        } else if !cursor.force_snapshot && cursor.instance_id == Some(hello.instance_id) {
            cursor.last_seq
        } else {
            self.resync_snapshot(&mut stream, &mut read_buf, tx, cursor, &hello, shutdown)
                .await?
        };

        // 3. Send CLIENT_HELLO
        let client_hello = encode_client_hello(PROTOCOL_VERSION, from_seq);
        stream.write_all(&client_hello).await?;

        // 4. Handle ACK / ERR_* handshake reply
        let ack = match read_frame_cancellable(&mut stream, &mut read_buf, shutdown).await? {
            Some(WireFrame::Ack(ack)) => ack,
            Some(WireFrame::ErrSeqTooOld {
                oldest_available_seq,
            }) => {
                self.handle_seq_too_old(tx, cursor, &hello, oldest_available_seq)
                    .await?;
                return Err(IpcError::SeqTooOld {
                    oldest_available_seq,
                });
            }
            Some(WireFrame::ErrVersion(err)) => {
                return Err(IpcError::ProtocolMismatch {
                    client: PROTOCOL_VERSION,
                    server: err.server_protocol_version,
                });
            }
            Some(other) => {
                return Err(IpcError::UnexpectedFrame {
                    expected: "ACK",
                    actual: format!("{other:?}"),
                });
            }
            None => return Ok(()),
        };

        cursor.force_snapshot = false;
        cursor.pending_skip_if_too_old = false;

        let mut pending_history: Option<(u64, HistoryBundle)> = None;
        let mut deferred_history_query: Option<HistoryQuery> = None;

        if ack.replay_count > 0 {
            let _ = tx
                .send(StreamEvent::HealthChanged(ConnectionHealth::Replaying {
                    count: ack.replay_count,
                }))
                .await;

            for _ in 0..ack.replay_count {
                let Some(frame) =
                    read_frame_cancellable(&mut stream, &mut read_buf, shutdown).await?
                else {
                    return Ok(());
                };
                self.dispatch_live_frame(tx, cursor, &mut pending_history, frame)
                    .await?;
            }
        }
        // Always advance cursor to the global replay window end watermark even when
        // trailing events were filtered out for this UID.
        cursor.last_seq = cursor.last_seq.max(ack.replay_end_seq);

        cursor.reset_backoff();
        if tx
            .send(StreamEvent::HealthChanged(ConnectionHealth::Live))
            .await
            .is_err()
        {
            return Ok(());
        }
        let _ = tx.send(StreamEvent::DaemonConnected(hello)).await;

        // 5. Stream live events and handle bidirectional RPC commands until disconnect or shutdown
        let mut cmds_closed = false;
        loop {
            if pending_history.is_none()
                && let Some(query) = deferred_history_query.take()
            {
                let req_id = cursor.alloc_request_id();
                let bytes = encode_history_req(req_id, &query);
                stream.write_all(&bytes).await?;
                pending_history = Some((req_id, HistoryBundle::default()));
            }

            tokio::select! {
                biased;
                _ = wait_for_shutdown(shutdown) => return Ok(()),
                cmd = cmd_rx.recv(), if !cmds_closed => {
                    match cmd {
                        Some(IpcCommand::FetchHistory(query)) => {
                            if pending_history.is_none() {
                                let req_id = cursor.alloc_request_id();
                                let bytes = encode_history_req(req_id, &query);
                                stream.write_all(&bytes).await?;
                                pending_history = Some((req_id, HistoryBundle::default()));
                            } else {
                                deferred_history_query = Some(query);
                            }
                        }
                        None => {
                            cmds_closed = true;
                        }
                    }
                }
                res = read_wire_frame(&mut stream, &mut read_buf) => {
                    let frame = res?;
                    self.dispatch_live_frame(tx, cursor, &mut pending_history, frame)
                        .await?;
                }
            }
        }
    }

    async fn resync_snapshot(
        &self,
        stream: &mut UnixStream,
        read_buf: &mut Vec<u8>,
        tx: &mpsc::Sender<StreamEvent>,
        cursor: &mut SyncCursor,
        hello: &DaemonHelloFrame,
        shutdown: &mut watch::Receiver<bool>,
    ) -> Result<u64, IpcError> {
        let uid_filter = (!hello.is_admin).then_some(hello.client_uid);

        if !cursor.force_snapshot
            && let Some(snap) = load_snapshot_async(self.config.database_path.clone(), uid_filter)
                .await?
                .filter(|s| s.instance_id == hello.instance_id)
        {
            let watermark = snap.committed_watermark;
            cursor.instance_id = Some(snap.instance_id);
            cursor.last_seq = watermark;
            cursor.pending_skip_if_too_old = true;
            let _ = tx.send(StreamEvent::SnapshotLoaded(snap)).await;
            return Ok(watermark);
        }

        // Fall back to UDS IPC SNAPSHOT_REQ (used by unprivileged users without DB access,
        // or when local SQLite lags during ERR_SEQ_TOO_OLD / RESYNC_REQUIRED).
        match self
            .fetch_ipc_snapshot(stream, read_buf, cursor, hello.instance_id, shutdown)
            .await
        {
            Ok(Some(snap)) => {
                let watermark = snap.committed_watermark;
                cursor.instance_id = Some(snap.instance_id);
                cursor.last_seq = watermark;
                cursor.force_snapshot = false;
                cursor.pending_skip_if_too_old = true;
                let _ = tx.send(StreamEvent::SnapshotLoaded(snap)).await;
                Ok(watermark)
            }
            Ok(None) => Err(IpcError::UnexpectedFrame {
                expected: "SNAPSHOT_RESP",
                actual: String::from("EOF during shutdown"),
            }),
            Err(IpcError::RpcError {
                code: RpcErrorCode::Unavailable,
                ..
            }) => {
                cursor.instance_id = Some(hello.instance_id);
                cursor.last_seq = 0;
                cursor.force_snapshot = false;
                let _ = tx.send(StreamEvent::StateReset).await;
                Ok(0)
            }
            Err(err) => Err(err),
        }
    }

    async fn fetch_ipc_snapshot(
        &self,
        stream: &mut UnixStream,
        read_buf: &mut Vec<u8>,
        cursor: &mut SyncCursor,
        expected_instance_id: u64,
        shutdown: &mut watch::Receiver<bool>,
    ) -> Result<Option<DatabaseSnapshot>, IpcError> {
        let req_id = cursor.alloc_request_id();
        let req_bytes = encode_snapshot_req(req_id, 0);
        stream.write_all(&req_bytes).await?;

        let mut merged: Option<DatabaseSnapshot> = None;
        let mut expected_chunk_idx = 0u32;

        loop {
            let Some(frame) = read_frame_cancellable(stream, read_buf, shutdown).await? else {
                return Ok(None);
            };

            match frame {
                WireFrame::SnapshotResp(chunk) => {
                    if chunk.request_id != req_id || chunk.chunk_index != expected_chunk_idx {
                        return Err(IpcError::UnexpectedFrame {
                            expected: "matching SNAPSHOT_RESP chunk",
                            actual: format!(
                                "request_id={} chunk_index={}",
                                chunk.request_id, chunk.chunk_index
                            ),
                        });
                    }
                    let snap = merged.get_or_insert_with(|| DatabaseSnapshot {
                        schema_version: EXPECTED_DB_SCHEMA_VERSION,
                        instance_id: if chunk.instance_id != 0 {
                            chunk.instance_id
                        } else {
                            expected_instance_id
                        },
                        committed_watermark: chunk.committed_watermark,
                        daemon_pid: chunk.daemon_pid,
                        started_at_ms: chunk.started_at_ms,
                        processes: Vec::new(),
                        active_flows: Vec::new(),
                    });
                    snap.processes.extend(chunk.processes);
                    snap.active_flows.extend(chunk.active_flows);
                    expected_chunk_idx = expected_chunk_idx.saturating_add(1);
                    if chunk.is_last {
                        return Ok(merged);
                    }
                }
                WireFrame::RpcError(err) => {
                    return Err(IpcError::RpcError {
                        request_id: err.request_id,
                        code: err.code,
                        message: err.message,
                    });
                }
                other => {
                    return Err(IpcError::UnexpectedFrame {
                        expected: "SNAPSHOT_RESP",
                        actual: format!("{other:?}"),
                    });
                }
            }
        }
    }

    async fn handle_seq_too_old(
        &self,
        tx: &mpsc::Sender<StreamEvent>,
        cursor: &mut SyncCursor,
        hello: &DaemonHelloFrame,
        oldest_available_seq: u64,
    ) -> Result<(), IpcError> {
        let uid_filter = (!hello.is_admin).then_some(hello.client_uid);

        if let Some(snap) = load_snapshot_async(self.config.database_path.clone(), uid_filter)
            .await?
            .filter(|s| s.instance_id == hello.instance_id)
        {
            let watermark = snap.committed_watermark;
            cursor.instance_id = Some(snap.instance_id);
            cursor.last_seq = watermark;
            let _ = tx.send(StreamEvent::SnapshotLoaded(snap)).await;

            let can_replay =
                oldest_available_seq > 0 && watermark.saturating_add(1) >= oldest_available_seq;
            if !can_replay {
                cursor.skip_replay_next_seq = Some(hello.current_seq);
            }
            return Ok(());
        }

        cursor.instance_id = Some(hello.instance_id);
        if cursor.pending_skip_if_too_old {
            cursor.last_seq = hello.current_seq;
            cursor.skip_replay_next_seq = Some(hello.current_seq);
            cursor.force_snapshot = false;
            cursor.pending_skip_if_too_old = false;
        } else {
            cursor.force_snapshot = true;
            cursor.pending_skip_if_too_old = true;
        }
        Ok(())
    }

    async fn dispatch_live_frame(
        &self,
        tx: &mpsc::Sender<StreamEvent>,
        cursor: &mut SyncCursor,
        pending_history: &mut Option<(u64, HistoryBundle)>,
        frame: WireFrame,
    ) -> Result<(), IpcError> {
        match frame {
            WireFrame::ProcessEvent(ev) => {
                cursor.last_seq = cursor.last_seq.max(ev.seq);
                let _ = tx.send(StreamEvent::ProcessEvent(ev)).await;
            }
            WireFrame::FlowDelta(delta) => {
                cursor.last_seq = cursor.last_seq.max(delta.seq);
                let _ = tx.send(StreamEvent::FlowDelta(delta)).await;
            }
            WireFrame::Heartbeat(hb) => {
                cursor.last_seq = cursor.last_seq.max(hb.current_seq);
                let _ = tx.send(StreamEvent::Heartbeat(hb)).await;
            }
            WireFrame::HistoryResp(chunk) => {
                if let Some((req_id, _)) = pending_history.as_ref()
                    && *req_id == chunk.request_id
                    && let Some((_, mut bundle)) = pending_history.take()
                {
                    bundle.interface_rollups_restricted = chunk.interface_rollups_restricted;
                    bundle.closed_flows.extend(chunk.closed_flows);
                    bundle.process_hourly.extend(chunk.process_hourly);
                    bundle.process_daily.extend(chunk.process_daily);
                    bundle.interface_hourly.extend(chunk.interface_hourly);
                    bundle.interface_daily.extend(chunk.interface_daily);
                    if chunk.is_last {
                        let _ = tx.send(StreamEvent::HistoryLoaded(bundle)).await;
                    } else {
                        *pending_history = Some((chunk.request_id, bundle));
                    }
                }
            }
            WireFrame::RpcError(err) => {
                if pending_history
                    .as_ref()
                    .is_some_and(|(id, _)| *id == err.request_id)
                {
                    *pending_history = None;
                    let _ = tx.send(StreamEvent::HistoryFailed(err.message)).await;
                }
            }
            WireFrame::ResyncRequired(reason) => {
                cursor.force_snapshot = true;
                cursor.pending_skip_if_too_old = false;
                return Err(IpcError::ResyncRequired(reason));
            }
            WireFrame::Shutdown(reason) => {
                return Err(IpcError::DaemonShutdown(reason));
            }
            WireFrame::Unknown { .. }
            | WireFrame::DaemonHello(_)
            | WireFrame::ClientHello(_)
            | WireFrame::Ack(_)
            | WireFrame::ErrVersion(_)
            | WireFrame::ErrSeqTooOld { .. }
            | WireFrame::SnapshotReq(_)
            | WireFrame::SnapshotResp(_)
            | WireFrame::HistoryReq(_) => {}
        }
        Ok(())
    }
}

async fn read_frame_cancellable(
    stream: &mut UnixStream,
    body_buf: &mut Vec<u8>,
    shutdown: &mut watch::Receiver<bool>,
) -> Result<Option<WireFrame>, IpcError> {
    tokio::select! {
        biased;
        _ = wait_for_shutdown(shutdown) => Ok(None),
        res = read_wire_frame(stream, body_buf) => res.map(Some),
    }
}

async fn read_wire_frame(
    stream: &mut UnixStream,
    body_buf: &mut Vec<u8>,
) -> Result<WireFrame, IpcError> {
    let mut header = [0u8; FRAME_HEADER_SIZE];
    stream.read_exact(&mut header).await?;

    let len_bytes: [u8; 4] = header[0..4].try_into().expect("4 header bytes");
    let payload_len = u32::from_le_bytes(len_bytes);
    let body_len = validate_payload_length(payload_len)?;
    let frame_type_byte = header[4];

    body_buf.resize(body_len, 0);
    if body_len > 0 {
        stream.read_exact(body_buf).await?;
    }

    decode_frame_body(frame_type_byte, body_buf).map_err(IpcError::from)
}

async fn wait_for_shutdown(shutdown: &mut watch::Receiver<bool>) {
    let _ = shutdown.wait_for(|&stopped| stopped).await;
}

async fn load_snapshot_async(
    db_path: Option<PathBuf>,
    uid_filter: Option<u32>,
) -> Result<Option<DatabaseSnapshot>, IpcError> {
    let Some(path) = db_path else {
        return Ok(None);
    };

    tokio::task::spawn_blocking(move || match DatabaseReader::open_read_only(&path) {
        Ok(mut reader) => reader.load_snapshot_for_uid(uid_filter).map(Some),
        Err(StorageError::DatabaseNotFound(_) | StorageError::PermissionDenied(_)) => Ok(None),
        Err(err) => Err(err),
    })
    .await
    .map_err(|err| IpcError::TaskJoin(err.to_string()))?
    .map_err(IpcError::from)
}

#[cfg(test)]
mod tests {
    use std::sync::atomic::{AtomicU64, Ordering};

    use rusqlite::{Connection, params};
    use tokio::net::UnixListener;

    use super::*;
    use crate::ipc::{
        AckFrame, DaemonHelloFrame, HeartbeatFrame, HistoryRespChunk, ProcessChangeType,
        ProcessEventFrame, ShutdownReason, SnapshotRespChunk, encode_frame,
    };
    use crate::model::{InterfaceBandwidthRollup, ProcessInfo, ProcessKey};
    use crate::storage::test_support::create_v5_schema;

    static TEST_COUNTER: AtomicU64 = AtomicU64::new(0);

    struct TempArtifacts {
        db_path: PathBuf,
        sock_path: PathBuf,
    }

    impl Drop for TempArtifacts {
        fn drop(&mut self) {
            let _ = std::fs::remove_file(&self.sock_path);
            let _ = std::fs::remove_file(&self.db_path);
            let _ = std::fs::remove_file(format!("{}-wal", self.db_path.display()));
            let _ = std::fs::remove_file(format!("{}-shm", self.db_path.display()));
        }
    }

    #[tokio::test]
    async fn client_resumes_from_db_watermark_replays_and_streams_live() {
        let id = TEST_COUNTER.fetch_add(1, Ordering::Relaxed);
        let dir = std::env::temp_dir();
        let db_path = dir.join(format!(
            "netscope_ipc_test_{}_{}.db",
            std::process::id(),
            id
        ));
        let sock_path = dir.join(format!(
            "netscope_ipc_test_{}_{}.sock",
            std::process::id(),
            id
        ));
        let _guard = TempArtifacts {
            db_path: db_path.clone(),
            sock_path: sock_path.clone(),
        };

        // Prepare WAL DB with instance_id=555, committed_watermark=5
        {
            let conn = Connection::open(&db_path).unwrap();
            conn.pragma_update(None, "journal_mode", "WAL").unwrap();
            create_v5_schema(&conn);
            conn.execute(
                "INSERT INTO app_state (key, value) VALUES (?1, ?2), (?3, ?4);",
                params!["instance_id", "555", "committed_watermark", "5"],
            )
            .unwrap();
        }

        let listener = UnixListener::bind(&sock_path).unwrap();

        let server_task = tokio::spawn(async move {
            let (mut conn, _) = listener.accept().await.unwrap();

            let hello = encode_frame(&WireFrame::DaemonHello(DaemonHelloFrame {
                instance_id: 555,
                protocol_version: PROTOCOL_VERSION,
                schema_version: IPC_SCHEMA_VERSION,
                daemon_pid: 9001,
                uptime_ms: 12_000,
                current_seq: 6,
                active_flow_count: 0,
                is_admin: true,
                client_uid: 0,
            }))
            .unwrap();
            conn.write_all(&hello).await.unwrap();

            let mut buf = Vec::new();
            let client_hello = read_wire_frame(&mut conn, &mut buf).await.unwrap();
            match client_hello {
                WireFrame::ClientHello(ch) => assert_eq!(ch.from_seq, 5),
                other => panic!("expected ClientHello, got {other:?}"),
            }

            let ack = encode_frame(&WireFrame::Ack(AckFrame {
                replay_start_seq: 6,
                replay_count: 1,
                replay_end_seq: 6,
            }))
            .unwrap();
            conn.write_all(&ack).await.unwrap();

            let proc_ev = encode_frame(&WireFrame::ProcessEvent(ProcessEventFrame {
                seq: 6,
                change_type: ProcessChangeType::Created,
                key: ProcessKey::new(777, 1_700_000_000_000),
                end_time: None,
                parent: None,
                uid: Some(0),
                name: String::from("curl"),
                exe_path: String::from("/usr/bin/curl"),
            }))
            .unwrap();
            conn.write_all(&proc_ev).await.unwrap();

            let shutdown = encode_frame(&WireFrame::Shutdown(ShutdownReason::Normal)).unwrap();
            conn.write_all(&shutdown).await.unwrap();
        });

        let (tx, mut rx) = mpsc::channel(32);
        let (shutdown_tx, shutdown_rx) = watch::channel(false);
        let client = IpcClient::new(IpcClientConfig {
            socket_path: sock_path,
            database_path: Some(db_path),
        });

        let client_task = tokio::spawn(async move {
            client.run(tx, shutdown_rx).await;
        });

        let mut saw_snapshot = false;
        let mut saw_proc_6 = false;
        let mut saw_live = false;

        while let Some(ev) = rx.recv().await {
            match ev {
                StreamEvent::SnapshotLoaded(snap) => {
                    assert_eq!(snap.instance_id, 555);
                    assert_eq!(snap.committed_watermark, 5);
                    saw_snapshot = true;
                }
                StreamEvent::ProcessEvent(pe) => {
                    assert_eq!(pe.seq, 6);
                    assert_eq!(pe.name, "curl");
                    saw_proc_6 = true;
                }
                StreamEvent::HealthChanged(ConnectionHealth::Live) => {
                    saw_live = true;
                    break;
                }
                _ => {}
            }
        }

        let _ = shutdown_tx.send(true);
        server_task.await.unwrap();
        client_task.await.unwrap();

        assert!(saw_snapshot);
        assert!(saw_proc_6);
        assert!(saw_live);
    }

    #[tokio::test]
    async fn ipc_snapshot_bootstrap_filtered_replay_watermark_and_live_history_rpc() {
        let id = TEST_COUNTER.fetch_add(1, Ordering::Relaxed);
        let sock_path = std::env::temp_dir().join(format!(
            "netscope_ipc_rpc_test_{}_{}.sock",
            std::process::id(),
            id
        ));
        let _guard = TempArtifacts {
            db_path: std::env::temp_dir().join("nonexistent_unused_db"),
            sock_path: sock_path.clone(),
        };
        let _ = std::fs::remove_file(&sock_path);

        let listener = UnixListener::bind(&sock_path).unwrap();

        let server_task = tokio::spawn(async move {
            // Connection 1: unprivileged user gets 2-chunk SNAPSHOT_RESP, empty filtered replay ACK(0, 0, 15),
            // Heartbeat(16), answers HISTORY_REQ with 2-chunk HISTORY_RESP, then shuts down to force reconnect.
            {
                let (mut conn, _) = listener.accept().await.unwrap();
                conn.write_all(
                    &encode_frame(&WireFrame::DaemonHello(DaemonHelloFrame {
                        instance_id: 888,
                        protocol_version: PROTOCOL_VERSION,
                        schema_version: IPC_SCHEMA_VERSION,
                        daemon_pid: 4242,
                        uptime_ms: 1000,
                        current_seq: 15,
                        active_flow_count: 1,
                        is_admin: false,
                        client_uid: 1000,
                    }))
                    .unwrap(),
                )
                .await
                .unwrap();

                let mut buf = Vec::new();
                let snap_req = match read_wire_frame(&mut conn, &mut buf).await.unwrap() {
                    WireFrame::SnapshotReq(r) => r,
                    other => panic!("expected SNAPSHOT_REQ, got {other:?}"),
                };
                assert_eq!(snap_req.flags, 0);

                // Two chunks
                conn.write_all(
                    &encode_frame(&WireFrame::SnapshotResp(SnapshotRespChunk {
                        request_id: snap_req.request_id,
                        chunk_index: 0,
                        is_last: false,
                        instance_id: 888,
                        committed_watermark: 12,
                        daemon_pid: 4242,
                        started_at_ms: 5000,
                        is_admin: false,
                        client_uid: 1000,
                        processes: vec![ProcessInfo {
                            key: ProcessKey::new(100, 10),
                            parent: None,
                            name: String::from("procA"),
                            exe_path: String::from("/bin/a"),
                            end_time: None,
                            uid: Some(1000),
                        }],
                        active_flows: vec![],
                    }))
                    .unwrap(),
                )
                .await
                .unwrap();

                conn.write_all(
                    &encode_frame(&WireFrame::SnapshotResp(SnapshotRespChunk {
                        request_id: snap_req.request_id,
                        chunk_index: 1,
                        is_last: true,
                        instance_id: 888,
                        committed_watermark: 12,
                        daemon_pid: 4242,
                        started_at_ms: 5000,
                        is_admin: false,
                        client_uid: 1000,
                        processes: vec![ProcessInfo {
                            key: ProcessKey::new(101, 20),
                            parent: Some(ProcessKey::new(100, 10)),
                            name: String::from("procB"),
                            exe_path: String::from("/bin/b"),
                            end_time: None,
                            uid: Some(1000),
                        }],
                        active_flows: vec![],
                    }))
                    .unwrap(),
                )
                .await
                .unwrap();

                let client_hello = match read_wire_frame(&mut conn, &mut buf).await.unwrap() {
                    WireFrame::ClientHello(ch) => ch,
                    other => panic!("expected ClientHello, got {other:?}"),
                };
                assert_eq!(client_hello.from_seq, 12);

                // Simulate all seq 13..15 filtered for UID 1000: count=0, replay_end_seq=15
                conn.write_all(
                    &encode_frame(&WireFrame::Ack(AckFrame {
                        replay_start_seq: 0,
                        replay_count: 0,
                        replay_end_seq: 15,
                    }))
                    .unwrap(),
                )
                .await
                .unwrap();

                // Advance via HEARTBEAT(16)
                conn.write_all(
                    &encode_frame(&WireFrame::Heartbeat(HeartbeatFrame {
                        current_seq: 16,
                        active_flow_count: 1,
                    }))
                    .unwrap(),
                )
                .await
                .unwrap();

                // Handle live HISTORY_REQ
                let hreq = match read_wire_frame(&mut conn, &mut buf).await.unwrap() {
                    WireFrame::HistoryReq(r) => r,
                    other => panic!("expected HISTORY_REQ, got {other:?}"),
                };
                conn.write_all(
                    &encode_frame(&WireFrame::HistoryResp(HistoryRespChunk {
                        request_id: hreq.request_id,
                        chunk_index: 0,
                        is_last: true,
                        is_admin: false,
                        interface_rollups_restricted: true,
                        closed_flows: vec![],
                        process_hourly: vec![],
                        process_daily: vec![],
                        interface_hourly: vec![InterfaceBandwidthRollup {
                            interface_name: String::from("should_be_empty_in_prod"),
                            bucket_timestamp_ms: 0,
                            tx_bytes: 0,
                            rx_bytes: 0,
                            tx_packets: 0,
                            rx_packets: 0,
                        }],
                        interface_daily: vec![],
                    }))
                    .unwrap(),
                )
                .await
                .unwrap();

                conn.write_all(
                    &encode_frame(&WireFrame::Shutdown(ShutdownReason::Normal)).unwrap(),
                )
                .await
                .unwrap();
            }

            // Connection 2 verifies cursor advanced cleanly to 16 (no stale replay from 12)!
            {
                let (mut conn, _) = listener.accept().await.unwrap();
                conn.write_all(
                    &encode_frame(&WireFrame::DaemonHello(DaemonHelloFrame {
                        instance_id: 888,
                        protocol_version: PROTOCOL_VERSION,
                        schema_version: IPC_SCHEMA_VERSION,
                        daemon_pid: 4242,
                        uptime_ms: 1500,
                        current_seq: 16,
                        active_flow_count: 1,
                        is_admin: false,
                        client_uid: 1000,
                    }))
                    .unwrap(),
                )
                .await
                .unwrap();

                let mut buf = Vec::new();
                let ch2 = match read_wire_frame(&mut conn, &mut buf).await.unwrap() {
                    WireFrame::ClientHello(ch) => ch,
                    other => panic!("expected ClientHello on reconnect, got {other:?}"),
                };
                assert_eq!(ch2.from_seq, 16);

                conn.write_all(
                    &encode_frame(&WireFrame::Ack(AckFrame {
                        replay_start_seq: 0,
                        replay_count: 0,
                        replay_end_seq: 16,
                    }))
                    .unwrap(),
                )
                .await
                .unwrap();
            }
        });

        let (tx, mut rx) = mpsc::channel(32);
        let (cmd_tx, cmd_rx) = mpsc::channel(8);
        let (shutdown_tx, shutdown_rx) = watch::channel(false);
        let client = IpcClient::new(IpcClientConfig {
            socket_path: sock_path,
            database_path: None,
        });

        let client_task = tokio::spawn(async move {
            client.run_with_commands(tx, cmd_rx, shutdown_rx).await;
        });

        let mut snap_proc_count = 0usize;
        let mut history_seen = false;
        let mut live_count = 0u32;

        while let Some(ev) = rx.recv().await {
            match ev {
                StreamEvent::SnapshotLoaded(snap) => {
                    snap_proc_count = snap.processes.len();
                    assert_eq!(snap.committed_watermark, 12);
                }
                StreamEvent::DaemonConnected(_) => {
                    live_count += 1;
                    if live_count == 1 {
                        cmd_tx
                            .send(IpcCommand::FetchHistory(HistoryQuery::default()))
                            .await
                            .unwrap();
                    } else if live_count == 2 {
                        break;
                    }
                }
                StreamEvent::HistoryLoaded(bundle) => {
                    assert!(bundle.interface_rollups_restricted);
                    history_seen = true;
                }
                _ => {}
            }
        }

        let _ = shutdown_tx.send(true);
        server_task.await.unwrap();
        client_task.await.unwrap();

        assert_eq!(snap_proc_count, 2);
        assert!(history_seen);
        assert_eq!(live_count, 2);
    }
}
