#!/usr/bin/env python3
"""NetScope Phase 4 workload, IPC v4 backpressure, and SQLite verification helper."""

import argparse
import json
import os
import selectors
import signal
import socket
import sqlite3
import struct
import sys
import threading
import time

FRAME_DAEMON_HELLO = 0x01
FRAME_CLIENT_HELLO = 0x02
FRAME_ACK = 0x03
FRAME_FLOW_DELTA = 0x10
FRAME_PROCESS_EVENT = 0x11
FRAME_HEARTBEAT = 0x20
FRAME_RESYNC_REQUIRED = 0x21
FRAME_HISTORY_REQ = 0x32
FRAME_HISTORY_RESP = 0x33
FRAME_RPC_ERROR = 0x34

PROTOCOL_VERSION = 1
IPC_SCHEMA_VERSION = 4


def recv_exact(sock: socket.socket, length: int) -> bytes:
    chunks = []
    remaining = length
    while remaining > 0:
        chunk = sock.recv(remaining)
        if not chunk:
            raise EOFError("socket closed by peer")
        chunks.append(chunk)
        remaining -= len(chunk)
    return b"".join(chunks)


def read_frame(sock: socket.socket):
    hdr = recv_exact(sock, 5)
    payload_len, frame_type = struct.unpack("<IB", hdr)
    if payload_len < 1 or payload_len > 65536:
        raise ValueError(f"invalid payload_len={payload_len}")
    body = recv_exact(sock, payload_len - 1) if payload_len > 1 else b""
    return frame_type, body


def pack_frame(frame_type: int, body: bytes) -> bytes:
    return struct.pack("<IB", 1 + len(body), frame_type) + body


def build_client_hello(from_seq: int = 0) -> bytes:
    return pack_frame(FRAME_CLIENT_HELLO, struct.pack("<HQ", PROTOCOL_VERSION, from_seq))


def build_history_req(request_id: int = 1) -> bytes:
    # u64 req_id, u32 closed_limit, 4x (i64 since_ms, u32 limit) -> 60 bytes
    body = struct.pack(
        "<QIqIqIqIqI",
        request_id,
        50,
        0, 50,
        0, 50,
        0, 50,
        0, 50,
    )
    return pack_frame(FRAME_HISTORY_REQ, body)


def run_server(args: argparse.Namespace) -> int:
    stop_event = threading.Event()

    def on_signal(_signum, _frame):
        stop_event.set()

    signal.signal(signal.SIGTERM, on_signal)
    signal.signal(signal.SIGINT, on_signal)

    tcp_socks = []
    udp_socks = []
    sel = selectors.DefaultSelector()

    def handle_tcp_conn(conn: socket.socket):
        with conn:
            conn.settimeout(1.0)
            while not stop_event.is_set():
                try:
                    data = conn.recv(65536)
                    if not data:
                        break
                except socket.timeout:
                    continue
                except OSError:
                    break

    def accept_worker(srv: socket.socket):
        while not stop_event.is_set():
            try:
                conn, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            t = threading.Thread(target=handle_tcp_conn, args=(conn,), daemon=True)
            t.start()

    threads = []
    for port in range(args.tcp_port_base, args.tcp_port_base + args.tcp_ports):
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind((args.bind_ip, port))
        s.listen(64)
        s.settimeout(0.5)
        tcp_socks.append(s)
        t = threading.Thread(target=accept_worker, args=(s,), daemon=True)
        t.start()
        threads.append(t)

    for port in range(args.udp_port_base, args.udp_port_base + args.udp_ports):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind((args.bind_ip, port))
        s.setblocking(False)
        udp_socks.append(s)
        sel.register(s, selectors.EVENT_READ)

    if args.ready_file:
        with open(args.ready_file, "w", encoding="utf-8") as f:
            f.write("ready\n")

    try:
        while not stop_event.is_set():
            for key, _ in sel.select(timeout=0.25):
                sock = key.fileobj
                while True:
                    try:
                        data, _ = sock.recvfrom(4096)
                        if not data:
                            break
                    except BlockingIOError:
                        break
                    except OSError:
                        break
    finally:
        sel.close()
        for s in tcp_socks + udp_socks:
            try:
                s.close()
            except OSError:
                pass
    return 0


