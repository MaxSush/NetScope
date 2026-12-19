# NetScope CodeMap

## 1. Layer Hierarchy & Dependency Direction

The NetScope C++17 daemon (`netscope-daemon/`) consists of the following CMake targets, ordered from foundational layers upward:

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

> **Note:** Terminal presentation lives externally in the `netscope-client/` Rust workspace (`netscope-core` +
> `netscope-tui`, with `netscope-desktop` planned as a future desktop client) on top of **SQLite (`v5`)**, **UDS binary
> IPC (`v4`)** with
> daemon-enforced `SO_PEERCRED` per-user isolation, and **`runtime.toml`** discovery.

---

## 2. Daemon Module Interfaces, Class Contracts & Workings (`netscope-daemon/`)

### Core (`netscope-daemon/src/core`)

* `Config` / `ConfigLoader` / `CliOptions`: Parses CLI flags (`ParseDaemonCliArgs()` for `--help`, `--version`,
  `--config`), loads TOML settings in priority order (`/etc/netscope/netscope-config.toml` -> `$XDG_CONFIG_HOME` /
  `~/.config/netscope/netscope-config.toml` -> `--config`) via `LoadStrict()` (fail-fast on invalid/missing overrides),
  and configures `health_log_interval_secs`, queues, timeouts, and retention windows.
*   `RuntimeInfo` (`RuntimeInfo.h/.cpp`): Provides `NormalizeAbsolutePath()` and atomic `WriteRuntimeInfo()` (written with `O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC` + `rename`, `chmod 0644`) to `/run/netscope/runtime.toml`, falling back only to user-private XDG directories (`$XDG_RUNTIME_DIR/netscope/runtime.toml`, then `$XDG_STATE_HOME` / `~/.local/state/netscope/runtime.toml`)—never `/tmp`. Stores `instance_id` as a string because TOML integers are signed 64-bit.
*   `Logger`: Thread-safe rotating file logger (`logs/netscope.log`) + `stderr` color sink with configurable level and shutdown flush.
* `BoundedEventQueue<T>` / `EventQueue<T>`: Thread-safe bounded/unbounded queues supporting `TryPush()`, `Pop()`,
  `PopBatch()`, `PopFor()`, drain-on-shutdown (`Shutdown()`), and `QueueMetrics` (`GetMetrics()`, `HighWatermark()`,
  `TotalPushed()`, `TotalDropped()`).
*   `IOrderedEventSubscriber`: Subscriber interface receiving monotonically sequenced `processing::SequencedEvent` records under `NetworkCoordinator::m_publishMutex`.
*   `DomainEventBus<T>` / `Thread` / `Timer` / `Expected` / `HashUtils`: Base concurrency, timing, hashing, and error-handling primitives.

### Shared (`netscope-daemon/src/shared`)
*   `ProcessInfo`: `{ pid, start_time, end_time, name, exe_path, parent_pid, parent_start_time, uid }`.
    *   `(parent_pid, parent_start_time)` holds the **accepted NetScope hierarchy parent** (`(0, 0)` when root or when lineage stops at an ignored/mismatched/exited boundary — never an unvalidated raw OS PPID).
    *   `uid` (`std::optional<uint32_t>`) holds the first-observed `/proc/<pid>` owner `st_uid`; `std::nullopt` indicates unknown ownership (fails closed to admin-only visibility, never coerced to `0`).
*   `query::ITelemetryQueryProvider` (`query/ITelemetryQueryProvider.h`): Abstract read-only query interface + storage-agnostic DTOs (`SnapshotData`, `HistoryQuery`, `HistoryData`, `PersistedFlowRecord`, `ProcessBandwidthRecord`, `InterfaceBandwidthRecord`) enabling `NetScopeIpc` to request UID-scoped DB snapshots and history without importing `NetScopeStorage`.
*   `FlowSnapshot` (includes `process_start_time` and `uid` alongside `flow_id`), `FlowKey`, `FlowStatistics`, `FlowResult`, `ProcessResult`, `NetworkEvent`, `IBpfTracker` (`TrackPid(pid) -> bool`, `UntrackPid(pid)`).
*   `ProcessingContext`: Carries input `NetworkEvent`, `drop` flag, `flow`, `closedFlows`, `process`, and `newlyDiscoveredAncestors` (ordered root -> immediate parent).
*   `DomainEvent`: `std::variant<FlowCreatedEvent, FlowUpdatedEvent, FlowClosedEvent, ProcessDiscoveredEvent, ProcessClosedEvent>`.

