# NetScope

> A high-performance Linux network monitoring daemon (`netscoped`) and Rust terminal client (`netscope-tui`) that attributes socket-level traffic, connections, hostnames, and process hierarchies using **eBPF**, **SQLite**, and Unix Domain Socket binary **IPC**.

---

## Overview

NetScope instruments socket traffic and hostname resolution directly inside the Linux kernel via **eBPF**, streams events into user space over lock-free kernel **Ring Buffers**, and coordinates per-process flow attribution through a bounded, multi-threaded C++17 architecture.

`netscoped` runs headlessly as a background daemon—persisting process hierarchies, owner UIDs, flow history, and live hourly/daily bandwidth rollups to **SQLite (WAL mode, schema v5)** while enforcing per-user telemetry isolation (`SO_PEERCRED`) over a Unix Domain Socket (**IPC v4**, including chunked snapshot/history RPCs) and publishing active runtime paths to `/run/netscope/runtime.toml` (with user-private XDG fallbacks).

Terminal presentation is decoupled into the `netscope-client/` Cargo workspace:
- **`netscope-core`**: Shared Rust library implementing binary IPC v4 framing + chunked RPCs, SQLite v5 WAL snapshots & history queries, runtime discovery, parent-child process tree aggregation, and monotonic rate/sparkline tracking.
- **`netscope-tui`**: Interactive 4-tab `ratatui` terminal dashboard launched with zero required path flags
  (`netscope-tui` or `cargo run -p netscope-tui`).
- **`netscope-desktop`**: Planned Phase 5 desktop application (React + TypeScript + Tauri 2).

---

## Headless Daemon Preview (`sudo ./netscoped`)

Background daemon logging structured runtime diagnostics to `stderr` and rotating log files (`logs/netscope.log`), maintaining the SQLite WAL database, and serving IPC streams over a Unix Domain Socket.

![NetScope Headless Daemon Running](docs/screenshots/netscope-headless.png)

---

## Key Capabilities

### `netscoped` (C++17 / eBPF Daemon)
- **Zero-Overhead Kernel Telemetry (eBPF + `libbpf`)**
    - Attaches to `tcp_sendmsg`, `tcp_recvmsg`, `udp_sendmsg`, `udp_recvmsg`, `udpv6_sendmsg`, `udpv6_recvmsg`,
      `tcp_set_state`, and `sched_process_exit` (`packet_monitor.bpf.o`, including `msg->msg_name` unconnected UDP
      destination fallback for IPv4/IPv6) alongside `tc` classifiers for passive DNS & TLS SNI extraction
      (`hostname_capture.bpf.o`), with `skc_bound_dev_if` fallback on socket interface lookup.
    - Tracks kernel ring-buffer drops (`ringbuf_drops` map), userspace queue overflows, queue high-watermarks, IPC
      slow-client disconnects, and persistence batch/retention metrics via periodic and shutdown health summaries.
- **Process Identity, Hierarchy & Flow Attribution**
  - Resolves processes via `/proc/<pid>/stat` boot-time + ticks (`(pid, start_time)` in epoch milliseconds), preventing PID-reuse misattribution.
  - Discovers same-executable `/proc` ancestor lineage (`parent_pid`, `parent_start_time`, up to 8 ancestor hops) with live start-time validation and lazy eBPF exit tracking for zero-socket ancestors.
  - Resolves missing `ifindex == 0` flows (such as unconnected UDP/QUIC sockets with `NULL` `sk_dst_cache`) upstream in `flow::InterfaceResolver` before publishing to both IPC and persistence.
- **Durable SQLite Persistence & Crash Recovery**
  - Coalescing transaction batches (`RETRY_SAME_BATCH`), rollback-safe `BatchOverlay`, atomic `committed_watermark` + `instance_id` persistence, and live hourly **and** daily process/interface rollups reconciled idempotently during retention.
  - Ordered migrations (`v1 → v5`), WAL checkpointing, UID ownership persistence, parent-preserving orphan cleanup, and startup crash recovery (`DAEMON_RESTARTED` + live process reseeding).
