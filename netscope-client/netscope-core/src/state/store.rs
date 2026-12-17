use std::collections::{HashMap, HashSet, VecDeque};
use std::time::Instant;

use crate::ipc::{FlowDeltaFrame, ProcessChangeType, ProcessEventFrame};
use crate::model::{
    CanonicalFlowKey, ConnectionHealth, DaemonStatus, FlowRecord, FlowState, InterfaceSummary,
    ProcessInfo, ProcessKey, TrafficCounters, TrafficRates,
};
use crate::net::InterfaceResolver;
use crate::state::StreamEvent;
use crate::state::rates::{RateSample, RateTracker};
use crate::state::tree::{
    ProcessSortBy, ProcessTreeRow, SortDirection, build_flat_processes, build_process_tree,
    collect_subtree_keys,
};
use crate::storage::snapshot::DatabaseSnapshot;

#[derive(Debug, Clone)]
struct StoredProcess {
    info: ProcessInfo,
    is_placeholder: bool,
}

/// Complete client-side mirror of `netscoped`'s processes, flows, rates, and health.
#[derive(Debug, Clone)]
pub struct NetscopeState {
    health: ConnectionHealth,
    daemon_status: Option<DaemonStatus>,
    processes: HashMap<ProcessKey, StoredProcess>,
    flows: HashMap<CanonicalFlowKey, FlowRecord>,
    /// Maps daemon runtime `FLOW_DELTA.flow_id` -> `CanonicalFlowKey`.
    ipc_flow_index: HashMap<u64, CanonicalFlowKey>,
    iface_resolver: InterfaceResolver,
    rate_tracker: RateTracker,
}

impl Default for NetscopeState {
    fn default() -> Self {
        Self::new()
    }
}

impl NetscopeState {
    pub fn new() -> Self {
        Self {
            health: ConnectionHealth::Connecting,
            daemon_status: None,
            processes: HashMap::new(),
            flows: HashMap::new(),
            ipc_flow_index: HashMap::new(),
            iface_resolver: InterfaceResolver::new(),
            rate_tracker: RateTracker::default(),
        }
    }

    pub fn apply_stream_event(&mut self, event: StreamEvent) {
        self.apply_stream_event_at(event, Instant::now());
    }

    pub fn apply_stream_event_at(&mut self, event: StreamEvent, now: Instant) {
        match event {
            StreamEvent::HealthChanged(health) => {
                self.health = health;
            }
            StreamEvent::SnapshotLoaded(snap) => {
                self.apply_snapshot(snap, now);
            }
            StreamEvent::StateReset => {
                self.reset_state();
            }
            StreamEvent::DaemonConnected(hello) => {
                let watermark = self
                    .daemon_status
                    .as_ref()
                    .map(|s| s.committed_watermark)
                    .unwrap_or(0);
                self.daemon_status = Some(DaemonStatus {
                    instance_id: hello.instance_id,
                    daemon_pid: hello.daemon_pid,
                    uptime_ms: hello.uptime_ms,
                    current_seq: hello.current_seq,
                    committed_watermark: watermark,
                    active_flow_count: hello.active_flow_count,
                    protocol_version: hello.protocol_version,
                    schema_version: hello.schema_version,
                    is_admin: hello.is_admin,
                    client_uid: hello.client_uid,
                });
            }
            StreamEvent::ProcessEvent(ev) => {
                if let Some(status) = &mut self.daemon_status {
                    status.current_seq = status.current_seq.max(ev.seq);
                }
                self.apply_process_event(ev);
            }
            StreamEvent::FlowDelta(delta) => {
                if let Some(status) = &mut self.daemon_status {
                    status.current_seq = status.current_seq.max(delta.seq);
                }
                self.apply_flow_delta(delta);
            }
            StreamEvent::Heartbeat(hb) => {
                if let Some(status) = &mut self.daemon_status {
                    status.current_seq = status.current_seq.max(hb.current_seq);
                    status.active_flow_count = hb.active_flow_count;
                }
            }
            StreamEvent::HistoryLoaded(_) | StreamEvent::HistoryFailed(_) => {}
        }
    }