### Flow (`netscope-daemon/src/flow`)

* `InterfaceResolver` (`net/InterfaceResolver.{h,cpp}`): Thread-safe (`std::mutex`) mapping of
  `ifindex -> interface name` (`if_indextoname` cache) and missing `ifindex == 0` route resolution via
  `ResolveRoute(destination)` (`SOCK_DGRAM | SOCK_CLOEXEC` kernel `connect()` + `getsockname()` + `getifaddrs()`,
  handling `IN6_IS_ADDR_V4MAPPED`, guarding `0.0.0.0`/`::`, never caching `0` failures permanently, bounding
  `m_routeCache` at `8192` entries, and invalidating stale caches via `30s` TTL `RefreshIfExpired()` invoked from
  `FlowManager::Process(LifecycleContext&)`). Also supports injectable `RouteProbeFn` and `ClockFn` for deterministic
  tests.
*   `Flow`: Accumulates per-direction byte/packet counters (`Update()`), manages `ACTIVE` / `IDLE` / `CLOSED` transitions (`IsIdle()`, `HasTcpIdleTimeout()`, `HasUdpIdleTimeout()`), exposes `IfIndex()` / `SetIfIndex()`, and builds immutable `FlowSnapshot`s (`GetSnapshot()`).
*   `FlowTable`: Thread-safe (`std::shared_mutex`) flow table assigning runtime `flow_id`s, resolving `ifindex == 0` upstream on first packet via `ResolveRoute()`, updating existing flows without re-querying routes once `ifindex != 0`, closing flows, and sweeping expired entries.
*   `FlowManager` (`IContextProcessor`, `ILifecycleProcessor`): Owns `FlowTable` + `InterfaceResolver` so resolved `ifindex` values propagate immediately into both live IPC and persistence.

### Hostname (`netscope-daemon/src/hostname`)
*   `DnsCache`: Bounded LRU map associating IP addresses with resolved DNS/SNI hostnames (`Insert()`, `Lookup()`).
*   `RdnsResolver`: Background worker performing reverse DNS (`getnameinfo()`) lookups for unresolved IPs.
*   `DnsResponseParser` / `SniParser`: Parsers extracting hostnames from passive DNS replies and TLS ClientHello SNI extensions.

### Packet Capture (`netscope-daemon/src/packet_capture`)

* `packet_monitor.bpf.c` / `BPFLoader`: Attaches `fentry`/`fexit` probes (`tcp_sendmsg`, `tcp_recvmsg`, `udp_sendmsg`,
  `udp_recvmsg`, `udpv6_sendmsg`, `udpv6_recvmsg`, `tcp_set_state`) and `tp_btf/sched_process_exit`, including safe
  `msg->msg_name` destination fallback for unconnected IPv4/IPv6 UDP sends and IPv6 loopback (`::1` /
  `::ffff:127.0.0.0/8`) filtering.
    *   `read_sk_ifindex()` reads `sk->sk_dst_cache->dev->ifindex` and falls back to `sk->__sk_common.skc_bound_dev_if`.
    *   Packet probes emit events for **all** eligible sockets regardless of `tracked_pids`; `tracked_pids` gates `PROCESS_EXIT` emission (`trace_process_exit`).
*   `HostnameLoader`: Attaches `hostname_capture.bpf.c` TC ingress/egress classifiers to active non-virtual interfaces for DNS/SNI capture (`LOG_INFO("TC attached to ...")`).
*   `CaptureRuntime`: Implements `IBpfTracker` and polls the BPF ring buffer into `BoundedEventQueue<NetworkEvent>`.

