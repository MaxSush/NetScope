#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DAEMON_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BENCH_HELPER="$SCRIPT_DIR/bench_load.py"

DURATION=20
DAEMON_BIN=""
BPF_DIR=""
USE_NETNS=1
KEEP_ARTIFACTS=0
TCP_STREAMS=4
UDP_WORKERS=2
UDP_SLEEP_US=50

C_RESET=""
C_BOLD=""
C_CYAN=""
C_GREEN=""
C_YELLOW=""
C_RED=""
if [ -t 1 ] && [ -z "${NO_COLOR:-}" ]; then
    C_RESET=$'\033[0m'
    C_BOLD=$'\033[1m'
    C_CYAN=$'\033[36m'
    C_GREEN=$'\033[32m'
fi
if [ -t 2 ] && [ -z "${NO_COLOR:-}" ]; then
    C_YELLOW=$'\033[33m'
    C_RED=$'\033[31m'
fi

log_info()  { printf '%s==> %s%s\n' "${C_BOLD}${C_CYAN}" "$*" "${C_RESET}"; }
log_field() { printf '    %-22s : %s\n' "$1" "$2"; }
log_ok()    { printf '    %s[OK]%s %s\n' "${C_GREEN}" "${C_RESET}" "$*"; }
log_warn()  { printf '    %s[WARN]%s %s\n' "${C_YELLOW}" "${C_RESET}" "$*" >&2; }
log_error() { printf '    %s[ERROR]%s %s\n' "${C_RED}" "${C_RESET}" "$*" >&2; }

usage() {
    cat <<EOF
Usage: sudo $(basename "$0") [OPTIONS]

Run a repeatable NetScope throughput/backpressure benchmark or soak test and
report CPU, RSS, ringbuf_drops, queue watermarks, IPC backpressure, and DB metrics.

Options:
  --duration <secs>      Workload duration in seconds (default: 20; use >= 90 for soak + retention)
  --daemon-bin <path>    Path to netscoped executable (auto-detected if omitted)
  --bpf-dir <dir>        Directory containing packet_monitor.bpf.o & hostname_capture.bpf.o
  --tcp-streams <n>      Concurrent TCP throughput streams (default: 4)
  --udp-workers <n>      Concurrent UDP flow-churn workers (default: 2)
  --udp-sleep-us <us>    Microsecond pacing per UDP packet (default: 50; 0 = max burst)
  --no-netns             Use primary non-loopback host IP instead of isolated veth network namespace
  --keep-artifacts       Keep temp DB and daemon logs after completion
  -h, --help             Show this help message
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --duration)
            [ "$#" -ge 2 ] || { log_error "--duration requires a value"; exit 1; }
            DURATION="$2"
            shift 2
            ;;
        --daemon-bin)
            [ "$#" -ge 2 ] || { log_error "--daemon-bin requires a value"; exit 1; }
            DAEMON_BIN="$2"
            shift 2
            ;;
        --bpf-dir)
            [ "$#" -ge 2 ] || { log_error "--bpf-dir requires a value"; exit 1; }
            BPF_DIR="$2"
            shift 2
            ;;
        --tcp-streams)
            [ "$#" -ge 2 ] || { log_error "--tcp-streams requires a value"; exit 1; }
            TCP_STREAMS="$2"
            shift 2
            ;;
        --udp-workers)
            [ "$#" -ge 2 ] || { log_error "--udp-workers requires a value"; exit 1; }
            UDP_WORKERS="$2"
            shift 2
            ;;
        --udp-sleep-us)
            [ "$#" -ge 2 ] || { log_error "--udp-sleep-us requires a value"; exit 1; }
            UDP_SLEEP_US="$2"
            shift 2
            ;;
        --no-netns)
            USE_NETNS=0
            shift
            ;;
        --keep-artifacts)
            KEEP_ARTIFACTS=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            log_error "Unknown option '$1'"
            usage >&2
            exit 1
            ;;
    esac
done

if [ "${EUID:-$(id -u)}" -ne 0 ]; then
    log_error "This script must run as root (use: sudo $0 $*)"
    exit 1
fi

command -v python3 >/dev/null 2>&1 || { log_error "python3 is required"; exit 1; }
[ -f "$BENCH_HELPER" ] || { log_error "Helper script missing: $BENCH_HELPER"; exit 1; }

if [ -z "$DAEMON_BIN" ]; then
    for candidate in \
        "$DAEMON_ROOT/out/build/linux-release/app/netscope/netscoped" \
        "$DAEMON_ROOT/out/build/linux-debug/app/netscope/netscoped" \
        "/usr/bin/netscoped"; do
        if [ -x "$candidate" ]; then
            DAEMON_BIN="$candidate"
            break
        fi
    done
