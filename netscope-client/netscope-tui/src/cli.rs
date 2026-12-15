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

    /// Load a SQLite v4 snapshot + recent rollups, print a summary, and exit
    #[arg(long)]
    pub dump_db: bool,

    /// Connect to netscoped over UDS IPC and stream decoded events to stdout
    #[arg(long)]
    pub stream_raw: bool,
}