### Process (`netscope-daemon/src/process`)
*   `ProcessManager` (`IContextProcessor`, `ILifecycleProcessor`):
    *   **Stat & UID probing:** `ParseProcessStatLine()` and `ReadProcessStat()` parse `pid`, `ppid` (field 4), and epoch-ms `start_time` (field 22 after `rfind(')')`); `ReadProcessUid()` reads `/proc/<pid>` `st_uid` (`std::optional<uint32_t>`, also injectable via `ProcProbe::readUid` for tests). Failed reads stay `std::nullopt`.
    *   **On-demand bounded `/proc` hierarchy (`ResolveWithLineage()` / `ResolveInternal()`):** Walks immediate OS ancestors up to `kMaxAncestorHops = 8` outside `m_mutex`, requiring `!child.exe_path.empty() && child.exe_path == parent.exe_path`, non-ignored names, monotonic `parent.startTime <= child.start_time`, and a `(pid, start_time)` cycle guard.
    *   **PID reuse protection & lazy BPF tracking:** Validates live `/proc/<pid>/stat` `startTime`; zero-socket ancestors are cached/persisted with `trackedInBpf = false` until they emit packets. `SeedRecoveredProcesses()` re-populates live surviving processes at startup.

### Processing (`netscope-daemon/src/processing`)
*   `ProcessingPipeline`: Runs `NetworkEvent`s sequentially through `ProcessManager` and `FlowManager`.
*   `NetworkCoordinator`: Single serialized publication point (`m_publishMutex`, monotonic `m_nextSeq >= 1`), guaranteeing `ProcessDiscovered(Parent) < ProcessDiscovered(Child) < FlowEvent(Child)`.
*   `PacketDispatcher`: Pops raw events from `BoundedEventQueue<NetworkEvent>` and drives `ProcessingPipeline`.
*   `LifecycleScheduler`: Periodically runs `ILifecycleProcessor`s and publishes lifecycle changes through `NetworkCoordinator`.

### Storage (`netscope-daemon/src/storage`)
*   `SQLiteDatabase` / `Statement`: RAII SQLite3 wrappers using WAL mode, foreign keys, and prepared statements (`OpenReadOnly()` configures `SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX`, `busy_timeout = 5000`, `PRAGMA query_only = ON`).
*   `SchemaManager` (`CURRENT_DB_SCHEMA_VERSION = 5`): Runs ordered transactional migrations `v1 -> v2 -> v3 -> v4 -> v5` (`processes.uid INTEGER` nullable + `idx_processes_uid`).
*   `ProcessRepository`, `FlowRepository`, `AppStateRepository`: Enforce paired parent identity invariants, bind/validate `uid` as 64-bit signed SQLite integers (preserving known UIDs with `COALESCE`), and reconcile stale processes/flows on startup.
*   `SQLiteQueryProvider` (`query::ITelemetryQueryProvider`): Owns a dedicated read-only WAL SQLite connection to serve consistent `QuerySnapshot` (`BEGIN DEFERRED` closed before return, cross-UID parents nulled in SQL, `kMaxSnapshotRows = 50,000`) and `QueryHistory` (omits host-wide interface rollups when `uidFilter` is set).
*   `BandwidthRepository` & `InterfaceBandwidthRepository`: Expose both `AccumulateHourly()` and `AccumulateDaily()` (sharing a unified `AccumulateBucket()` helper) plus idempotent `RollUpDaily()` and `Purge*()`.
*   `PersistenceService` (`IOrderedEventSubscriber`):
    *   Batches queued `SequencedEvent`s, persists via `BatchOverlay` rollback-safe transactions updating `app_state('committed_watermark')`, and accumulates both hourly and daily process/interface buckets live on every persisted batch (keeping `InterfaceResolver` safety fallback).
    *   `RunRetention()` purges closed flows, reconciles both `yesterdayStart` and `todayStart` (`hourlyRetentionDays >= 1`) daily rollups idempotently from hourly rows, and deletes orphaned closed processes only when unreferenced by `flows` and retained child rows.
    * Exposes `GetMetrics()` (`PersistenceMetrics`: queue watermark/drops, committed batches, raw vs coalesced event
      counts, batch retries, retention runs/failures).

