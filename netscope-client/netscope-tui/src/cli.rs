use std::path::PathBuf;

use clap::Parser;

#[derive(Debug, Parser)]
#[command(name = "netscope-tui", about = "NetScope terminal monitor client")]
pub struct Cli {
    /// Path to NetScope SQLite database (defaults to netscope.dev.toml output location)
    #[arg(
        long,
        default_value = "../netscope-daemon/out/build/linux-debug/app/netscope/netscope.db"
    )]
    pub db: PathBuf,

    /// Path to NetScope IPC Unix socket (used starting in Phase 3.4)
    #[arg(long, default_value = "/tmp/netscope.sock")]
    pub socket: PathBuf,

    /// Load a SQLite v4 snapshot + recent rollups, print a summary, and exit
    #[arg(long)]
    pub dump_db: bool,
}