    pub fn refresh_rates(&mut self) -> bool {
        self.refresh_rates_at(Instant::now())
    }

    pub fn refresh_rates_at(&mut self, now: Instant) -> bool {
        self.rate_tracker.sample_at(now, &self.flows)
    }

    pub const fn health(&self) -> &ConnectionHealth {
        &self.health
    }

    pub const fn daemon_status(&self) -> Option<&DaemonStatus> {
        self.daemon_status.as_ref()
    }

    pub fn process_count(&self) -> usize {
        self.processes.len()
    }

    pub fn flow_counts(&self) -> (usize, usize, usize) {
        let mut active = 0;
        let mut idle = 0;
        let mut closed = 0;
        for flow in self.flows.values() {
            match flow.state {
                FlowState::Active => active += 1,
                FlowState::Idle => idle += 1,
                FlowState::Closed => closed += 1,
            }
        }
        (active, idle, closed)
    }

    pub fn total_stats(&self) -> TrafficCounters {
        let mut total = TrafficCounters::default();
        for flow in self.flows.values() {
            total.accumulate(&flow.stats);
        }
        total
    }

    pub const fn total_rates(&self) -> TrafficRates {
        self.rate_tracker.total_rates()
    }

    pub fn sparkline_history(&self) -> &VecDeque<RateSample> {
        self.rate_tracker.history()
    }

    pub fn interface_rates(&self) -> &HashMap<String, TrafficRates> {
        self.rate_tracker.interface_rates()
    }

    pub fn process_info(&self, key: ProcessKey) -> Option<&ProcessInfo> {
        self.processes.get(&key).map(|p| &p.info)
    }

    pub fn all_flows(&self) -> impl Iterator<Item = &FlowRecord> {
        self.flows.values()
    }

    pub fn flow(&self, key: &CanonicalFlowKey) -> Option<&FlowRecord> {
        self.flows.get(key)
    }

    /// Aggregates active/idle/closed flows, process counts, byte totals, and live rates per interface.
    pub fn interface_summaries(&self) -> Vec<InterfaceSummary> {
        struct Accum {
            active: usize,
            idle: usize,
            closed: usize,
            procs: HashSet<ProcessKey>,
            stats: TrafficCounters,
        }

        let mut map: HashMap<&str, Accum> = HashMap::new();
        for flow in self.flows.values() {
            let name = flow.interface_name.as_deref().unwrap_or("(unresolved)");
            let acc = map.entry(name).or_insert_with(|| Accum {
                active: 0,
                idle: 0,
                closed: 0,
                procs: HashSet::new(),
                stats: TrafficCounters::default(),
            });
            acc.procs.insert(flow.key.process);
            acc.stats.accumulate(&flow.stats);
            match flow.state {
                FlowState::Active => acc.active += 1,
                FlowState::Idle => acc.idle += 1,
                FlowState::Closed => acc.closed += 1,
            }
        }

        // Preserve interfaces with recent rate samples even if all flows were cleared.
        for name in self.rate_tracker.interface_rates().keys() {
            map.entry(name.as_str()).or_insert_with(|| Accum {
                active: 0,
                idle: 0,
                closed: 0,
                procs: HashSet::new(),
                stats: TrafficCounters::default(),
            });
        }

        let mut out: Vec<InterfaceSummary> = map
            .into_iter()
            .map(|(name, acc)| {
                let rates = self
                    .rate_tracker
                    .interface_rates()
                    .get(name)
                    .copied()
                    .unwrap_or_default();
                InterfaceSummary {
                    interface_name: name.to_owned(),
                    active_flows: acc.active,
                    idle_flows: acc.idle,
                    closed_flows: acc.closed,
                    process_count: acc.procs.len(),
                    stats: acc.stats,
                    rates,
                }
            })
            .collect();

        out.sort_by(|a, b| {
            b.rates
                .total_bps()
                .cmp(&a.rates.total_bps())
                .then_with(|| b.stats.total_bytes().cmp(&a.stats.total_bytes()))
                .then_with(|| a.interface_name.cmp(&b.interface_name))
        });
        out
    }