def run_load(args: argparse.Namespace) -> int:
    deadline = time.monotonic() + args.duration
    stats_lock = threading.Lock()
    totals = {
        "tcp_bytes": 0,
        "udp_bytes": 0,
        "udp_packets": 0,
        "flows_opened": 0,
        "errors": 0,
    }
    tcp_payload = b"N" * 65536
    udp_payload = b"U" * 1200

    def tcp_worker(worker_idx: int):
        local_bytes = 0
        local_flows = 0
        local_errs = 0
        port = args.tcp_port_base + (worker_idx % args.tcp_ports)
        while time.monotonic() < deadline:
            sock = None
            try:
                sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                sock.settimeout(2.0)
                sock.connect((args.target_ip, port))
                local_flows += 1
                sub_deadline = min(deadline, time.monotonic() + 1.5)
                while time.monotonic() < sub_deadline:
                    sent = sock.send(tcp_payload)
                    if sent <= 0:
                        break
                    local_bytes += sent
            except OSError:
                local_errs += 1
                time.sleep(0.05)
            finally:
                if sock is not None:
                    try:
                        sock.close()
                    except OSError:
                        pass
        with stats_lock:
            totals["tcp_bytes"] += local_bytes
            totals["flows_opened"] += local_flows
            totals["errors"] += local_errs

    def udp_worker(worker_idx: int):
        local_bytes = 0
        local_pkts = 0
        local_flows = 0
        local_errs = 0
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        local_flows += 1
        pkt_on_sock = 0
        target_port = args.udp_port_base + (worker_idx % args.udp_ports)
        try:
            while time.monotonic() < deadline:
                if pkt_on_sock >= 120:
                    sock.close()
                    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                    local_flows += 1
                    pkt_on_sock = 0
                    target_port = args.udp_port_base + ((target_port - args.udp_port_base + 1) % args.udp_ports)
                try:
                    sent = sock.sendto(udp_payload, (args.target_ip, target_port))
                    local_bytes += sent
                    local_pkts += 1
                    pkt_on_sock += 1
                except OSError:
                    local_errs += 1
                if args.udp_sleep_us > 0:
                    time.sleep(args.udp_sleep_us / 1_000_000.0)
        finally:
            try:
                sock.close()
            except OSError:
                pass
        with stats_lock:
            totals["udp_bytes"] += local_bytes
            totals["udp_packets"] += local_pkts
            totals["flows_opened"] += local_flows
            totals["errors"] += local_errs

    start = time.monotonic()
    threads = []
    for i in range(args.tcp_streams):
        t = threading.Thread(target=tcp_worker, args=(i,), daemon=True)
        t.start()
        threads.append(t)
    for i in range(args.udp_workers):
        t = threading.Thread(target=udp_worker, args=(i,), daemon=True)
        t.start()
        threads.append(t)

    for t in threads:
        t.join()

    elapsed = max(time.monotonic() - start, 0.001)
    total_bytes = totals["tcp_bytes"] + totals["udp_bytes"]
    totals["elapsed_secs"] = round(elapsed, 3)
    totals["throughput_mbps"] = round((total_bytes * 8.0) / (elapsed * 1_000_000.0), 2)
    print(json.dumps(totals))
    return 0


def connect_ipc_live(sock_path: str, recv_buf: int = 0):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    if recv_buf > 0:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, recv_buf)
    s.settimeout(5.0)
    s.connect(sock_path)

    ftype, body = read_frame(s)
    if ftype != FRAME_DAEMON_HELLO or len(body) != 41:
        raise RuntimeError(f"bad DAEMON_HELLO frame={ftype:#x} len={len(body)}")
    _inst, proto, schema, _pid, _up, cur_seq, _active, _admin, _uid = struct.unpack("<QHHIQQIBI", body)
    if proto != PROTOCOL_VERSION or schema != IPC_SCHEMA_VERSION:
        raise RuntimeError(f"version mismatch proto={proto} schema={schema}")

    s.sendall(build_client_hello(cur_seq))
    ack_type, _ack_body = read_frame(s)
    if ack_type != FRAME_ACK:
        raise RuntimeError(f"expected ACK, got {ack_type:#x}")
    return s


class BufferedFrameReader:
    """High-throughput UDS frame parser reducing per-frame recv() syscalls."""

    def __init__(self, sock: socket.socket):
        self._sock = sock
        self._buf = bytearray()
        self._pos = 0

    def read_chunk_frames(self):
        """Read one socket chunk if needed and yield all complete frames parsed from it."""
        while True:
            frames = self._drain_complete_frames()
            if frames:
                return frames

            if self._pos > 0:
                del self._buf[: self._pos]
                self._pos = 0

            chunk = self._sock.recv(262144)
            if not chunk:
                raise EOFError("socket closed by peer")
            self._buf.extend(chunk)

    def _drain_complete_frames(self):
        frames = []
        buf = self._buf
        pos = self._pos
        buf_len = len(buf)
        while buf_len - pos >= 5:
            payload_len, frame_type = struct.unpack_from("<IB", buf, pos)
            if payload_len < 1 or payload_len > 65536:
                raise ValueError(f"invalid payload_len={payload_len}")
            total_len = 4 + payload_len
            if buf_len - pos < total_len:
                break
            seq = None
            if frame_type in (FRAME_FLOW_DELTA, FRAME_PROCESS_EVENT) and payload_len >= 9:
                seq = struct.unpack_from("<Q", buf, pos + 5)[0]
                body = b""
            elif payload_len > 1:
                body = bytes(buf[pos + 5 : pos + total_len])
            else:
                body = b""
            frames.append((frame_type, seq, body))
            pos += total_len

        self._pos = pos
        if self._pos >= 65536 and (buf_len - self._pos) < 65536:
            del buf[: self._pos]
            self._pos = 0
        return frames


