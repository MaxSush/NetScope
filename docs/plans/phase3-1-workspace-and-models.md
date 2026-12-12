# Phase 3.1 Plan: Cargo Workspace, Domain Models & Formatters

**Goal:** Establish the Rust Cargo workspace inside `netscope-client/` (`netscope-core` + `netscope-tui`), translate NetScope's C++ `shared` models into idiomatic Rust types, implement byte/rate/duration formatters, and write your first Rust unit tests.

**Estimated scope:** Pure Rust (`std` only, zero external crate dependencies yet) so you can focus 100% on Rust syntax, types, ownership, and Cargo tooling.

---

## 1. Rust Concepts You Will Learn in This Phase

| Concept | C++ Equivalent | How We Use It Here |
|---|---|---|
| **Cargo Workspace** | Root `netscope-daemon/CMakeLists.txt` + `add_subdirectory()` | `netscope-client/Cargo.toml` manages `netscope-core` (lib), `netscope-tui` (bin), and later `netscope-desktop/src-tauri` together. |
| **Module System (`mod`, `pub`, `use`)** | Header/namespace separation (`#include`, `namespace`) | No header files! `lib.rs` declares `pub mod model;`, and files/folders define module paths. |
| **Structs & Immutability** | `struct` + `const` by default | Variables and fields are immutable unless marked `mut`. Methods live in `impl MyStruct { ... }` blocks. |
| **Algebraic `enum`s** | `enum class` + `std::variant` | Rust `enum`s carry payloads directly (e.g., `std::net::IpAddr::V4` / `V6`), checked exhaustively by `match`. |
| **`#[derive(...)]` Macros** | Boilerplate `operator==`, `std::hash`, `ToString` | One attribute generates `Debug`, `Clone`, `Copy`, `PartialEq`, `Eq`, `Hash` automatically. |
| **`Option<T>` & `Result<T, E>`** | `std::optional<T>` & `Expected<T, Err>` | Built into the standard library; the compiler forces handling `None` and `Err`. |
| **Ownership, `Copy` vs `Clone`, `&str` vs `String`** | Value semantics, `std::string_view` vs `std::string` | Small keys (`ProcessKey`) implement `Copy`; heap strings (`String`) use borrowing (`&str`) in function arguments. |

---

## 2. Target File Layout for Phase 3.1

```text
NetScope/
├── .gitignore                        # Add target/ so Rust build artifacts aren't tracked
├── netscope-daemon/                  # Existing C++17 / eBPF daemon
└── netscope-client/                  # Unified Rust Cargo workspace
    ├── Cargo.toml                    # [workspace] members = ["netscope-core", "netscope-tui"]
    ├── netscope-core/
    │   ├── Cargo.toml                # Library crate metadata (edition.workspace = true)
    │   └── src/
    │       ├── lib.rs                # Public module exports
    │       ├── format.rs             # Byte, rate, and duration formatting + tests
    │       └── model/
    │           ├── mod.rs            # Re-exports model types cleanly
    │           ├── process.rs        # ProcessKey, ProcessInfo, TrafficCounters, ProcessSummary
    │           ├── flow.rs           # Protocol, FlowState, CloseReason, Endpoint, CanonicalFlowKey, FlowRecord
    │           └── daemon.rs         # DaemonStatus, ConnectionHealth, Bandwidth records
    └── netscope-tui/
        ├── Cargo.toml                # Binary crate depending on netscope-core (path = "../netscope-core")
        └── src/
            └── main.rs               # Minimal smoke entrypoint verifying workspace wiring
```

*(Later in Phase 4, `netscope-client/netscope-desktop/` will hold the React + TypeScript frontend and `src-tauri/`, and `"netscope-desktop/src-tauri"` will be added to `netscope-client/Cargo.toml` `members`.)*

---

## 3. Step-by-Step Implementation Plan

### Step 1: Update `.gitignore` and Create `netscope-client/Cargo.toml`
1. Append `target/` to root `.gitignore` (Cargo stores compiled artifacts inside `netscope-client/target/`).
2. Create `netscope-client/Cargo.toml`:
   ```toml
   [workspace]
   resolver = "2"
   members = [
       "netscope-core",
       "netscope-tui",
   ]

   [workspace.package]
   version = "0.1.0"
   edition = "2021"
   license = "MIT"
   ```
   - **Why `resolver = "2"`?** Modern Cargo feature resolution (required for workspaces in Edition 2021+).
   - **Why `[workspace.package]`?** Shared metadata (`version`, `edition`) inherited by child crates via `edition.workspace = true`.

