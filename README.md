# NetScope

> A high-performance Linux network monitoring daemon (`netscoped`) that attributes socket-level traffic, connections, and hostnames to individual processes using **eBPF**, **SQLite**, Unix Domain Socket binary **IPC**, and modern **C++17**.

---

## Overview

NetScope instruments socket traffic and hostname resolution directly inside the Linux kernel via **eBPF**, streams events into user space over lock-free kernel **Ring Buffers**, and coordinates per-process flow attribution through a bounded, multi-threaded C++17 architecture.

`netscoped` runs headlessly as a background daemon—persisting process hierarchies, flow history, and hourly/daily bandwidth rollups to **SQLite (WAL mode, schema v4)** while fanning out ordered live and replayed events over a Unix Domain Socket (**IPC v3**). Terminal, TUI, and desktop presentation are intentionally decoupled from the daemon and implemented externally (e.g., in Rust) on top of SQLite and UDS IPC.

---

## Headless Daemon Preview (`sudo ./netscoped`)

Background daemon logging structured runtime diagnostics to `stderr` and rotating log files (`logs/netscope.log`), maintaining the SQLite WAL database, and serving IPC streams over a Unix Domain Socket.

![NetScope Headless Daemon Running](docs/screenshots/netscope-headless.png)

---

## Key Capabilities

- **Zero-Overhead Kernel Telemetry (eBPF + `libbpf`)**
  - Attaches to `tcp_sendmsg`, `tcp_recvmsg`, `udp_sendmsg`, `udp_recvmsg`, `tcp_set_state`, and `sched_process_exit` (`packet_monitor.bpf.o`) alongside `tc` classifiers for passive DNS & TLS SNI extraction (`hostname_capture.bpf.o`).
  - Tracks kernel ring-buffer drops (`ringbuf_drops` map) and userspace queue overflows explicitly so capture degradation is always visible.
- **Process Identity, Hierarchy & Lifecycle Engine**
  - Resolves processes via `/proc/<pid>/stat` boot-time + ticks (`(pid, start_time)` in epoch milliseconds), preventing PID-reuse misattribution.
  - Discovers same-executable `/proc` ancestor lineage (`parent_pid`, `parent_start_time`, up to 8 ancestor hops) with live start-time validation and lazy eBPF exit tracking for zero-socket ancestors.
  - Manages `ACTIVE`, `IDLE`, and `CLOSED` flow states with TCP/UDP idle timeouts and clean `CAPTURE_STOPPED` closure on shutdown.
- **Durable SQLite Persistence & Crash Recovery**
  - Coalescing transaction batches with an explicit retry state machine (`RETRY_SAME_BATCH`), rollback-safe cache overlays, and atomic `committed_watermark` + `instance_id` persistence.
  - Bounds memory under DB outages with queue overflow protection (`UNHEALTHY` watermark ceiling) and maintains ordered schema migrations (`v1 → v4`), WAL checkpointing, parent-preserving orphan cleanup, and hourly/daily retention rollups.
  - Reconciles prior crashes on startup by closing orphaned active/idle flows (`DAEMON_RESTARTED`), closing exited processes, and reseeding surviving processes (including open zero-flow parents) back into BPF tracking.
- **Serialize-Once Binary IPC Stream (v3)**
  - `epoll`-driven Unix Domain Socket server (`IpcStreamServer`) streaming `PROCESS_EVENT` (`CREATED` / `CLOSED` with parent identity), `FLOW_DELTA`, `HEARTBEAT`, `RESYNC_REQUIRED`, and `SHUTDOWN_FRAME` payloads.
  - Dual-bound `ReplayBuffer` (`from_seq` validation and gap-free replay-to-live handoff) and slow-consumer backpressure protection (64 KiB write buffer cap).