fi
[ -n "$DAEMON_BIN" ] && [ -x "$DAEMON_BIN" ] || { log_error "Could not find executable netscoped binary"; exit 1; }

if [ -z "$BPF_DIR" ]; then
    DAEMON_BIN_DIR="$(dirname "$DAEMON_BIN")"
    for candidate in "$DAEMON_BIN_DIR" "/usr/lib/netscope"; do
        if [ -f "$candidate/packet_monitor.bpf.o" ] && [ -f "$candidate/hostname_capture.bpf.o" ]; then
            BPF_DIR="$candidate"
            break
        fi
    done
fi
[ -n "$BPF_DIR" ] && [ -f "$BPF_DIR/packet_monitor.bpf.o" ] && [ -f "$BPF_DIR/hostname_capture.bpf.o" ] || {
    log_error "Could not find packet_monitor.bpf.o and hostname_capture.bpf.o"
    exit 1
}

if [ "$USE_NETNS" -eq 1 ] && ! command -v ip >/dev/null 2>&1; then
    log_warn "'ip' command not found; falling back to --no-netns"
    USE_NETNS=0
fi

WORK_DIR=""
NETNS_NAME="nsbench_$$"
VETH_HOST="nsbh_$$"
VETH_PEER="nsbp_$$"
SERVER_PID=""
DAEMON_PID=""
LOAD_PID=""
IPC_PID=""
MON_PID=""
WAS_SERVICE_ACTIVE=0

cleanup() {
    local rc=$?
    for pid_var in LOAD_PID IPC_PID MON_PID SERVER_PID; do
        local p="${!pid_var:-}"
        if [ -n "$p" ] && kill -0 "$p" 2>/dev/null; then
            kill -TERM "$p" 2>/dev/null || true
            wait "$p" 2>/dev/null || true
        fi
    done

    if [ -n "$DAEMON_PID" ] && kill -0 "$DAEMON_PID" 2>/dev/null; then
        kill -TERM "$DAEMON_PID" 2>/dev/null || true
        wait "$DAEMON_PID" 2>/dev/null || true
    fi

    if [ "$USE_NETNS" -eq 1 ]; then
        ip link del "$VETH_HOST" 2>/dev/null || true
        ip netns del "$NETNS_NAME" 2>/dev/null || true
    fi

    if [ "$WAS_SERVICE_ACTIVE" -eq 1 ] && command -v systemctl >/dev/null 2>&1; then
        systemctl start netscoped.service 2>/dev/null || true
    fi

    if [ -n "$WORK_DIR" ] && [ "$KEEP_ARTIFACTS" -eq 0 ]; then
        rm -rf "$WORK_DIR"
    fi
    return "$rc"
}
trap cleanup EXIT INT TERM

printf '%sNetScope Benchmark & Soak Suite%s\n' "${C_BOLD}" "${C_RESET}"
printf '%s\n' '================================'

# ── [1/5] Pre-flight check ──────────────────────────────────────────────────
printf '\n'
log_info "[1/5] Checking environment & stopping live service if active"
if command -v systemctl >/dev/null 2>&1 && systemctl is-active --quiet netscoped.service 2>/dev/null; then
    WAS_SERVICE_ACTIVE=1
    systemctl stop netscoped.service
    log_field "System Service" "temporarily stopped (will restart on exit)"
fi
log_field "Daemon Binary" "$DAEMON_BIN"
log_field "BPF Objects" "$BPF_DIR"
log_field "Duration" "${DURATION}s (tcp_streams=${TCP_STREAMS}, udp_workers=${UDP_WORKERS})"

# ── [2/5] Prepare temp config & isolated traffic target ─────────────────────
printf '\n'
log_info "[2/5] Setting up isolated workspace & traffic endpoint"
WORK_DIR="$(mktemp -d /tmp/netscope-bench.XXXXXX)"
chmod 0755 "$WORK_DIR"

TARGET_IP=""
if [ "$USE_NETNS" -eq 1 ]; then
    ip netns add "$NETNS_NAME"
    ip link add "$VETH_HOST" type veth peer name "$VETH_PEER"
    ip link set "$VETH_PEER" netns "$NETNS_NAME"
    ip addr add 172.31.254.1/30 dev "$VETH_HOST"
    ip link set "$VETH_HOST" up
    ip netns exec "$NETNS_NAME" ip link set lo up
    ip netns exec "$NETNS_NAME" ip addr add 172.31.254.2/30 dev "$VETH_PEER"
    ip netns exec "$NETNS_NAME" ip link set "$VETH_PEER" up
    TARGET_IP="172.31.254.2"

    READY_FILE="$WORK_DIR/server.ready"
    ip netns exec "$NETNS_NAME" python3 "$BENCH_HELPER" server \
        --bind-ip "$TARGET_IP" \
        --ready-file "$READY_FILE" >/dev/null 2>&1 &
    SERVER_PID=$!
