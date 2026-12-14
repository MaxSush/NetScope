# Phase 3.1 Implementation Guide: Cargo Workspace, Domain Models & Formatters

> **How to use this guide:** Do not expect pre-written code in `netscope-client/` yet—**you** will create each file
> below in JetBrains RustRover (connected to your Ubuntu VM) so you learn Rust hands-on. Every code block is complete,
> warning-free, and explained step by step.

**Goal:** Build the `netscope-client/` Cargo workspace with `netscope-core` (domain models + formatters) and
`netscope-tui` (minimal smoke binary), using **only Rust's standard library (`std`)** before introducing external crates
in Phase 3.2.

**Development Config Note:** You are using `netscope-daemon/scripts/netscope.dev.toml`
(`socket_path = "/tmp/netscope.sock"`, `database_path = "out/build/linux-debug/app/netscope/netscope.db"`). Phase 3.1
builds pure in-memory data types and formatters first, so you do not need `netscoped` running yet.

---

## 1. Quick C++ -> Rust Mental Map for Phase 3.1

| Concept in Phase 3.1                                 | C++ Equivalent                          | Key Rust Rule                                                                                      |
|------------------------------------------------------|-----------------------------------------|----------------------------------------------------------------------------------------------------|
| **Workspace** (`netscope-client/Cargo.toml`)         | Root `CMakeLists.txt`                   | Groups `netscope-core` and `netscope-tui` with one lockfile and shared `target/`.                  |
| **Crate** (`Cargo.toml` + `src/lib.rs` or `main.rs`) | Static library / executable target      | Hyphens in package names (`netscope-core`) become underscores in code (`use netscope_core::...`).  |
| **`mod foo;`**                                       | `#include` + `namespace`                | Rust only compiles `.rs` files reachable from `lib.rs` or `main.rs` via `mod`.                     |
| **`pub` vs private**                                 | `public:` vs `private:`                 | Everything in Rust is **private by default**; `pub` exposes structs, fields, or functions.         |
| **`Copy` vs `Clone`**                                | Trivial value copy vs copy constructor  | Stack-only types (`ProcessKey`) can derive `Copy`; heap-owning types (`String`) use `.clone()`.    |
| **`&str` vs `String`**                               | `std::string_view` vs `std::string`     | Borrow strings with `&str` in function parameters; store owned strings as `String` in structs.     |
| **`Option<T>` & `Result<T, E>`**                     | `std::optional<T>` & `Expected<T, E>`   | Built-in enums (`Some`/`None`, `Ok`/`Err`); the compiler forces you to handle missing/error cases. |
| **`#[cfg(test)] mod tests`**                         | Separate `tests/*.cpp` unit test target | Unit tests live directly at the bottom of each `.rs` module and are stripped from release builds.  |

---

## 2. Target File Layout After Phase 3.1

```text
NetScope/
├── .gitignore                                  # Step 1: Ignore target/ and Rust backup files
├── netscope-daemon/                            # Existing C++17 daemon (untouched)
└── netscope-client/                            # Open this folder in RustRover!
    ├── Cargo.toml                              # Step 2: Workspace manifest
    ├── netscope-core/
    │   ├── Cargo.toml                          # Step 3: Core library manifest
    │   └── src/
    │       ├── lib.rs                          # Step 3: Exports `format` and `model`
    │       ├── model/
    │       │   ├── mod.rs                      # Step 6: Module exports for model/*
    │       │   ├── process.rs                  # Step 4: ProcessKey, ProcessInfo, TrafficCounters, Rates
    │       │   ├── flow.rs                     # Step 5: Protocol, FlowState, CloseReason, Endpoint, FlowRecord
    │       │   └── daemon.rs                   # Step 6: DaemonStatus, ConnectionHealth, Bandwidth structs
    │       └── format.rs                       # Step 7: Byte, rate, duration, UTF-8 truncation helpers
    └── netscope-tui/
        ├── Cargo.toml                          # Step 8: TUI binary manifest
        └── src/
            └── main.rs                         # Step 8: Smoke test binary printing formatted models
```

---

## 3. Step-by-Step Implementation

### Step 1: Ignore Rust Build Artifacts in Root `.gitignore`

Open `NetScope/.gitignore`. You already have `/netscope-client/netscope-core/target/` from your Hello World test;
replace or append a general rule so the shared workspace `netscope-client/target/` (and future
`netscope-desktop/src-tauri/target/`) are also ignored:

```gitignore
# Rust / Cargo
target/
**/*.rs.bk
```

**Why:**

- Once `netscope-client/Cargo.toml` becomes a workspace, Cargo compiles all crates into `netscope-client/target/`
  (instead of `netscope-core/target/`).
