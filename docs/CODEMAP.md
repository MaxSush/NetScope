# NetScope CodeMap

## 1. Layer Hierarchy & Dependency Direction

The NetScope headless daemon architecture consists of the following CMake targets, ordered from foundational layers upward:

*   **core** (`NetScopeCore`)
    *   **Dependencies:** `PUBLIC fmt::fmt`, `PUBLIC spdlog::spdlog`, `PRIVATE tomlplusplus::tomlplusplus`
*   **shared** (`NetScopeShared`)
    *   **Dependencies:** `PUBLIC NetScopeCore`
*   **flow** (`NetScopeFlow`)
    *   **Dependencies:** `PUBLIC NetScopeShared`
*   **hostname** (`NetscopeHostname`)
    *   **Dependencies:** `PUBLIC NetScopeShared`, `PUBLIC NetScopeFlow`
*   **packet_capture** (`NetScopePacketCapture`)
    *   **Dependencies:** `PUBLIC NetScopeShared`, `PUBLIC NetscopeHostname`, `PUBLIC ${LIBBPF_LIBRARIES}` *(depends on `NetScopeBPFPrograms`)*
*   **process** (`NetScopeProcess`)
    *   **Dependencies:** `PUBLIC NetScopeShared`
*   **processing** (`NetScopeProcessor`)
    *   **Dependencies:** `PUBLIC NetScopeShared`
*   **storage** (`NetScopeStorage`)
    *   **Dependencies:** `PRIVATE SQLite::SQLite3`, `PRIVATE NetScopeShared`, `PRIVATE NetscopeHostname`, `PRIVATE NetScopeFlow`
*   **ipc** (`NetScopeIpc`)
    *   **Dependencies:** `PUBLIC NetScopeShared`, `PUBLIC NetScopeCore`, `PUBLIC NetscopeHostname`
*   **application** (`NetScopeApplication`)
    *   **Dependencies:** `PUBLIC NetScopeCore`, `PUBLIC NetScopeProcess`, `PUBLIC NetScopeProcessor`, `PUBLIC NetScopeFlow`, `PUBLIC NetScopePacketCapture`, `PUBLIC NetScopeStorage`, `PUBLIC NetScopeIpc`
*   **app** (`NetScope`, output binary `netscoped`)
    *   **Dependencies:** `PRIVATE NetScopeApplication`, `PRIVATE NetScopeFlow`, `PRIVATE NetScopePacketCapture`, `PRIVATE NetScopeProcess`, `PRIVATE NetScopeProcessor`

> **Note:** Terminal/console UI (`NetScopePresentation`) has been stripped from the C++ daemon. All terminal, TUI, and desktop presentation is implemented externally (in Rust) on top of **SQLite (`v4`)** snapshots and the **Unix Domain Socket binary IPC (`v3`)** stream.

---

## 2. Module Interfaces, Class Contracts, and Method Workings

### Core (`netscope-daemon/src/core`)
*   `Config` / `ConfigLoader`: Loads TOML settings in priority order (`/etc/netscope/config.toml` -> `$XDG_CONFIG_HOME` / `~/.config/netscope/config.toml` -> CLI `--config`), covering database/BPF paths, logging, raw/persistence/IPC bounded queues, timeouts, and retention windows.
*   `Logger`: Thread-safe rotating file logger (`logs/netscope.log`) + `stderr` color sink with configurable level and shutdown flush.
*   `BoundedEventQueue<T>` / `EventQueue<T>`: Thread-safe bounded/unbounded queues supporting `TryPush()`, `Pop()`, `PopBatch()`, `PopFor()`, and drain-on-shutdown (`Shutdown()`).
*   `IOrderedEventSubscriber`: Subscriber interface receiving monotonically sequenced `processing::SequencedEvent` records under `NetworkCoordinator::m_publishMutex`.
*   `DomainEventBus<T>` / `Thread` / `Timer` / `Expected` / `HashUtils`: Base concurrency, timing, hashing, and error-handling primitives.

