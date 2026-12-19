pub mod app;
pub mod cli;
pub mod terminal;
pub mod ui;

use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::time::{Duration, Instant};

use clap::Parser;
use crossterm::event::{Event, EventStream};
use futures::StreamExt;
use netscope_core::config::ClientConfig;
use netscope_core::error::StorageError;
use netscope_core::format::{format_bytes, format_duration_ms, truncate_ellipsis};
use netscope_core::ipc::{IpcClient, IpcClientConfig, IpcCommand};
use netscope_core::model::{ConnectionHealth, HistoryBundle, HistoryQuery};
use netscope_core::state::StreamEvent;
use netscope_core::storage::DatabaseReader;
use tokio::sync::{mpsc, watch};
use tracing_appender::non_blocking::WorkerGuard;
use tracing_subscriber::EnvFilter;

use crate::app::App;
use crate::cli::Cli;
use crate::terminal::TerminalGuard;

const MAX_RENDER_INTERVAL: Duration = Duration::from_millis(120);

#[tokio::main]
async fn main() -> ExitCode {
    let cli = Cli::parse();

    let log_path = ClientConfig::default_log_file_path();
    let _log_guard = match init_logging(&log_path) {
        Ok(guard) => guard,
        Err(err) => {
            eprintln!(
                "Failed to initialize log file {}: {err}",
                log_path.display()
            );
            return ExitCode::FAILURE;
        }
    };

    tracing::info!(
        offline = cli.offline,
        dump_db = cli.dump_db,
        log_path = %log_path.display(),
        "Starting netscope-tui"
    );

    let config = match ClientConfig::discover() {
        Ok(cfg) => cfg,
        Err(err) => {
            eprintln!("Configuration error: {err}");
            return ExitCode::FAILURE;
        }
    };

    tracing::info!(
        socket_path = ?config.socket_path,
        database_path = ?config.database_path,
        "Resolved client paths"
    );

    if cli.dump_db {
        let db_path = match require_existing_db_path(&config) {
            Ok(path) => path,
            Err(msg) => {
                eprintln!("{msg}");
                return ExitCode::FAILURE;
            }
        };
        if let Err(err) = run_dump_db(&db_path) {
            eprintln!("Failed to inspect {}: {err}", db_path.display());
            return ExitCode::FAILURE;
        }
        return ExitCode::SUCCESS;
    }

    let (socket_path, database_path) = if cli.offline {
        let db_path = match require_existing_db_path(&config) {
            Ok(path) => path,
            Err(msg) => {
                eprintln!("{msg}");
                return ExitCode::FAILURE;
            }
        };
        (None, Some(db_path))
    } else {
        let sock = match config.require_socket_path() {
            Ok(path) => path.to_path_buf(),
            Err(err) => {
                eprintln!("Configuration error: {err}");
                return ExitCode::FAILURE;
            }
        };
        (Some(sock), config.database_path.clone())
    };

    if let Err(err) = run_tui(
        socket_path,
        database_path,
        Duration::from_millis(cli.refresh_ms),
    )
    .await
    {
        tracing::error!(error = %err, "Terminal UI terminated with error");
        eprintln!("Terminal UI error: {err}");
        return ExitCode::FAILURE;
    }

    tracing::info!("netscope-tui exited cleanly");
    ExitCode::SUCCESS
}

fn require_existing_db_path(config: &ClientConfig) -> Result<PathBuf, String> {
    let db_path = config
        .require_database_path()
        .map_err(|err| format!("Configuration error: {err}"))?;
    match DatabaseReader::open_read_only(db_path) {
        Ok(_) => Ok(db_path.to_path_buf()),
        Err(StorageError::DatabaseNotFound(p)) => {
            Err(format!("Database file not found: {}", p.display()))
        }
        Err(StorageError::PermissionDenied(p)) => Err(format!(
            "Permission denied reading database {}: run with `sudo netscope-tui` for --offline / --dump-db (live mode works without sudo via daemon IPC)",
            p.display()
        )),
        Err(err) => Err(format!(
            "Failed to open database {}: {err}",
            db_path.display()
        )),
    }
}

fn init_logging(log_path: &Path) -> Result<WorkerGuard, Box<dyn std::error::Error>> {
    if let Some(parent) = log_path.parent().filter(|p| !p.as_os_str().is_empty()) {
        std::fs::create_dir_all(parent)?;
    }

    let file = std::fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(log_path)?;
    let (non_blocking, guard) = tracing_appender::non_blocking(file);

    let filter = EnvFilter::try_from_default_env()
        .unwrap_or_else(|_| EnvFilter::new("netscope_tui=info,netscope_core=info"));

    tracing_subscriber::fmt()
        .with_writer(non_blocking)
        .with_ansi(false)
        .with_env_filter(filter)
        .init();

    Ok(guard)
}

