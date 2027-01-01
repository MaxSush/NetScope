use std::cmp::Ordering;
use std::collections::{HashMap, HashSet};

use crate::model::{
    CanonicalFlowKey, FlowRecord, FlowState, ProcessInfo, ProcessKey, ProcessSummary,
    TrafficCounters, TrafficRates,
};

const MAX_TREE_DEPTH: usize = 16;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ProcessSortBy {
    DownRate,
    UpRate,
    TotalBytes,
    ActiveFlows,
    Pid,
    Name,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SortDirection {
    Ascending,
    Descending,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProcessTreeRow {
    pub summary: ProcessSummary,
    pub depth: usize,
    pub has_children: bool,
    pub is_last_sibling: bool,
}

/// Computes `self_*` summaries per process from active/known flows.
pub fn compute_process_summaries(
    processes: &HashMap<ProcessKey, ProcessInfo>,
    flows: &HashMap<CanonicalFlowKey, FlowRecord>,
    process_rates: &HashMap<ProcessKey, TrafficRates>,
) -> HashMap<ProcessKey, ProcessSummary> {
    compute_direct_data(processes, flows, process_rates).0
}

fn compute_direct_data(
    processes: &HashMap<ProcessKey, ProcessInfo>,
    flows: &HashMap<CanonicalFlowKey, FlowRecord>,
    process_rates: &HashMap<ProcessKey, TrafficRates>,
) -> (
    HashMap<ProcessKey, ProcessSummary>,
    HashMap<ProcessKey, HashMap<String, u64>>,
) {
    struct DirectAccum {
        stats: TrafficCounters,
        active: usize,
        idle: usize,
        closed: usize,
        iface_bytes: HashMap<String, u64>,
    }

    let mut accum_map: HashMap<ProcessKey, DirectAccum> = HashMap::new();

    for flow in flows.values() {
        let entry = accum_map
            .entry(flow.key.process)
            .or_insert_with(|| DirectAccum {
                stats: TrafficCounters::default(),
                active: 0,
                idle: 0,
                closed: 0,
                iface_bytes: HashMap::new(),
            });

        entry.stats.accumulate(&flow.stats);
        match flow.state {
            FlowState::Active => entry.active += 1,
            FlowState::Idle => entry.idle += 1,
            FlowState::Closed => entry.closed += 1,
        }

        if let Some(iface) = flow.interface_name.as_deref() {
            let bytes = entry.iface_bytes.entry(iface.to_owned()).or_insert(0);
            *bytes = bytes.saturating_add(flow.stats.total_bytes());
        }
    }

    let mut iface_maps = HashMap::with_capacity(processes.len());
    let summaries = processes
        .iter()
        .map(|(&key, info)| {
            let acc = accum_map.remove(&key);
            let (self_stats, active_flows, idle_flows, closed_flows, iface_bytes) = match acc {
                Some(a) => (a.stats, a.active, a.idle, a.closed, a.iface_bytes),
                None => (TrafficCounters::default(), 0, 0, 0, HashMap::new()),
            };

            let primary_interface = pick_primary_interface(&iface_bytes);
            if !iface_bytes.is_empty() {
                iface_maps.insert(key, iface_bytes);
            }

            let self_rates = process_rates.get(&key).copied().unwrap_or_default();

            let summary = ProcessSummary {
                info: info.clone(),
                self_stats,
                subtree_stats: self_stats,
                self_rates,
                subtree_rates: self_rates,
                active_flows,
                idle_flows,
                closed_flows,
                primary_interface,
            };
            (key, summary)
        })
        .collect();

    (summaries, iface_maps)
}

fn pick_primary_interface(iface_bytes: &HashMap<String, u64>) -> Option<String> {
    iface_bytes
        .iter()
        .max_by(|(name_a, bytes_a), (name_b, bytes_b)| {
            bytes_a.cmp(bytes_b).then_with(|| name_b.cmp(name_a))
        })
        .map(|(name, _)| name.clone())
}

/// Builds a flattened hierarchy tree aggregating `subtree_*` metrics, flow counts,
/// and dominant interface bottom-up.
///
/// If `expanded` is `Some(set)`, children of collapsed nodes are omitted from the output
/// while still contributing to their parent's subtree metrics.
pub fn build_process_tree(
    processes: &HashMap<ProcessKey, ProcessInfo>,
    flows: &HashMap<CanonicalFlowKey, FlowRecord>,
    process_rates: &HashMap<ProcessKey, TrafficRates>,
    expanded: Option<&HashSet<ProcessKey>>,
    sort_by: ProcessSortBy,
    sort_dir: SortDirection,
) -> Vec<ProcessTreeRow> {
    let (mut summaries, iface_maps) = compute_direct_data(processes, flows, process_rates);

    // Build parent -> children adjacency list (missing parents promote node to root).
    let mut children_map: HashMap<Option<ProcessKey>, Vec<ProcessKey>> = HashMap::new();
    for (&key, info) in processes {
        let effective_parent = info
            .parent
            .filter(|parent_key| *parent_key != key && processes.contains_key(parent_key));
        children_map.entry(effective_parent).or_default().push(key);
    }

    // Aggregate subtree metrics bottom-up from roots (with cycle protection).
    let roots = children_map.get(&None).cloned().unwrap_or_default();
    let mut visited = HashSet::new();
    for &root in &roots {
        aggregate_subtree(
            root,
            &children_map,
            &mut summaries,
            &iface_maps,
            &mut visited,
            0,
        );
    }

    // Also aggregate any disconnected cycle components not reached from a root.
    let all_keys: Vec<ProcessKey> = processes.keys().copied().collect();
    for key in all_keys {
        if !visited.contains(&key) {
            aggregate_subtree(
                key,
                &children_map,
                &mut summaries,
                &iface_maps,
                &mut visited,
                0,
            );
        }
    }

    // Flatten into visible sorted rows.
    let mut rows = Vec::new();
    let mut emit_visited = HashSet::new();
    let mut sorted_roots = roots;
    sort_keys(&mut sorted_roots, &summaries, sort_by, sort_dir, true);

    let root_count = sorted_roots.len();
    for (idx, root) in sorted_roots.into_iter().enumerate() {
        flatten_recursive(
            root,
            0,
            idx + 1 == root_count,
            &children_map,
            &summaries,
            expanded,
            sort_by,
            sort_dir,
            &mut emit_visited,
            &mut rows,
        );
    }

    rows
}

/// Builds a flat (depth 0) process list sorted by direct `self_*` metrics.
pub fn build_flat_processes(
    processes: &HashMap<ProcessKey, ProcessInfo>,
    flows: &HashMap<CanonicalFlowKey, FlowRecord>,
    process_rates: &HashMap<ProcessKey, TrafficRates>,
    sort_by: ProcessSortBy,
    sort_dir: SortDirection,
) -> Vec<ProcessTreeRow> {
    let summaries = compute_process_summaries(processes, flows, process_rates);
    let mut keys: Vec<ProcessKey> = summaries.keys().copied().collect();
    sort_keys(&mut keys, &summaries, sort_by, sort_dir, false);

    let total = keys.len();
    keys.into_iter()
        .enumerate()
        .filter_map(|(idx, key)| {
            summaries.get(&key).cloned().map(|summary| ProcessTreeRow {
                summary,
                depth: 0,
                has_children: false,
                is_last_sibling: idx + 1 == total,
            })
        })
        .collect()
}

/// Collects `root` plus all descendant `ProcessKey`s reachable in `processes`.
pub fn collect_subtree_keys(
    root: ProcessKey,
    processes: &HashMap<ProcessKey, ProcessInfo>,
) -> HashSet<ProcessKey> {
    let mut children_map: HashMap<ProcessKey, Vec<ProcessKey>> = HashMap::new();
    for (&key, info) in processes {
        if let Some(parent) = info
            .parent
            .filter(|p| *p != key && processes.contains_key(p))
        {
            children_map.entry(parent).or_default().push(key);
        }
    }

    let mut result = HashSet::new();
    let mut stack = vec![root];
    while let Some(curr) = stack.pop() {
        if !result.insert(curr) {
            continue;
        }
        if let Some(children) = children_map.get(&curr) {
            stack.extend(children.iter().copied());
        }
    }
    result
}

#[derive(Default)]
struct SubtreeAccum {
    stats: TrafficCounters,
    rates: TrafficRates,
    active_flows: usize,
    idle_flows: usize,
    closed_flows: usize,
    iface_bytes: HashMap<String, u64>,
}

fn self_accum(
    key: ProcessKey,
    summaries: &HashMap<ProcessKey, ProcessSummary>,
    iface_maps: &HashMap<ProcessKey, HashMap<String, u64>>,
) -> SubtreeAccum {
    match summaries.get(&key) {
        Some(s) => SubtreeAccum {
            stats: s.self_stats,
            rates: s.self_rates,
            active_flows: s.active_flows,
            idle_flows: s.idle_flows,
            closed_flows: s.closed_flows,
            iface_bytes: iface_maps.get(&key).cloned().unwrap_or_default(),
        },
        None => SubtreeAccum::default(),
    }
}

fn aggregate_subtree(
    key: ProcessKey,
    children_map: &HashMap<Option<ProcessKey>, Vec<ProcessKey>>,
    summaries: &mut HashMap<ProcessKey, ProcessSummary>,
    iface_maps: &HashMap<ProcessKey, HashMap<String, u64>>,
    visited: &mut HashSet<ProcessKey>,
    depth: usize,
) -> SubtreeAccum {
    if !visited.insert(key) {
        return SubtreeAccum::default();
    }
    if depth >= MAX_TREE_DEPTH {
        return self_accum(key, summaries, iface_maps);
    }

    let children = children_map.get(&Some(key)).cloned().unwrap_or_default();
    let mut total = self_accum(key, summaries, iface_maps);

    for child in children {
        let child_acc = aggregate_subtree(
            child,
            children_map,
            summaries,
            iface_maps,
            visited,
            depth + 1,
        );
        total.stats.accumulate(&child_acc.stats);
        total.rates.upload_bps = total
            .rates
            .upload_bps
            .saturating_add(child_acc.rates.upload_bps);
        total.rates.download_bps = total
            .rates
            .download_bps
            .saturating_add(child_acc.rates.download_bps);
        total.active_flows = total.active_flows.saturating_add(child_acc.active_flows);
        total.idle_flows = total.idle_flows.saturating_add(child_acc.idle_flows);
        total.closed_flows = total.closed_flows.saturating_add(child_acc.closed_flows);
        for (iface, bytes) in child_acc.iface_bytes {
            let entry = total.iface_bytes.entry(iface).or_insert(0);
            *entry = entry.saturating_add(bytes);
        }
    }

    if let Some(summary) = summaries.get_mut(&key) {
        summary.subtree_stats = total.stats;
        summary.subtree_rates = total.rates;
        summary.active_flows = total.active_flows;
        summary.idle_flows = total.idle_flows;
        summary.closed_flows = total.closed_flows;
        summary.primary_interface = pick_primary_interface(&total.iface_bytes);
    }

    total
}

#[allow(clippy::too_many_arguments)]
fn flatten_recursive(
    key: ProcessKey,
    depth: usize,
    is_last_sibling: bool,
    children_map: &HashMap<Option<ProcessKey>, Vec<ProcessKey>>,
    summaries: &HashMap<ProcessKey, ProcessSummary>,
    expanded: Option<&HashSet<ProcessKey>>,
    sort_by: ProcessSortBy,
    sort_dir: SortDirection,
    visited: &mut HashSet<ProcessKey>,
    out: &mut Vec<ProcessTreeRow>,
) {
    if depth >= MAX_TREE_DEPTH || !visited.insert(key) {
        return;
    }

    let Some(summary) = summaries.get(&key).cloned() else {
        return;
    };

    let mut children = children_map.get(&Some(key)).cloned().unwrap_or_default();
    let has_children = !children.is_empty();

    out.push(ProcessTreeRow {
        summary,
        depth,
        has_children,
        is_last_sibling,
    });

    let is_expanded = expanded.is_none_or(|set| set.contains(&key));
    if has_children && is_expanded {
        sort_keys(&mut children, summaries, sort_by, sort_dir, true);
        let child_count = children.len();
        for (idx, child) in children.into_iter().enumerate() {
            flatten_recursive(
                child,
                depth + 1,
                idx + 1 == child_count,
                children_map,
                summaries,
                expanded,
                sort_by,
                sort_dir,
                visited,
                out,
            );
        }
    }
}

fn sort_keys(
    keys: &mut [ProcessKey],
    summaries: &HashMap<ProcessKey, ProcessSummary>,
    sort_by: ProcessSortBy,
    sort_dir: SortDirection,
    use_subtree: bool,
) {
    keys.sort_by(|a, b| {
        let ord = match (summaries.get(a), summaries.get(b)) {
            (Some(sa), Some(sb)) => compare_summaries(sa, sb, sort_by, use_subtree),
            _ => a.cmp(b),
        };
        let directed = match sort_dir {
            SortDirection::Ascending => ord,
            SortDirection::Descending => ord.reverse(),
        };
        directed.then_with(|| a.cmp(b))
    });
}

fn compare_summaries(
    a: &ProcessSummary,
    b: &ProcessSummary,
    sort_by: ProcessSortBy,
    use_subtree: bool,
) -> Ordering {
    let (rates_a, stats_a) = if use_subtree {
        (a.subtree_rates, a.subtree_stats)
    } else {
        (a.self_rates, a.self_stats)
    };
    let (rates_b, stats_b) = if use_subtree {
        (b.subtree_rates, b.subtree_stats)
    } else {
        (b.self_rates, b.self_stats)
    };

    match sort_by {
        ProcessSortBy::DownRate => rates_a.download_bps.cmp(&rates_b.download_bps),
        ProcessSortBy::UpRate => rates_a.upload_bps.cmp(&rates_b.upload_bps),
        ProcessSortBy::TotalBytes => stats_a.total_bytes().cmp(&stats_b.total_bytes()),
        ProcessSortBy::ActiveFlows => a.active_flows.cmp(&b.active_flows),
        ProcessSortBy::Pid => a.info.key.pid.cmp(&b.info.key.pid),
        ProcessSortBy::Name => a.info.name.to_lowercase().cmp(&b.info.name.to_lowercase()),
    }
}

#[cfg(test)]
mod tests {
    use std::net::{IpAddr, Ipv4Addr};

    use super::*;
    use crate::model::{CloseReason, Endpoint, Protocol};

    fn make_proc(pid: u32, start: u64, parent: Option<ProcessKey>, name: &str) -> ProcessInfo {
        ProcessInfo {
            key: ProcessKey::new(pid, start),
            parent,
            name: name.to_owned(),
            exe_path: String::from("/usr/lib/firefox/firefox"),
            end_time: None,
            uid: Some(1000),
        }
    }

    #[test]
    fn subtree_rolls_up_child_bytes_and_rates_separately_from_self() {
        let root_key = ProcessKey::new(100, 1000);
        let child_key = ProcessKey::new(101, 2000);

        let mut processes = HashMap::new();
        processes.insert(root_key, make_proc(100, 1000, None, "firefox"));
        processes.insert(
            child_key,
            make_proc(101, 2000, Some(root_key), "WebContent"),
        );

        let mut flows = HashMap::new();
        let flow_key = CanonicalFlowKey {
            process: child_key,
            protocol: Protocol::Tcp,
            local: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 50000),
            remote: Endpoint::new(IpAddr::V4(Ipv4Addr::new(1, 1, 1, 1)), 443),
        };
        flows.insert(
            flow_key,
            FlowRecord {
                key: flow_key,
                uid: Some(1000),
                db_flow_id: None,
                ipc_flow_id: Some(1),
                hostname: None,
                ifindex: 2,
                interface_name: Some(String::from("enp0s3")),
                stats: TrafficCounters {
                    upload_bytes: 500,
                    download_bytes: 2000,
                    upload_packets: 5,
                    download_packets: 10,
                },
                first_seen_ms: 10,
                last_seen_ms: 20,
                state: FlowState::Active,
                close_reason: CloseReason::NotClosed,
            },
        );

        let mut rates = HashMap::new();
        rates.insert(
            child_key,
            TrafficRates {
                upload_bps: 100,
                download_bps: 900,
            },
        );

        let rows = build_process_tree(
            &processes,
            &flows,
            &rates,
            None,
            ProcessSortBy::DownRate,
            SortDirection::Descending,
        );
        assert_eq!(rows.len(), 2);

        let root_row = &rows[0];
        assert_eq!(root_row.depth, 0);
        assert!(root_row.has_children);
        assert_eq!(root_row.summary.self_stats.total_bytes(), 0);
        assert_eq!(root_row.summary.subtree_stats.total_bytes(), 2500);
        assert_eq!(root_row.summary.subtree_rates.download_bps, 900);
        assert_eq!(root_row.summary.active_flows, 1);
        assert_eq!(
            root_row.summary.primary_interface.as_deref(),
            Some("enp0s3")
        );

        let child_row = &rows[1];
        assert_eq!(child_row.depth, 1);
        assert!(!child_row.has_children);
        assert_eq!(child_row.summary.self_stats.total_bytes(), 2500);

        // Collapsed root hides child while preserving parent's subtree rollup
        let collapsed_set = HashSet::new();
        let collapsed = build_process_tree(
            &processes,
            &flows,
            &rates,
            Some(&collapsed_set),
            ProcessSortBy::DownRate,
            SortDirection::Descending,
        );
        assert_eq!(collapsed.len(), 1);
        assert_eq!(collapsed[0].summary.subtree_stats.total_bytes(), 2500);
        assert_eq!(collapsed[0].summary.active_flows, 1);
        assert_eq!(
            collapsed[0].summary.primary_interface.as_deref(),
            Some("enp0s3")
        );
    }

    #[test]
    fn nested_parent_aggregates_child_flows_and_dominant_interface() {
        let gp = ProcessKey::new(1228, 1000);
        let parent = ProcessKey::new(3124, 2000);
        let child = ProcessKey::new(3169, 3000);

        let mut processes = HashMap::new();
        processes.insert(gp, make_proc(1228, 1000, None, "sshd"));
        processes.insert(parent, make_proc(3124, 2000, Some(gp), "sshd"));
        processes.insert(child, make_proc(3169, 3000, Some(parent), "sshd"));

        let fk1 = CanonicalFlowKey {
            process: child,
            protocol: Protocol::Tcp,
            local: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 22),
            remote: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 2)), 59237),
        };
        let fk2 = CanonicalFlowKey {
            process: parent,
            protocol: Protocol::Udp,
            local: Endpoint::new(IpAddr::V4(Ipv4Addr::new(127, 0, 0, 1)), 5353),
            remote: Endpoint::new(IpAddr::V4(Ipv4Addr::new(127, 0, 0, 1)), 53),
        };

        let mut flows = HashMap::new();
        flows.insert(
            fk1,
            FlowRecord {
                key: fk1,
                uid: Some(1000),
                db_flow_id: None,
                ipc_flow_id: Some(1),
                hostname: None,
                ifindex: 2,
                interface_name: Some(String::from("enp0s3")),
                stats: TrafficCounters {
                    upload_bytes: 3_000,
                    download_bytes: 1_000,
                    upload_packets: 10,
                    download_packets: 10,
                },
                first_seen_ms: 10,
                last_seen_ms: 20,
                state: FlowState::Active,
                close_reason: CloseReason::NotClosed,
            },
        );
        flows.insert(
            fk2,
            FlowRecord {
                key: fk2,
                uid: Some(1000),
                db_flow_id: None,
                ipc_flow_id: Some(2),
                hostname: None,
                ifindex: 1,
                interface_name: Some(String::from("lo")),
                stats: TrafficCounters {
                    upload_bytes: 50,
                    download_bytes: 50,
                    upload_packets: 1,
                    download_packets: 1,
                },
                first_seen_ms: 10,
                last_seen_ms: 20,
                state: FlowState::Idle,
                close_reason: CloseReason::NotClosed,
            },
        );

        let rows = build_process_tree(
            &processes,
            &flows,
            &HashMap::new(),
            None,
            ProcessSortBy::Pid,
            SortDirection::Ascending,
        );
        assert_eq!(rows.len(), 3);

        // Grandparent 1228 & Parent 3124 both get child's active flow + parent's idle flow (1/1)
        // and pick enp0s3 (4000 bytes) over lo (100 bytes).
        assert_eq!(rows[0].summary.active_flows, 1);
        assert_eq!(rows[0].summary.idle_flows, 1);
        assert_eq!(rows[0].summary.primary_interface.as_deref(), Some("enp0s3"));
        assert_eq!(rows[1].summary.active_flows, 1);
        assert_eq!(rows[1].summary.idle_flows, 1);
        assert_eq!(rows[1].summary.primary_interface.as_deref(), Some("enp0s3"));
    }
}