### IPC (`netscope-daemon/src/ipc`)
*   `WireProtocol` (`PROTOCOL_VERSION = 1`, `IPC_SCHEMA_VERSION = 4`):
    *   Frames: `DAEMON_HELLO` (41B payload including `is_admin`, `client_uid`, scoped `active_flow_count`), `CLIENT_HELLO`, `ACK` (includes `replay_end_seq` global window watermark), `ERR_VERSION`, `ERR_SEQ_TOO_OLD`, `FLOW_DELTA` (includes `process_start_time` + `uid_known`/`uid` on all change types and resolved `ifindex`), `PROCESS_EVENT` (includes `uid_known`/`uid`, cross-UID parent redaction for non-admin), `HEARTBEAT` (`m_processedSeq`), `RESYNC_REQUIRED`, `SNAPSHOT_REQ`/`SNAPSHOT_RESP`, `HISTORY_REQ`/`HISTORY_RESP` (`RPC_CHUNK_SOFT_LIMIT = 32 KiB`, `MAX_PENDING_RPC_BYTES = 16 MiB`), `RPC_ERROR`, `SHUTDOWN_FRAME`.
*   `IpcMapper`: Adapter translating `SequencedEvent` variants and `query::SnapshotData` / `query::HistoryData` DTOs into bounded wire frames.
*   `ReplayBuffer`: Bounded frame history (`16,384` entries / `4 MiB` max) storing UID attribution + optional redacted process frame variant per entry for fast per-client filtering and dual-bound `from_seq` validation.
* `IpcStreamServer` / `ClientConnection`: Non-blocking `epoll` UDS server (`0666` socket, `0755` dir,
  `MAX_CLIENTS = 64`, `MAX_CLIENTS_PER_UID = 16`), authenticates connections with `SO_PEERCRED` (`uid == 0` admin,
  non-root strictly isolated to `cred.uid`, fails closed on `uid == nullopt`), tracks `flow_id -> {startTime, uid}`
  (rebuilding from `FlowManager::GetSnapshot()` after queue overflow), paces chunked `SNAPSHOT_RESP`/`HISTORY_RESP`
  replies off a single bounded RPC worker thread via `EPOLLOUT`, enforces `2 MiB` live / `16 MiB` RPC slow-client
  backpressure limits, and exposes `GetMetrics()` (`IpcServerMetrics`: queue watermarks, processed events, overflow
  episodes, slow-client disconnects).

### Application (`netscope-daemon/src/application`) & Entrypoint (`netscope-daemon/app/netscope`)

* `NetscopeApplication`: Wires queues, capture, pipeline, lifecycle scheduler, hostname resolver, persistence,
  `SQLiteQueryProvider`, and IPC server; writes `RuntimeInfo` on `Start()`, emits periodic/shutdown `Health summary`
  diagnostics (`GetHealthSnapshot()`, capturing kernel/userspace drops before BPF unload), removes `runtime.toml` on
  clean `Stop()`, and drains capture -> raw queue -> lifecycle -> IPC (closing `m_queryProvider` after
  `m_ipcThread.join()`) -> persistence -> WAL checkpoint -> DB close.
* `netscope-daemon/app/netscope/main.cpp`: Handles `ParseDaemonCliArgs` (`--help`, `--version`, `--config`) and
  `ConfigLoader::LoadStrict`, normalizes `database_path`/`socket_path`/`log_file` to absolute paths before
  `Config::Initialize`, logs startup paths (`Database=`, `BPF=`, `HostnameBPF=`, `Log=`), and runs the `signalfd` +
  `eventfd` loop.

---

## 3. Core Event, Hierarchy & Data Pipeline