def run_ipc_stress(args: argparse.Namespace) -> int:
    fast = connect_ipc_live(args.socket)
    fast.settimeout(0.5)
    fast_reader = BufferedFrameReader(fast)

    slow = None
    if args.with_slow_client:
        slow = connect_ipc_live(args.socket, recv_buf=2048)

    result = {
        "fast_frames": 0,
        "flow_deltas": 0,
        "process_events": 0,
        "heartbeats": 0,
        "resyncs": 0,
        "history_rpc_ok": False,
        "monotonic_ok": True,
        "fast_disconnected": False,
        "slow_disconnected": False,
        "max_seq": 0,
    }

    end_time = time.monotonic() + args.duration
    history_sent = False
    history_deadline = end_time + 2.0
    prev_seq = 0

    def handle_frame(ftype, seq, body):
        nonlocal prev_seq
        result["fast_frames"] += 1
        if ftype in (FRAME_FLOW_DELTA, FRAME_PROCESS_EVENT):
            if ftype == FRAME_FLOW_DELTA:
                result["flow_deltas"] += 1
            else:
                result["process_events"] += 1
            if seq is None or seq <= prev_seq:
                result["monotonic_ok"] = False
            if seq is not None:
                prev_seq = seq
                result["max_seq"] = seq
        elif ftype == FRAME_HEARTBEAT:
            result["heartbeats"] += 1
        elif ftype == FRAME_RESYNC_REQUIRED:
            result["resyncs"] += 1
        elif ftype == FRAME_HISTORY_RESP:
            req_id, _row_count, is_last = struct.unpack_from("<QIB", body, 0)
            if req_id == 99 and is_last == 1:
                result["history_rpc_ok"] = True
        elif ftype == FRAME_RPC_ERROR:
            result["history_rpc_ok"] = False

    try:
        while True:
            now = time.monotonic()
            if now >= end_time:
                break
            if not history_sent and now >= (end_time - max(1.0, args.duration / 2.0)):
                fast.sendall(build_history_req(99))
                history_sent = True

            try:
                frames = fast_reader.read_chunk_frames()
            except socket.timeout:
                continue
            except EOFError:
                result["fast_disconnected"] = True
                break

            for ftype, seq, body in frames:
                handle_frame(ftype, seq, body)

        # Drain brief trailing history reply if not yet received.
        while history_sent and not result["history_rpc_ok"] and time.monotonic() < history_deadline:
            try:
                for ftype, seq, body in fast_reader.read_chunk_frames():
                    handle_frame(ftype, seq, body)
            except (socket.timeout, EOFError):
                break
    finally:
        fast.close()

    if slow is not None:
        slow.setblocking(False)
        eof_reached = False
        while True:
            try:
                data = slow.recv(65536)
                if not data:
                    eof_reached = True
                    break
            except BlockingIOError:
                break
            except OSError:
                eof_reached = True
                break
        result["slow_disconnected"] = eof_reached
        slow.close()

    print(json.dumps(result))
    return 0


def inspect_db(args: argparse.Namespace) -> int:
    conn = sqlite3.connect(f"file:{args.db}?mode=ro", uri=True)
    cur = conn.cursor()
    summary = {}
    for key, query in (
        ("processes", "SELECT COUNT(*) FROM processes"),
        ("flows", "SELECT COUNT(*) FROM flows"),
        ("open_flows", "SELECT COUNT(*) FROM flows WHERE state != 'CLOSED'"),
        ("bandwidth_hourly", "SELECT COUNT(*) FROM bandwidth_hourly"),
        ("bandwidth_daily", "SELECT COUNT(*) FROM bandwidth_daily"),
        ("iface_hourly", "SELECT COUNT(*) FROM bandwidth_interface_hourly"),
        ("iface_daily", "SELECT COUNT(*) FROM bandwidth_interface_daily"),
        ("committed_watermark", "SELECT value FROM app_state WHERE key='committed_watermark'"),
        ("db_upload_bytes", "SELECT COALESCE(SUM(upload_bytes), 0) FROM flows"),
        ("db_download_bytes", "SELECT COALESCE(SUM(download_bytes), 0) FROM flows"),
    ):
        row = cur.execute(query).fetchone()
        summary[key] = row[0] if row else 0
    conn.close()
    print(json.dumps(summary))
    return 0