- Notice we do **not** ignore `Cargo.lock`: because `netscope-client/` builds an executable (`netscope-tui`), committing
  `Cargo.lock` guarantees reproducible dependency versions across machines.

---

### Step 2: Create the Cargo Workspace (`netscope-client/Cargo.toml`)

Create `netscope-client/Cargo.toml`:

```toml
[workspace]
resolver = "2"
members = [
   "netscope-core",
   "netscope-tui",
]

[workspace.package]
version = "0.1.0"
edition = "2024"
license = "MIT"
```

**What this does:**

- `resolver = "2"` enables modern Cargo feature resolution (prevents dev-dependency features from leaking into release
  builds).
- `[workspace.package]` defines `version`, `edition = "2024"` (matching your `rustup` toolchain), and `license` once so
  member crates inherit them cleanly.
- **RustRover tip:** Re-open `NetScope/netscope-client` (or click **Reload All Cargo Projects** / attach
  `netscope-client/Cargo.toml` in RustRover's Cargo tool window) so RustRover sees both crates under the workspace.

---

### Step 3: Convert `netscope-core` From Hello World Binary to a Library Crate

Right now `netscope-client/netscope-core/` has your Hello World `src/main.rs`, `Cargo.lock`, and `target/`. Clean those
up and switch it to a library crate (`src/lib.rs`):

1. Delete these three items inside `netscope-client/netscope-core/` (if present):
   - `src/main.rs` *(because `netscope-core` is a library crate, not an executable)*
   - `Cargo.lock` *(replaced by `netscope-client/Cargo.lock` at workspace root)*
   - `target/` *(optional cleanup; builds now go to `netscope-client/target/`)*

2. Update `netscope-client/netscope-core/Cargo.toml`:

```toml
[package]
name = "netscope-core"
version.workspace = true
edition.workspace = true
license.workspace = true

[dependencies]
```

3. Create `netscope-client/netscope-core/src/lib.rs`:

```rust
//! Core domain models, protocol codecs, storage readers, and state engine
//! shared across NetScope client frontends (`netscope-tui` and desktop UI).

pub mod format;
pub mod model;
```

**Rust syntax note:**

- `//!` writes module-level documentation (for `cargo doc`).
- `pub mod format;` tells Rust to look for `src/format.rs` (or `src/format/mod.rs`) and make it publicly accessible as
  `netscope_core::format`.

---

### Step 4: Implement Process Models (`netscope-client/netscope-core/src/model/process.rs`)

Mirrors `netscope-daemon/src/shared/model/ProcessInfo.h`, `FlowStatistics.h`, and `CODEMAP.md` §3.4 (`self_*` vs
`subtree_*` stats).

Create `netscope-client/netscope-core/src/model/process.rs`:

```rust
use std::fmt;

/// Uniquely identifies a Linux process instance across PID reuse.
/// Mirrors `netscope::process::ProcessInfo`'s `(pid, start_time)` composite key.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct ProcessKey {
   pub pid: u32,
   pub start_time: u64,
}

impl ProcessKey {
   /// Creates a new `ProcessKey` from an OS PID and epoch-ms start time.
   pub const fn new(pid: u32, start_time: u64) -> Self {
      Self { pid, start_time }
   }

   /// Converts a `(parent_pid, parent_start_time)` pair from IPC/SQLite into `Option<ProcessKey>`.
   ///
   /// Both values must be non-zero for a valid parent; `(0, 0)` (root or stopped lineage)
   /// and malformed half-zero pairs return `None`.
   pub const fn from_optional_parent(parent_pid: u32, parent_start_time: u64) -> Option<Self> {
      if parent_pid != 0 && parent_start_time != 0 {
         Some(Self {
            pid: parent_pid,
            start_time: parent_start_time,
         })
      } else {
         None
      }
   }
}

impl fmt::Display for ProcessKey {
   fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
      write!(f, "{}@{}", self.pid, self.start_time)
   }
}

/// Process metadata and lifecycle state captured by `netscoped`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProcessInfo {
   pub key: ProcessKey,
   pub parent: Option<ProcessKey>,
   pub name: String,
   pub exe_path: String,
   /// Epoch milliseconds when the process exited (`None` while still running).
   pub end_time: Option<u64>,
}

impl ProcessInfo {
   pub const fn is_running(&self) -> bool {
      self.end_time.is_none()
   }

   /// Returns a readable label borrowed from `self` without allocating a new `String`.
   pub fn display_name(&self) -> &str {
      if self.name.is_empty() {
         "<unknown>"
      } else {
         &self.name
      }
   }
}

/// Cumulative byte and packet counters matching `netscope::flow::FlowStatistics`.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct TrafficCounters {
   pub upload_bytes: u64,
   pub download_bytes: u64,
   pub upload_packets: u64,
   pub download_packets: u64,
}

impl TrafficCounters {
   pub const fn total_bytes(&self) -> u64 {
      self.upload_bytes.saturating_add(self.download_bytes)
   }

   pub const fn total_packets(&self) -> u64 {
      self.upload_packets.saturating_add(self.download_packets)
   }

   /// Adds another counter snapshot into `self` using saturating arithmetic.
   pub fn accumulate(&mut self, other: &Self) {
      self.upload_bytes = self.upload_bytes.saturating_add(other.upload_bytes);
      self.download_bytes = self.download_bytes.saturating_add(other.download_bytes);
      self.upload_packets = self.upload_packets.saturating_add(other.upload_packets);
      self.download_packets = self.download_packets.saturating_add(other.download_packets);
   }

   /// Computes non-negative counter increments (`self - previous`), clamping resets to `0`.
   pub const fn saturating_delta(&self, previous: &Self) -> Self {
      Self {
         upload_bytes: self.upload_bytes.saturating_sub(previous.upload_bytes),
         download_bytes: self.download_bytes.saturating_sub(previous.download_bytes),
         upload_packets: self.upload_packets.saturating_sub(previous.upload_packets),
         download_packets: self.download_packets.saturating_sub(previous.download_packets),
      }
   }
}

/// Instantaneous throughput in bytes per second.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct TrafficRates {
   pub upload_bps: u64,
   pub download_bps: u64,
}

impl TrafficRates {
   pub const fn total_bps(&self) -> u64 {
      self.upload_bps.saturating_add(self.download_bps)
   }

   /// Converts byte deltas over `elapsed_ms` into bytes/second without overflow or divide-by-zero.
   pub fn from_delta(delta: &TrafficCounters, elapsed_ms: u64) -> Self {
      if elapsed_ms == 0 {
         return Self::default();
      }
      let elapsed = elapsed_ms as u128;
      let up = ((delta.upload_bytes as u128) * 1000) / elapsed;
      let down = ((delta.download_bytes as u128) * 1000) / elapsed;

      Self {
         upload_bps: u64::try_from(up).unwrap_or(u64::MAX),
         download_bps: u64::try_from(down).unwrap_or(u64::MAX),
      }
   }
}

/// Aggregated process view combining direct (`self_*`) and descendant (`subtree_*`) metrics.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProcessSummary {
   pub info: ProcessInfo,
   pub self_stats: TrafficCounters,
   pub subtree_stats: TrafficCounters,
   pub self_rates: TrafficRates,
   pub subtree_rates: TrafficRates,
   pub active_flows: usize,
   pub idle_flows: usize,
   pub closed_flows: usize,
   pub primary_interface: Option<String>,
}

#[cfg(test)]
mod tests {
   use super::*;

   #[test]
   fn optional_parent_requires_both_non_zero() {
      assert_eq!(ProcessKey::from_optional_parent(0, 0), None);
      assert_eq!(ProcessKey::from_optional_parent(42, 0), None);
      assert_eq!(ProcessKey::from_optional_parent(0, 999), None);
      assert_eq!(
         ProcessKey::from_optional_parent(42, 999),
         Some(ProcessKey::new(42, 999))
      );
   }

   #[test]
   fn process_running_and_display_name() {
      let mut proc_info = ProcessInfo {
         key: ProcessKey::new(100, 5000),
         parent: None,
         name: String::new(),
         exe_path: String::from("/usr/bin/curl"),
         end_time: None,
      };
      assert!(proc_info.is_running());
      assert_eq!(proc_info.display_name(), "<unknown>");

      proc_info.name = String::from("curl");
      proc_info.end_time = Some(6000);
      assert!(!proc_info.is_running());
      assert_eq!(proc_info.display_name(), "curl");
   }

   #[test]
   fn counters_delta_and_rates() {
      let prev = TrafficCounters {
         upload_bytes: 1_000,
         download_bytes: 2_000,
         upload_packets: 10,
         download_packets: 20,
      };
      let curr = TrafficCounters {
         upload_bytes: 3_500,
         download_bytes: 1_500, // simulates reset: saturates to 0
         upload_packets: 25,
         download_packets: 20,
      };

      let delta = curr.saturating_delta(&prev);
      assert_eq!(delta.upload_bytes, 2_500);
      assert_eq!(delta.download_bytes, 0);
      assert_eq!(delta.upload_packets, 15);
      assert_eq!(delta.download_packets, 0);

      let rates = TrafficRates::from_delta(&delta, 500);
      assert_eq!(rates.upload_bps, 5_000);
      assert_eq!(rates.download_bps, 0);
      assert_eq!(TrafficRates::from_delta(&delta, 0), TrafficRates::default());
   }
}
```

**Why Rust is written this way:**

- **`Copy` on `ProcessKey` & `TrafficCounters`:** Because these structs contain only integers, deriving `Copy` lets you
  pass them around or use `ProcessKey` as a `HashMap` key without writing `.clone()` everywhere or triggering borrow
  errors.
- **Saturating math (`saturating_add`, `saturating_sub`):** In C++, unsigned integer underflow wraps silently to
  `UINT64_MAX`. In Rust debug builds, overflow panics! `saturating_sub` matches `PersistenceService.cpp`'s
  `>= prev ? curr - prev : 0` guard concisely.
- **`u128` widening in `from_delta`:** Multiplying `delta.upload_bytes * 1000` in `u64` could overflow on
  high-throughput links; widening to `u128` avoids overflow cleanly.

---

### Step 5: Implement Flow & Protocol Models (`netscope-client/netscope-core/src/model/flow.rs`)

Mirrors `Protocol.h`, `FlowState.h`, `CloseReason.h`, `Endpoint.h`, `FlowSnapshot.h`, and `FlowRepository.cpp` under
`netscope-daemon/src/`.

Create `netscope-client/netscope-core/src/model/flow.rs`:

```rust
use std::fmt;
use std::net::IpAddr;
use std::str::FromStr;

use super::process::{ProcessKey, TrafficCounters};

/// Transport/network protocol numbers matching `netscope::flow::Protocol`.
#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Protocol {
   Unknown = 0,
   Icmp = 1,
   Tcp = 6,
   Udp = 17,
   IcmpV6 = 58,
}

impl From<u8> for Protocol {
   fn from(value: u8) -> Self {
      match value {
         1 => Self::Icmp,
         6 => Self::Tcp,
         17 => Self::Udp,
         58 => Self::IcmpV6,
         _ => Self::Unknown,
      }
   }
}

impl Protocol {
   pub fn from_db_int(value: i64) -> Self {
      u8::try_from(value).map(Self::from).unwrap_or(Self::Unknown)
   }
}

impl fmt::Display for Protocol {
   fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
      let label = match self {
         Self::Unknown => "UNKNOWN",
         Self::Icmp => "ICMP",
         Self::Tcp => "TCP",
         Self::Udp => "UDP",
         Self::IcmpV6 => "ICMPv6",
      };
      f.write_str(label)
   }
}

/// Flow lifecycle states matching `netscope::flow::FlowState` (`0=ACTIVE, 1=IDLE, 2=CLOSED`).
#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum FlowState {
   Active = 0,
   Idle = 1,
   Closed = 2,
}

impl TryFrom<u8> for FlowState {
   type Error = u8;

   fn try_from(value: u8) -> Result<Self, Self::Error> {
      match value {
         0 => Ok(Self::Active),
         1 => Ok(Self::Idle),
         2 => Ok(Self::Closed),
         other => Err(other),
      }
   }
}

impl FromStr for FlowState {
   type Err = String;

   fn from_str(s: &str) -> Result<Self, Self::Err> {
      match s {
         "ACTIVE" => Ok(Self::Active),
         "IDLE" => Ok(Self::Idle),
         "CLOSED" => Ok(Self::Closed),
         other => Err(format!("unknown FlowState: {other}")),
      }
   }
}

impl fmt::Display for FlowState {
   fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
      let label = match self {
         Self::Active => "ACTIVE",
         Self::Idle => "IDLE",
         Self::Closed => "CLOSED",
      };
      f.write_str(label)
   }
}

/// Flow termination reasons matching `netscope::CloseReason` (`0..=10`).
#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum CloseReason {
   NotClosed = 0,
   TcpFin = 1,
   TcpReset = 2,
   ConnectionRefused = 3,
   TcpTimeout = 4,
   ProcessExited = 5,
   IdleTimeout = 6,
   KernelError = 7,
   CaptureStopped = 8,
   Unknown = 9,
   DaemonRestarted = 10,
}

impl From<u8> for CloseReason {
   fn from(value: u8) -> Self {
      match value {
         0 => Self::NotClosed,
         1 => Self::TcpFin,
         2 => Self::TcpReset,
         3 => Self::ConnectionRefused,
         4 => Self::TcpTimeout,
         5 => Self::ProcessExited,
         6 => Self::IdleTimeout,
         7 => Self::KernelError,
         8 => Self::CaptureStopped,
         9 => Self::Unknown,
         10 => Self::DaemonRestarted,
         _ => Self::Unknown,
      }
   }
}

impl FromStr for CloseReason {
   type Err = String;

   fn from_str(s: &str) -> Result<Self, Self::Err> {
      match s {
         "NOT_CLOSED" => Ok(Self::NotClosed),
         "TCP_FIN" => Ok(Self::TcpFin),
         "TCP_RESET" => Ok(Self::TcpReset),
         "CONNECTION_REFUSED" => Ok(Self::ConnectionRefused),
         "TCP_TIMEOUT" => Ok(Self::TcpTimeout),
         "PROCESS_EXITED" => Ok(Self::ProcessExited),
         "IDLE_TIMEOUT" => Ok(Self::IdleTimeout),
         "KERNEL_ERROR" => Ok(Self::KernelError),
         "CAPTURE_STOPPED" => Ok(Self::CaptureStopped),
         "UNKNOWN" => Ok(Self::Unknown),
         "DAEMON_RESTARTED" => Ok(Self::DaemonRestarted),
         other => Err(format!("unknown CloseReason: {other}")),
      }
   }
}

impl fmt::Display for CloseReason {
   fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
      let label = match self {
         Self::NotClosed => "NOT_CLOSED",
         Self::TcpFin => "TCP_FIN",
         Self::TcpReset => "TCP_RESET",
         Self::ConnectionRefused => "CONNECTION_REFUSED",
         Self::TcpTimeout => "TCP_TIMEOUT",
         Self::ProcessExited => "PROCESS_EXITED",
         Self::IdleTimeout => "IDLE_TIMEOUT",
         Self::KernelError => "KERNEL_ERROR",
         Self::CaptureStopped => "CAPTURE_STOPPED",
         Self::Unknown => "UNKNOWN",
         Self::DaemonRestarted => "DAEMON_RESTARTED",
      };
      f.write_str(label)
   }
}

/// IP address + port pair using standard library `IpAddr` (IPv4 or IPv6).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct Endpoint {
   pub addr: IpAddr,
   pub port: u16,
}

impl Endpoint {
   pub const fn new(addr: IpAddr, port: u16) -> Self {
      Self { addr, port }
   }
}

impl fmt::Display for Endpoint {
   fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
      match self.addr {
         IpAddr::V4(v4) => write!(f, "{v4}:{}", self.port),
         IpAddr::V6(v6) => write!(f, "[{v6}]:{}", self.port),
      }
   }
}

/// Natural identity reconciling SQLite `flows` rows with IPC `FLOW_DELTA` frames.
///
/// Matches SQLite's `UNIQUE(process_id, protocol, local_address, local_port,
/// remote_address, remote_port)` constraint regardless of differing `flow_id` sequences.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct CanonicalFlowKey {
   pub process: ProcessKey,
   pub protocol: Protocol,
   pub local: Endpoint,
   pub remote: Endpoint,
}

/// Complete tracked network flow record stored in `NetscopeState`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FlowRecord {
   pub key: CanonicalFlowKey,
   /// SQLite `flows.flow_id` (`AUTOINCREMENT`), when loaded from DB.
   pub db_flow_id: Option<i64>,
   /// Daemon runtime `FlowTable` `flow_id` (`FLOW_DELTA.flow_id`), when seen via IPC.
   pub ipc_flow_id: Option<u64>,
   pub hostname: Option<String>,
   pub ifindex: u32,
   pub interface_name: Option<String>,
   pub stats: TrafficCounters,
   pub first_seen_ms: u64,
   pub last_seen_ms: u64,
   pub state: FlowState,
   pub close_reason: CloseReason,
}