- **Per-User Isolated Binary IPC Stream (`v4`) & Runtime Discovery**
    - `epoll`-driven UDS server (`IpcStreamServer`) with `SO_PEERCRED` peer authentication (`uid == 0` sees whole-system
      telemetry; non-root users see only their own UID's processes/flows/history), `ReplayBuffer` (`from_seq` validation
      with `replay_end_seq` global watermarks), chunked `SNAPSHOT_RESP`/`HISTORY_RESP` RPCs off a bounded worker thread,
      and `2 MiB` / `16 MiB` backpressure guards.
  - Normalizes configured paths to absolute paths and writes atomic `runtime.toml` metadata (`/run/netscope/runtime.toml`, or `$XDG_RUNTIME_DIR`/`$XDG_STATE_HOME` user-private fallback—never `/tmp`).

### `netscope-tui` (Rust Client)
- **Zero-Flag Startup, Per-User Scope & Offline Support**
  - Auto-discovers socket and database paths from `netscoped`'s `runtime.toml` (falling back to `/etc/netscope/netscope-config.toml` -> `~/.config/netscope/netscope-config.toml`), bootstrapping snapshots and history over UDS IPC without requiring DB read access (with explicit `sudo` guidance if `--offline`/`--dump-db` hits `PermissionDenied`).
- **4-Tab Terminal Dashboard (`ratatui`)**
  - **`[1] Live Monitor`**: Header displays `System (root/admin)` vs `User (<name>/<uid>)` session scope, Live Upload/Download speed + 60s peak sparklines, expandable same-executable process tree (zero-flow processes hidden by default, toggle with `z`), and selected-process flow pane sorted by state (`ACTIVE -> IDLE -> CLOSED`) then total bytes.
  - **`[2] Flows`**: Full searchable/sortable explorer across all visible flows.
  - **`[3] Interfaces`**: Live per-interface TX/RX rates, flow state counts, and packet/byte totals (clearly labeled `attributed to this user` for non-admin sessions).
  - **`[4] History`**: Closed flows & hourly/daily rollups loaded via UDS `HISTORY_REQ` (or SQLite v5 in `--offline` mode) with `[r]` refresh and admin-only restriction notice for host-wide interface rollups when non-root.
  - Interactive `/` live filter, `d`/`Enter` process & flow detail modals, `p` freeze/pause snapshot, and `?` keybindings help overlay.

---

## Architecture