- **Configurable & Observable Runtime**
  - External TOML configuration (`--config`) covering capture queues, flow timeouts, persistence, retention, IPC, and rotating file logging (`logs/netscope.log`).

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
            │                           │     (FlowTable)       │          │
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
  │  • BoundedEventQueue + Batch Optimize() │            │  • BoundedEventQueue      │
  │  • Retry state machine + BatchOverlay   │            │  • IpcMapper (once/event) │
  │  • Atomic committed_watermark + Rollups │            │  • ReplayBuffer (16K/4MB) │
  │  • SchemaManager (v1 → v4) + Retention  │            │  • epoll multi-client I/O │
  └───────────────────┬─────────────────────┘            └─────────────┬─────────────┘
                      ▼                                                ▼
             ┌─────────────────┐                            ┌─────────────────────┐
             │ SQLite DB (WAL) │                            │  Unix Domain Socket │
             │  netscope.db    │                            │    netscope.sock    │
             └────────▲────────┘                            └──────────▲──────────┘
                      │       (Snapshot + Live Delta Consumers)        │
                      └───────────────────────┬────────────────────────┘
                                              │
                              External Rust Clients (CLI / TUI / Desktop UI)

  [Control Loop: netscope-daemon/app/netscope/main.cpp]
  signalfd (SIGINT / SIGTERM) + eventfd (unhealthy escalation) ──► Ordered NetscopeApplication::Stop()
=====================================================================================================
```

---

## Project Evolution & Roadmap

NetScope has been built incrementally from kernel instrumentation to a hardened, production-structured daemon:

| Phase | Milestone | Scope & Highlights | Status |
|---|---|---|---|
| **Phase 0** | **Core Capture & Flow Engine** | Built `packet_monitor` & `hostname_capture` eBPF programs, ring-buffer ingestion, `/proc` PID resolution, `FlowTable` state tracking, and basic console aggregation. | ✅ Complete |
| **Phase 1** | **Ordered Events, SQLite & IPC Daemon** | Introduced `NetworkCoordinator` monotonic sequencing, SQLite WAL persistence with atomic `committed_watermark`, LRU `DnsCache` + `RdnsResolver`, interface bandwidth tracking, and `epoll`-based `IpcStreamServer` + `ReplayBuffer`. | ✅ Complete |
| **Phase 2** | **Daemon Hardening & Crash Recovery** | Unified `BoundedEventQueue`, built `PersistenceService` retry state machine + rollback-safe `BatchOverlay` + `UNHEALTHY` ceiling guard, ordered `v1 → v4` schema migrations (including process hierarchy `(parent_pid, parent_start_time)` + IPC `v3`), epoch-ms PID-reuse resistance, crash recovery (`DAEMON_RESTARTED` + surviving process seeding), clean `CAPTURE_STOPPED` shutdown, `signalfd`/`eventfd` handling, TOML config, and rotating file logging (`logs/netscope.log`). | ✅ Complete |
| **Phase 3** | **External Rust Consumers (CLI / TUI / Desktop Backend)** | Tokio UDS `SocketClient` (IPC `v3`) with exponential-backoff reconnect, `SQLITE_OPEN_FULL_MUTEX` `SnapshotLoader` (`v4` schema) with instance-scoped watermark reconciliation, and terminal/desktop presentation. | ⏳ Next |
| **Phase 4** | **Desktop Dashboard UI (React + TypeScript)** | Zustand store keyed by `(pid, start_time)` & `flow_id`, real-time bandwidth graphs, searchable flow/hostname explorer, connection banner, historical rollups, and system tray. | ⏳ Planned |
| **Phase 5** | **Packaging & System Integration** | `.deb` packaging (`conffiles` for `/etc/netscope/netscope.toml`), `netscope:netscope` least-privilege `systemd` service hardening, and sustained high-rate load tuning. | ⏳ Planned |

---

## Requirements

- **OS:** Linux kernel with BTF / eBPF Ring Buffer support (developed on Ubuntu 24.04 LTS)
- **Toolchain:** C++17 compiler (`g++` / `clang++`), `clang` (BPF target), `cmake` (≥ 3.10), `ninja`
- **Libraries:** `libbpf`, `sqlite3`, `fmt`, `spdlog`, kernel BTF (`vmlinux.h`)

---

## Build & Usage

### Build from Source

```bash
cd netscope-daemon
cmake -G Ninja -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