impl FlowRecord {
   /// Formats destination preferring resolved DNS/SNI hostname over raw IP.
   pub fn display_destination(&self) -> String {
      match self.hostname.as_deref() {
         Some(host) if !host.is_empty() => format!("{host}:{}", self.key.remote.port),
         _ => self.key.remote.to_string(),
      }
   }
}

#[cfg(test)]
mod tests {
   use super::*;
   use std::net::{Ipv4Addr, Ipv6Addr};

   #[test]
   fn protocol_conversions() {
      assert_eq!(Protocol::from(6), Protocol::Tcp);
      assert_eq!(Protocol::from(17), Protocol::Udp);
      assert_eq!(Protocol::from(255), Protocol::Unknown);
      assert_eq!(Protocol::from_db_int(6), Protocol::Tcp);
      assert_eq!(Protocol::Tcp.to_string(), "TCP");
      assert_eq!(Protocol::IcmpV6.to_string(), "ICMPv6");
   }

   #[test]
   fn flow_state_wire_and_sql_round_trips() {
      assert_eq!(FlowState::try_from(0), Ok(FlowState::Active));
      assert_eq!(FlowState::try_from(1), Ok(FlowState::Idle));
      assert_eq!(FlowState::try_from(2), Ok(FlowState::Closed));
      assert_eq!(FlowState::try_from(99), Err(99));

      assert_eq!("ACTIVE".parse::<FlowState>(), Ok(FlowState::Active));
      assert_eq!("IDLE".parse::<FlowState>(), Ok(FlowState::Idle));
      assert_eq!("CLOSED".parse::<FlowState>(), Ok(FlowState::Closed));
      assert!("BOGUS".parse::<FlowState>().is_err());
   }