### Shared (`netscope-daemon/src/shared`)
*   `ProcessInfo`: `{ pid, start_time, end_time, name, exe_path, parent_pid, parent_start_time }`.
    *   `(parent_pid, parent_start_time)` holds the **accepted NetScope hierarchy parent** (`(0, 0)` when root or when lineage stops at an ignored/mismatched/exited boundary — never an unvalidated raw OS PPID).
*   `FlowSnapshot`, `FlowKey`, `FlowStatistics`, `FlowResult`, `ProcessResult`, `NetworkEvent`, `IBpfTracker` (`TrackPid(pid) -> bool`, `UntrackPid(pid)`).
*   `ProcessingContext`: Carries input `NetworkEvent`, `drop` flag, `flow`, `closedFlows`, `process`, and `newlyDiscoveredAncestors` (ordered root -> immediate parent).
*   `DomainEvent`: `std::variant<FlowCreatedEvent, FlowUpdatedEvent, FlowClosedEvent, ProcessDiscoveredEvent, ProcessClosedEvent>`.

### Flow (`netscope-daemon/src/flow`)
*   `Flow`: Accumulates per-direction byte/packet counters (`Update()`), manages `ACTIVE` / `IDLE` / `CLOSED` state transitions (`IsIdle()`, `HasTcpIdleTimeout()`), and exposes immutable `FlowSnapshot`s (`GetSnapshot()`).
*   `FlowTable`: Thread-safe (`std::shared_mutex`) flow table assigning runtime `flow_id`s, upserting packet events, closing flows on connection/process exit, and sweeping expired entries.
*   `FlowManager` (`IContextProcessor`, `ILifecycleProcessor`): Updates `FlowTable` on packet/close/exit events and runs periodic idle/eviction sweeps.

### Hostname (`netscope-daemon/src/hostname`)
*   `DnsCache`: Bounded LRU map associating IP addresses with resolved DNS/SNI hostnames (`Insert()`, `Lookup()`).
*   `RdnsResolver`: Background worker performing reverse DNS (`getnameinfo()`) lookups for unresolved IPs.
*   `DnsResponseParser` / `SniParser`: Parsers extracting hostnames from passive DNS replies and TLS ClientHello SNI extensions.

### Packet Capture (`netscope-daemon/src/packet_capture`)
*   `packet_monitor.bpf.c` / `BPFLoader`: Attaches `fentry`/`fexit` probes (`tcp_sendmsg`, `tcp_recvmsg`, `udp_sendmsg`, `udp_recvmsg`, `tcp_set_state`) and `tp_btf/sched_process_exit`.
    *   Packet probes emit events for **all** eligible sockets regardless of `tracked_pids`.
    *   `tracked_pids` gates kernel `PROCESS_EXIT` emission (`trace_process_exit`) and deletes the kernel entry on exit; `BPFLoader::TrackPid()` returns `bool` and `UntrackPid()` tolerates `-ENOENT`.
*   `HostnameLoader`: Attaches `hostname_capture.bpf.c` TC ingress/egress classifiers to active interfaces for DNS/SNI capture.
*   `CaptureRuntime`: Implements `IBpfTracker` and polls the BPF ring buffer into `BoundedEventQueue<NetworkEvent>`.