    pub fn flows_for_process(
        &self,
        key: ProcessKey,
        include_descendants: bool,
    ) -> Vec<&FlowRecord> {
        let info_map = self.process_info_map();
        let allowed = if include_descendants {
            collect_subtree_keys(key, &info_map)
        } else {
            let mut set = HashSet::new();
            set.insert(key);
            set
        };

        let mut matching: Vec<&FlowRecord> = self
            .flows
            .values()
            .filter(|f| allowed.contains(&f.key.process))
            .collect();

        matching.sort_by(|a, b| a.cmp_live_priority(b));
        matching
    }

    pub fn build_tree_rows(
        &self,
        expanded: Option<&HashSet<ProcessKey>>,
        sort_by: ProcessSortBy,
        sort_dir: SortDirection,
    ) -> Vec<ProcessTreeRow> {
        let info_map = self.process_info_map();
        build_process_tree(
            &info_map,
            &self.flows,
            self.rate_tracker.process_rates(),
            expanded,
            sort_by,
            sort_dir,
        )
    }

    pub fn build_flat_rows(
        &self,
        sort_by: ProcessSortBy,
        sort_dir: SortDirection,
    ) -> Vec<ProcessTreeRow> {
        let info_map = self.process_info_map();
        build_flat_processes(
            &info_map,
            &self.flows,
            self.rate_tracker.process_rates(),
            sort_by,
            sort_dir,
        )
    }

    fn process_info_map(&self) -> HashMap<ProcessKey, ProcessInfo> {
        self.processes
            .iter()
            .map(|(&k, entry)| (k, entry.info.clone()))
            .collect()
    }

    fn reset_state(&mut self) {
        self.daemon_status = None;
        self.processes.clear();
        self.flows.clear();
        self.ipc_flow_index.clear();
        self.rate_tracker.reset();
    }

    fn apply_snapshot(&mut self, snap: DatabaseSnapshot, now: Instant) {
        self.processes.clear();
        for proc_info in snap.processes {
            self.processes.insert(
                proc_info.key,
                StoredProcess {
                    info: proc_info,
                    is_placeholder: false,
                },
            );
        }

        self.flows.clear();
        for flow in snap.active_flows {
            self.flows.insert(flow.key, flow);
        }
        self.ipc_flow_index.clear();

        let prev_uptime = self
            .daemon_status
            .as_ref()
            .map(|s| s.uptime_ms)
            .unwrap_or(0);
        let prev_proto = self
            .daemon_status
            .as_ref()
            .map(|s| s.protocol_version)
            .unwrap_or(crate::ipc::PROTOCOL_VERSION);
        let prev_ipc_schema = self
            .daemon_status
            .as_ref()
            .map(|s| s.schema_version)
            .unwrap_or(crate::ipc::IPC_SCHEMA_VERSION);
        let default_uid = crate::net::current_euid();
        let prev_is_admin = self
            .daemon_status
            .as_ref()
            .map(|s| s.is_admin)
            .unwrap_or(default_uid == 0);
        let prev_client_uid = self
            .daemon_status
            .as_ref()
            .map(|s| s.client_uid)
            .unwrap_or(default_uid);

        self.daemon_status = Some(DaemonStatus {
            instance_id: snap.instance_id,
            daemon_pid: snap.daemon_pid,
            uptime_ms: prev_uptime,
            current_seq: snap.committed_watermark,
            committed_watermark: snap.committed_watermark,
            active_flow_count: u32::try_from(self.flows.len()).unwrap_or(u32::MAX),
            protocol_version: prev_proto,
            schema_version: prev_ipc_schema,
            is_admin: prev_is_admin,
            client_uid: prev_client_uid,
        });

        self.rate_tracker.seed_baseline(now, &self.flows);
    }