   #[test]
   fn close_reason_round_trips() {
      assert_eq!(CloseReason::from(10), CloseReason::DaemonRestarted);
      assert_eq!(CloseReason::from(200), CloseReason::Unknown);
      assert_eq!(
         "DAEMON_RESTARTED".parse::<CloseReason>(),
         Ok(CloseReason::DaemonRestarted)
      );
      assert_eq!(CloseReason::CaptureStopped.to_string(), "CAPTURE_STOPPED");
   }

   #[test]
   fn endpoint_and_destination_display() {
      let v4 = Endpoint::new(IpAddr::V4(Ipv4Addr::new(142, 251, 155, 4)), 443);
      let v6 = Endpoint::new(IpAddr::V6(Ipv6Addr::LOCALHOST), 8080);
      assert_eq!(v4.to_string(), "142.251.155.4:443");
      assert_eq!(v6.to_string(), "[::1]:8080");

      let mut flow = FlowRecord {
         key: CanonicalFlowKey {
            process: ProcessKey::new(1000, 50000),
            protocol: Protocol::Tcp,
            local: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 51234),
            remote: v4,
         },
         db_flow_id: Some(1),
         ipc_flow_id: Some(7),
         hostname: None,
         ifindex: 2,
         interface_name: Some(String::from("enp0s3")),
         stats: TrafficCounters::default(),
         first_seen_ms: 100,
         last_seen_ms: 200,
         state: FlowState::Active,
         close_reason: CloseReason::NotClosed,
      };
      assert_eq!(flow.display_destination(), "142.251.155.4:443");

