# NetScope Current State Snapshot

> Updated at Option B completion (`SO_PEERCRED` per-user isolation + SQLite v5 + IPC v4 + chunked Snapshot/History RPC).

## Phase Status

- **Phase 0 – Phase 2 (`netscope-daemon`):** ✅ Complete (eBPF capture, `/proc` hierarchy + UID resolution, SQLite v5 WAL persistence, `SQLiteQueryProvider`, crash recovery, UDS IPC v4 server with `SO_PEERCRED` isolation & chunked RPC, `RuntimeInfo` discovery).
- **Phase 3 (`netscope-core` + `netscope-tui`):** ✅ Complete (Phases 3.1–3.7 + Option B multi-user isolation verified live under `User=netscope` + `CAP_SYS_PTRACE`).
- **Phase 4 (`netscope-desktop`):** ⏳ Next (Tauri 2 + React + TypeScript desktop UI consuming `netscope-core`).
- **Phase 5 (Packaging & System Integration):** 🔄 In Progress (`netscoped.service`, `postinst.sh`, `netscope-config.toml`, `0700`/`0600` DB isolation, `0755`/`0666` UDS access done; `.deb` packaging & high-rate benchmarking remaining).

---

## Active Contracts

| Contract | Version / Format | Key Details |
|---|---|---|
| **SQLite Schema** | `v5` (`WAL`, `foreign_keys = ON`) | Tables: `schema_version`, `app_state`, `processes` (includes nullable `uid INTEGER` + `idx_processes_uid`), `flows`, `bandwidth_hourly`, `bandwidth_daily`, `bandwidth_interface_hourly`, `bandwidth_interface_daily`. Legacy rows keep `uid IS NULL` (admin-only fail-closed). Daily totals accumulate live and reconcile idempotently in `RunRetention()`. |
| **UDS Binary IPC** | `PROTOCOL_VERSION = 1`, `IPC_SCHEMA_VERSION = 4` | `SO_PEERCRED` auth on accept (`uid == 0` admin, non-root strictly isolated to `cred.uid`). Frames: `DAEMON_HELLO` (41B payload, includes `is_admin`, `client_uid`, scoped `active_flow_count`), `CLIENT_HELLO`, `ACK` (includes `replay_end_seq` global watermark), `ERR_VERSION`, `ERR_SEQ_TOO_OLD`, `FLOW_DELTA` (carries `process_start_time` + `uid_known`/`uid` on all change types), `PROCESS_EVENT` (carries `uid_known`/`uid`, redacts cross-UID parents for non-admin), `HEARTBEAT` (`m_processedSeq`), `RESYNC_REQUIRED`, `SNAPSHOT_REQ`/`SNAPSHOT_RESP`, `HISTORY_REQ`/`HISTORY_RESP`, `RPC_ERROR`, `SHUTDOWN_FRAME`. |
| **Daemon Permissions** | `User=netscope` / `Group=netscope` | Service retains `CAP_BPF`, `CAP_NET_ADMIN`, `CAP_PERFMON`, `CAP_SYS_RESOURCE`, `CAP_SYS_PTRACE`. `/var/lib/netscope` (`0700`) + `netscope.db{,-wal,-shm}` (`0600`) are inaccessible to non-root users; `/run/netscope` (`0755`), `runtime.toml` (`0644`), and `netscope.sock` (`0666`) allow any local user to connect and authenticate via `SO_PEERCRED`. |
| **Config & Discovery** | `netscope-config.toml` & `runtime.toml` (`schema_version = 1`) | Config discovery loads `/etc/netscope/netscope-config.toml` -> `$XDG_CONFIG_HOME` / `~/.config/netscope/netscope-config.toml` -> `--config`. `netscoped` writes atomic `runtime.toml` to `/run/netscope/runtime.toml`, or `$XDG_RUNTIME_DIR/netscope/runtime.toml` / `$XDG_STATE_HOME` (`~/.local/state/netscope/runtime.toml`). Never uses `/tmp`. |
| **Client Logs** | Tracing file appender | Written automatically by `netscope-tui` to `$XDG_STATE_HOME/netscope/netscope-tui.log` or `~/.local/state/netscope/netscope-tui.log`. |

---

## Implemented Workspaces & Entry Points

- `netscope-daemon/`: C++17 / CMake / Ninja daemon (`netscoped`) + `NetScopeTests` (`GoogleTest` / `CTest`).
- `netscope-client/netscope-core/`: Reusable Rust library crate (zero UI dependencies).
- `netscope-client/netscope-tui/`: 4-tab `ratatui` monitor (`cargo run -p netscope-tui`; CLI flags: `--refresh-ms`, `--offline`, `--dump-db`).
- `netscope-client/netscope-desktop/`: Directory ready for Phase 4 Tauri 2 + React frontend.