    fn apply_process_event(&mut self, ev: ProcessEventFrame) {
        let key = ev.key;
        let change = ev.change_type;

        match self.processes.get_mut(&key) {
            Some(existing) => {
                if !ev.name.is_empty() {
                    existing.info.name = ev.name;
                }
                if !ev.exe_path.is_empty() {
                    existing.info.exe_path = ev.exe_path;
                }
                if ev.parent.is_some() {
                    existing.info.parent = ev.parent;
                }
                if ev.uid.is_some() {
                    existing.info.uid = ev.uid;
                }
                if ev.end_time.is_some() || change == ProcessChangeType::Closed {
                    existing.info.end_time = ev.end_time.or(existing.info.end_time);
                }
                existing.is_placeholder = false;
            }
            None => {
                self.processes.insert(
                    key,
                    StoredProcess {
                        info: ev.into_process_info(),
                        is_placeholder: false,
                    },
                );
            }
        }
    }

    fn apply_flow_delta(&mut self, delta: FlowDeltaFrame) {
        let Some(canonical_key) = self.resolve_flow_key(&delta) else {
            return;
        };

        self.ipc_flow_index.insert(delta.flow_id, canonical_key);
        let resolved_iface = self
            .iface_resolver
            .resolve(delta.ifindex)
            .map(str::to_owned);
        let delta_hostname = (!delta.hostname.is_empty()).then_some(delta.hostname);

        match self.flows.get_mut(&canonical_key) {
            Some(existing) => {
                existing.ipc_flow_id = Some(delta.flow_id);
                if existing.uid.is_none() {
                    existing.uid = delta.uid;
                }
                existing.stats = delta.stats;
                existing.last_seen_ms = delta.last_seen_ms;
                existing.state = delta.state;
                existing.close_reason = delta.close_reason;

                if delta.ifindex != 0 {
                    existing.ifindex = delta.ifindex;
                }
                if resolved_iface.is_some() {
                    existing.interface_name = resolved_iface;
                }
                if delta_hostname.is_some() {
                    existing.hostname = delta_hostname;
                }
            }
            None => {
                self.flows.insert(
                    canonical_key,
                    FlowRecord {
                        key: canonical_key,
                        uid: delta.uid,
                        db_flow_id: None,
                        ipc_flow_id: Some(delta.flow_id),
                        hostname: delta_hostname,
                        ifindex: delta.ifindex,
                        interface_name: resolved_iface,
                        stats: delta.stats,
                        first_seen_ms: delta.first_seen_ms,
                        last_seen_ms: delta.last_seen_ms,
                        state: delta.state,
                        close_reason: delta.close_reason,
                    },
                );
            }
        }
    }

