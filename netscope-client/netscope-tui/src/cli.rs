use clap::Parser;

#[derive(Debug, Parser)]
#[command(
    name = "netscope-tui",
    version,
    about = "NetScope terminal monitor client"
)]
pub struct Cli {
    /// Rate & UI tick interval in milliseconds (100..=10000)
    #[arg(long, default_value_t = 500, value_parser = clap::value_parser!(u64).range(100..=10_000))]
    pub refresh_ms: u64,

    /// Inspect persisted SQLite snapshots and history without connecting to netscoped IPC
    #[arg(long)]
    pub offline: bool,

    /// Load a SQLite v5 snapshot + recent rollups, print a summary, and exit
    #[arg(long)]
    pub dump_db: bool,
}
