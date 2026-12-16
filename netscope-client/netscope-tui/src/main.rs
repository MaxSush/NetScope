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
use netscope_core::format::{format_bytes, format_duration_ms, truncate_ellipsis};
use netscope_core::ipc::{IpcClient, IpcClientConfig};
use netscope_core::model::ConnectionHealth;
use netscope_core::state::StreamEvent;
use netscope_core::storage::DatabaseReader;
use tokio::sync::{mpsc, watch};
use tracing_appender::non_blocking::WorkerGuard;
use tracing_subscriber::EnvFilter;

use crate::app::{App, HistoryBundle};
use crate::cli::Cli;
use crate::terminal::TerminalGuard;

const MAX_RENDER_INTERVAL: Duration = Duration::from_millis(120);

#[tokio::main]
async fn main() -> ExitCode {
    let cli = Cli::parse();

    let _log_guard = match init_logging(cli.log_file.as_deref()) {
        Ok(guard) => guard,
        Err(err) => {
            eprintln!("Failed to initialize log file: {err}");
            return ExitCode::FAILURE;
        }
    };

    tracing::info!(
        offline = cli.offline,
        dump_db = cli.dump_db,
        stream_raw = cli.stream_raw,
        "Starting netscope-tui"
    );

    if cli.offline && cli.stream_raw {
        eprintln!("Configuration error: --offline cannot be combined with --stream-raw");
        return ExitCode::FAILURE;
    }

    let config = match ClientConfig::resolve(
        cli.config.as_deref(),
        cli.db.as_deref(),
        cli.socket.as_deref(),
    ) {
        Ok(cfg) => cfg,
        Err(err) => {
            eprintln!("Configuration error: {err}");
            return ExitCode::FAILURE;
        }
    };

    if cli.dump_db {
        let db_path = match config.require_database_path() {
            Ok(path) => path,
            Err(err) => {
                eprintln!("Configuration error: {err}");
                return ExitCode::FAILURE;
            }
        };
        if let Err(err) = run_dump_db(db_path) {
            eprintln!("Failed to inspect {}: {err}", db_path.display());
            return ExitCode::FAILURE;
        }
        return ExitCode::SUCCESS;
    }

    let socket_path = if cli.offline {
        if let Err(err) = config.require_database_path() {
            eprintln!("Configuration error: {err}");
            return ExitCode::FAILURE;
        }
        None
    } else {
        match config.require_socket_path() {
            Ok(path) => Some(path.to_path_buf()),
            Err(err) => {
                eprintln!("Configuration error: {err}");
                return ExitCode::FAILURE;
            }
        }
    };

    if let Some(db_path) = config.database_path.as_deref().filter(|p| !p.exists()) {
        eprintln!("Database file not found: {}", db_path.display());
        return ExitCode::FAILURE;
    }

    if cli.stream_raw {
        let Some(sock) = socket_path else {
            return ExitCode::FAILURE;
        };
        run_stream_raw(sock, config.database_path).await;
        return ExitCode::SUCCESS;
    }

    if let Err(err) = run_tui(
        socket_path,
        config.database_path,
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

fn init_logging(
    log_file: Option<&Path>,
) -> Result<Option<WorkerGuard>, Box<dyn std::error::Error>> {
    let Some(path) = log_file else {
        return Ok(None);
    };

    if let Some(parent) = path.parent().filter(|p| !p.as_os_str().is_empty()) {
        std::fs::create_dir_all(parent)?;
    }

    let file = std::fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(path)?;
    let (non_blocking, guard) = tracing_appender::non_blocking(file);

    let filter = EnvFilter::try_from_default_env()
        .unwrap_or_else(|_| EnvFilter::new("netscope_tui=info,netscope_core=info"));

    tracing_subscriber::fmt()
        .with_writer(non_blocking)
        .with_ansi(false)
        .with_env_filter(filter)
        .init();

    Ok(Some(guard))
}

async fn run_tui(
    socket_path: Option<PathBuf>,
    database_path: Option<PathBuf>,
    refresh_interval: Duration,
) -> Result<(), Box<dyn std::error::Error>> {
    let mut term = TerminalGuard::enter()?;
    let mut app = App::new();
    app.set_database_available(database_path.is_some());

    let (tx, mut rx) = mpsc::channel::<StreamEvent>(2048);
    // Keep one sender handle alive in this task so `rx.recv()` does not break
    // out of `tokio::select!` after one-shot `--offline` loading finishes.
    let _keep_stream_tx = tx.clone();
    let (shutdown_tx, shutdown_rx) = watch::channel(false);

    let worker = if let Some(sock) = socket_path {
        let client = IpcClient::new(IpcClientConfig {
            socket_path: sock,
            database_path: database_path.clone(),
        });
        Some(tokio::spawn(async move {
            client.run(tx, shutdown_rx).await;
        }))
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
        None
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
        if let Some(db_path) = database_path
            .as_ref()
            .filter(|_| app.take_history_reload_request())
        {
            let db_clone = db_path.clone();
            let tx_clone = hist_tx.clone();
            tokio::spawn(async move {
                let res = load_history_bundle_async(db_clone).await;
                let _ = tx_clone.send(res).await;
            });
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
            tracing::info!(pid = h.daemon_pid, seq = h.current_seq, "Daemon connected")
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
        Ok(HistoryBundle {
            closed_flows: reader.recent_closed_flows(200).map_err(|e| e.to_string())?,
            process_hourly: reader
                .process_hourly_bandwidth(0, 200)
                .map_err(|e| e.to_string())?,
            process_daily: reader
                .process_daily_bandwidth(0, 100)
                .map_err(|e| e.to_string())?,
            interface_hourly: reader
                .interface_hourly_bandwidth(0, 200)
                .map_err(|e| e.to_string())?,
            interface_daily: reader
                .interface_daily_bandwidth(0, 100)
                .map_err(|e| e.to_string())?,
        })
    })
    .await
    .map_err(|e| format!("history task panicked: {e}"))?
}

async fn run_stream_raw(socket_path: PathBuf, database_path: Option<PathBuf>) {
    println!(
        "Streaming IPC from {} (DB snapshot: {}). Press Ctrl+C to stop.",
        socket_path.display(),
        database_path
            .as_deref()
            .map(|p| p.display().to_string())
            .unwrap_or_else(|| String::from("<disabled>")),
    );

    let (tx, mut rx) = mpsc::channel::<StreamEvent>(1024);
    let (shutdown_tx, shutdown_rx) = watch::channel(false);

    let client = IpcClient::new(IpcClientConfig {
        socket_path,
        database_path,
    });

    let worker = tokio::spawn(async move {
        client.run(tx, shutdown_rx).await;
    });

    loop {
        tokio::select! {
            _ = tokio::signal::ctrl_c() => {
                println!("\nShutting down stream...");
                let _ = shutdown_tx.send(true);
                break;
            }
            maybe_event = rx.recv() => {
                let Some(event) = maybe_event else {
                    break;
                };
                print_stream_event(&event);
            }
        }
    }

    let _ = worker.await;
}

fn print_stream_event(event: &StreamEvent) {
    match event {
        StreamEvent::HealthChanged(health) => println!("[HEALTH] {health}"),
        StreamEvent::SnapshotLoaded(snap) => println!(
            "[SNAPSHOT] instance_id={} watermark={} procs={} flows={}",
            snap.instance_id,
            snap.committed_watermark,
            snap.processes.len(),
            snap.active_flows.len(),
        ),
        StreamEvent::StateReset => println!("[RESET] Daemon instance changed; clearing old state"),
        StreamEvent::DaemonConnected(hello) => println!(
            "[CONNECTED] pid={} uptime={} current_seq={} active_flows={}",
            hello.daemon_pid,
            format_duration_ms(hello.uptime_ms),
            hello.current_seq,
            hello.active_flow_count,
        ),
        StreamEvent::ProcessEvent(pe) => println!(
            "[PROC seq={}] {:?} {} name={} parent={}",
            pe.seq,
            pe.change_type,
            pe.key,
            pe.name,
            pe.parent
                .map(|p| p.to_string())
                .unwrap_or_else(|| String::from("-")),
        ),
        StreamEvent::FlowDelta(d) => {
            let dest = if d.hostname.is_empty() {
                d.destination.to_string()
            } else {
                format!("{}:{}", d.hostname, d.destination.port)
            };
            println!(
                "[FLOW seq={}] {:?} id={} pid={} {} {} -> {} up={} down={} ifindex={}",
                d.seq,
                d.change_type,
                d.flow_id,
                d.pid,
                d.protocol,
                d.source,
                dest,
                format_bytes(d.stats.upload_bytes),
                format_bytes(d.stats.download_bytes),
                d.ifindex,
            );
        }
        StreamEvent::Heartbeat(hb) => println!(
            "[HEARTBEAT] current_seq={} active_flows={}",
            hb.current_seq, hb.active_flow_count
        ),
    }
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