    /// Resolves `FLOW_DELTA` to a `CanonicalFlowKey`, handling `start_time == 0` on
    /// `Updated`/`Closed` and reconciling flows first loaded from SQLite.
    fn resolve_flow_key(&mut self, delta: &FlowDeltaFrame) -> Option<CanonicalFlowKey> {
        if let Some(proc_key) = delta.process_key() {
            self.processes
                .entry(proc_key)
                .and_modify(|existing| {
                    if existing.info.uid.is_none() {
                        existing.info.uid = delta.uid;
                    }
                })
                .or_insert_with(|| StoredProcess {
                    info: ProcessInfo {
                        key: proc_key,
                        parent: None,
                        name: format!("pid:{}", proc_key.pid),
                        exe_path: String::new(),
                        end_time: None,
                        uid: delta.uid,
                    },
                    is_placeholder: true,
                });
            return Some(CanonicalFlowKey {
                process: proc_key,
                protocol: delta.protocol,
                local: delta.source,
                remote: delta.destination,
            });
        }

        if let Some(&key) = self.ipc_flow_index.get(&delta.flow_id) {
            return Some(key);
        }

        // Fallback 1: match flow loaded from SQLite by `(pid, protocol, local, remote)`.
        if let Some(key) = self
            .flows
            .values()
            .filter(|f| {
                f.key.process.pid == delta.pid
                    && f.key.protocol == delta.protocol
                    && f.key.local == delta.source
                    && f.key.remote == delta.destination
            })
            .max_by_key(|f| (f.state != FlowState::Closed, f.last_seen_ms))
            .map(|f| f.key)
        {
            return Some(key);
        }

        // Fallback 2: attach to the newest running process matching `delta.pid` (never create `(pid, 0)`).
        let proc_key = self
            .processes
            .values()
            .filter(|p| p.info.key.pid == delta.pid && p.info.is_running())
            .max_by_key(|p| p.info.key.start_time)
            .map(|p| p.info.key)?;

        Some(CanonicalFlowKey {
            process: proc_key,
            protocol: delta.protocol,
            local: delta.source,
            remote: delta.destination,
        })
    }
}

#[cfg(test)]
mod tests {
    use std::net::{IpAddr, Ipv4Addr};
    use std::time::Duration;

    use super::*;
    use crate::ipc::{DaemonHelloFrame, FlowChangeType};
    use crate::model::{CloseReason, Endpoint, Protocol};

