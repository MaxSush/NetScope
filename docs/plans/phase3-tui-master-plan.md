# Phase 3 Master Plan: Rust Terminal UI (TTY) & Shared Core

> **Strategy Update:** Before building the React + TypeScript desktop dashboard (Tauri 2), we will build the **Terminal / TTY UI (`netscope-tui`)** in Rust across **7 sequential sub-phases**. Every sub-phase delivers working, testable code while teaching core Rust concepts step-by-step.

---

## 1. Why This Architecture Works for Both TTY and React

Instead of putting daemon-sync logic directly inside terminal UI code, we organize the repository cleanly into daemon vs. client directories, with `netscope-client/` acting as a single **Cargo Workspace**:

```text
NetScope/
├── docs/                       # Architecture docs, screenshots & Phase 3+ plans
├── netscope-daemon/            # C++17 / eBPF headless daemon (app/, src/, tests/, scripts/)
└── netscope-client/            # Single Rust Cargo workspace (Cargo.toml, Cargo.lock, target/)
    ├── Cargo.toml              # [workspace] members = ["netscope-core", "netscope-tui", ...]
    ├── netscope-core/          # Reusable Rust library (models, IPC v3, SQLite v4, state & tree)
    ├── netscope-tui/           # Phase 3: Ratatui + Crossterm TTY dashboard binary
    └── netscope-desktop/       # (Later: Phase 4) React + TypeScript UI + src-tauri/ (same workspace!)
        ├── package.json        # Vite / React / TypeScript frontend dependencies
        ├── src/                # React + TypeScript dashboard components
        └── src-tauri/          # Tauri 2 Rust crate (depends on netscope-core)
```

### Key Payoff
- **Zero throwaway work:** Everything built in **Phases 3.1 – 3.5** (`netscope-core`) powers the TUI now **and** becomes the exact backend engine for `netscope-desktop/src-tauri` later.
- **Shared build cache & lockfile:** Keeping `netscope-desktop/` inside `netscope-client/` lets `netscope-tui` and `netscope-desktop/src-tauri` share one `Cargo.lock` and one `target/` folder so heavy crates (`tokio`, `rusqlite`) compile once.
- **Gradual Rust learning curve:** You start with pure structs, enums, and tests in `netscope-core` before tackling async I/O (`tokio`), FFI (`if_indextoname`), or terminal rendering (`ratatui`).

---

## 2. Verified Daemon Contracts (`netscoped` C++17)

Our Rust client integrates with two interfaces exposed by `netscoped` (verified directly in the C++ source under `netscope-daemon/`):

### A. SQLite WAL Database (`CURRENT_DB_SCHEMA_VERSION = 4`)
- **Paths:**
  - Production (`netscope-daemon/scripts/netscope.toml`): `/var/lib/netscope/netscope.db`
  - Local dev (`netscope-daemon/scripts/netscope.dev.toml`): `out/build/linux-debug/app/netscope/netscope.db`
- **Tables:**
  - `schema_version(version, description, applied_at)`
  - `app_state(key, value)` — `instance_id`, `committed_watermark`, `daemon_pid`, `started_at`
  - `processes(process_id, pid, start_time, end_time, name, exe_path, parent_pid, parent_start_time)`
  - `flows(flow_id, process_id, protocol, interface_name, local_address, local_port, remote_address, remote_port, remote_hostname, upload_bytes, download_bytes, upload_packets, download_packets, first_seen, last_seen, state, close_reason)`
  - `bandwidth_hourly`, `bandwidth_daily`, `bandwidth_interface_hourly`, `bandwidth_interface_daily`

### B. Unix Domain Socket Binary IPC (`PROTOCOL_VERSION = 1`, `IPC_SCHEMA_VERSION = 3`)
- **Paths:**
  - Production: `/run/netscope/netscope.sock`
  - Local dev: `/tmp/netscope.sock`
- **Framing (`netscope-daemon/src/ipc/protocol/WireProtocol.cpp`):**
  - Little-endian header: `[payload_length: u32 LE][frame_type: u8][body: payload_length - 1 bytes]`
  - `1 <= payload_length <= 65536` (`MAX_PAYLOAD_SIZE`)
  - Strings: `[len: u16 LE][utf8_bytes]` (max 256 bytes)
  - IP addresses: `[family: u8]` (`0 = IPv4` + 4 network-byte-order octets, `1 = IPv6` + 16 octets)