      flow.hostname = Some(String::from("i.ytimg.com"));
      assert_eq!(flow.display_destination(), "i.ytimg.com:443");
   }
}
```

**Rust syntax notes:**

- **`IpAddr` from `std::net`:** Instead of writing a custom `union AddressStorage` like C++, Rust's built-in `IpAddr`
  enum cleanly holds `V4(Ipv4Addr)` or `V6(Ipv6Addr)` and handles formatting (`Display`), equality, and hashing out of
  the box.
- **`TryFrom` vs `From`:** Use `From` when conversion can never fail (`CloseReason::from(200) -> Unknown`); use
  `TryFrom` when invalid inputs must be rejected (`FlowState::try_from(99) -> Err(99)`).
- **`as_deref()`:** Converts `&Option<String>` into `Option<&str>`, making `match` patterns ergonomic without cloning
  the hostname.

---

### Step 6: Implement Daemon & Bandwidth Models and Export `model` (`daemon.rs` + `mod.rs`)

1. Create `netscope-client/netscope-core/src/model/daemon.rs`:

```rust
use std::fmt;

use super::process::ProcessKey;

/// Metadata about the active or last-known `netscoped` daemon instance.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DaemonStatus {
   pub instance_id: u64,
   pub daemon_pid: u32,
   pub uptime_ms: u64,
   pub current_seq: u64,
   pub committed_watermark: u64,
   pub active_flow_count: u32,
   pub protocol_version: u16,
   pub schema_version: u16,
}

