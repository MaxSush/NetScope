pub mod cli;

use std::process::ExitCode;

use clap::Parser;
use netscope_core::format::{format_bytes, format_duration_ms, truncate_ellipsis};
use netscope_core::storage::DatabaseReader;

use crate::cli::Cli;

fn main() -> ExitCode {
    let cli = Cli::parse();

    if cli.dump_db {
        if let Err(err) = run_dump_db(&cli) {
            eprintln!("Failed to inspect {}: {err}", cli.db.display());
            return ExitCode::FAILURE;
        }
        return ExitCode::SUCCESS;
    }

    println!(
        "netscope-tui ready (db={}, socket={}). Run with `--dump-db` to inspect SQLite.",
        cli.db.display(),
        cli.socket.display()
    );
    ExitCode::SUCCESS
}

fn run_dump_db(cli: &Cli) -> Result<(), Box<dyn std::error::Error>> {
    let mut reader = DatabaseReader::open_read_only(&cli.db)?;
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