### Process (`netscope-daemon/src/process`)
*   `ProcessManager` (`IContextProcessor`, `ILifecycleProcessor`):
    *   **Stat parsing:** `ParseProcessStatLine()` and `ReadProcessStat()` parse `pid`, `ppid` (field 4), and epoch-ms `start_time` (field 22 after `rfind(')')`); `ReadProcessStartTime()` wraps `ReadProcessStat()` for compatibility.
    *   **On-demand bounded `/proc` hierarchy (`ResolveWithLineage()` / `ResolveInternal()`):** Walks immediate OS ancestors up to `kMaxAncestorHops = 8` (up to 9 total nodes: leaf + 8 ancestors) outside `m_mutex`, requiring `!child.exe_path.empty() && child.exe_path == parent.exe_path`, non-ignored process names, monotonic `parent.startTime <= child.start_time`, and a `(pid, start_time)` cycle guard (`visited`).
    *   **PID reuse protection:** Cache reuse checks `state != TERMINATED` **and** exact live `/proc/<ppid>/stat` `startTime` equality (never timestamp inequality alone).
    *   **Lazy BPF tracking (`CachedProcess::trackedInBpf`):** Newly discovered packet-emitting leaves call `TrackPid(pid)` under `m_mutex` and record the `bool` result; zero-socket ancestors are cached (`RUNNING`), persisted, and lifecycle-monitored with `trackedInBpf = false` (calling `TrackPid()` lazily if they later generate packets, or retrying if a previous `TrackPid()` failed). Exits call `UntrackPid()` at most once inside the single transition to `TERMINATED`.
    *   **Lifecycle & Recovery:** `Process(LifecycleContext&)` scans `/proc` outside `m_mutex` before transitioning exited processes (including zero-flow ancestors). `SeedRecoveredProcesses()` re-populates live recovered processes at startup and enables BPF tracking (`trackedInBpf = m_tracker.TrackPid(pid)`).

### Processing (`netscope-daemon/src/processing`)
*   `ProcessingPipeline`: Runs `NetworkEvent`s sequentially through `ProcessManager` and `FlowManager`.
*   `NetworkCoordinator`: Single serialized publication point (`m_publishMutex`, monotonic `m_nextSeq` starting at `1`).
    *   `Coordinate(const ProcessingContext&)` emits `ProcessDiscoveredEvent` for `newlyDiscoveredAncestors` (root -> parent) and `context.process` (when `IsStarted()`) **strictly before** flow events (`FlowCreatedEvent`, `FlowUpdatedEvent`, `FlowClosedEvent`), guaranteeing `ProcessDiscovered(Parent) < ProcessDiscovered(Child) < FlowEvent(Child)`.
    *   `Coordinate(const LifecycleContext&)` publishes lifecycle flow updates/closures and `ProcessClosedEvent`.
*   `PacketDispatcher`: Pops raw events from `BoundedEventQueue<NetworkEvent>` and drives `ProcessingPipeline` + `NetworkCoordinator`.
*   `LifecycleScheduler`: Periodically runs `ILifecycleProcessor`s and publishes lifecycle changes through `NetworkCoordinator`.

### Storage (`netscope-daemon/src/storage`)
*   `SQLiteDatabase` / `Statement`: RAII SQLite3 wrappers using WAL mode, foreign keys, and prepared statements.
*   `SchemaManager` (`CURRENT_DB_SCHEMA_VERSION = 4`): Runs ordered transactional migrations `v1 -> v2 -> v3 -> v4`:
    *   `v4` adds nullable `parent_pid`, `parent_start_time`, and composite index `idx_processes_parent_identity` on `processes`.
*   `ProcessRepository`:
    *   `Upsert()` enforces the paired parent identity invariant (both zero `-> NULL, NULL`, or both non-zero; rejects half-populated pairs) and uses `COALESCE(processes.parent_pid, excluded.parent_pid)` so known parent identity is never lost.
    *   `Find()`, `GetProcessId()`, `GetOpenProcesses()`, and `CloseProcessById()` read/reconcile full hierarchy fields.
*   `PersistenceService` (`IOrderedEventSubscriber`):
    *   Batches queued `SequencedEvent`s, preserves `ProcessDiscoveredEvent` and `ProcessClosedEvent` order across `Optimize()`, persists via `BatchOverlay` rollback-safe transactions updating `app_state('committed_watermark')` atomically, and enforces degraded/overflow watermarks.
    *   `RunRetention()` purges closed flows, rolls up hourly bandwidth to daily tables, and deletes orphaned closed processes **only when** no `flows` rows AND no retained child rows (`child.parent_pid = processes.pid AND child.parent_start_time = processes.start_time`) still reference them.