/// Client-to-daemon stream connection lifecycle state.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ConnectionHealth {
   Connecting,
   Live,
   Replaying { count: u32 },
   Reconnecting { attempt: u32, last_error: String },
   OfflineDbOnly { reason: String },
}

impl fmt::Display for ConnectionHealth {
   fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
      match self {
         Self::Connecting => f.write_str("CONNECTING"),
         Self::Live => f.write_str("LIVE"),
         Self::Replaying { count } => write!(f, "REPLAYING ({count})"),
         Self::Reconnecting { attempt, .. } => write!(f, "RECONNECTING (#{attempt})"),
         Self::OfflineDbOnly { .. } => f.write_str("DB-ONLY"),
      }
   }
}

/// Row from SQLite `bandwidth_hourly` or `bandwidth_daily`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProcessBandwidthRollup {
   pub db_process_id: i64,
   pub process_key: Option<ProcessKey>,
   pub process_name: Option<String>,
   pub bucket_timestamp_ms: i64,
   pub upload_bytes: u64,
   pub download_bytes: u64,
   pub flow_count: u64,
}

/// Row from SQLite `bandwidth_interface_hourly` or `bandwidth_interface_daily`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct InterfaceBandwidthRollup {
   pub interface_name: String,
   pub bucket_timestamp_ms: i64,
   pub tx_bytes: u64,
   pub rx_bytes: u64,
   pub tx_packets: u64,
   pub rx_packets: u64,
}
```

2. Create `netscope-client/netscope-core/src/model/mod.rs`:

```rust
pub mod daemon;
pub mod flow;
pub mod process;