    #[test]
    fn reconciles_sqlite_flow_with_ipc_zero_start_time_delta() {
        let mut state = NetscopeState::new();
        let proc_key = ProcessKey::new(5988, 1_700_000_000_000);
        let local = Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 22);
        let remote = Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 2)), 59237);
        let canonical = CanonicalFlowKey {
            process: proc_key,
            protocol: Protocol::Tcp,
            local,
            remote,
        };

        // 1. SQLite snapshot loads flow with db_flow_id=42 (no ipc_flow_id yet)
        let snap = DatabaseSnapshot {
            schema_version: 5,
            instance_id: 123,
            committed_watermark: 10,
            daemon_pid: 4000,
            started_at_ms: 1_700_000_000_000,
            processes: vec![ProcessInfo {
                key: proc_key,
                parent: None,
                name: String::from("sshd"),
                exe_path: String::from("/usr/sbin/sshd"),
                end_time: None,
                uid: Some(0),
            }],
            active_flows: vec![FlowRecord {
                key: canonical,
                uid: Some(0),
                db_flow_id: Some(42),
                ipc_flow_id: None,
                hostname: None,
                ifindex: 0,
                interface_name: Some(String::from("enp0s3")),
                stats: TrafficCounters {
                    upload_bytes: 100,
                    download_bytes: 200,
                    upload_packets: 1,
                    download_packets: 2,
                },
                first_seen_ms: 1000,
                last_seen_ms: 2000,
                state: FlowState::Active,
                close_reason: CloseReason::NotClosed,
            }],
        };

        let t0 = Instant::now();
        state.apply_stream_event_at(StreamEvent::SnapshotLoaded(snap), t0);
        assert_eq!(state.flow_counts(), (1, 0, 0));

        // 2. Live FLOW_DELTA(Updated) arrives with flow_id=1 and process_start_time=0
        state.apply_stream_event_at(
            StreamEvent::FlowDelta(FlowDeltaFrame {
                seq: 11,
                change_type: FlowChangeType::Updated,
                flow_id: 1,
                pid: 5988,
                process_start_time: 0,
                uid: Some(0),
                source: local,
                destination: remote,
                protocol: Protocol::Tcp,
                stats: TrafficCounters {
                    upload_bytes: 600,
                    download_bytes: 1200,
                    upload_packets: 4,
                    download_packets: 8,
                },
                first_seen_ms: 1000,
                last_seen_ms: 3000,
                state: FlowState::Active,
                close_reason: CloseReason::NotClosed,
                hostname: String::new(),
                ifindex: 0,
            }),
            t0 + Duration::from_millis(200),
        );

        // Must NOT create a duplicate flow or a bogus (5988, 0) process!
        assert_eq!(state.process_count(), 1);
        assert_eq!(state.flow_counts(), (1, 0, 0));

        let updated = state.flows.get(&canonical).unwrap();
        assert_eq!(updated.ipc_flow_id, Some(1));
        assert_eq!(updated.interface_name.as_deref(), Some("enp0s3"));
        assert_eq!(updated.stats.upload_bytes, 600);

        // 3. Rate tick computes 500 B/s UP, 1000 B/s DOWN over 1s
        assert!(state.refresh_rates_at(t0 + Duration::from_secs(1)));
        assert_eq!(state.total_rates().upload_bps, 500);
        assert_eq!(state.total_rates().download_bps, 1_000);
    }

    #[test]
    fn placeholder_process_is_enriched_when_process_event_arrives() {
        let mut state = NetscopeState::new();
        let proc_key = ProcessKey::new(923, 55_000);
        let local = Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 38418);
        let remote = Endpoint::new(IpAddr::V4(Ipv4Addr::new(192, 168, 60, 144)), 53);

        state.apply_stream_event(StreamEvent::DaemonConnected(DaemonHelloFrame {
            instance_id: 1,
            protocol_version: 1,
            schema_version: 4,
            daemon_pid: 10,
            uptime_ms: 500,
            current_seq: 0,
            active_flow_count: 0,
            is_admin: false,
            client_uid: 1000,
        }));

        state.apply_stream_event(StreamEvent::FlowDelta(FlowDeltaFrame {
            seq: 1,
            change_type: FlowChangeType::Created,
            flow_id: 2,
            pid: 923,
            process_start_time: 55_000,
            uid: Some(1000),
            source: local,
            destination: remote,
            protocol: Protocol::Udp,
            stats: TrafficCounters {
                upload_bytes: 40,
                download_bytes: 0,
                upload_packets: 1,
                download_packets: 0,
            },
            first_seen_ms: 100,
            last_seen_ms: 100,
            state: FlowState::Active,
            close_reason: CloseReason::NotClosed,
            hostname: String::new(),
            ifindex: 0,
        }));
        assert_eq!(state.process_info(proc_key).unwrap().name, "pid:923");
        assert_eq!(state.process_info(proc_key).unwrap().uid, Some(1000));

        state.apply_stream_event(StreamEvent::ProcessEvent(ProcessEventFrame {
            seq: 2,
            change_type: ProcessChangeType::Created,
            key: proc_key,
            end_time: None,
            parent: None,
            uid: Some(1000),
            name: String::from("systemd-resolve"),
            exe_path: String::from("/usr/lib/systemd/systemd-resolved"),
        }));
        assert_eq!(
            state.process_info(proc_key).unwrap().name,
            "systemd-resolve"
        );
    }

    #[test]
    fn aggregates_interface_summaries_and_supports_cloning() {
        let mut state = NetscopeState::new();
        let p1 = ProcessKey::new(100, 1000);
        let k1 = CanonicalFlowKey {
            process: p1,
            protocol: Protocol::Tcp,
            local: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 40000),
            remote: Endpoint::new(IpAddr::V4(Ipv4Addr::new(1, 1, 1, 1)), 443),
        };
        let k2 = CanonicalFlowKey {
            process: ProcessKey::new(200, 2000),
            protocol: Protocol::Udp,
            local: Endpoint::new(IpAddr::V4(Ipv4Addr::new(127, 0, 0, 1)), 5353),
            remote: Endpoint::new(IpAddr::V4(Ipv4Addr::new(127, 0, 0, 1)), 53),
        };

        let snap = DatabaseSnapshot {
            schema_version: 5,
            instance_id: 77,
            committed_watermark: 1,
            daemon_pid: 500,
            started_at_ms: 1_700_000_000_000,
            processes: vec![],
            active_flows: vec![
                FlowRecord {
                    key: k1,
                    uid: Some(1000),
                    db_flow_id: Some(1),
                    ipc_flow_id: None,
                    hostname: None,
                    ifindex: 2,
                    interface_name: Some(String::from("enp0s3")),
                    stats: TrafficCounters {
                        upload_bytes: 500,
                        download_bytes: 1500,
                        upload_packets: 5,
                        download_packets: 10,
                    },
                    first_seen_ms: 100,
                    last_seen_ms: 200,
                    state: FlowState::Active,
                    close_reason: CloseReason::NotClosed,
                },
                FlowRecord {
                    key: k2,
                    uid: Some(1000),
                    db_flow_id: Some(2),
                    ipc_flow_id: None,
                    hostname: None,
                    ifindex: 1,
                    interface_name: Some(String::from("lo")),
                    stats: TrafficCounters {
                        upload_bytes: 64,
                        download_bytes: 64,
                        upload_packets: 1,
                        download_packets: 1,
                    },
                    first_seen_ms: 100,
                    last_seen_ms: 200,
                    state: FlowState::Idle,
                    close_reason: CloseReason::NotClosed,
                },
            ],
        };

        state.apply_stream_event(StreamEvent::SnapshotLoaded(snap));
        let frozen = state.clone();

        let summaries = frozen.interface_summaries();
        assert_eq!(summaries.len(), 2);
        assert_eq!(summaries[0].interface_name, "enp0s3");
        assert_eq!(summaries[0].active_flows, 1);
        assert_eq!(summaries[0].stats.total_bytes(), 2000);
        assert_eq!(summaries[1].interface_name, "lo");
        assert_eq!(summaries[1].idle_flows, 1);
        assert!(frozen.flow(&k1).is_some());
    }

    #[test]
    fn flows_for_process_sorts_by_state_then_total_usage() {
        let mut state = NetscopeState::new();
        let proc_key = ProcessKey::new(42, 1000);

        let make_key = |port: u16| CanonicalFlowKey {
            process: proc_key,
            protocol: Protocol::Tcp,
            local: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), port),
            remote: Endpoint::new(IpAddr::V4(Ipv4Addr::new(1, 1, 1, 1)), 443),
        };
        let make_flow = |port: u16, up: u64, down: u64, flow_state: FlowState| FlowRecord {
            key: make_key(port),
            uid: Some(1000),
            db_flow_id: None,
            ipc_flow_id: Some(u64::from(port)),
            hostname: None,
            ifindex: 2,
            interface_name: Some(String::from("enp0s3")),
            stats: TrafficCounters {
                upload_bytes: up,
                download_bytes: down,
                upload_packets: 1,
                download_packets: 1,
            },
            first_seen_ms: 10,
            last_seen_ms: 20,
            state: flow_state,
            close_reason: CloseReason::NotClosed,
        };

        let snap = DatabaseSnapshot {
            schema_version: 5,
            instance_id: 1,
            committed_watermark: 1,
            daemon_pid: 10,
            started_at_ms: 1000,
            processes: vec![],
            active_flows: vec![
                // Closed flow has the highest bytes overall, but must still appear last.
                make_flow(1001, 50_000, 50_000, FlowState::Closed),
                make_flow(1002, 500, 1_500, FlowState::Idle),
                make_flow(1003, 100, 200, FlowState::Active),
                make_flow(1004, 3_000, 1_000, FlowState::Active),
                make_flow(1005, 5_000, 5_000, FlowState::Idle),
            ],
        };

        state.apply_stream_event(StreamEvent::SnapshotLoaded(snap));

        let ordered = state.flows_for_process(proc_key, true);
        let ports: Vec<u16> = ordered.iter().map(|f| f.key.local.port).collect();
        assert_eq!(ports, vec![1004, 1003, 1005, 1002, 1001]);
    }
}