### IPC (`netscope-daemon/src/ipc`)
*   `WireProtocol` (`PROTOCOL_VERSION = 1`, `IPC_SCHEMA_VERSION = 3`):
    *   Frames: `DAEMON_HELLO` (includes `instance_id`, `protocol_version`, `schema_version`, `daemon_pid`, `uptime_ms`, `current_seq`, `active_flow_count`), `CLIENT_HELLO`, `ACK`, `ERR_VERSION`, `ERR_SEQ_TOO_OLD`, `FLOW_DELTA` (unchanged `(pid, start_time)` layout), `PROCESS_EVENT` (uniform v3 layout for `ProcessChangeType::CREATED = 1` and `CLOSED = 2`: `seq`, `change_type`, `pid`, `start_time`, `end_time`, `parent_pid`, `parent_start_time`, `name`, `exe_path`), `HEARTBEAT`, `RESYNC_REQUIRED`, `SHUTDOWN_FRAME`.
*   `IpcMapper`: Serialize-once adapter translating `SequencedEvent` variants into wire frames (`ProcessDiscoveredEvent` -> `PROCESS_EVENT(CREATED)`, `ProcessClosedEvent` -> `PROCESS_EVENT(CLOSED)`).
*   `ReplayBuffer`: Bounded frame history (`16,384` entries / `4 MiB` max) with dual-bound `from_seq` validation.
*   `IpcStreamServer` / `ClientConnection`: Non-blocking `epoll` UDS server with `m_wakeupPending` coalesced wakeup pipe/eventfd, per-client 64 KiB backpressure eviction, and gap-free replay-to-live handoff.

### Application (`netscope-daemon/src/application`) & Entrypoint (`netscope-daemon/app/netscope`)
*   `NetscopeApplication`: Wires queues, capture, pipeline, lifecycle scheduler, hostname resolver, persistence, and IPC server in headless mode.
    *   `StartupAppState()` writes new `instance_id`, resets `committed_watermark = "0"`, marks prior flows `DAEMON_RESTARTED`, reconciles `GetOpenProcesses()` against live `/proc/<pid>/stat` start times, and seeds surviving processes (including open zero-flow ancestors) into `ProcessManager`.
    *   `Stop()` drains capture -> raw queue -> lifecycle -> IPC -> persistence (`WaitForCompletion`) -> WAL checkpoint -> DB close.
*   `netscope-daemon/app/netscope/main.cpp`: Parses `--config`, initializes logging, blocks `SIGINT`/`SIGTERM` for `signalfd` + `eventfd` unhealthy shutdown monitoring, and runs `NetscopeApplication` headlessly.

---

## 3. Core Event, Hierarchy & Data Pipeline

1. **Kernel to User-Space:** eBPF probes emit `NetworkEvent`s (`PACKET`, `CONNECTION_CLOSED`, `PROCESS_EXITED`) and passive DNS/SNI events into lock-free ring buffers polled into bounded queues.
2. **Lineage Discovery & Attribution:** `PacketDispatcher` pops an event into `ProcessingContext`. `ProcessManager` resolves the leaf process and walks up to 8 same-executable `/proc` parents, returning newly discovered ancestors root -> parent in `context.newlyDiscoveredAncestors`. `FlowManager` updates `FlowTable`.
3. **Serialized Event Fan-Out:** `NetworkCoordinator::Coordinate()` publishes `ProcessDiscoveredEvent` (`root -> parent -> child`) strictly before `FlowCreatedEvent` / `FlowUpdatedEvent` / `FlowClosedEvent` under `m_publishMutex`. Both `PersistenceService` and `IpcStreamServer` receive identical `SequencedEvent` order.
4. **External Client Bootstrap Contract (Rust CLI / TUI / Desktop):**
   - Open one consistent SQLite read transaction to read `processes` (including `parent_pid`, `parent_start_time`), active/open `flows`, bandwidth tables, `app_state('instance_id')`, and `app_state('committed_watermark')`.
   - Connect to UDS, compare SQLite `instance_id` with `DAEMON_HELLO.instance_id`, and send `CLIENT_HELLO(from_seq = watermark)` if matching (or `0` on new instance), falling back to full DB re-snapshot on `ERR_SEQ_TOO_OLD` or `RESYNC_REQUIRED`.
   - Maintain a flat map keyed by `(pid, start_time)` preserving `self_*` vs `subtree_*` statistics separately.

