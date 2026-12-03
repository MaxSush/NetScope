# NetScope

> A high-performance Linux network monitoring daemon (`netscoped`) that attributes socket-level traffic, connections, and hostnames to individual processes using **eBPF**, **SQLite**, Unix Domain Socket binary **IPC**, and modern **C++17**.

---

## Overview

NetScope instruments socket traffic and hostname resolution directly inside the Linux kernel via **eBPF**, streams events into user space over lock-free kernel **Ring Buffers**, and coordinates per-process flow attribution through a bounded, multi-threaded C++17 architecture.

`netscoped` runs headlessly by default as a background daemon—persisting flow history and hourly/daily bandwidth rollups to **SQLite (WAL mode)** while fanning out ordered live and replayed events to external consumers over a Unix Domain Socket. For standalone terminal inspection without a graphical client, NetScope also ships an optional **NetScope Lite** live console view via `--console`.

---

## Live Previews

### 1. NetScope Lite Console Mode (`sudo ./netscoped --console`)

Interactive alternate-screen terminal view displaying live upload/download rates (`UP/s`, `DOWN/s`), resolved interfaces (`wlan0`, `eth0`, `lo`), capture/persistence/IPC health status, and top active flows with DNS/SNI hostnames.

> **[Image Placeholder — Upload Live Console Terminal Screenshot Here]**
> ```markdown
> ![NetScope Lite Console Output](docs/screenshots/netscoped-console.png)
> ```

---

### 2. Headless Daemon Mode (`sudo ./netscoped`)

Default background mode without terminal UI — logs structured runtime diagnostics to `stderr` and rotating log files (`logs/netscope.log`), maintains the SQLite WAL database, and serves IPC streams over Unix Domain Socket.

> **[Image Placeholder — Upload Headless Daemon Screenshot Here]**
> ```markdown
> ![NetScope Headless Daemon Running](docs/screenshots/netscoped-headless.png)
> ```

---

## Key Capabilities

- **Zero-Overhead Kernel Telemetry (eBPF + `libbpf`)**
  - Attaches to `tcp_sendmsg`, `tcp_recvmsg`, `udp_sendmsg`, `udp_recvmsg`, `tcp_set_state`, and `sched_process_exit` (`packet_monitor.bpf.o`) alongside `tc` classifiers for passive DNS & TLS SNI extraction (`hostname_capture.bpf.o`).
  - Tracks kernel ring-buffer drops (`ringbuf_drops` map) and userspace queue overflows explicitly so capture degradation is always visible.
- **Process Identity & Lifecycle Engine**
  - Resolves processes via `/proc/<pid>/stat` boot-time + ticks (`(pid, start_time)` in epoch milliseconds), preventing PID-reuse misattribution.
  - Manages `ACTIVE`, `IDLE`, and `CLOSED` flow states with TCP/UDP idle timeouts and clean `CAPTURE_STOPPED` closure on shutdown.
- **Durable SQLite Persistence & Crash Recovery**
  - Coalescing transaction batches with an explicit retry state machine (`RETRY_SAME_BATCH`), rollback-safe cache overlays, and atomic `committed_watermark` + `instance_id` persistence.
  - Bounds memory under DB outages with queue overflow protection (`UNHEALTHY` watermark ceiling) and maintains ordered schema migrations (`v1 → v3`), WAL checkpointing, and hourly/daily retention rollups.
  - Reconciles prior crashes on startup by closing orphaned active/idle flows (`DAEMON_RESTARTED`), closing exited processes, and reseeding surviving processes back into BPF tracking.
- **Serialize-Once Binary IPC Stream**
  - `epoll`-driven Unix Domain Socket server (`IpcStreamServer`) streaming `FLOW_DELTA`, `PROCESS_EVENT`, `HEARTBEAT`, `RESYNC_REQUIRED`, and `SHUTDOWN_FRAME` payloads.
  - Dual-bound `ReplayBuffer` (`from_seq` validation and gap-free replay-to-live handoff) and slow-consumer backpressure protection (64 KiB write buffer cap).
- **Optional NetScope Lite Terminal Dashboard (`--console`)**
  - Disabled by default (`[display] enabled = false`); opt in via `--console`.
  - Computes real-time per-process throughput deltas, resolves network interface names via `if_indextoname`, and quiets `stderr` info chatter while preserving full logs on disk.
