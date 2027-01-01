# FlowTail Current State Snapshot

> Current architecture contracts, verified platform status, and release roadmap.

## Implementation & Release Status

- **Daemon (`flowtaild`, C++17 / eBPF):** ✅ Implemented & verified on Ubuntu 24.04 LTS (eBPF capture, `/proc`
  hierarchy + UID resolution, SQLite v5 WAL persistence, `SQLiteQueryProvider`, crash recovery, UDS IPC v4 server with
  `SO_PEERCRED` isolation & chunked RPC, `RuntimeInfo` discovery, health/load telemetry).
- **Terminal Client (`flowtail-core` + `flowtail-tui`, Rust):** ✅ Implemented & verified on Ubuntu 24.04 LTS (IPC v4
  codec & async Tokio client, read-only SQLite v5 reader, UID-isolated 4-tab `ratatui` TUI, zero-flag runtime
  discovery).
- **Production Hardening, `systemd`, `.deb` Packaging & Benchmarks:** ✅ Verified on Ubuntu 24.04 LTS (`linux-release`
  preset, strict CLI/config validation, IPv6-UDP & `InterfaceResolver` TTL hardening, `flowtail:flowtail` `systemd`
  unit, validated `.deb` package + `conffiles`, daemon/TUI test suites, and `5.10 Gbps` zero-drop / `9.79 Gbps` 120s
  soak benchmarks).
- **`v0.1.0` Release (Ubuntu 24.04 LTS):** ✅ Complete — shipped Ubuntu 24.04 LTS (`amd64`) `.deb` release
  (`flowtaild` + `flowtail-tui` + `systemd` unit + documentation & demo gallery).
- **`v1.0.0` Stable Release:** 🔄 Next — expand `.deb` packaging and compatibility testing across major Debian-based
  Linux distributions, harden edge cases, and complete extended stability validation across Daemon + TUI
  (`flowtaild` + `flowtail-tui`).
- **Desktop UI (`flowtail-desktop`):** ⏳ Future — Tauri 2 + React + TypeScript desktop UI consuming `flowtail-core`
  (planned post-`v1.0.0`).

---

## Active Contracts

| Contract               | Version / Format                                               | Key Details                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
|------------------------|----------------------------------------------------------------|----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| **SQLite Schema**      | `v5` (`WAL`, `foreign_keys = ON`)                              | Tables: `schema_version`, `app_state`, `processes` (includes nullable `uid INTEGER` + `idx_processes_uid`), `flows`, `bandwidth_hourly`, `bandwidth_daily`, `bandwidth_interface_hourly`, `bandwidth_interface_daily`. Legacy rows keep `uid IS NULL` (admin-only fail-closed). Daily totals accumulate live and reconcile idempotently in `RunRetention()`.                                                                                                                                                                                                                                                                     |
| **UDS Binary IPC**     | `PROTOCOL_VERSION = 1`, `IPC_SCHEMA_VERSION = 4`               | `SO_PEERCRED` auth on accept (`uid == 0` admin, non-root strictly isolated to `cred.uid`). Frames: `DAEMON_HELLO` (41B payload, includes `is_admin`, `client_uid`, scoped `active_flow_count`), `CLIENT_HELLO`, `ACK` (includes `replay_end_seq` global watermark), `ERR_VERSION`, `ERR_SEQ_TOO_OLD`, `FLOW_DELTA` (carries `process_start_time` + `uid_known`/`uid` on all change types), `PROCESS_EVENT` (carries `uid_known`/`uid`, redacts cross-UID parents for non-admin), `HEARTBEAT` (`m_processedSeq`), `RESYNC_REQUIRED`, `SNAPSHOT_REQ`/`SNAPSHOT_RESP`, `HISTORY_REQ`/`HISTORY_RESP`, `RPC_ERROR`, `SHUTDOWN_FRAME`. |
| **Daemon Permissions** | `User=flowtail` / `Group=flowtail`                             | Service retains `CAP_BPF`, `CAP_NET_ADMIN`, `CAP_PERFMON`, `CAP_SYS_RESOURCE`, `CAP_SYS_PTRACE`. `/var/lib/flowtail` (`0700`) + `flowtail.db{,-wal,-shm}` (`0600`) are inaccessible to non-root users; `/run/flowtail` (`0755`), `runtime.toml` (`0644`), and `flowtail.sock` (`0666`) allow any local user to connect and authenticate via `SO_PEERCRED`.                                                                                                                                                                                                                                                                       |
| **Config & Discovery** | `flowtail-config.toml` & `runtime.toml` (`schema_version = 1`) | Config discovery loads `/etc/flowtail/flowtail-config.toml` -> `$XDG_CONFIG_HOME` / `~/.config/flowtail/flowtail-config.toml` -> `--config` (`LoadStrict` fails fast on malformed/missing explicit config; includes `health_log_interval_secs = 60`). `flowtaild` writes atomic `runtime.toml` to `/run/flowtail/runtime.toml`, or `$XDG_RUNTIME_DIR`/`$XDG_STATE_HOME`, and cleans it up on shutdown. Never uses `/tmp`.                                                                                                                                                                                                        |
| **Debian Packaging**   | `flowtail_<ver>_<arch>.deb` (`packaging/build-deb.sh`)         | Clean-by-default Release builder staging `/usr/bin/{flowtaild,flowtail-tui}`, `/usr/lib/flowtail/*.bpf.o`, `/usr/lib/systemd/system/flowtaild.service`, `/etc/flowtail/flowtail-config.toml` (`conffiles`), and `/usr/share/flowtail/flowtail-config.toml.default`, with `deb-systemd-helper`/`deb-systemd-invoke` maintainer scripts.                                                                                                                                                                                                                                                                                           |
| **Client Logs**        | Tracing file appender                                          | Written automatically by `flowtail-tui` to `$XDG_STATE_HOME/flowtail/flowtail-tui.log` or `~/.local/state/flowtail/flowtail-tui.log`.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |

---

## Implemented Workspaces & Entry Points

- `flowtail-daemon/`: C++17 / CMake / Ninja daemon (`flowtaild`), `FlowTailTests` (`GoogleTest` / `CTest`), and
  `scripts/benchmark-soak.sh` load/soak harness.
- `packaging/`: Debian package builder (`build-deb.sh`) and `debian/{conffiles,postinst,prerm,postrm}`.
- `flowtail-client/flowtail-core/`: Reusable Rust library crate (zero UI dependencies).
- `flowtail-client/flowtail-tui/`: 4-tab `ratatui` monitor (`flowtail-tui --refresh-ms --offline --dump-db`).