else
    TARGET_IP="$(ip -4 route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p' | head -n 1)"
    [ -n "$TARGET_IP" ] || { log_error "Could not determine primary non-loopback IPv4 address"; exit 1; }
    READY_FILE="$WORK_DIR/server.ready"
    python3 "$BENCH_HELPER" server \
        --bind-ip "$TARGET_IP" \
        --ready-file "$READY_FILE" >/dev/null 2>&1 &
    SERVER_PID=$!
fi

for _ in $(seq 1 50); do
    [ -f "$READY_FILE" ] && break
    sleep 0.1
done
[ -f "$READY_FILE" ] || { log_error "Traffic sink server failed to become ready"; exit 1; }

BENCH_CFG="$WORK_DIR/bench-config.toml"
BENCH_DB="$WORK_DIR/bench.db"
BENCH_SOCK="$WORK_DIR/netscope.sock"
BENCH_LOG="$WORK_DIR/bench-daemon.log"

cat > "$BENCH_CFG" <<EOF
[general]
database_path = "${BENCH_DB}"
bpf_object_path = "${BPF_DIR}/packet_monitor.bpf.o"
hostname_bpf_object_path = "${BPF_DIR}/hostname_capture.bpf.o"
log_level = "info"
log_file = "${BENCH_LOG}"
log_max_size_mb = 20
log_max_files = 2
raw_queue_capacity = 65536
shutdown_drain_timeout_ms = 5000
health_log_interval_secs = 5

[flow]
idle_timeout_secs = 15
tcp_idle_hard_timeout_secs = 60
udp_idle_close_timeout_secs = 20
eviction_timeout_secs = 30

[process]
eviction_timeout_secs = 30
ignored_processes = []

[persistence]
batch_size = 1000
batch_delay_ms = 500
queue_capacity = 100000
degraded_timeout_secs = 300

[retention]
retention_hours = 0
hourly_retention_days = 7
daily_retention_days = 365
check_interval_secs = 15

[lifecycle]
interval_secs = 2

[ipc]
socket_path = "${BENCH_SOCK}"
queue_capacity = 65536
heartbeat_interval_secs = 2
EOF
log_field "Target Endpoint" "${TARGET_IP} (netns=${USE_NETNS})"
log_ok "Traffic sink ready"

# ── [3/5] Launch daemon + parallel workload/IPC/proc-sampler ────────────────
printf '\n'
log_info "[3/5] Running throughput, IPC backpressure, and telemetry capture (${DURATION}s)"

"$DAEMON_BIN" --config "$BENCH_CFG" >"$WORK_DIR/daemon.stdout" 2>&1 &
DAEMON_PID=$!

for _ in $(seq 1 100); do
    if [ -S "$BENCH_SOCK" ] && kill -0 "$DAEMON_PID" 2>/dev/null; then
        break
    fi
    sleep 0.1
done
[ -S "$BENCH_SOCK" ] && kill -0 "$DAEMON_PID" 2>/dev/null || {
    log_error "netscoped failed to start; stderr follows:"
    cat "$WORK_DIR/daemon.stdout" >&2 || true
    cat "$BENCH_LOG" >&2 || true
    exit 1
}

LOAD_JSON="$WORK_DIR/load.json"
IPC_JSON="$WORK_DIR/ipc.json"
MON_JSON="$WORK_DIR/mon.json"

python3 "$BENCH_HELPER" monitor \
    --pid "$DAEMON_PID" \
    --wal "${BENCH_DB}-wal" \
    --duration "$DURATION" > "$MON_JSON" &
MON_PID=$!

python3 "$BENCH_HELPER" ipc-stress \
    --socket "$BENCH_SOCK" \
    --duration "$DURATION" \
    --with-slow-client > "$IPC_JSON" &
IPC_PID=$!

python3 "$BENCH_HELPER" load \
    --target-ip "$TARGET_IP" \
    --duration "$DURATION" \
    --tcp-streams "$TCP_STREAMS" \
    --udp-workers "$UDP_WORKERS" \
    --udp-sleep-us "$UDP_SLEEP_US" > "$LOAD_JSON" &
LOAD_PID=$!

wait "$LOAD_PID"
LOAD_PID=""
wait "$IPC_PID"
IPC_PID=""
wait "$MON_PID"
MON_PID=""
log_ok "Workload and IPC stress completed"