def read_proc_sample(pid: int):
    with open(f"/proc/{pid}/stat", "r", encoding="utf-8") as f:
        stat_line = f.read()
    rparen = stat_line.rfind(") ")
    fields = stat_line[rparen + 2 :].split()
    cpu_ticks = int(fields[11]) + int(fields[12])  # utime + stime (all threads)

    rss_kib = 0
    hwm_kib = 0
    with open(f"/proc/{pid}/status", "r", encoding="utf-8") as f:
        for line in f:
            if line.startswith("VmRSS:"):
                rss_kib = int(line.split()[1])
            elif line.startswith("VmHWM:"):
                hwm_kib = int(line.split()[1])
    return cpu_ticks, rss_kib, hwm_kib


def run_monitor(args: argparse.Namespace) -> int:
    clk_tck = os.sysconf(os.sysconf_names["SC_CLK_TCK"])
    t0 = time.monotonic()
    ticks0, rss_start, hwm_kib = read_proc_sample(args.pid)
    ticks1 = ticks0
    rss_samples = [rss_start]
    max_wal_bytes = 0
    deadline = t0 + args.duration

    while time.monotonic() < deadline:
        time.sleep(1.0)
        try:
            ticks1, rss_now, hwm_now = read_proc_sample(args.pid)
            rss_samples.append(rss_now)
            hwm_kib = max(hwm_kib, hwm_now)
        except OSError:
            break
        if args.wal and os.path.exists(args.wal):
            try:
                max_wal_bytes = max(max_wal_bytes, os.path.getsize(args.wal))
            except OSError:
                pass
    else:
        try:
            ticks1, rss_now, hwm_now = read_proc_sample(args.pid)
            rss_samples.append(rss_now)
            hwm_kib = max(hwm_kib, hwm_now)
        except OSError:
            pass

    elapsed = max(time.monotonic() - t0, 0.001)
    cpu_secs = max(0.0, (ticks1 - ticks0) / float(clk_tck))
    summary = {
        "samples": len(rss_samples),
        "elapsed_secs": round(elapsed, 2),
        "cpu_secs": round(cpu_secs, 3),
        "avg_cpu_pct": round((cpu_secs / elapsed) * 100.0, 2),
        "rss_start_mib": round(rss_start / 1024.0, 2),
        "rss_end_mib": round(rss_samples[-1] / 1024.0, 2),
        "rss_peak_mib": round(max(max(rss_samples), hwm_kib) / 1024.0, 2),
        "max_wal_mib": round(max_wal_bytes / (1024.0 * 1024.0), 3),
    }
    print(json.dumps(summary))
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="NetScope Phase 4 load & IPC helper")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_srv = sub.add_parser("server")
    p_srv.add_argument("--bind-ip", required=True)
    p_srv.add_argument("--tcp-port-base", type=int, default=19001)
    p_srv.add_argument("--tcp-ports", type=int, default=4)
    p_srv.add_argument("--udp-port-base", type=int, default=19100)
    p_srv.add_argument("--udp-ports", type=int, default=32)
    p_srv.add_argument("--ready-file", default="")

    p_load = sub.add_parser("load")
    p_load.add_argument("--target-ip", required=True)
    p_load.add_argument("--duration", type=float, default=15.0)
    p_load.add_argument("--tcp-port-base", type=int, default=19001)
    p_load.add_argument("--tcp-ports", type=int, default=4)
    p_load.add_argument("--tcp-streams", type=int, default=4)
    p_load.add_argument("--udp-port-base", type=int, default=19100)
    p_load.add_argument("--udp-ports", type=int, default=32)
    p_load.add_argument("--udp-workers", type=int, default=2)
    p_load.add_argument("--udp-sleep-us", type=int, default=50)

    p_ipc = sub.add_parser("ipc-stress")
    p_ipc.add_argument("--socket", required=True)
    p_ipc.add_argument("--duration", type=float, default=15.0)
    p_ipc.add_argument("--with-slow-client", action="store_true")

    p_db = sub.add_parser("inspect-db")
    p_db.add_argument("--db", required=True)

    p_mon = sub.add_parser("monitor")
    p_mon.add_argument("--pid", type=int, required=True)
    p_mon.add_argument("--duration", type=float, default=15.0)
    p_mon.add_argument("--wal", default="")

    args = parser.parse_args()
    if args.cmd == "server":
        return run_server(args)
    if args.cmd == "load":
        return run_load(args)
    if args.cmd == "ipc-stress":
        return run_ipc_stress(args)
    if args.cmd == "inspect-db":
        return inspect_db(args)
    if args.cmd == "monitor":
        return run_monitor(args)
    return 1


if __name__ == "__main__":
    sys.exit(main())