### Step 2: Create `netscope-client/netscope-core/Cargo.toml` and `src/lib.rs`
1. `netscope-client/netscope-core/Cargo.toml` defines `[package]` with zero external dependencies for Phase 3.1.
2. `netscope-client/netscope-core/src/lib.rs` declares:
   ```rust
   pub mod format;
   pub mod model;
   ```
   - Notice: in Rust, items are **private by default** (`pub` exposes them outside the module/crate).

### Step 3: Implement Process Models (`netscope-client/netscope-core/src/model/process.rs`)
Mirror `netscope-daemon/src/shared/model/ProcessInfo.h` and `CODEMAP.md` §3.4 (`self_*` vs `subtree_*` statistics):
1. **`ProcessKey`** (`#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]`):
   - Fields: `pub pid: u32`, `pub start_time: u64` (epoch milliseconds, matching `/proc` resolution in C++).
   - Helper method `ProcessKey::new(pid: u32, start_time: u64) -> Self` and `impl fmt::Display` (`"{pid}@{start_time}"`).
   - Also define `ProcessKey::from_optional_parent(pid: u32, start_time: u64) -> Option<ProcessKey>`: returns `None` when `(0, 0)` (root / lineage boundary), `Some(ProcessKey { pid, start_time })` when both non-zero.
2. **`ProcessInfo`**:
   - Fields:
     - `pub key: ProcessKey`
     - `pub parent: Option<ProcessKey>` *(replaces raw `(0, 0)` / SQL `NULL` pairs with type-safe `Option`!)*
     - `pub name: String`
     - `pub exe_path: String`
     - `pub end_time: Option<u64>` *(`None` while running; `Some(ms)` when exited)*
   - Helper method `pub fn is_running(&self) -> bool { self.end_time.is_none() }`.
3. **`TrafficCounters`** (`#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]`):
   - Fields: `upload_bytes: u64`, `download_bytes: u64`, `upload_packets: u64`, `download_packets: u64`.
   - Helper methods: `total_bytes(&self) -> u64`, `saturating_add(&mut self, other: &Self)`, `saturating_delta(&self, prev: &Self) -> Self`.
4. **`TrafficRates`** (`#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]`):
   - Fields: `upload_bps: u64`, `download_bps: u64` (bytes per second).
5. **`ProcessSummary`** (UI-ready view structure combining `info`, `self_stats`, `subtree_stats`, `self_rates`, `subtree_rates`, `active_flows: usize`, `idle_flows: usize`, `closed_flows: usize`, `primary_interface: Option<String>`).

### Step 4: Implement Flow & Protocol Models (`netscope-client/netscope-core/src/model/flow.rs`)
Mirror `Protocol.h`, `FlowState.h`, `CloseReason.h`, `Endpoint.h`, `FlowSnapshot.h`, and `FlowRepository.cpp` under `netscope-daemon/src/`:
1. **`Protocol` enum** (`#[repr(u8)]` / `#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]`):
   - Variants: `Unknown = 0`, `Icmp = 1`, `Tcp = 6`, `Udp = 17`, `IcmpV6 = 58`.
   - Implement `From<u8> for Protocol` (matching `netscope::flow::ToProtocol`) and `fmt::Display` (`"TCP"`, `"UDP"`, etc.).
2. **`FlowState` enum**:
   - Variants: `Active`, `Idle`, `Closed`.
   - Implement `TryFrom<u8>` (wire protocol: `0 -> Active`, `1 -> Idle`, `2 -> Closed`), `FromStr` (SQLite text: `"ACTIVE"`, `"IDLE"`, `"CLOSED"`), and `fmt::Display`.
3. **`CloseReason` enum**:
   - Variants matching `CloseReason.h` values `0..=10`:
     `NotClosed`, `TcpFin`, `TcpReset`, `ConnectionRefused`, `TcpTimeout`, `ProcessExited`, `IdleTimeout`, `KernelError`, `CaptureStopped`, `Unknown`, `DaemonRestarted`.
   - Implement `From<u8>` (defaulting unknown byte values safely to `CloseReason::Unknown`), `FromStr` (for SQLite `close_reason` column), and `fmt::Display`.
4. **`Endpoint`** (`#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]`):
   - Fields: `pub addr: std::net::IpAddr`, `pub port: u16`.
   - `fmt::Display` handling IPv4 (`1.2.3.4:443`) vs IPv6 (`[::1]:443`) cleanly!
