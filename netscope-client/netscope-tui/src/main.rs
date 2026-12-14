use std::net::{IpAddr, Ipv4Addr};

use netscope_core::format::{format_bytes, format_duration_ms, format_rate, truncate_ellipsis};
use netscope_core::model::{
    CanonicalFlowKey, CloseReason, ConnectionHealth, DaemonStatus, Endpoint, FlowRecord, FlowState,
    ProcessInfo, ProcessKey, Protocol, TrafficCounters, TrafficRates,
};

fn main() {
    let status = DaemonStatus {
        instance_id: 1,
        daemon_pid: 4120,
        uptime_ms: 94_000,
        current_seq: 120,
        committed_watermark: 118,
        active_flow_count: 1,
        protocol_version: 1,
        schema_version: 3,
    };

    let proc_info = ProcessInfo {
        key: ProcessKey::new(54300, 1_700_000_000_000),
        parent: None,
        name: String::from("firefox"),
        exe_path: String::from("/usr/lib/firefox/firefox"),
        end_time: None,
    };

    let flow = FlowRecord {
        key: CanonicalFlowKey {
            process: proc_info.key,
            protocol: Protocol::Udp,
            local: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 51420),
            remote: Endpoint::new(IpAddr::V4(Ipv4Addr::new(142, 251, 155, 4)), 443),
        },
        db_flow_id: Some(1),
        ipc_flow_id: Some(1),
        hostname: Some(String::from("i.ytimg.com")),
        ifindex: 2,
        interface_name: Some(String::from("enp0s3")),
        stats: TrafficCounters {
            upload_bytes: 184_084,
            download_bytes: 7_161_774,
            upload_packets: 210,
            download_packets: 5_400,
        },
        first_seen_ms: 1_700_000_001_000,
        last_seen_ms: 1_700_000_095_000,
        state: FlowState::Active,
        close_reason: CloseReason::NotClosed,
    };

    let rates = TrafficRates {
        upload_bps: 5_683,
        download_bps: 4_372_562,
    };

    println!(
        "NetScope TUI [{}] | Daemon PID {} | Uptime {} | Dev socket: /tmp/netscope.sock",
        ConnectionHealth::Live,
        status.daemon_pid,
        format_duration_ms(status.uptime_ms)
    );
    println!(
        "Process {:<8} {:<16} UP/s {:<10} DOWN/s {:<10} Total UP {:<10} Total DOWN {}",
        proc_info.key.pid,
        truncate_ellipsis(proc_info.display_name(), 16),
        format_rate(rates.upload_bps),
        format_rate(rates.download_bps),
        format_bytes(flow.stats.upload_bytes),
        format_bytes(flow.stats.download_bytes),
    );
    println!(
        "Flow    {:<8} {:<24} {:<8} {}",
        flow.key.protocol,
        flow.display_destination(),
        flow.state,
        flow.interface_name.as_deref().unwrap_or("-"),
    );
}