async fn run_tui(
    socket_path: Option<PathBuf>,
    database_path: Option<PathBuf>,
    refresh_interval: Duration,
) -> Result<(), Box<dyn std::error::Error>> {
    let mut term = TerminalGuard::enter()?;
    let mut app = App::new();
    let is_live = socket_path.is_some();
    app.configure_history_source(is_live, database_path.is_some());

    let (tx, mut rx) = mpsc::channel::<StreamEvent>(2048);
    // Keep one sender handle alive in this task so `rx.recv()` does not break
    // out of `tokio::select!` after one-shot `--offline` loading finishes.
    let _keep_stream_tx = tx.clone();
    let (shutdown_tx, shutdown_rx) = watch::channel(false);

    let (worker, cmd_tx) = if let Some(sock) = socket_path {
        let (cmd_tx, cmd_rx) = mpsc::channel::<IpcCommand>(8);
        let client = IpcClient::new(IpcClientConfig {
            socket_path: sock,
            database_path: database_path.clone(),
        });
        let handle = tokio::spawn(async move {
            client.run_with_commands(tx, cmd_rx, shutdown_rx).await;
        });
        (Some(handle), Some(cmd_tx))
    } else {
        let db_for_offline = database_path.clone();
        tokio::spawn(async move {
            if let Some(db_path) = db_for_offline {
                match load_snapshot_for_offline(db_path).await {
                    Ok(snap) => {
                        let _ = tx.send(StreamEvent::SnapshotLoaded(snap)).await;
                        let _ = tx
                            .send(StreamEvent::HealthChanged(
                                ConnectionHealth::OfflineDbOnly {
                                    reason: String::from("--offline"),
                                },
                            ))
                            .await;
                    }
                    Err(err) => {
                        let _ = tx
                            .send(StreamEvent::HealthChanged(
                                ConnectionHealth::OfflineDbOnly { reason: err },
                            ))
                            .await;
                    }
                }
            }
        });
        (None, None)
    };

    let (hist_tx, mut hist_rx) = mpsc::channel::<Result<HistoryBundle, String>>(4);
    let _keep_hist_tx = hist_tx.clone();

    let mut term_events = EventStream::new();
    let mut rate_tick = tokio::time::interval(refresh_interval);
    let mut last_draw = Instant::now()
        .checked_sub(MAX_RENDER_INTERVAL)
        .unwrap_or_else(Instant::now);
    let mut needs_redraw = true;

    while !app.should_quit {
        if app.take_history_reload_request() {
            if let Some(ipc_cmd_tx) = &cmd_tx {
                if let Err(err) =
                    ipc_cmd_tx.try_send(IpcCommand::FetchHistory(HistoryQuery::default()))
                {
                    app.apply_history_result(Err(format!(
                        "Failed sending IPC history request: {err}"
                    )));
                }
            } else if let Some(db_path) = &database_path {
                let db_clone = db_path.clone();
                let tx_clone = hist_tx.clone();
                tokio::spawn(async move {
                    let res = load_history_bundle_async(db_clone).await;
                    let _ = tx_clone.send(res).await;
                });
            }
        }

        if needs_redraw && last_draw.elapsed() >= MAX_RENDER_INTERVAL {
            term.draw(|frame| ui::render(frame, &mut app))?;
            last_draw = Instant::now();
            needs_redraw = false;
        }

        tokio::select! {
            maybe_term = term_events.next() => {
                match maybe_term {
                    Some(Ok(Event::Key(key))) => {
                        app.handle_key(key);
                        last_draw = Instant::now()
                            .checked_sub(MAX_RENDER_INTERVAL)
                            .unwrap_or_else(Instant::now);
                        needs_redraw = true;
                    }
                    Some(Ok(Event::Resize(_, _))) => {
                        last_draw = Instant::now()
                            .checked_sub(MAX_RENDER_INTERVAL)
                            .unwrap_or_else(Instant::now);
                        needs_redraw = true;
                    }
                    Some(Ok(_)) => {}
                    Some(Err(_)) | None => break,
                }
            }
            maybe_stream = rx.recv() => {
                let Some(ev) = maybe_stream else {
                    break;
                };
                log_stream_milestone(&ev);
                app.apply_stream_event(ev);
                for _ in 0..256 {
                    match rx.try_recv() {
                        Ok(more) => {
                            log_stream_milestone(&more);
                            app.apply_stream_event(more);
                        }
                        Err(_) => break,
                    }
                }
                if !app.is_paused() {
                    needs_redraw = true;
                }
            }
            maybe_hist = hist_rx.recv() => {
                if let Some(res) = maybe_hist {
                    if let Err(ref err) = res {
                        tracing::warn!(error = %err, "Failed loading SQLite history bundle");
                    } else {
                        tracing::info!("Loaded SQLite history bundle");
                    }
                    app.apply_history_result(res);
                    needs_redraw = true;
                }
            }
            _ = rate_tick.tick() => {
                app.on_rate_tick();
                if !app.is_paused() {
                    needs_redraw = true;
                }
            }
        }
    }

    let _ = shutdown_tx.send(true);
    if let Some(handle) = worker {
        let _ = handle.await;
    }
    drop(term);
    Ok(())
}