- **Configurable & Observable Runtime**
  - External TOML configuration (`--config`) covering capture queues, flow timeouts, persistence, retention, IPC, display, and rotating file logging (`logs/netscope.log`).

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
  │  • SchemaManager (v1 → v3) + Retention  │            │  • epoll multi-client I/O │
  └───────────────────┬─────────────────────┘            └─────────────┬─────────────┘
                      ▼                                                ▼
             ┌─────────────────┐                            ┌─────────────────────┐
             │ SQLite DB (WAL) │                            │  Unix Domain Socket │
             │  netscope.db    │                            │    netscope.sock    │
             └────────▲────────┘                            └──────────▲──────────┘
                      │       (Snapshot + Live Delta Consumers)        │
                      └───────────────────────┬────────────────────────┘
                                              │
                                    Future Tauri Desktop App
                                 (Rust Backend + React UI)

  [Optional --console]
  FlowManager::GetSnapshot() + ProcessAggregator (read-only TryGetCached) + DnsCache
         └──► ConsoleReporter (NetScope Lite: rates, if_indextoname, status bar, active flows)

  [Control Loop: app/netscope/main.cpp]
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
| **Phase 2** | **Daemon Hardening & Crash Recovery** | Unified `BoundedEventQueue`, built `PersistenceService` retry state machine + rollback-safe `BatchOverlay` + `UNHEALTHY` ceiling guard, ordered `v1 → v3` schema migrations, epoch-ms PID-reuse resistance, crash recovery (`DAEMON_RESTARTED` + surviving process seeding), clean `CAPTURE_STOPPED` shutdown, `signalfd`/`eventfd` handling, TOML config, and rotating file logging (`logs/netscope.log`). | ✅ Complete |
| **Phase 2.5** | **Optional NetScope Lite Console Mode** | Refined `ConsoleReporter` into an opt-in (`--console`) flicker-free terminal monitor with live ↑/↓ delta rates, resolved interface names, health telemetry bar, active flow hostnames, and log isolation. | ✅ Complete |
| **Phase 3** | **Tauri Desktop Foundation (Rust Backend)** | Tokio UDS `SocketClient` with exponential-backoff reconnect, `SQLITE_OPEN_FULL_MUTEX` `SnapshotLoader` with instance-scoped watermark reconciliation, and batched WebKitGTK `EventBridge`. | ⏳ Next |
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
cmake -G Ninja -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

*(Compiled binaries and BPF objects are emitted to `build/app/netscope/`.)*

### Run `netscoped`

Root privileges (or `CAP_BPF`, `CAP_NET_ADMIN`, `CAP_PERFMON`, `CAP_SYS_RESOURCE`) are required to attach kernel eBPF probes:

```bash
# 1. Headless daemon mode (writes SQLite DB, rotating logs/netscope.log, and UDS IPC):
cd build/app/netscope
sudo ./netscoped

# 2. Optional NetScope Lite terminal dashboard:
sudo ./netscoped --console

# 3. Run from repository root using the development TOML configuration:
sudo ./build/app/netscope/netscoped --config scripts/netscope.dev.toml --console
```

*(Note: When passing `scripts/netscope.dev.toml` for another build directory such as `out/build/linux-debug`, ensure paths inside the TOML file match your build folder.)*

### Install Artifacts (Optional)

```bash
cmake --install build --prefix /usr/local
```

Installs the `netscoped` executable (`bin/netscoped`), compiled eBPF objects (`lib/netscope/*.bpf.o`), and the default configuration template (`share/netscope/netscope.toml.default`).

---

## Project Structure

```
NetScope/
├── app/netscope/              # netscoped entry point (CLI flags, signalfd/eventfd control loop)
├── scripts/                   # Configuration templates & service assets (netscope.toml, netscope.dev.toml, netscoped.service, postinst.sh)
└── src/
    ├── application/           # NetscopeApplication orchestration & ordered shutdown
    ├── core/                  # Config/ConfigLoader, BoundedEventQueue, rotating Logger, ByteFormatter, time
    ├── flow/                  # FlowManager, FlowTable, Flow model & hashing
    ├── hostname/              # Passive DNS/TLS SNI parsers, LRU DnsCache, RdnsResolver
    ├── ipc/                   # WireProtocol, IpcMapper, ReplayBuffer, epoll IpcStreamServer
    ├── packet_capture/        # eBPF C programs, BPFLoader, HostnameLoader, CaptureRuntime
    ├── presentation/          # Read-only ProcessAggregator & optional ConsoleReporter (NetScope Lite)
    ├── process/               # ProcessManager (/proc identity & cache)
    ├── processing/            # NetworkCoordinator, ProcessingPipeline, PacketDispatcher, LifecycleScheduler
    ├── shared/                # Domain events, NetworkEvent, FlowSnapshot, ProcessInfo, interface traits
    └── storage/               # SQLiteDatabase, SchemaManager (v1→v3), repositories, PersistenceService
```

---

## Future Scope

- **Cross-Process Desktop UI (Phase 3 & 4):** Native Linux desktop interface built with **Tauri 2 (Rust + React/TypeScript)** combining historical SQLite queries with live zero-gap UDS delta streaming.
- **Interactive Analytics & Filtering:** Per-process bandwidth time-series charts, hostname/IP/port flow search, protocol breakdown, and exportable reports.
- **Production Linux Packaging (Phase 5):** `.deb` package with dedicated `netscope:netscope` unprivileged user/group, ambient capability-scoped `systemd` unit, `conffiles` management, and high-throughput benchmarking.

---

## License

Developed to explore Linux systems programming, kernel eBPF instrumentation, concurrent C++17 networking architecture, inter-process communication, and reliable data storage.