- **Critical Integration Subtlety (Caught from C++ Source):**
  1. `FLOW_DELTA` sends `start_time = 0` on `UPDATED` and `CLOSED` frames (`netscope-daemon/src/ipc/mapper/IpcMapper.cpp` lines 150–159). Only `CREATED` carries `process.start_time`.
  2. SQLite `flows.flow_id` is an `AUTOINCREMENT` primary key (`netscope-daemon/src/storage/repository/FlowRepository.cpp`), which differs from `netscoped`'s in-memory `FlowTable` `flow_id` sent in `FLOW_DELTA`.
  3. **Solution in `netscope-core`:** Canonicalize flows by their natural 5-tuple + process identity (matching SQLite's `UNIQUE(process_id, protocol, local_address, local_port, remote_address, remote_port)` constraint) and maintain a runtime lookup map from `ipc_flow_id -> CanonicalFlowKey` plus fallback matching on `(pid, protocol, local_endpoint, remote_endpoint)`!

---

## 3. Sequential Sub-Phase Roadmap (TTY UI)

| Sub-Phase | Title | Crate(s) | What We Build | Rust Concepts Learned | Verification Gate |
|---|---|---|---|---|---|
| **3.1** | **Workspace, Domain Models & Formatters** | `netscope-core`, `netscope-tui` | Cargo workspace, `.gitignore`, shared models (`ProcessKey`, `ProcessInfo`, `FlowRecord`, `FlowKey`, enums), byte/rate/duration formatters | Cargo, modules, ownership vs borrowing, `struct`, `enum`, `Option`/`Result`, `derive` traits, unit tests | `cargo test` passes all model & formatter tests |
| **3.2** | **Binary IPC v3 Wire Codec** | `netscope-core` | Pure-Rust zero-copy/cursor `FrameReader` & `FrameWriter` for all 10 frame types (`DAEMON_HELLO`..`SHUTDOWN_FRAME`) + unknown-frame skipping | `&[u8]` slices, `from_le_bytes`, `IpAddr`, custom `Error` enum with `thiserror`, `?` operator, pattern matching | Binary round-trip & golden-byte tests matching `WireProtocol.cpp` |
| **3.3** | **SQLite v4 Snapshot & History Reader** | `netscope-core`, `netscope-tui` | Read-only WAL `SnapshotLoader` (`BEGIN DEFERRED` snapshot of `app_state`, `processes`, `flows`) + hourly/daily bandwidth queries + `--dump-db` diagnostic command | External crates (`rusqlite`), closures, iterators, `TryFrom` integer conversions, SQL transactions | Temp SQLite v4 fixture tests + `--dump-db` prints real DB |
| **3.4** | **Async Tokio UDS Client & Reconnect Loop** | `netscope-core`, `netscope-tui` | `tokio::net::UnixStream` client, `DAEMON_HELLO`/`CLIENT_HELLO` watermark negotiation, replay-to-live handoff, backoff reconnect, `mpsc` event channel + `--stream-raw` mode | `async`/`await`, `tokio::select!`, `AsyncReadExt`/`AsyncWriteExt`, `mpsc` channels, state machine enums | `--stream-raw` survives daemon stop/restart cleanly |
| **3.5** | **State Store, Process Tree & Rate Engine** | `netscope-core` | `NetscopeState` reconciling DB + IPC deltas, flat `(pid, start_time)` process store + parent/child tree builder (`self_*` vs `subtree_*`), canonical flow mapping, `Instant` throughput + 60s sparkline ring buffers, `if_indextoname` cache | Borrow checker patterns (flat `HashMap` + index tree instead of self-referential pointers), `VecDeque`, `Instant`, safe FFI | Deterministic event-sequence tests (hierarchy, `start_time=0` deltas, rate math) |
| **3.6** | **Interactive TTY Dashboard (`ratatui`)** | `netscope-tui` | CLI flags (`clap` + TOML daemon config auto-discovery), RAII terminal guard (`Drop`), live dashboard: Status header, 60s sparkline, interactive process tree table (`↑/↓`, expand/collapse, flat/tree toggle, sort), active flows panel | RAII & `Drop`, `ratatui` immediate-mode layout & widgets, `crossterm` async event stream, clean separation of state vs render | Smooth live TTY dashboard connected to `netscoped` |
| **3.7** | **Views, Search, Detail Modal & Hardening** | `netscope-tui`, `netscope-core` | 4 tabs (`Live`, `Flows`, `Interfaces`, `History`), `/` live search filter, `d` detail popup, `p` pause UI, `?` help modal, file logging (`tracing`) so TTY stays clean, `cargo clippy` cleanup | Generics/trait bounds for table sorting, modal `InputMode` enum, structured logging, `clippy` lints | Full end-to-end validation & zero `clippy` warnings |

---

## 4. How Each Phase Will Run

1. **Before coding a phase:** You read its detailed `docs/plans/phase3-X-*.md` guide, which breaks down every file, data type, Rust idiom, and "C++ vs Rust" comparison.
2. **During the phase:** We implement the exact steps together, run `cargo test` / `cargo clippy` / live checks, and verify the phase gate.
3. **After the phase:** Once you understand the code and tests pass, we move to the next sub-phase.
4. **After Phase 3.7:** `netscope-core` is battle-tested in the terminal, and **Phase 4 (React + Tauri)** starts with the entire Rust backend already working!

---

## 5. Development Environment Note

Because `netscoped` uses Linux eBPF, `/proc`, `if_indextoname`, and Unix Domain Sockets (`AF_UNIX`), the Rust TUI should be compiled and run on **Ubuntu / Linux** (the same environment where `netscoped` builds and runs).
- Pure library phases (**3.1** and **3.2**) compile identically on any OS, while **3.3 – 3.7** target Linux directly for `UnixStream` and `if_indextoname`.