1. **Kernel to User-Space:** eBPF probes emit `NetworkEvent`s (`PACKET`, `CONNECTION_CLOSED`, `PROCESS_EXITED`) and passive DNS/SNI events into lock-free ring buffers polled into bounded queues.
2. **Lineage Discovery & Route Resolution:** `PacketDispatcher` pops an event into `ProcessingContext`. `ProcessManager` resolves the leaf process and up to 8 same-executable `/proc` parents; `FlowManager` updates `FlowTable` and resolves missing `ifindex == 0` routes once via `InterfaceResolver`.
3. **Serialized Event Fan-Out:** `NetworkCoordinator::Coordinate()` publishes `ProcessDiscoveredEvent` (`root -> parent -> child`) strictly before flow events under `m_publishMutex` to both `PersistenceService` and `IpcStreamServer`.
4. **External Client Bootstrap Contract (Rust CLI / TUI / Desktop):**
   - Discover active `socket_path` and `database_path` from `runtime.toml` (`/run/netscope/runtime.toml` or XDG fallbacks, falling back to `netscope-config.toml`).
   - Connect to UDS, read `DAEMON_HELLO` (learning `is_admin`, `client_uid`, `instance_id`), bootstrap from SQLite if readable as root or via `SNAPSHOT_REQ`/`SNAPSHOT_RESP` over UDS IPC (always used by non-root users since `/var/lib/netscope` is `0700`), and send `CLIENT_HELLO(from_seq = watermark)`.
   - Advance global cursor via `ACK.replay_end_seq` (handling filtered replay windows cleanly) and live `HEARTBEAT.current_seq`; recover from `ERR_SEQ_TOO_OLD` / `RESYNC_REQUIRED` via `SNAPSHOT_REQ`; query `[4] History` over bidirectional `HISTORY_REQ`/`HISTORY_RESP`.

---

## 4. Storage & Persistence Layout (Schema v5)

Configured in `SchemaManager` (`SQLite` WAL mode with `foreign_keys = ON`):

*   **`schema_version`**: `version` (PK), `description`, `applied_at` (`CURRENT_DB_SCHEMA_VERSION = 5`)
*   **`app_state`**: `key` (PK), `value` (`instance_id`, `committed_watermark`, `daemon_pid`, `started_at`)
*   **`processes`**: `process_id` (PK), `pid`, `start_time`, `end_time`, `name`, `exe_path`, `parent_pid` (nullable), `parent_start_time` (nullable), `uid` (nullable `INTEGER`) (`UNIQUE(pid, start_time)`, `idx_processes_pid`, `idx_processes_parent_identity`, `idx_processes_uid`)
*   **`flows`**: `flow_id` (PK), `process_id` (FK -> `processes`), `protocol`, `interface_name`, `local_address`, `local_port`, `remote_address`, `remote_port`, `remote_hostname`, `upload_bytes`, `download_bytes`, `upload_packets`, `download_packets`, `first_seen`, `last_seen`, `state`, `close_reason` (`UNIQUE(process_id, protocol, local_address, local_port, remote_address, remote_port)`)
*   **`bandwidth_hourly` / `bandwidth_daily`**: `id` (PK), `process_id` (FK), `hour_timestamp` / `day_timestamp`, `upload_bytes`, `download_bytes`, `flow_count`
*   **`bandwidth_interface_hourly` / `bandwidth_interface_daily`**: `id` (PK), `interface_name`, `hour_timestamp` / `day_timestamp`, `tx_bytes`, `rx_bytes`, `tx_packets`, `rx_packets`

---

## 5. Daemon Boundary Invariants & Rules

To keep unidirectional dependencies clean across CMake targets:

1. **`core`** MUST NOT import any other module.
2. **`shared`** MUST ONLY import `core`.
3. **`flow`**, **`process`**, and **`processing`** MUST ONLY import `shared` (and `core` transitively).
4. **`hostname`** CANNOT import `process`, `processing`, `packet_capture`, `storage`, or `ipc`.
5. **`packet_capture`** CANNOT import `process`, `processing`, `storage`, or `ipc`.
6. **`storage`** CANNOT import `packet_capture`, `process`, `processing`, or `ipc`.
7. **`ipc`** CANNOT import `packet_capture`, `process`, `processing`, or `storage`.

---

## 6. Rust Client Architecture (`netscope-client/`)