```
=====================================================================================================
                                      LINUX KERNEL SPACE (eBPF)
=====================================================================================================
  packet_monitor.bpf.o                                       hostname_capture.bpf.o
  ├─ fentry/tcp_sendmsg   ├─ fexit/tcp_recvmsg               ├─ SEC("tc") Passive DNS Response Parser
  ├─ fentry/udp_sendmsg   ├─ fexit/udp_recvmsg               └─ SEC("tc") TLS ClientHello SNI Parser
  ├─ fentry/tcp_set_state └─ tp_btf/sched_process_exit             │
  │                                                                ├─► Map: tls_connections
  ├─► Map: tracked_pids   ├─► Map: ringbuf_drops                   └─► RingBuf: hostname_events
  └─► RingBuf: events                                                      │
          │                                                                │
==========│================================================================│=========================
          ▼                        USER SPACE DAEMON (netscoped, C++17)    ▼
  ┌───────────────────┐                                          ┌────────────────────┐
  │  CaptureRuntime   │  non-blocking TryPush()                  │   HostnameLoader   │
  │   (BPFLoader)     ├─────────────────────────┐                │    (ringbuf poll)  │
  └─────────▲─────────┘                         ▼                └─────────┬──────────┘
            │ TrackPid / UntrackPid     ┌───────────────────────┐          │
            │                           │ BoundedEventQueue     │          ▼
            │                           │   <NetworkEvent>      │    ┌───────────┐   ┌──────────────┐
            │                           └───────────┬───────────┘    │  DnsCache │◄──┤ RdnsResolver │
            │                                       ▼                │   (LRU)   │   │ (async rDNS) │
            │                           ┌───────────────────────┐    └─────┬─────┘   └──────────────┘
            │                           │   PacketDispatcher    │          │
            │                           └───────────┬───────────┘          │
            │                                       ▼                      │
            │                           ┌───────────────────────┐          │
            │                           │  ProcessingPipeline   │          │
            ├───────────────────────────┤  1. ProcessManager    │          │
            │                           │  2. FlowManager       │          │
            │                           │     + InterfaceRes.   │          │
            │                           └───────────┬───────────┘          │
            │                                       │                      │
  ┌─────────┴─────────┐                             ▼                      │
  │LifecycleScheduler ├────────────────►┌───────────────────────┐          │
  │ (Idle / Exits /   │                 │  NetworkCoordinator   │          │
  │  Shutdown hook)   │                 │  (m_publishMutex +    │          │
  └───────────────────┘                 │   monotonic seq >= 1) │          │
                                        └─────┬───────────┬─────┘          │
                                              │           │                │
            ┌─────────────────────────────────┘           └────────────┐   │
            ▼                                                          ▼   ▼
  ┌─────────────────────────────────────────┐            ┌───────────────────────────┐
  │           PersistenceService            │            │      IpcStreamServer      │
  │  • Batch Optimize() + Retry + Overlay   │            │  • SO_PEERCRED + Per-UID  │
  │  • Atomic committed_watermark           │            │  • ReplayBuffer (16K/4MB) │
  │  • Live Hourly & Daily Rollups          │            │  • Chunked Snapshot/Hist  │
  │  • SchemaManager (v1 → v5) + Retention  │            │  • epoll multi-client I/O │
  └─────────┬──────────────▲────────────────┘            └─────────────▲──────┬──────┘
            │              │ SQLiteQueryProvider                       │      │
            │              │ (RO WAL via ITelemetryQueryProvider)      │      │
            ▼              └───────────────────────────┐               │      │
   ┌─────────────────┐   ┌───────────────────────┐     └───────────────┘      ▼
   │ SQLite DB (WAL) │   │ /run/netscope/        │                   ┌─────────────────────┐
   │netscope.db(0600)│   │   runtime.toml (0644) │                   │  Unix Domain Socket │
   └────────▲────────┘   └──────────▲────────────┘                   │  netscope.sock(0666)│
            │                       │                                └──────────▲──────────┘
            │                       │                                           │
============│=======================│===========================================│===========
            └───────────────────────┼───────────────────────────────────────────┘
                                    │
                       RUST CLIENT WORKSPACE (netscope-client/)
                    ┌───────────────┴────────────────────────────────┐
                    │  netscope-core (Discovery, IPC v4 RPC, WAL v5, │
                    │                 Tree, Rates, InterfaceRes.)    │
                    └───────────────────────┬────────────────────────┘
                                              │
                          ┌───────────────────┴───────────────────┐
                          ▼                                       ▼
                 netscope-tui (Phase 3 ✅)             netscope-desktop (Phase 5 ⏳)

  [Control Loop: netscope-daemon/app/netscope/main.cpp]
  signalfd (SIGINT / SIGTERM) + eventfd (unhealthy escalation) ──► Ordered NetscopeApplication::Stop()
=====================================================================================================
```

---

## Project Evolution & Roadmap