fn log_stream_milestone(event: &StreamEvent) {
    match event {
        StreamEvent::HealthChanged(ConnectionHealth::Reconnecting {
            attempt,
            last_error,
        }) => tracing::warn!(
            attempt = *attempt,
            error = %last_error,
            "Daemon IPC connection failed; reconnecting"
        ),
        StreamEvent::HealthChanged(h) => tracing::info!(health = %h, "Stream health changed"),
        StreamEvent::SnapshotLoaded(s) => tracing::info!(
            instance_id = s.instance_id,
            watermark = s.committed_watermark,
            procs = s.processes.len(),
            flows = s.active_flows.len(),
            "Loaded SQLite snapshot"
        ),
        StreamEvent::StateReset => tracing::warn!("Daemon instance changed; state reset"),
        StreamEvent::DaemonConnected(h) => {
            tracing::info!(
                pid = h.daemon_pid,
                seq = h.current_seq,
                is_admin = h.is_admin,
                client_uid = h.client_uid,
                "Daemon connected"
            );
        }
        StreamEvent::HistoryLoaded(h) => {
            tracing::info!(
                closed = h.closed_flows.len(),
                proc_hourly = h.process_hourly.len(),
                restricted = h.interface_rollups_restricted,
                "Loaded history bundle"
            );
        }
        StreamEvent::HistoryFailed(err) => {
            tracing::warn!(error = %err, "Failed loading history over IPC");
        }
        StreamEvent::ProcessEvent(_) | StreamEvent::FlowDelta(_) | StreamEvent::Heartbeat(_) => {}
    }
}

async fn load_snapshot_for_offline(
    db_path: PathBuf,
) -> Result<netscope_core::storage::snapshot::DatabaseSnapshot, String> {
    tokio::task::spawn_blocking(move || {
        let mut reader = DatabaseReader::open_read_only(&db_path).map_err(|e| e.to_string())?;
        reader.load_snapshot().map_err(|e| e.to_string())
    })
    .await
    .map_err(|e| format!("snapshot task panicked: {e}"))?
}

async fn load_history_bundle_async(db_path: PathBuf) -> Result<HistoryBundle, String> {
    tokio::task::spawn_blocking(move || {
        let reader = DatabaseReader::open_read_only(&db_path).map_err(|e| e.to_string())?;
        reader
            .load_history_bundle(&HistoryQuery::default(), None)
            .map_err(|e| e.to_string())
    })
    .await
    .map_err(|e| format!("history task panicked: {e}"))?
}

fn run_dump_db(db_path: &Path) -> Result<(), Box<dyn std::error::Error>> {
    let mut reader = DatabaseReader::open_read_only(db_path)?;
    let snap = reader.load_snapshot()?;
    let closed = reader.recent_closed_flows(5)?;
    let iface_hourly = reader.interface_hourly_bandwidth(0, 5)?;

    println!(
        "SQLite Snapshot (schema v{}) | instance_id={} | watermark={} | daemon_pid={}",
        snap.schema_version, snap.instance_id, snap.committed_watermark, snap.daemon_pid
    );
    println!(
        "Loaded {} open/ancestor processes, {} active/idle flows",
        snap.processes.len(),
        snap.active_flows.len()
    );

    println!("\nProcesses (top 10):");
    for p in snap.processes.iter().take(10) {
        let status = if p.is_running() { "RUN" } else { "EXIT" };
        println!(
            "  [{status}] pid={:<6} parent={:<16} name={}",
            p.key.pid,
            p.parent
                .map(|pk| pk.to_string())
                .unwrap_or_else(|| String::from("-")),
            truncate_ellipsis(p.display_name(), 28),
        );
    }

    println!("\nActive/Idle Flows (top 10):");
    for f in snap.active_flows.iter().take(10) {
        let age_ms = f.last_seen_ms.saturating_sub(f.first_seen_ms);
        println!(
            "  {:<6} pid={:<6} {:<26} {:<7} up={:<10} down={:<10} dur={} iface={}",
            f.key.protocol,
            f.key.process.pid,
            truncate_ellipsis(&f.display_destination(), 26),
            f.state,
            format_bytes(f.stats.upload_bytes),
            format_bytes(f.stats.download_bytes),
            format_duration_ms(age_ms),
            f.interface_name.as_deref().unwrap_or("-"),
        );
    }

    println!("\nRecent Closed Flows ({}):", closed.len());
    for f in &closed {
        println!(
            "  {:<6} pid={:<6} {:<26} reason={} down={}",
            f.key.protocol,
            f.key.process.pid,
            truncate_ellipsis(&f.display_destination(), 26),
            f.close_reason,
            format_bytes(f.stats.download_bytes),
        );
    }

    println!("\nInterface Hourly Rollups ({}):", iface_hourly.len());
    for row in &iface_hourly {
        println!(
            "  {:<10} ts={} tx={} rx={}",
            row.interface_name,
            row.bucket_timestamp_ms,
            format_bytes(row.tx_bytes),
            format_bytes(row.rx_bytes),
        );
    }

    Ok(())
}