# ── [4/5] Graceful daemon stop & DB/log collection ──────────────────────────
printf '\n'
log_info "[4/5] Stopping netscoped cleanly and collecting final metrics"
kill -TERM "$DAEMON_PID"
DAEMON_EXIT=0
wait "$DAEMON_PID" || DAEMON_EXIT=$?
DAEMON_PID=""

DB_JSON="$WORK_DIR/db.json"
python3 "$BENCH_HELPER" inspect-db --db "$BENCH_DB" > "$DB_JSON"

PERIODIC_HEALTH_COUNT="$(grep -c 'Health summary (periodic):' "$BENCH_LOG" || true)"
SHUTDOWN_HEALTH_LINE="$(grep 'Health summary (shutdown):' "$BENCH_LOG" | tail -n 1 || true)"

# ── [5/5] Structured Report ─────────────────────────────────────────────────
printf '\n'
log_info "[5/5] Benchmark & Soak Verification Report"

python3 - "$LOAD_JSON" "$IPC_JSON" "$MON_JSON" "$DB_JSON" "$DAEMON_EXIT" "$PERIODIC_HEALTH_COUNT" "$SHUTDOWN_HEALTH_LINE" <<'PYEOF'
import json
import sys

load = json.load(open(sys.argv[1]))
ipc = json.load(open(sys.argv[2]))
mon = json.load(open(sys.argv[3]))
db = json.load(open(sys.argv[4]))
daemon_exit = int(sys.argv[5])
periodic_count = int(sys.argv[6])
shutdown_line = sys.argv[7]

def f(label, value):
    print(f"    {label:<24} : {value}")

print("  [Traffic Load]")
f("Elapsed", f"{load['elapsed_secs']}s")
f("TCP Bytes Sent", f"{load['tcp_bytes']} ({load['tcp_bytes'] / (1024*1024):.2f} MiB)")
f("UDP Packets / Bytes", f"{load['udp_packets']} pkts / {load['udp_bytes']} bytes")
f("Flows Opened", load["flows_opened"])
f("Aggregate Throughput", f"{load['throughput_mbps']} Mbps")

print("  [Daemon CPU & Memory]")
f("Daemon Exit Code", daemon_exit)
f("CPU Time / Avg %CPU", f"{mon['cpu_secs']}s / {mon['avg_cpu_pct']}%")
f("RSS Start -> End", f"{mon['rss_start_mib']} MiB -> {mon['rss_end_mib']} MiB")
f("RSS Peak (VmHWM)", f"{mon['rss_peak_mib']} MiB")
f("Max WAL Size", f"{mon['max_wal_mib']} MiB")

print("  [IPC v4 Backpressure & Clients]")
f("Fast Client Frames", f"{ipc['fast_frames']} (flows={ipc['flow_deltas']}, procs={ipc['process_events']}, hb={ipc['heartbeats']})")
f("Sequence Monotonic", ipc["monotonic_ok"])
f("Fast Disconnected", ipc["fast_disconnected"])
f("Resyncs Received", ipc["resyncs"])
f("Slow Client Dropped", ipc["slow_disconnected"])
f("HISTORY_REQ RPC OK", ipc["history_rpc_ok"])

print("  [SQLite Persistence]")
f("Processes / Flows", f"{db['processes']} / {db['flows']} (open={db['open_flows']})")
f("Hourly / Daily Rollups", f"proc={db['bandwidth_hourly']}/{db['bandwidth_daily']} iface={db['iface_hourly']}/{db['iface_daily']}")
f("Committed Watermark", db["committed_watermark"])
f("DB Sum Upload+Download", f"{db['db_upload_bytes']} + {db['db_download_bytes']} bytes")

print("  [Daemon Health Logs]")
f("Periodic Summaries", periodic_count)
if shutdown_line:
    idx = shutdown_line.find("Health summary")
    print(f"    {shutdown_line[idx:]}")
else:
    print("    [WARN] Missing shutdown Health summary line")

failures = []
if daemon_exit != 0:
    failures.append(f"daemon_exit={daemon_exit}")
if not ipc["monotonic_ok"]:
    failures.append("ipc_sequence_non_monotonic")
if ipc["fast_disconnected"]:
    failures.append("fast_client_disconnected_unexpectedly")
if not shutdown_line:
    failures.append("missing_shutdown_health_summary")
if failures:
    print(f"\nBENCHMARK FAILED: {', '.join(failures)}", file=sys.stderr)
    sys.exit(1)
PYEOF

if [ "$KEEP_ARTIFACTS" -eq 1 ]; then
    log_field "Artifacts Preserved" "$WORK_DIR"
fi
printf '\n%s\n' '----------------------------------------'
printf '%sBENCHMARK / SOAK RUN PASSED%s\n' "${C_BOLD}${C_GREEN}" "${C_RESET}"
printf '%s\n' '----------------------------------------'
