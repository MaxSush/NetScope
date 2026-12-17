use std::collections::{HashMap, VecDeque};
use std::time::{Duration, Instant};

use crate::model::{CanonicalFlowKey, FlowRecord, ProcessKey, TrafficCounters, TrafficRates};

pub const DEFAULT_HISTORY_CAPACITY: usize = 60;
const MIN_RATE_SAMPLE_INTERVAL: Duration = Duration::from_millis(500);

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct RateSample {
    pub total: TrafficRates,
}

/// Computes per-second upload/download rates and keeps a rolling 60-sample sparkline window.
#[derive(Debug, Clone)]
pub struct RateTracker {
    history_capacity: usize,
    last_sample_at: Option<Instant>,
    prev_flow_stats: HashMap<CanonicalFlowKey, TrafficCounters>,
    process_rates: HashMap<ProcessKey, TrafficRates>,
    interface_rates: HashMap<String, TrafficRates>,
    total_rates: TrafficRates,
    history: VecDeque<RateSample>,
}

impl Default for RateTracker {
    fn default() -> Self {
        Self::new(DEFAULT_HISTORY_CAPACITY)
    }
}

impl RateTracker {
    pub fn new(history_capacity: usize) -> Self {
        Self {
            history_capacity: history_capacity.max(1),
            last_sample_at: None,
            prev_flow_stats: HashMap::new(),
            process_rates: HashMap::new(),
            interface_rates: HashMap::new(),
            total_rates: TrafficRates::default(),
            history: VecDeque::with_capacity(history_capacity.max(1)),
        }
    }

    /// Clears all baselines, cached rates, and sparkline samples.
    pub fn reset(&mut self) {
        self.last_sample_at = None;
        self.prev_flow_stats.clear();
        self.process_rates.clear();
        self.interface_rates.clear();
        self.total_rates = TrafficRates::default();
        self.history.clear();
    }

    /// Records current cumulative flow byte counts as the baseline (`0 B/s`) so loading a
    /// historical snapshot does not produce an artificial burst on the first tick.
    pub fn seed_baseline(&mut self, now: Instant, flows: &HashMap<CanonicalFlowKey, FlowRecord>) {
        self.prev_flow_stats.clear();
        for (key, flow) in flows {
            self.prev_flow_stats.insert(*key, flow.stats);
        }
        self.process_rates.clear();
        self.interface_rates.clear();
        self.total_rates = TrafficRates::default();
        self.last_sample_at = Some(now);
    }

    /// Recalculates rates if at least `MIN_RATE_SAMPLE_INTERVAL` elapsed since the last sample.
    /// Returns `true` when a new sample was committed.
    pub fn sample_at(
        &mut self,
        now: Instant,
        flows: &HashMap<CanonicalFlowKey, FlowRecord>,
    ) -> bool {
        let Some(prev_at) = self.last_sample_at else {
            self.seed_baseline(now, flows);
            return false;
        };

        let elapsed = now.saturating_duration_since(prev_at);
        if elapsed < MIN_RATE_SAMPLE_INTERVAL {
            return false;
        }

        let elapsed_ms = u64::try_from(elapsed.as_millis())
            .unwrap_or(u64::MAX)
            .max(1);

        let mut total_delta = TrafficCounters::default();
        let mut proc_deltas: HashMap<ProcessKey, TrafficCounters> = HashMap::new();
        let mut iface_deltas: HashMap<String, TrafficCounters> = HashMap::new();
        let mut next_flow_stats = HashMap::with_capacity(flows.len());

        for (key, flow) in flows {
            let prev = self.prev_flow_stats.get(key).copied().unwrap_or_default();
            let delta = flow.stats.saturating_delta(&prev);

            total_delta.accumulate(&delta);
            proc_deltas
                .entry(key.process)
                .or_default()
                .accumulate(&delta);

            if let Some(iface) = flow.interface_name.as_deref() {
                iface_deltas
                    .entry(iface.to_owned())
                    .or_default()
                    .accumulate(&delta);
            }

            next_flow_stats.insert(*key, flow.stats);
        }

        self.prev_flow_stats = next_flow_stats;
        self.total_rates = TrafficRates::from_delta(&total_delta, elapsed_ms);
        self.process_rates = proc_deltas
            .into_iter()
            .map(|(k, d)| (k, TrafficRates::from_delta(&d, elapsed_ms)))
            .collect();
        self.interface_rates = iface_deltas
            .into_iter()
            .map(|(k, d)| (k, TrafficRates::from_delta(&d, elapsed_ms)))
            .collect();

        if self.history.len() >= self.history_capacity {
            self.history.pop_front();
        }
        self.history.push_back(RateSample {
            total: self.total_rates,
        });
        self.last_sample_at = Some(now);

        true
    }

