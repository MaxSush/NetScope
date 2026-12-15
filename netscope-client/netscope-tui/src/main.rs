pub mod cli;

use std::path::{Path, PathBuf};
use std::process::ExitCode;

use clap::Parser;
use netscope_core::config::ClientConfig;
use netscope_core::format::{format_bytes, format_duration_ms, truncate_ellipsis};
use netscope_core::ipc::{IpcClient, IpcClientConfig};
use netscope_core::state::StreamEvent;
use netscope_core::storage::DatabaseReader;
use tokio::sync::{mpsc, watch};

use crate::cli::Cli;

#[tokio::main]
async fn main() -> ExitCode {
    let cli = Cli::parse();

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

    let socket_path = match config.require_socket_path() {
        Ok(path) => path.to_path_buf(),
        Err(err) => {
            eprintln!("Configuration error: {err}");
            return ExitCode::FAILURE;
        }
    };

    if let Some(db_path) = config.database_path.as_deref().filter(|p| !p.exists()) {
        eprintln!("Database file not found: {}", db_path.display());
        return ExitCode::FAILURE;
    }

    if cli.stream_raw {
        run_stream_raw(socket_path, config.database_path).await;
        return ExitCode::SUCCESS;
    }

    println!(
        "netscope-tui configured (socket={}, db={}). Run with `--dump-db` or `--stream-raw`.",
        socket_path.display(),
        config
            .database_path
            .as_deref()
            .map(|p| p.display().to_string())
            .unwrap_or_else(|| String::from("<none>")),
    );
    ExitCode::SUCCESS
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