pub use daemon::*;
pub use flow::*;
pub use process::*;
```

**Why `mod.rs` re-exports (`pub use`):** Callers can write `use netscope_core::model::{ProcessKey, FlowRecord};` without
needing to remember which submodule (`process`, `flow`, `daemon`) holds which struct.

---

### Step 7: Implement Formatting Helpers (`netscope-client/netscope-core/src/format.rs`)

Mirrors `netscope-daemon/src/core/format/ByteFormatter.cpp` (`1024.0` divisor, `["B", "KB", "MB", "GB", "TB"]`, 2
decimals from `KB` upward).

Create `netscope-client/netscope-core/src/format.rs`:

```rust
/// Formats a byte count matching `netscope::ByteFormatter::Format(bytes, 2)`.
pub fn format_bytes(bytes: u64) -> String {
   const UNITS: [&str; 5] = ["B", "KB", "MB", "GB", "TB"];

   let mut value = bytes as f64;
   let mut unit_idx = 0;

   while value >= 1024.0 && unit_idx < UNITS.len() - 1 {
      value /= 1024.0;
      unit_idx += 1;
   }

   if unit_idx == 0 {
      format!("{bytes} {}", UNITS[0])
   } else {
      format!("{value:.2} {}", UNITS[unit_idx])
   }
}

/// Formats throughput in bytes/second (e.g. `"4.17 MB/s"`).
pub fn format_rate(bytes_per_sec: u64) -> String {
   format!("{}/s", format_bytes(bytes_per_sec))
}

/// Formats milliseconds as `HH:MM:SS` (or `Xd HH:MM:SS` for >= 24 hours).
pub fn format_duration_ms(ms: u64) -> String {
   let total_secs = ms / 1000;
   let days = total_secs / 86_400;
   let hours = (total_secs % 86_400) / 3_600;
   let mins = (total_secs % 3_600) / 60;
   let secs = total_secs % 60;

   if days > 0 {
      format!("{days}d {hours:02}:{mins:02}:{secs:02}")
   } else {
      format!("{hours:02}:{mins:02}:{secs:02}")
   }
}

/// Truncates `text` to at most `max_chars` Unicode scalar values, appending `...` when shortened.
///
/// Always slices on `.chars()` boundaries so multi-byte UTF-8 text never panics.
pub fn truncate_ellipsis(text: &str, max_chars: usize) -> String {
   if max_chars == 0 {
      return String::new();
   }

   let char_count = text.chars().count();
   if char_count <= max_chars {
      return text.to_string();
   }

   if max_chars <= 3 {
      return text.chars().take(max_chars).collect();
   }

   let mut out: String = text.chars().take(max_chars - 3).collect();
   out.push_str("...");
   out
}

#[cfg(test)]
mod tests {
   use super::*;

   #[test]
   fn bytes_match_daemon_formatter() {
      assert_eq!(format_bytes(0), "0 B");
      assert_eq!(format_bytes(512), "512 B");
      assert_eq!(format_bytes(1024), "1.00 KB");
      assert_eq!(format_bytes(4_372_562), "4.17 MB");
      assert_eq!(format_rate(5_683), "5.55 KB/s");
   }

   #[test]
   fn duration_formats_with_and_without_days() {
      assert_eq!(format_duration_ms(94_000), "00:01:34");
      assert_eq!(format_duration_ms(86_400_000 + 3_661_000), "1d 01:01:01");
   }

   #[test]
   fn truncate_is_utf8_safe() {
      assert_eq!(truncate_ellipsis("firefox", 10), "firefox");
      assert_eq!(truncate_ellipsis("firefox", 7), "firefox");
      assert_eq!(truncate_ellipsis("systemd-resolved", 10), "systemd...");
      assert_eq!(truncate_ellipsis("abcdef", 3), "abc");
      assert_eq!(truncate_ellipsis("abcdef", 0), "");
      // Multi-byte UTF-8 check: would panic with naive `&text[..max]`
      assert_eq!(truncate_ellipsis("net🚀scope", 7), "net🚀...");
   }
}
```

**Rust safety spotlight:** In C++, `text.substr(0, maxLen)` silently cuts multi-byte UTF-8 sequences in half. In Rust,
byte-indexing `&text[..max]` panics if `max` lands inside a UTF-8 sequence—using `.chars().take(...)` guarantees safety!

---

### Step 8: Create `netscope-tui` Binary Skeleton

1. Create `netscope-client/netscope-tui/Cargo.toml`:

```toml
[package]
name = "netscope-tui"
version.workspace = true
edition.workspace = true
license.workspace = true

