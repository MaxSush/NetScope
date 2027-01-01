<div align="center">

# FlowTail

**High-performance Linux eBPF network monitoring daemon (`flowtaild`) and interactive Rust terminal dashboard (
`flowtail-tui`)**

[![OS](https://img.shields.io/badge/Ubuntu-24.04%20LTS-E95420?logo=ubuntu&logoColor=white)](https://ubuntu.com/)
[![Kernel](https://img.shields.io/badge/Linux-eBPF%20%7C%20Ring%20Buffer-FCC624?logo=linux&logoColor=black)](#architecture)
[![Daemon](https://img.shields.io/badge/Daemon-C%2B%2B17-00599C?logo=cplusplus&logoColor=white)](#build-from-source)
[![Client](https://img.shields.io/badge/Client-Rust%20%7C%20ratatui-DEA584?logo=rust&logoColor=black)](#build-from-source)
[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)
[![Release](https://img.shields.io/badge/Release-v0.1.0-blue)](https://github.com/MaxSush/FlowTail/releases/tag/v0.1.0)

[Overview](#overview) ·
[Key Capabilities](#key-capabilities) ·
[Security & Isolation](#security--isolation-model) ·
[Architecture](#architecture) ·
[Quick Start](#quick-start) ·
[Build from Source](#build-from-source) ·
[Benchmarks](#benchmarks--soak-verification) ·
[Roadmap](#implemented-capabilities--roadmap) ·
[Demo Gallery](#demo-gallery)

<br/>

![FlowTail Live Monitor Demo](docs/gif/flowtail_live_monitor.gif)

</div>

---

## Overview

FlowTail instruments socket traffic and hostname resolution directly inside the Linux kernel using **eBPF**, streams
telemetry to user space over lock-free kernel **Ring Buffers**, and coordinates per-process flow attribution through a
bounded, multi-threaded **C++17 daemon (`flowtaild`)**.

`flowtaild` runs headlessly as an unprivileged `systemd` service—persisting process hierarchies, owner UIDs, flow
history, and hourly/daily bandwidth rollups to **SQLite (WAL mode)** while enforcing kernel-verified **per-user
isolation (`SO_PEERCRED`)** over a **Unix Domain Socket** binary IPC stream.

Presentation and client logic are decoupled in the `flowtail-client/` Cargo workspace:

- **`flowtail-core`**: Reusable Rust library handling zero-flag runtime discovery, async binary IPC streaming with
  replay/resync, read-only SQLite WAL snapshots and history queries, parent-child process tree aggregation, and
  rate/sparkline tracking.
- **`flowtail-tui`**: Interactive 4-tab `ratatui` terminal monitor (`flowtail-tui`) supporting live per-user or root
  monitoring as well as offline database inspection.
- **`flowtail-desktop`** *(Planned)*: Native Linux desktop UI (React + TypeScript + Tauri 2) planned after the `v1.0.0`
  Daemon + TUI stability release.

---

## Key Capabilities

### Kernel Telemetry & Daemon (`flowtaild`)

- **Zero-Overhead Kernel Capture (`eBPF`):** Attaches `fentry/tcp_sendmsg`, `fexit/tcp_recvmsg`, `fentry/udp_sendmsg`,
  `fexit/udp_recvmsg`, `fentry/udpv6_sendmsg`, `fexit/udpv6_recvmsg`, `fentry/tcp_set_state`, and
  `tp_btf/sched_process_exit` probes to trace IPv4/IPv6 TCP and UDP traffic, connection closures, and process exits over
  lock-free kernel ring buffers.
- **Passive Hostname Visibility (`TC`):** Extracts DNS responses and TLS ClientHello SNI hostnames inline using
  `SEC("tc")` ingress/egress Traffic Control classifiers, backed by a bounded LRU hostname cache and asynchronous
  reverse-DNS resolution.
- **Ordered Event Dispatch, Process Hierarchy & Dual Fan-Out**
    - **Bounded Queue & Pipeline:** Drains kernel ring-buffer events through a bounded queue into a sequential
      processing pipeline.
    - **Process Identity & Hierarchy:** Keys processes by `(PID, start time)` to prevent PID-reuse misattribution,
      resolves owner UIDs, and discovers bounded same-executable parent-child hierarchies (emitting parent discoveries
      strictly before child flows).
    - **Flow & Interface Resolution:** Tracks TCP/UDP flow lifecycles and resolves missing network interfaces upstream,
      including unconnected UDP/QUIC sockets.
    - **Serialized Coordinator (`seq`):** Assigns monotonic sequence numbers and fans the exact same ordered event
      stream out to both **SQLite persistence** and **IPC streaming**.
- **Sequence-Synced Persistence & Live IPC Resume**
    - **Coalesced Storage & Crash Recovery:** Persists processes, owner UIDs, flows, and live hourly/daily rollups to
      SQLite (WAL mode) using coalesced batch writes and restart recovery.
    - **Watermark Bootstrap (`seq`):** On connect or reconnect, clients load the persisted snapshot and committed `seq`
      watermark directly from SQLite (or via daemon snapshot RPC when unprivileged).
    - **Gapless Replay & Live Streaming:** Clients send that `seq` to replay newer events from the daemon's in-memory
      replay buffer, then continue receiving live runtime deltas over IPC with zero gaps or duplicates.
    - **On-Demand History Queries:** Serves persisted closed flows and hourly/daily process and interface rollups over
      IPC for historical inspection.
- **Self-Monitoring Health Telemetry:** Tracks kernel ring-buffer drops, internal queue high-watermarks and overflows,
  persistence batch retries, retention passes, and slow-client disconnects via periodic and shutdown health summaries.

### Interactive Terminal Dashboard (`flowtail-tui`)

- **Zero-Flag Auto-Discovery & Offline Modes:** Automatically discovers active daemon socket and database locations on
  launch without required path arguments, and also supports offline database browsing and CLI summary dumps.
- **Live Monitor & Process Hierarchy (`[1] Live Monitor`):** Shows privilege scope (`System` vs `User`), live
  upload/download speeds with 60-second peak sparklines, an expandable parent-child process tree (hiding zero-traffic
  processes by default), and per-process flows sorted by active state and traffic volume.
- **Flows, Interfaces & History Views (`[2]–[4]`):** Includes a searchable/sortable global flow explorer (`Flows`), live
  per-NIC throughput and packet/byte counters (`Interfaces`), and closed flows plus hourly/daily bandwidth rollups
  (`History`).
- **Fast Triage Controls:** Offers `/` live search filtering, multi-column sorting, detailed process and flow inspector
  modals, snapshot freeze/pause mode, and an on-demand help overlay.

---

## Security & Isolation Model

FlowTail is built around least-privilege telemetry collection and strict multi-user isolation:

1. **Unprivileged Service Identity (`flowtail:flowtail`):**
   When installed via `.deb` and managed by `systemd`, `flowtaild` never runs as `root`. It executes as a dedicated
   system account granted only the minimal Linux capabilities required for kernel capture and executable inspection
   (`CAP_BPF`, `CAP_NET_ADMIN`, `CAP_PERFMON`, `CAP_SYS_RESOURCE`, `CAP_SYS_PTRACE`), reinforced with
   `NoNewPrivileges=yes`, `ProtectSystem=strict`, `ProtectHome=yes`, and `PrivateTmp=yes`.
2. **Kernel-Verified Per-User Isolation (`SO_PEERCRED`):**
   Every local client connecting to the Unix Domain Socket is authenticated by kernel peer credentials:
    - **`root` (`uid == 0`)** receives `System (root/admin)` visibility across all processes, flows, and host-wide
      interface history.
    - **Standard users (`uid != 0`)** receive `User (<name>/<uid>)` visibility scoped strictly to processes and flows
      owned by their own UID, with cross-UID parent metadata redacted.
3. **Private Storage & Fail-Closed Defaults:**
   The SQLite database, WAL files, and daemon logs live inside `0700` / `0750` directories with `0600` file permissions
   owned by `flowtail:flowtail`. Unprivileged users cannot read raw database files directly and instead bootstrap
   snapshots and history safely over the authenticated IPC socket. Legacy or unattributed records with unknown UIDs fail
   closed to admin-only visibility.
4. **Atomic Runtime Discovery:**
   Active runtime discovery metadata is written atomically (`O_NOFOLLOW`) to standard runtime directories (or
   user-private XDG state/runtime fallbacks when run manually without root).

---

## Architecture

```text
=======================================================================================================================
                                            LINUX KERNEL SPACE (eBPF)
=======================================================================================================================
  Socket & Process Probes                                    Traffic Control (TC) Packet Classifiers
  ├─ fentry/tcp_sendmsg     ├─ fexit/tcp_recvmsg             ├─ SEC("tc") ingress (Passive DNS)
  ├─ fentry/udp_sendmsg     ├─ fexit/udp_recvmsg             └─ SEC("tc") egress  (TLS SNI)
  ├─ fentry/udpv6_sendmsg   ├─ fexit/udpv6_recvmsg                │
  ├─ fentry/tcp_set_state   └─ tp_btf/sched_process_exit          ├─► Connection-to-SNI map
  │                                                               └─► Ring Buffer (hostnames)
  └─► Lock-free kernel Ring Buffer (network events)                            │
      ├─► Exit-Tracked PID map                                                 │
      ├─► Kernel-Drop counter map                                              │
      └─► Ring Buffer (packet, close & exit stream)                            │
                     │                                                         │
=====================┴=========================================================┴=======================================
                                     USER-SPACE DAEMON (flowtaild, C++17)
=====================┬=========================================================┬=======================================
                     │                                                         │
                     └────────────────────────────┐                            │
                                                  ▼                            ▼
                                    ┌───────────────────────────┐  ┌────────────────────────┐
                                    │      Capture Runtime      │  │    Hostname Capture    │
                                    │    (Non-Blocking Ring     │  │ (DNS & TLS SNI parser) │
                                    │       Buffer Poller)      │  └───────────┬────────────┘
                                    └─────────────┬─────────────┘              │
                                                  ▼                            ▼
   (drop & high-watermark           ┌───────────────────────────┐  ┌────────────────────────┐  ┌─────────────────┐
    telemetry) ────────────────────►│    Bounded Event Queue    │  │        DnsCache        │  │  RdnsResolver   │
                                    └─────────────┬─────────────┘  │ (bounded LRU cache:    │◄─│  (async rDNS    │
                                                  ▼                │  IP -> domain)         │  │   fallback)     │
   PID + start-time key             ┌───────────────────────────┐  └───────────┬────────────┘  └─────────────────┘
   (anti-PID-reuse), owner UID      │    Processing Pipeline    │              │
   & same-exe ancestor tree  ──────►│  1. Process Lineage       │              │
   Per-socket counters, states      │     & UID Probe           │              │
   & missing NIC lookup      ──────►│  2. Flow Engine &         │              │
   (unconnected UDP/QUIC)           │     Route Lookup          │              │
                                    └─────────────┬─────────────┘              │
                                                  │                            │
  ┌───────────────────────────┐                   ▼                            │
  │    Periodic Lifecycle     │     ┌───────────────────────────────────┐      │
  │  (idle/exit sweeps        ├────►│   Serialized Event Coordinator    │      │
  │   & health logs)          │     │  • Single global event sequence   │      │
  └───────────────────────────┘     │  • Emits parents strictly pre-flow│      │
                                    └──────────┬──────────────┬─────────┘      │
                                               │              │                │
                                  ┌────────────┘              └────────┐       │
                                  ▼                                    ▼       ▼
                    ┌───────────────────────────────────┐  ┌─────────────────────────────────────┐
                    │        Persistence Engine         │  │       Binary IPC Server (v4)        │
                    │ • Coalesced batch writes          │  │ • epoll Unix Domain Socket          │
                    │ • Rollback-safe retry logic       │  │ • SO_PEERCRED per-UID isolation     │
                    │ • Live hourly & daily rollups     │  │ • Bounded replay buffer             │
                    │ • Schema v5 & data retention      │  │ • Chunked snapshot/history RPCs     │
                    └────────────────────┬──────────────┘  │ • Slow-client backpressure guard    │
                                         │                 └───────▲─────────────────────┬───────┘
                                         │                         │ Read-only WAL query │
                                         │          ┌──────────────┘                     │
        (Daemon Startup)                 ▼          │                                    ▼
  ┌───────────────────────────────┐ ┌───────────────┴──────────┐               ┌────────────────────┐
  │     Runtime Metadata File     │ │    SQLite WAL (0600)     │               │ Shared Unix Socket │
  │     Auto-discovery (0644)     │ │        private DB;       │               │ (0666, SO_PEERCRED │
  │ paths for UI; removed on stop │ │      flowtail-owned      │               │ enforces UID scope)│
  └───────────────▲───────────────┘ └───────────────▲──────────┘               └─────────▲──────────┘
                  │                                 │                                    │
                  └─────────────────────────────────┴────────────────┬───────────────────┘
                                                                     │
=====================================================================┴=================================================
                                    RUST CLIENT WORKSPACE (flowtail-client/)
===========================================================┬===========================================================
                                                           │
                        ┌──────────────────────────────────▼──────────────────────────────────┐
                        │                            flowtail-core                            │
                        │  • Zero-flag daemon & runtime discovery                             │
                        │  • Async binary IPC client (auto-reconnect & resync)                │
                        │  • Read-only SQLite v5 WAL snapshot & history reader                │
                        │  • Process hierarchy builder & 60s rate/sparklines                  │
                        └──────────────────────────────────┬──────────────────────────────────┘
                                                           │
                                          ┌────────────────┴────────────────┐
                                          ▼                                 ▼
                                 flowtail-tui (✅)                 flowtail-desktop (⏳)
                               4-tab ratatui monitor             Planned Tauri 2 + React UI
=======================================================================================================================
  Control & Ops: ConfigLoader (strict TOML) + Rotating Logs + Startup Recovery (live /proc reseed) +
                 signalfd (SIGINT/SIGTERM) + eventfd (unhealthy escalation) ──► Ordered drain & stop

```

---

## Quick Start

> **Platform Compatibility:** **`v0.1.0`** is verified and released for **Ubuntu 24.04 LTS (`x86_64`)** on a Linux kernel with BTF
> (`/sys/kernel/btf/vmlinux`) and eBPF Ring Buffer support. Broadening `.deb` compatibility across major Debian-based Linux
> distributions and completing extended stability validation are targeted for **`v1.0.0`** (Daemon + TUI).

### 1. Download & Install the `.deb` Release

Download `flowtail_0.1.0_amd64.deb` from [GitHub Releases](https://github.com/MaxSush/FlowTail/releases), then install
and check the service:

```bash
sudo apt update
sudo apt install -y ./flowtail_0.1.0_amd64.deb
sudo systemctl status flowtaild.service   # uses /etc/flowtail/flowtail-config.toml (start service if inactive)
```

### 2. Launch the Terminal UI

```bash
# Monitor only your current user's traffic (enforced via SO_PEERCRED)
flowtail-tui

# Monitor another user's traffic (runs under that user's UID & HOME)
sudo -Hu <username> flowtail-tui

# Monitor whole-system traffic across all users & host-wide interface history
sudo flowtail-tui
```

---

## Build from Source

For source compiling of `flowtaild` and `flowtail-tui` locally:

### 1. Install Build Prerequisites (Ubuntu 24.04 LTS)

- **Daemon C++17 & eBPF Build Dependencies:**
  ```bash
  sudo apt update && sudo apt install -y \
    build-essential cmake ninja-build pkg-config \
    clang llvm bpftool libbpf-dev libelf-dev zlib1g-dev \
    libsqlite3-dev libfmt-dev libspdlog-dev
  ```

- **Rust Toolchain Requirement:** Requires **Rust 2024 edition (`rustc >= 1.85`)** and `cargo` to compile
  `flowtail-core` and `flowtail-tui`. Download and install Rust from the
  official [Rust installation page](https://www.rust-lang.org/tools/install).

### 2. Build, Test & Run `flowtaild` (`flowtail-daemon/`)

```bash
git clone https://github.com/MaxSush/FlowTail.git
cd FlowTail/flowtail-daemon

cmake --preset linux-release   # or linux-debug
cmake --build --preset linux-release -j"$(nproc)"
ctest --preset linux-release --output-on-failure
```

`vmlinux.h` is generated automatically via `bpftool` from `/sys/kernel/btf/vmlinux` during the build, and
`flowtail-config.dev.toml` is staged next to `flowtaild`:

```bash
cd out/build/linux-release/app/flowtail
# pass --config to run with local dev paths instead
sudo ./flowtaild --config flowtail-config.dev.toml
```

### 3. Build, Test, Lint & Run `flowtail-tui` (`flowtail-client/`)

```bash
# From the repository root (FlowTail/)
cd flowtail-client
cargo test --workspace
cargo clippy --workspace --all-targets -- -D warnings

# Launch live terminal monitor (auto-discovers socket & DB)
cargo run -p flowtail-tui
```

### 4. Build a `.deb` Package Locally (Optional)

```bash
./packaging/build-deb.sh
```

---

## Tested Dependency Versions

Verified on **Ubuntu 24.04 LTS (`x86_64`)**:

| Component                  | Dependency / Package                       | Tested Version / Source                                                                                                                                                                        |
|----------------------------|--------------------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| **Target OS**              | Ubuntu Desktop/Server                      | `24.04 LTS (x86_64)` (BTF kernel required)                                                                                                                                                     |
| **C / C++ Compiler**       | GCC / G++ (`C++17`)                        | `13.3.0`                                                                                                                                                                                       |
| **Build System**           | CMake / Ninja                              | `CMake 3.28.3`, `Ninja` (Ubuntu 24.04 LTS)                                                                                                                                                     |
| **eBPF & Kernel**          | `libbpf` / `clang` / `llvm` / `bpftool`    | `libbpf 1.3.0`; `clang`, `llvm`, `bpftool` (Ubuntu 24.04 LTS)                                                                                                                                  |
| **System C++ Libraries**   | `SQLite3`, `fmt`, `spdlog`                 | `SQLite3 3.45.1`; `fmt` & `spdlog` (Ubuntu 24.04 LTS)                                                                                                                                          |
| **CMake FetchContent**     | `tomlplusplus`, `GoogleTest`               | `tomlplusplus v3.4.0`, `GoogleTest v1.14.0`                                                                                                                                                    |
| **Rust Toolchain**         | `rustc` / `cargo`                          | Rust `2024` edition (`rustc >= 1.85`)                                                                                                                                                          |
| **Rust Core & TUI Crates** | `flowtail-client` workspace (`Cargo.lock`) | `ratatui 0.29.0`, `tokio 1.54.2`, `rusqlite 0.32.1`, `crossterm 0.28.1`, `clap 4.6.10`, `serde 1.0.230`, `toml 0.8.23`, `thiserror 2.0.21`, `futures 0.3.34`, `libc 0.2.191`, `tracing 0.1.45` |

---

## Guide: Configuration, CLI & Keybindings

### Discovery & File Locations

- **Daemon config priority:** `/etc/flowtail/flowtail-config.toml` -> `$XDG_CONFIG_HOME` /
  `~/.config/flowtail/flowtail-config.toml` -> `--config <path>` (strict fail-fast validation on malformed or missing
  overrides).
- **Runtime discovery:** `flowtaild` publishes active paths to `/run/flowtail/runtime.toml` (or `$XDG_RUNTIME_DIR` /
  `$XDG_STATE_HOME` fallback when unprivileged) and removes it on clean shutdown.
- **Logs:** Daemon logs write to `/var/log/flowtail/flowtail.log` under `systemd` (configurable via
  `[general].log_file`); TUI logs write to `$XDG_STATE_HOME/flowtail/flowtail-tui.log`
  (`~/.local/state/flowtail/flowtail-tui.log`).

### CLI Flags

| Binary         | Flag                           | Description                                                                                             |
|----------------|--------------------------------|---------------------------------------------------------------------------------------------------------|
| `flowtaild`    | `--config <path>`              | Load an explicit TOML configuration file (fails fast if missing or invalid)                             |
| `flowtaild`    | `-v, --version` / `-h, --help` | Print version or usage information                                                                      |
| `flowtail-tui` | `--refresh-ms <100..10000>`    | UI & rate calculation tick interval in milliseconds (default: `500`)                                    |
| `flowtail-tui` | `--offline`                    | Browse persisted SQLite snapshots and history without connecting to IPC *(requires DB read permission)* |
| `flowtail-tui` | `--dump-db`                    | Print a persisted SQLite snapshot + rollup summary and exit *(requires DB read permission)*             |
| `flowtail-tui` | `-V, --version` / `-h, --help` | Print version or usage information                                                                      |

### Interactive TUI Keybindings

| Key                               | Action                                                                                                |
|-----------------------------------|-------------------------------------------------------------------------------------------------------|
| `1` / `2` / `3` / `4`             | Switch between **Live Monitor**, **Flows**, **Interfaces**, and **History** tabs                      |
| `Tab` / `Shift+Tab`               | Toggle Processes ↔ Flows focus (`Live`), or cycle History sub-views                                   |
| `←` `→` or `[` `]`                | Switch History sub-views (`Closed Flows`, `Proc Hourly`, `Proc Daily`, `Iface Hourly`, `Iface Daily`) |
| `↑` `↓` / `j` `k` / `PgUp` `PgDn` | Navigate rows                                                                                         |
| `Enter` / `Space`                 | Expand or collapse selected parent process (`Live`), or inspect selected item                         |
| `e` / `c`                         | Expand all / collapse all parent processes                                                            |
| `/`                               | Live search filter (`Enter` keeps filter, `Esc` clears)                                               |
| `s` / `S`                         | Cycle sort column / reverse sort direction                                                            |
| `d` (or `Enter` on flow)          | Open Process or Flow detail modal                                                                     |
| `p`                               | Pause / freeze UI snapshot while IPC continues buffering in the background                            |
| `z`                               | Toggle visibility of processes with zero flows/bytes                                                  |
| `r`                               | Refresh History data                                                                                  |
| `?` / `Esc` / `q`                 | Toggle help overlay / close modal or clear filter / quit                                              |

---

## Benchmarks & Soak Verification

Validated on an **Ubuntu 24.04 LTS VM** inside an isolated `veth` network namespace running concurrent TCP streams,
high-churn UDP flows, and competing fast vs. deliberately stalled Unix socket clients:

| Metric                                   | 20s Throughput & Backpressure Run               | 120s Sustained Soak & Retention Run                                |
|------------------------------------------|-------------------------------------------------|--------------------------------------------------------------------|
| **Aggregate Throughput**                 | **`5.10 Gbps`**                                 | **`9.79 Gbps`** (`146.8 GB` transferred)                           |
| **Monotonic IPC Frames Streamed**        | `418,876`                                       | `4,415,384`                                                        |
| **Kernel Ring-Buffer Drops**             | **`0`**                                         | `167,273` *(under sustained ~9.8 Gbps VM CPU saturation)*          |
| **Userspace Drops / IPC Overflows**      | **`0`** across all queues                       | **`0` IPC overflows** (`177,228` raw queue drops under saturation) |
| **Fast-Client Resyncs Required**         | **`0`**                                         | **`0`**                                                            |
| **Slow-Client Isolation**                | `1` slow client dropped; fast client unaffected | `1` slow client dropped; fast client unaffected                    |
| **Live History RPC (`HISTORY_REQ`)**     | Passed                                          | Passed                                                             |
| **SQLite Write Coalescing**              | **`103x`** (`419,589 → 4,073` persisted)        | **`112x`** (`4,415,800 → 39,312` persisted, `0` retries)           |
| **Periodic Retention Passes / Failures** | `—`                                             | `5` runs / **`0` failures**                                        |
| **Peak Daemon Memory (RSS)**             | **`30.54 MiB`**                                 | **`65.1 MiB`**                                                     |
| **Max SQLite WAL Size**                  | **`3.95 MiB`**                                  | **`4.01 MiB`**                                                     |

**What this validates:**

- Zero-drop kernel-to-IPC-to-SQLite capture and persistence at `5.10 Gbps`.
- Effective event coalescing (`103x`–`112x`) keeping SQLite WAL size under `~4 MiB` and daemon memory bounded
  (`30.5–65.1 MiB`).
- Clean slow-client isolation without stalling or breaking sequence monotonicity for healthy TUI clients.

---

## Implemented Capabilities & Roadmap

| Milestone                           | Scope & Deliverables                                                                                                                                                                        | Status               |
|-------------------------------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|----------------------|
| **`v0.1.0` Release (Ubuntu 24.04)** | eBPF capture (`flowtaild`), SQLite v5 WAL + rollups, `SO_PEERCRED` binary IPC v4, `flowtail-core`, 4-tab `flowtail-tui`, `systemd` unit, `.deb` packaging, load/soak verification & release | ✅ Complete          |
| **`v1.0.0` Stable Release**         | Multi-distro Debian `.deb` compatibility testing, edge-case hardening, and extended stability validation across **Daemon + TUI** (`flowtaild` + `flowtail-tui`)                              | 🔄 Next              |
| **`flowtail-desktop`**              | Native Linux desktop UI (**React + TypeScript + Tauri 2**) reusing `flowtail-core`                                                                                                          | ⏳ Future            |

---

## Project Structure

```text
FlowTail/
├── LICENSE                        # MIT License
├── docs/                          # CODEMAP.md, STATE.md, architecture.svg & demo GIFs
├── packaging/                     # Debian .deb builder & maintainer scripts
├── flowtail-daemon/               # C++17 / eBPF headless daemon
│   ├── app/flowtail/              # flowtaild CLI entry point & signal/event loop
│   ├── scripts/                   # Config templates, systemd unit & benchmark harness
│   ├── tests/                     # GoogleTest unit, hardening, IPC & telemetry tests
│   └── src/
│       ├── application/           # Lifecycle orchestration, health logs & ordered shutdown
│       ├── core/                  # CLI/TOML config, runtime discovery, bounded queues & logging
│       ├── flow/                  # Flow lifecycle, table & TTL route/interface resolver
│       ├── hostname/              # Passive DNS/TLS SNI parsers, LRU cache & async rDNS
│       ├── ipc/                   # Binary IPC v4 codec, replay buffer & SO_PEERCRED server
│       ├── packet_capture/        # eBPF C probes, loaders & ring-buffer capture runtime
│       ├── process/               # /proc identity, UID probing & bounded ancestor lineage
│       ├── processing/            # Event pipeline, ordered coordinator & lifecycle sweeps
│       ├── shared/                # Domain events, snapshots, query DTOs & interfaces
│       └── storage/               # SQLite WAL v5, migrations, query provider & persistence
└── flowtail-client/               # Rust workspace
    ├── Cargo.toml
    ├── flowtail-core/             # Reusable library (discovery, IPC v4, SQLite v5, tree, rates)
    └── flowtail-tui/              # 4-tab ratatui terminal UI binary
```

---

## Demo Gallery

### `.deb` Package Install & `systemd` Service
One-step installation via `apt` setting up the unprivileged `flowtail:flowtail` service (`flowtaild.service`), eBPF objects, and default config.

![FlowTail Install and Service Demo](docs/gif/flowtail_install_service.gif)

### Per-User Isolation (`SO_PEERCRED`)
Non-root sessions (`flowtail-tui`) automatically scope processes, live flows, and history strictly to the caller's UID (`[User (<name>/<uid>)]`), while `sudo flowtail-tui` unlocks whole-system telemetry (`[System (root/admin)]`).

![FlowTail Per-User Isolation Demo](docs/gif/flowtail_per_user_isolation.gif)

### Global Flows & Per-Interface Monitoring (`[2] Flows` & `[3] Interfaces`)
Live search (`/`), multi-column sorting (`s`/`S`), resolved DNS/TLS SNI hostnames across all visible flows, and per-interface TX/RX throughput breakdown.

![FlowTail Flows and Interfaces Demo](docs/gif/flowtail_flows_interfaces.gif)

### Persistent History & Bandwidth Rollups (`[4] History`)
Closed flows plus hourly and daily process/interface rollups retrieved from SQLite WAL (`HISTORY_REQ` over IPC when live, or directly via `--offline`).

![FlowTail History and Rollups Demo](docs/gif/flowtail_history_rollups.gif)

### CLI Options & Offline Database Summary (`--dump-db`)
Inspect CLI flags and print a persisted SQLite v5 snapshot + rollup summary directly from the terminal.

![FlowTail CLI Options and Dump DB Demo](docs/gif/flowtail_options_dump_db.gif)

---

## License

FlowTail is open-source software licensed under the [MIT License](LICENSE).