5. **`CanonicalFlowKey`** (`#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]`):
   - Fields: `pub process: ProcessKey`, `pub protocol: Protocol`, `pub local: Endpoint`, `pub remote: Endpoint`.
   - **Why this matters:** Mirrors SQLite's `UNIQUE(process_id, protocol, local_address, local_port, remote_address, remote_port)` constraint so SQLite rows and IPC `FLOW_DELTA` frames unify cleanly despite differing `flow_id` sequences!
6. **`FlowRecord`**:
   - Fields:
     - `pub key: CanonicalFlowKey`
     - `pub db_flow_id: Option<i64>`
     - `pub ipc_flow_id: Option<u64>`
     - `pub hostname: Option<String>`
     - `pub ifindex: u32`
     - `pub interface_name: Option<String>`
     - `pub stats: TrafficCounters`
     - `pub first_seen_ms: u64`
     - `pub last_seen_ms: u64`
     - `pub state: FlowState`
     - `pub close_reason: CloseReason`

### Step 5: Implement Daemon & Bandwidth Models (`netscope-client/netscope-core/src/model/daemon.rs` + `mod.rs`)
1. **`DaemonStatus`**:
   - `instance_id: u64`, `daemon_pid: u32`, `uptime_ms: u64`, `current_seq: u64`, `committed_watermark: u64`, `active_flow_count: u32`, `protocol_version: u16`, `schema_version: u16`.
2. **`ConnectionHealth` enum**:
   - `Connecting`, `Live`, `Replaying { count: u32 }`, `Reconnecting { attempt: u32, last_error: String }`, `OfflineDbOnly { reason: String }`.
3. **`HourlyBandwidth`** & **`DailyBandwidth`** & **`InterfaceBandwidth`** structs mirroring SQLite historical rollup tables (`bandwidth_hourly`, `bandwidth_daily`, `bandwidth_interface_hourly`, `bandwidth_interface_daily`).
4. Wire `netscope-client/netscope-core/src/model/mod.rs` to re-export all public types (`pub use process::*;`, etc.) so consumers write `use netscope_core::model::{ProcessKey, FlowRecord};`.

### Step 6: Implement Formatters (`netscope-client/netscope-core/src/format.rs`)
Mirror `netscope-daemon/src/core/format/ByteFormatter.cpp` and legacy `ConsoleReporter::FormatDuration` / `TruncateText`:
1. `format_bytes(bytes: u64) -> String` — matches `ByteFormatter.cpp` (`1024.0` divisor, units `["B", "KB", "MB", "GB", "TB"]`, integer `"0 B"` for bytes `< 1024`, `{:.2}` for `KB` and above, e.g., `"4.17 MB"`).
2. `format_rate(bytes_per_sec: u64) -> String` — appends `"/s"` (e.g., `"4.17 MB/s"`).
3. `format_duration_ms(ms: u64) -> String` — `"HH:MM:SS"` (and `"Xd HH:MM:SS"` if >= 24h).
4. `truncate_ellipsis(text: &str, max_chars: usize) -> String` — **UTF-8 safe** truncation using `.chars()` (unlike raw byte slicing, which panics in Rust if slicing inside a multi-byte UTF-8 character!).

### Step 7: Create `netscope-client/netscope-tui` Skeleton & Unit Tests
1. Create `netscope-client/netscope-tui/Cargo.toml` depending on `netscope-core = { path = "../netscope-core" }`.
2. Create `netscope-client/netscope-tui/src/main.rs` that constructs a sample `ProcessInfo`, `FlowRecord`, and prints formatted output using `netscope_core::format::*` so you can run `cargo run -p netscope-tui` (from inside `netscope-client/`) immediately.
3. Add comprehensive `#[cfg(test)] mod tests` blocks in `process.rs`, `flow.rs`, and `format.rs` testing:
   - `ProcessKey::from_optional_parent(0, 0)` vs `(1234, 999)`
   - `Protocol`, `FlowState`, `CloseReason` wire byte & SQL string round-trips
   - IPv4 and IPv6 `Endpoint` formatting
   - `format_bytes`, `format_rate`, `format_duration_ms`, and multi-byte UTF-8 `truncate_ellipsis`.

---

## 4. Verification Checklist for Phase 3.1

When we implement Phase 3.1 (running from `netscope-client/`), it is complete when:
- [ ] `cargo check --workspace` builds with zero warnings.
- [ ] `cargo test --workspace` passes all unit tests.
- [ ] `cargo run -p netscope-tui` runs cleanly and prints formatted sample domain objects.
- [ ] `git status` confirms no unintended files or `target/` artifacts are tracked.