[dependencies]
netscope-core = { path = "../netscope-core" }
```

2. Create `netscope-client/netscope-tui/src/main.rs`:

```rust
use std::net::{IpAddr, Ipv4Addr};

use netscope_core::format::{format_bytes, format_duration_ms, format_rate, truncate_ellipsis};
use netscope_core::model::{
   CanonicalFlowKey, CloseReason, ConnectionHealth, DaemonStatus, Endpoint, FlowRecord, FlowState,
   ProcessInfo, ProcessKey, Protocol, TrafficCounters, TrafficRates,
};

fn main() {
   let status = DaemonStatus {
      instance_id: 1,
      daemon_pid: 4120,
      uptime_ms: 94_000,
      current_seq: 120,
      committed_watermark: 118,
      active_flow_count: 1,
      protocol_version: 1,
      schema_version: 3,
   };

   let proc_info = ProcessInfo {
      key: ProcessKey::new(54300, 1_700_000_000_000),
      parent: None,
      name: String::from("firefox"),
      exe_path: String::from("/usr/lib/firefox/firefox"),
      end_time: None,
   };

   let flow = FlowRecord {
      key: CanonicalFlowKey {
         process: proc_info.key,
         protocol: Protocol::Udp,
         local: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 51420),
         remote: Endpoint::new(IpAddr::V4(Ipv4Addr::new(142, 251, 155, 4)), 443),
      },
      db_flow_id: Some(1),
      ipc_flow_id: Some(1),
      hostname: Some(String::from("i.ytimg.com")),
      ifindex: 2,
      interface_name: Some(String::from("enp0s3")),
      stats: TrafficCounters {
         upload_bytes: 184_084,
         download_bytes: 7_161_774,
         upload_packets: 210,
         download_packets: 5_400,
      },
      first_seen_ms: 1_700_000_001_000,
      last_seen_ms: 1_700_000_095_000,
      state: FlowState::Active,
      close_reason: CloseReason::NotClosed,
   };

   let rates = TrafficRates {
      upload_bps: 5_683,
      download_bps: 4_372_562,
   };

   println!(
      "NetScope TUI [{}] | Daemon PID {} | Uptime {} | Dev socket: /tmp/netscope.sock",
      ConnectionHealth::Live,
      status.daemon_pid,
      format_duration_ms(status.uptime_ms)
   );
   println!(
      "Process {:<8} {:<16} UP/s {:<10} DOWN/s {:<10} Total UP {:<10} Total DOWN {}",
      proc_info.key.pid,
      truncate_ellipsis(proc_info.display_name(), 16),
      format_rate(rates.upload_bps),
      format_rate(rates.download_bps),
      format_bytes(flow.stats.upload_bytes),
      format_bytes(flow.stats.download_bytes),
   );
   println!(
      "Flow    {:<8} {:<24} {:<8} {}",
      flow.key.protocol,
      flow.display_destination(),
      flow.state,
      flow.interface_name.as_deref().unwrap_or("-"),
   );
}
```

---

## 4. Verification Steps (Run in `NetScope/netscope-client/`)

Run these commands inside your Ubuntu VM / RustRover terminal from `netscope-client/`:

1. **Compile check:**
   ```bash
   cargo check --workspace
   ```
2. **Run all unit tests (`process`, `flow`, `format`):**
   ```bash
   cargo test --workspace
   ```
   *(Expected: all tests in `model::process::tests`, `model::flow::tests`, and `format::tests` pass.)*
3. **Run the smoke binary:**
   ```bash
   cargo run -p netscope-tui
   ```
   *(Expected: prints formatted `NetScope TUI [LIVE] ...`, `Process 54300 firefox ...`, and
   `Flow UDP i.ytimg.com:443 ...`.)*
4. **Lint check:**
   ```bash
   cargo clippy --workspace --all-targets -- -D warnings
   ```
5. **Confirm `git status`:**
   Ensure `target/` is ignored and only your new source files + `Cargo.lock` appear.

---

## 5. Ready for Phase 3.2?

Once all commands above succeed and you feel comfortable with `struct`, `enum`, `Option`/`Result`, `Display`, and
`#[cfg(test)]`, let me know and I will write **Phase 3.2 (`docs/plans/phase3-2-ipc-wire-codec.md`)** covering
`thiserror` error types and the binary IPC v3 frame reader/writer!