---

## 4. Storage & Persistence Layout (Schema v4)

Configured in `SchemaManager` (`SQLite` WAL mode with `foreign_keys = ON`):

*   **`schema_version`**: `version` (PK), `description`, `applied_at` (`CURRENT_DB_SCHEMA_VERSION = 4`)
*   **`app_state`**: `key` (PK), `value` (`instance_id`, `committed_watermark`, `daemon_pid`, `started_at`)
*   **`processes`**: `process_id` (PK), `pid`, `start_time`, `end_time`, `name`, `exe_path`, `parent_pid` (nullable), `parent_start_time` (nullable)
    *   *Constraint:* `UNIQUE(pid, start_time)`
    *   *Indices:* `idx_processes_pid`, `idx_processes_parent_identity(parent_pid, parent_start_time)`
*   **`flows`**: `flow_id` (PK), `process_id` (FK -> `processes`), `protocol`, `interface_name`, `local_address`, `local_port`, `remote_address`, `remote_port`, `remote_hostname`, `upload_bytes`, `download_bytes`, `upload_packets`, `download_packets`, `first_seen`, `last_seen`, `state`, `close_reason` (including `DAEMON_RESTARTED`)
    *   *Constraint:* `UNIQUE(process_id, protocol, local_address, local_port, remote_address, remote_port)`
    *   *Indices:* `idx_flows_active`, `idx_flows_process_id`, `idx_flows_last_seen`, `idx_flows_closed_time`
*   **`bandwidth_hourly`**: `id` (PK), `process_id` (FK), `hour_timestamp`, `upload_bytes`, `download_bytes`, `flow_count` (`UNIQUE(process_id, hour_timestamp)`, `idx_bandwidth_hourly_time`)
*   **`bandwidth_daily`**: `id` (PK), `process_id` (FK), `day_timestamp`, `upload_bytes`, `download_bytes`, `flow_count` (`UNIQUE(process_id, day_timestamp)`, `idx_bandwidth_daily_time`)
*   **`bandwidth_interface_hourly`**: `id` (PK), `interface_name`, `hour_timestamp`, `tx_bytes`, `rx_bytes`, `tx_packets`, `rx_packets` (`UNIQUE(interface_name, hour_timestamp)`, `idx_bw_iface_hourly_time`)
*   **`bandwidth_interface_daily`**: `id` (PK), `interface_name`, `day_timestamp`, `tx_bytes`, `rx_bytes`, `tx_packets`, `rx_packets` (`UNIQUE(interface_name, day_timestamp)`, `idx_bw_iface_daily_time`)

---

## 5. Boundary Invariants & Rules

To keep unidirectional dependencies clean across CMake targets:

1. **`core`** MUST NOT import any other module.
2. **`shared`** MUST ONLY import `core`.
3. **`flow`**, **`process`**, and **`processing`** MUST ONLY import `shared` (and `core` transitively).
4. **`hostname`** CANNOT import `process`, `processing`, `packet_capture`, `storage`, or `ipc`.
5. **`packet_capture`** CANNOT import `process`, `processing`, `storage`, or `ipc`.
6. **`storage`** CANNOT import `packet_capture`, `process`, `processing`, or `ipc`.
7. **`ipc`** CANNOT import `packet_capture`, `process`, `processing`, or `storage`.

Cross-layer data exchange runs strictly through `shared` models/domain events wired by `application`.