### `netscope-core` (`netscope-client/netscope-core/src/`)
Pure reusable domain, IPC, storage, and state crate (`never` imports `ratatui`, `crossterm`, or `tauri`):
*   `lib.rs`, `error.rs` (`CoreError`, `CodecError`, `StorageError`, `ConfigError`, `IpcError`), `format.rs` (`format_bytes`, `format_rate`, `format_duration_ms`, `format_timestamp_utc`, `truncate_ellipsis`)
*   `config.rs`: `ClientConfig::discover()` reading `/run/netscope/runtime.toml` / `$XDG_RUNTIME_DIR/netscope/runtime.toml` / `$XDG_STATE_HOME` (`~/.local/state/netscope/runtime.toml`) preferring live sockets then newest mtime, falling back to `/etc/netscope/netscope-config.toml` -> `~/.config/netscope/netscope-config.toml`; `ClientConfig::default_log_file_path()` for `~/.local/state/netscope/netscope-tui.log`
*   `model/` (`process.rs`, `flow.rs`, `daemon.rs`): Domain structs/enums (`ProcessInfo`/`FlowRecord`/`ProcessBandwidthRollup` carrying `uid: Option<u32>`, `DaemonStatus` carrying `is_admin`/`client_uid`, `HistoryQuery`/`HistoryBundle`), `CanonicalFlowKey`, and `FlowRecord::cmp_live_priority()` (`ACTIVE -> IDLE -> CLOSED`, then total bytes desc)
*   `ipc/` (`mod.rs`, `frame.rs`, `codec.rs`, `client.rs`): Binary IPC v4 frame definitions (including chunked `SNAPSHOT_REQ`/`SNAPSHOT_RESP`, `HISTORY_REQ`/`HISTORY_RESP`, `RPC_ERROR`), bounds-checked `FrameReader`/`FrameWriter`, async Tokio UDS `IpcClient` (`run_with_commands`, `IpcCommand::FetchHistory`) with `SNAPSHOT_REQ` bootstrap/resync fallback when DB is unavailable or `PermissionDenied`
*   `storage/` (`mod.rs`, `snapshot.rs`, `history.rs`): Read-only WAL `DatabaseReader` (`File::open` probe separating `DatabaseNotFound` vs `PermissionDenied` before `SQLITE_OPEN_READ_ONLY | SQLITE_OPEN_FULLMUTEX`), v5 snapshot & history queries with optional `uid_filter` isolation and cross-UID parent redaction
*   `net/` (`iface.rs`, `user.rs`): Linux `if_indextoname` FFI resolver and `current_euid()` / `getpwuid_r` session scope formatters (`System (root/admin)` vs `User (<name>/<uid>)`)
*   `state/` (`events.rs`, `store.rs`, `tree.rs`, `rates.rs`): `NetscopeState` reconciling snapshots with IPC deltas, `ProcessTree` (`self_*` vs aggregated `subtree_*` stats & cycle guard), and monotonic `RateTracker` + 60s `VecDeque` sparklines

### `netscope-tui` (`netscope-client/netscope-tui/src/`)
Thin reactive terminal monitor layered over `netscope-core`:
*   `cli.rs`: Minimal flags (`--refresh-ms`, `--offline`, `--dump-db`)
*   `main.rs`: Auto-discovers config/runtime paths, surfaces explicit `sudo` hint if `--offline`/`--dump-db` hits `StorageError::PermissionDenied`, runs live history via `IpcCommand::FetchHistory`, and drives `tokio::select!` across terminal events, IPC stream events, offline SQLite loader, and rate ticks
*   `terminal.rs`: Panic-safe `TerminalGuard` RAII alternate-screen/raw-mode wrapper
*   `app.rs`: 4-tab navigation, expandable process tree (`Space`/`Enter`/`e`/`c`), `/` live search filter, sort state, `z` zero-flow visibility toggle, `p` frozen snapshot mode, `d`/`Enter` detail modals, and IPC/offline History state management
*   `ui/` (`mod.rs`, `theme.rs`, `header.rs`, `sparkline.rs`, `process_table.rs`, `flow_table.rs`, `interfaces_tab.rs`, `history_tab.rs`, `modals.rs`): Immediate-mode `ratatui` widgets showing `System (root/admin)` vs `User (<name>/<uid>)` session badge, `attributed to this user` interface scope indicator, admin-only notice on restricted interface history rollups, and `Owner UID` in Process Detail.