| Phase       | Milestone                                                          | Scope & Highlights                                                                                                                                                                                                                                                                          | Status      |
|-------------|--------------------------------------------------------------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|-------------|
| **Phase 0** | **Core Capture & Flow Engine**                                     | Built `packet_monitor` & `hostname_capture` eBPF programs, ring-buffer ingestion, `/proc` PID resolution, and `FlowTable` tracking.                                                                                                                                                         | ✅ Complete |
| **Phase 1** | **Ordered Events, SQLite & IPC Daemon**                            | Introduced `NetworkCoordinator` monotonic sequencing, SQLite WAL persistence, `DnsCache` + `RdnsResolver`, interface rollups, and `epoll` `IpcStreamServer` + `ReplayBuffer`.                                                                                                               | ✅ Complete |
| **Phase 2** | **Daemon Hardening & Crash Recovery**                              | Retry state machine + rollback-safe `BatchOverlay`, `v1 → v5` migrations, epoch-ms PID-reuse resistance, ancestor lineage, crash recovery (`DAEMON_RESTARTED`), `signalfd`/`eventfd`, TOML config, rotating logs.                                                                           | ✅ Complete |
| **Phase 3** | **Rust Core & Terminal UI (`netscope-core` + `netscope-tui`)**     | Implemented IPC v4 codec & chunked RPC, read-only SQLite v5 snapshot & history queries, `SO_PEERCRED` per-user isolation, async Tokio reconnect/replay/RPC client, hierarchy & rate engine, 4-tab `ratatui` TUI, and `runtime.toml` auto-discovery.                                         | ✅ Complete |
| **Phase 4** | **Production Hardening, `systemd`, `.deb` Packaging & Benchmarks** | Added `linux-release` preset, CLI/strict-config/IPv6-UDP/`InterfaceResolver` TTL hardening, verified unprivileged `netscope:netscope` `systemd` unit, validated `.deb` package (`conffiles`, `deb-systemd-*`), and passed `5.10 Gbps` zero-drop / `9.79 Gbps` 120s soak + daemon/TUI tests. | ✅ Complete |
| **Phase 5** | **Desktop Dashboard UI (React + TypeScript + Tauri 2)**            | `netscope-desktop` consuming `netscope-core` models, IPC stream, and SQLite rollups with React + Zustand UI and system tray.                                                                                                                                                                | ⏳ Next     |

---

## Requirements

- **OS:** Linux kernel with BTF / eBPF Ring Buffer support (developed on Ubuntu 24.04 LTS)
- **Daemon Toolchain:** C++17 compiler (`g++` / `clang++`), `clang` (BPF target), `cmake` (≥ 3.10), `ninja`, `libbpf`, `sqlite3`, `fmt`, `spdlog`, `tomlplusplus`, kernel BTF (`vmlinux.h`)
- **Client Toolchain:** Rust toolchain (`rustup` / `cargo`, Rust 2024 edition)

---

## Build & Usage

### 1. Build & Run `netscoped` (`netscope-daemon/`)

```bash
cd netscope-daemon
cmake --preset linux-release   # or linux-debug
cmake --build --preset linux-release -j"$(nproc)"
ctest --preset linux-release --output-on-failure
```

Root privileges (or `CAP_BPF`, `CAP_NET_ADMIN`, `CAP_PERFMON`, `CAP_SYS_RESOURCE`, `CAP_SYS_PTRACE`) are required to attach eBPF probes and inspect cross-user `/proc/<pid>` metadata:

```bash
cd netscope-daemon/out/build/linux-release/app/netscope
sudo ./netscoped --config netscope.dev.toml
```

On startup, `netscoped` resolves relative DB/socket/log paths to absolute paths and publishes `runtime.toml` to
`/run/netscope/runtime.toml` (falling back to `$XDG_RUNTIME_DIR/netscope/runtime.toml` or `$XDG_STATE_HOME`/
`~/.local/state/netscope/runtime.toml` if unprivileged), removing it on clean shutdown.

### 2. Test & Run `netscope-tui` (`netscope-client/`)

```bash
cd netscope-client
cargo test --workspace
cargo clippy --workspace --all-targets

# Launch live terminal monitor (auto-discovers socket & DB from runtime.toml)
cargo run -p netscope-tui

# Optional modes (require read access to netscope.db; use sudo with root-only 0600 DB):
sudo target/debug/netscope-tui --offline      # Browse persisted SQLite snapshot & history without IPC
sudo target/debug/netscope-tui --dump-db      # Print SQLite snapshot & rollup summary and exit
cargo run -p netscope-tui -- --refresh-ms 250
```

TUI diagnostic logs are written automatically to `~/.local/state/netscope/netscope-tui.log` (or `$XDG_STATE_HOME/netscope/netscope-tui.log`).

### 3. Build & Install Debian Package (`.deb`)

```bash
./packaging/build-deb.sh
sudo apt install -y ./dist/netscope_0.1.0_amd64.deb
sudo systemctl status netscoped.service
```

The package installs `/usr/bin/netscoped`, `/usr/bin/netscope-tui`, `/usr/lib/netscope/*.bpf.o`,
`/usr/lib/systemd/system/netscoped.service` (running as least-privilege `netscope:netscope`), and
`/etc/netscope/netscope-config.toml` (registered in `conffiles` so local edits survive upgrades).