    pub const fn total_rates(&self) -> TrafficRates {
        self.total_rates
    }

    pub fn process_rates(&self) -> &HashMap<ProcessKey, TrafficRates> {
        &self.process_rates
    }

    pub fn interface_rates(&self) -> &HashMap<String, TrafficRates> {
        &self.interface_rates
    }

    pub fn history(&self) -> &VecDeque<RateSample> {
        &self.history
    }
}

#[cfg(test)]
mod tests {
    use std::net::{IpAddr, Ipv4Addr};

    use super::*;
    use crate::model::{CloseReason, Endpoint, FlowState, Protocol};

    fn make_flow(
        pid: u32,
        up: u64,
        down: u64,
        iface: Option<&str>,
    ) -> (CanonicalFlowKey, FlowRecord) {
        let key = CanonicalFlowKey {
            process: ProcessKey::new(pid, 1000),
            protocol: Protocol::Tcp,
            local: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 50000),
            remote: Endpoint::new(IpAddr::V4(Ipv4Addr::new(1, 1, 1, 1)), 443),
        };
        let flow = FlowRecord {
            key,
            uid: Some(1000),
            db_flow_id: None,
            ipc_flow_id: Some(1),
            hostname: None,
            ifindex: 2,
            interface_name: iface.map(str::to_owned),
            stats: TrafficCounters {
                upload_bytes: up,
                download_bytes: down,
                upload_packets: 1,
                download_packets: 1,
            },
            first_seen_ms: 100,
            last_seen_ms: 200,
            state: FlowState::Active,
            close_reason: CloseReason::NotClosed,
        };
        (key, flow)
    }

    #[test]
    fn snapshot_baseline_produces_no_spike_and_computes_exact_rates() {
        let t0 = Instant::now();
        let (key, mut flow) = make_flow(100, 10_000, 50_000, Some("enp0s3"));
        let mut flows = HashMap::new();
        flows.insert(key, flow.clone());

        let mut tracker = RateTracker::new(3);
        tracker.seed_baseline(t0, &flows);
        assert_eq!(tracker.total_rates(), TrafficRates::default());

        // Too early (100ms < 500ms minimum): skipped cleanly without wiping rates
        assert!(!tracker.sample_at(t0 + Duration::from_millis(100), &flows));

        // 1 second later: +2000 UP, +4000 DOWN
        flow.stats.upload_bytes += 2_000;
        flow.stats.download_bytes += 4_000;
        flows.insert(key, flow);

        let t1 = t0 + Duration::from_secs(1);
        assert!(tracker.sample_at(t1, &flows));
        assert_eq!(
            tracker.total_rates(),
            TrafficRates {
                upload_bps: 2_000,
                download_bps: 4_000,
            }
        );
        assert_eq!(
            tracker.interface_rates().get("enp0s3").copied(),
            Some(TrafficRates {
                upload_bps: 2_000,
                download_bps: 4_000,
            })
        );
        assert_eq!(tracker.history().len(), 1);
    }
}