*(Compiled binaries and BPF objects are emitted to `netscope-daemon/build/app/netscope/`.)*

### Run `netscoped`

Root privileges (or `CAP_BPF`, `CAP_NET_ADMIN`, `CAP_PERFMON`, `CAP_SYS_RESOURCE`) are required to attach kernel eBPF probes:

```bash
# 1. Headless daemon mode (writes SQLite DB, rotating logs/netscope.log, and UDS IPC):
cd netscope-daemon/build/app/netscope
sudo ./netscoped

# 2. Run from netscope-daemon/ using the development TOML configuration:
cd netscope-daemon
sudo ./build/app/netscope/netscoped --config scripts/netscope.dev.toml
```

*(Note: When passing `scripts/netscope.dev.toml` for another build directory such as `out/build/linux-debug`, ensure paths inside the TOML file match your build folder.)*

### Install Artifacts (Optional)

```bash
cmake --install netscope-daemon/build --prefix /usr/local
```

Installs the `netscoped` executable (`bin/netscoped`), compiled eBPF objects (`lib/netscope/*.bpf.o`), and the default configuration template (`share/netscope/netscope.toml.default`).

---

## Project Structure

```
NetScope/
├── docs/                          # Architecture docs, screenshots & Phase 3+ plans
├── netscope-daemon/               # C++17 / eBPF headless daemon
│   ├── app/netscope/              # netscoped entry point (CLI flags, signalfd/eventfd control loop)
│   ├── scripts/                   # Configuration templates & service assets (netscope.toml, netscope.dev.toml, netscoped.service, postinst.sh)
│   └── src/
│       ├── application/           # NetscopeApplication orchestration & ordered shutdown
│       ├── core/                  # Config/ConfigLoader, BoundedEventQueue, rotating Logger, ByteFormatter, time
│       ├── flow/                  # FlowManager, FlowTable, Flow model & hashing
│       ├── hostname/              # Passive DNS/TLS SNI parsers, LRU DnsCache, RdnsResolver
│       ├── ipc/                   # WireProtocol (IPC v3), IpcMapper, ReplayBuffer, epoll IpcStreamServer
│       ├── packet_capture/        # eBPF C programs, BPFLoader, HostnameLoader, CaptureRuntime
│       ├── process/               # ProcessManager (/proc identity, bounded lineage & cache)
│       ├── processing/            # NetworkCoordinator, ProcessingPipeline, PacketDispatcher, LifecycleScheduler
│       ├── shared/                # Domain events, NetworkEvent, FlowSnapshot, ProcessInfo, interface traits
│       └── storage/               # SQLiteDatabase, SchemaManager (v1→v4), repositories, PersistenceService
└── netscope-client/               # (Phase 3+) Rust workspace: netscope-core, netscope-tui, netscope-desktop
```

---

## Future Scope

- **Cross-Process Desktop UI (Phase 3 & 4):** Native Linux desktop interface built with **Tauri 2 (Rust + React/TypeScript)** combining historical SQLite queries with live zero-gap UDS delta streaming.
- **Interactive Analytics & Filtering:** Per-process bandwidth time-series charts, hostname/IP/port flow search, protocol breakdown, and exportable reports.
- **Production Linux Packaging (Phase 5):** `.deb` package with dedicated `netscope:netscope` unprivileged user/group, ambient capability-scoped `systemd` unit, `conffiles` management, and high-throughput benchmarking.

---

## License

Developed to explore Linux systems programming, kernel eBPF instrumentation, concurrent C++17 networking architecture, inter-process communication, and reliable data storage.