### 4. Throughput Benchmark & Soak Verification

```bash
sudo ./netscope-daemon/scripts/benchmark-soak.sh --duration 20
# Extended soak test (exercises periodic health summaries and retention runs):
sudo ./netscope-daemon/scripts/benchmark-soak.sh --duration 120
```

Verified on Ubuntu 24.04 VM (`netns`/`veth` synthetic load + fast/slow UDS clients):

- **20s Throughput Run (`5.10 Gbps`):** `ringbuf_drops=0`, `userspace_drops=0`, **418,876** monotonic IPC frames
  (`Slow Client Dropped: True`, `HISTORY_REQ RPC OK: True`), **103x** SQLite write coalescing (`419,589 → 4,073`),
  **`30.54 MiB`** Peak RSS, **`3.95 MiB`** Max WAL.
- **120s Extended Soak (`9.79 Gbps` / `146.8 GB`):** **4,415,384** monotonic IPC frames (`overflows=0`,
  `slow_disconnects=1`, `Resyncs: 0`, `HISTORY_REQ RPC OK: True`), **112x** SQLite write coalescing
  (`4,415,800 → 39,312`, `retries=0`, `retention=5/0`), **`65.1 MiB`** Peak RSS, **`4.01 MiB`** Max WAL. *(Under
  sustained ~9.8 Gbps VM CPU saturation, capture absorbed `4.41M` events with `167,273` kernel ringbuf drops / `177,228`
  raw queue drops.)*

---

## Project Structure

```text
NetScope/
├── docs/                          # CODEMAP.md, STATE.md, screenshots & phased plans
├── packaging/                     # build-deb.sh & debian/{conffiles,postinst,prerm,postrm}
├── netscope-daemon/               # C++17 / eBPF headless daemon
│   ├── app/netscope/              # netscoped entry point (CLI, strict config, signalfd/eventfd loop)
│   ├── scripts/                   # netscope-config.toml, netscope.dev.toml, netscoped.service, benchmark-soak.sh
│   ├── tests/                     # GoogleTest unit, hardening, IPC, and Phase 4 telemetry/load tests
│   └── src/
│       ├── application/           # NetscopeApplication lifecycle orchestration, health logs & ordered shutdown
│       ├── core/                  # CliOptions, ConfigLoader, RuntimeInfo, BoundedEventQueue (metrics), Logger
│       ├── flow/                  # FlowManager, FlowTable, Flow, thread-safe InterfaceResolver (+ TTL refresh)
│       ├── hostname/              # Passive DNS/TLS SNI parsers, LRU DnsCache, RdnsResolver
│       ├── ipc/                   # WireProtocol (IPC v4), IpcMapper, ReplayBuffer, SO_PEERCRED IpcStreamServer
│       ├── packet_capture/        # eBPF C programs, BPFLoader, HostnameLoader, CaptureRuntime
│       ├── process/               # ProcessManager (/proc identity, UID probing, bounded lineage & cache)
│       ├── processing/            # NetworkCoordinator, ProcessingPipeline, PacketDispatcher, LifecycleScheduler
│       ├── shared/                # Domain events, NetworkEvent, FlowSnapshot, ProcessInfo, query DTOs & interfaces
│       └── storage/               # SQLiteDatabase, SchemaManager (v1→v5), SQLiteQueryProvider, PersistenceService
└── netscope-client/               # Rust workspace
    ├── Cargo.toml
    ├── netscope-core/             # Reusable library (config, IPC v4 client/codec, SQLite v5, tree, rates)
    ├── netscope-tui/              # 4-tab ratatui terminal UI binary crate
    └── netscope-desktop/          # Phase 5 placeholder (React + TypeScript + Tauri 2)
```

---

## Future Scope

- **Cross-Process Desktop UI (Phase 5):** Native Linux desktop interface built with **Tauri 2 (Rust +
  React/TypeScript)** in `netscope-client/netscope-desktop/`, reusing `netscope-core` directly.

---

## License

Developed to explore Linux systems programming, kernel eBPF instrumentation, concurrent C++17 networking architecture, inter-process communication, reliable data storage, and Rust systems/UI development.
