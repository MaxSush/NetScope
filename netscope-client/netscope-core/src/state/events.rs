use crate::ipc::{DaemonHelloFrame, FlowDeltaFrame, HeartbeatFrame, ProcessEventFrame};
use crate::model::{ConnectionHealth, HistoryBundle};
use crate::storage::snapshot::DatabaseSnapshot;

/// Events emitted by the background `IpcClient` task toward `NetscopeState` / UI consumers.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum StreamEvent {
    HealthChanged(ConnectionHealth),
    SnapshotLoaded(DatabaseSnapshot),
    /// Emitted if `netscoped` restarted (`instance_id` changed) and no matching DB snapshot exists yet.
    StateReset,
    DaemonConnected(DaemonHelloFrame),
    ProcessEvent(ProcessEventFrame),
    FlowDelta(FlowDeltaFrame),
    Heartbeat(HeartbeatFrame),
    HistoryLoaded(HistoryBundle),
    HistoryFailed(String),
}
