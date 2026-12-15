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

    processes
        .iter()
        .map(|(&key, info)| {
            let acc = accum_map.remove(&key);
            let (self_stats, active_flows, idle_flows, closed_flows, primary_interface) = match acc
            {
                Some(a) => {
                    let top_iface = a
                        .iface_bytes
                        .into_iter()
                        .max_by(|(name_a, bytes_a), (name_b, bytes_b)| {
                            bytes_a.cmp(bytes_b).then_with(|| name_b.cmp(name_a))
                        })
                        .map(|(name, _)| name);
                    (a.stats, a.active, a.idle, a.closed, top_iface)
                }
                None => (TrafficCounters::default(), 0, 0, 0, None),
            };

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
        .collect()
}

/// Builds a flattened hierarchy tree aggregating `subtree_*` metrics bottom-up.
///
/// If `expanded` is `Some(set)`, children of collapsed nodes are omitted from the output
/// while still contributing to their parent's `subtree_*` totals.
pub fn build_process_tree(
    processes: &HashMap<ProcessKey, ProcessInfo>,
    flows: &HashMap<CanonicalFlowKey, FlowRecord>,
    process_rates: &HashMap<ProcessKey, TrafficRates>,
    expanded: Option<&HashSet<ProcessKey>>,
    sort_by: ProcessSortBy,
    sort_dir: SortDirection,
) -> Vec<ProcessTreeRow> {
    let mut summaries = compute_process_summaries(processes, flows, process_rates);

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
        aggregate_subtree(root, &children_map, &mut summaries, &mut visited, 0);
    }

    // Also aggregate any disconnected cycle components not reached from a root.
    let all_keys: Vec<ProcessKey> = processes.keys().copied().collect();
    for key in all_keys {
        if !visited.contains(&key) {
            aggregate_subtree(key, &children_map, &mut summaries, &mut visited, 0);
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

fn aggregate_subtree(
    key: ProcessKey,
    children_map: &HashMap<Option<ProcessKey>, Vec<ProcessKey>>,
    summaries: &mut HashMap<ProcessKey, ProcessSummary>,
    visited: &mut HashSet<ProcessKey>,
    depth: usize,
) -> (TrafficCounters, TrafficRates) {
    if depth >= MAX_TREE_DEPTH || !visited.insert(key) {
        return summaries
            .get(&key)
            .map(|s| (s.self_stats, s.self_rates))
            .unwrap_or_default();
    }

    let children = children_map.get(&Some(key)).cloned().unwrap_or_default();

    let (mut total_stats, mut total_rates) = summaries
        .get(&key)
        .map(|s| (s.self_stats, s.self_rates))
        .unwrap_or_default();

    for child in children {
        let (child_stats, child_rates) =
            aggregate_subtree(child, children_map, summaries, visited, depth + 1);
        total_stats.accumulate(&child_stats);
        total_rates.upload_bps = total_rates
            .upload_bps
            .saturating_add(child_rates.upload_bps);
        total_rates.download_bps = total_rates
            .download_bps
            .saturating_add(child_rates.download_bps);
    }

    if let Some(summary) = summaries.get_mut(&key) {
        summary.subtree_stats = total_stats;
        summary.subtree_rates = total_rates;
    }

    (total_stats, total_rates)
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
    }
}
