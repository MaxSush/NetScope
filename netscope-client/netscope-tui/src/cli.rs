use std::path::PathBuf;

use clap::Parser;

#[derive(Debug, Parser)]
#[command(name = "netscope-tui", about = "NetScope terminal monitor client")]
pub struct Cli {
    /// Optional path to daemon TOML config (overrides /etc/netscope/config.toml & ~/.config/netscope/config.toml)
    #[arg(long)]
    pub config: Option<PathBuf>,

    /// Path to NetScope SQLite database (overrides config file)
    #[arg(long)]
    pub db: Option<PathBuf>,

    /// Path to NetScope IPC Unix socket (overrides config file)
    #[arg(long)]
    pub socket: Option<PathBuf>,

    /// Rate & UI tick interval in milliseconds (100..=10000)
    #[arg(long,default_value_t = 500,value_parser = clap::value_parser!(u64).range(100..=10_000))]
    pub refresh_ms: u64,

    /// Inspect persisted SQLite snapshots and history without connecting to netscoped IPC
    #[arg(long)]
    pub offline: bool,

    /// Write diagnostic tracing logs to a file (never writes to stdout/stderr)
    #[arg(long)]
    pub log_file: Option<PathBuf>,

    /// Load a SQLite v4 snapshot + recent rollups, print a summary, and exit
    #[arg(long)]
    pub dump_db: bool,

    /// Connect to netscoped over UDS IPC and stream decoded events to stdout
    #[arg(long)]
    pub stream_raw: bool,
}
