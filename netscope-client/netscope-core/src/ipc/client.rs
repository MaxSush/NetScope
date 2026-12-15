use std::path::PathBuf;
use std::time::Duration;

use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::UnixStream;
use tokio::sync::{mpsc, watch};

use crate::error::{IpcError, StorageError};
use crate::ipc::{
    FRAME_HEADER_SIZE, IPC_SCHEMA_VERSION, PROTOCOL_VERSION, WireFrame, decode_frame_body,
    encode_client_hello, validate_payload_length,
};
use crate::model::ConnectionHealth;
use crate::state::StreamEvent;
use crate::storage::DatabaseReader;
use crate::storage::snapshot::DatabaseSnapshot;

const INITIAL_BACKOFF: Duration = Duration::from_millis(250);
const MAX_BACKOFF: Duration = Duration::from_secs(5);

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct IpcClientConfig {
    pub socket_path: PathBuf,
    pub database_path: Option<PathBuf>,
}

#[derive(Debug)]
struct SyncCursor {
    instance_id: Option<u64>,
    last_seq: u64,
    /// Set when `ERR_SEQ_TOO_OLD` fired and SQLite could not catch up to `oldest_available_seq`.
    skip_replay_next_seq: Option<u64>,
    attempt: u32,
    backoff: Duration,
}

impl Default for SyncCursor {
    fn default() -> Self {
        Self {
            instance_id: None,
            last_seq: 0,
            skip_replay_next_seq: None,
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
}

/// Async Unix Domain Socket stream client implementing the SQLite + IPC v3 bootstrap contract.
pub struct IpcClient {
    config: IpcClientConfig,
}

impl IpcClient {
    pub fn new(config: IpcClientConfig) -> Self {
        Self { config }
    }

    /// Runs the connect / handshake / replay / live-stream loop until `shutdown` becomes `true`.
    pub async fn run(&self, tx: mpsc::Sender<StreamEvent>, mut shutdown: watch::Receiver<bool>) {
        let mut cursor = SyncCursor::default();

        // Load initial DB snapshot when configured so UI has state even while daemon starts up.
        if let Ok(Some(snap)) = load_snapshot_async(self.config.database_path.clone()).await {
            cursor.instance_id = Some(snap.instance_id);
            cursor.last_seq = snap.committed_watermark;
            let _ = tx.send(StreamEvent::SnapshotLoaded(snap)).await;
        }

        while !*shutdown.borrow() {
            let _ = tx
                .send(StreamEvent::HealthChanged(ConnectionHealth::Connecting))
                .await;

            match self
                .run_single_session(&tx, &mut cursor, &mut shutdown)
                .await
            {
                Ok(()) => return, // Clean shutdown requested
                Err(err) => {
                    cursor.attempt = cursor.attempt.saturating_add(1);
                    let health = ConnectionHealth::Reconnecting {
                        attempt: cursor.attempt,
                        last_error: err.to_string(),
                    };
                    if tx.send(StreamEvent::HealthChanged(health)).await.is_err() {
                        return; // UI receiver dropped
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

        // 2. Reconcile instance_id with SQLite snapshot
        let from_seq = if let Some(jump_seq) = cursor.skip_replay_next_seq.take() {
            jump_seq
        } else if cursor.instance_id == Some(hello.instance_id) {
            cursor.last_seq
        } else {
            self.resync_from_db(tx, cursor, hello.instance_id).await?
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
                self.dispatch_stream_frame(tx, cursor, frame).await?;
            }
        }

        cursor.reset_backoff();
        if tx
            .send(StreamEvent::HealthChanged(ConnectionHealth::Live))
            .await
            .is_err()
        {
            return Ok(());
        }
        let _ = tx.send(StreamEvent::DaemonConnected(hello)).await;

        // 5. Stream live events until disconnect, shutdown, or resync
        loop {
            let Some(frame) = read_frame_cancellable(&mut stream, &mut read_buf, shutdown).await?
            else {
                return Ok(());
            };
            self.dispatch_stream_frame(tx, cursor, frame).await?;
        }
    }

    async fn resync_from_db(
        &self,
        tx: &mpsc::Sender<StreamEvent>,
        cursor: &mut SyncCursor,
        expected_instance_id: u64,
    ) -> Result<u64, IpcError> {
        if let Some(snap) = load_snapshot_async(self.config.database_path.clone())
            .await?
            .filter(|s| s.instance_id == expected_instance_id)
        {
            let watermark = snap.committed_watermark;
            cursor.instance_id = Some(snap.instance_id);
            cursor.last_seq = watermark;
            let _ = tx.send(StreamEvent::SnapshotLoaded(snap)).await;
            return Ok(watermark);
        }

        cursor.instance_id = Some(expected_instance_id);
        cursor.last_seq = 0;
        let _ = tx.send(StreamEvent::StateReset).await;
        Ok(0)
    }

    async fn handle_seq_too_old(
        &self,
        tx: &mpsc::Sender<StreamEvent>,
        cursor: &mut SyncCursor,
        hello: &crate::ipc::DaemonHelloFrame,
        oldest_available_seq: u64,
    ) -> Result<(), IpcError> {
        if let Some(snap) = load_snapshot_async(self.config.database_path.clone())
            .await?
            .filter(|s| s.instance_id == hello.instance_id)
        {
            let watermark = snap.committed_watermark;
            cursor.instance_id = Some(snap.instance_id);
            cursor.last_seq = watermark;
            let _ = tx.send(StreamEvent::SnapshotLoaded(snap)).await;

            // Only replay from DB watermark if it falls inside the daemon's ReplayBuffer window.
            let can_replay =
                oldest_available_seq > 0 && watermark.saturating_add(1) >= oldest_available_seq;
            if !can_replay {
                cursor.skip_replay_next_seq = Some(hello.current_seq);
            }
            return Ok(());
        }

        cursor.instance_id = Some(hello.instance_id);
        cursor.last_seq = hello.current_seq;
        cursor.skip_replay_next_seq = Some(hello.current_seq);
        let _ = tx.send(StreamEvent::StateReset).await;
        Ok(())
    }

    async fn dispatch_stream_frame(
        &self,
        tx: &mpsc::Sender<StreamEvent>,
        cursor: &mut SyncCursor,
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
                let _ = tx.send(StreamEvent::Heartbeat(hb)).await;
            }
            WireFrame::ResyncRequired(reason) => {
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
            | WireFrame::ErrSeqTooOld { .. } => {
                // Skip unknown or unexpected post-handshake control frames gracefully.
            }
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
) -> Result<Option<DatabaseSnapshot>, IpcError> {
    let Some(path) = db_path else {
        return Ok(None);
    };

    tokio::task::spawn_blocking(move || match DatabaseReader::open_read_only(&path) {
        Ok(mut reader) => reader.load_snapshot().map(Some),
        Err(StorageError::DatabaseNotFound(_)) => Ok(None),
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
        AckFrame, DaemonHelloFrame, ProcessChangeType, ProcessEventFrame, ShutdownReason,
        encode_frame,
    };
    use crate::model::ProcessKey;
    use crate::storage::test_support::create_v4_schema;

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
            create_v4_schema(&conn);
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
            }))
            .unwrap();
            conn.write_all(&ack).await.unwrap();

            let proc_ev = encode_frame(&WireFrame::ProcessEvent(ProcessEventFrame {
                seq: 6,
                change_type: ProcessChangeType::Created,
                key: ProcessKey::new(777, 1_700_000_000_000),
                end_time: None,
                parent: None,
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
}
