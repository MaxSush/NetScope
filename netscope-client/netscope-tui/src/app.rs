use std::cmp::Ordering;
use std::collections::{HashMap, HashSet};
use std::time::Instant;

use crossterm::event::{KeyCode, KeyEvent, KeyEventKind, KeyModifiers};
use netscope_core::model::{
    ConnectionHealth, FlowRecord, HistoryBundle, InterfaceBandwidthRollup, InterfaceSummary,
    ProcessBandwidthRollup, ProcessKey, ProcessSummary,
};
use netscope_core::state::{
    NetscopeState, ProcessSortBy, ProcessTreeRow, SortDirection, StreamEvent,
};
use ratatui::widgets::TableState;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FocusedPane {
    Processes,
    Flows,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ActiveTab {
    Live,
    Flows,
    Interfaces,
    History,
}

impl ActiveTab {
    pub const ALL: [Self; 4] = [Self::Live, Self::Flows, Self::Interfaces, Self::History];

    pub const fn index(self) -> usize {
        match self {
            Self::Live => 0,
            Self::Flows => 1,
            Self::Interfaces => 2,
            Self::History => 3,
        }
    }

    pub const fn label(self) -> &'static str {
        match self {
            Self::Live => "[1] Live Monitor",
            Self::Flows => "[2] Flows",
            Self::Interfaces => "[3] Interfaces",
            Self::History => "[4] History",
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HistorySection {
    ClosedFlows,
    ProcessHourly,
    ProcessDaily,
    InterfaceHourly,
    InterfaceDaily,
}

impl HistorySection {
    pub const ALL: [Self; 5] = [
        Self::ClosedFlows,
        Self::ProcessHourly,
        Self::ProcessDaily,
        Self::InterfaceHourly,
        Self::InterfaceDaily,
    ];

    pub const fn index(self) -> usize {
        match self {
            Self::ClosedFlows => 0,
            Self::ProcessHourly => 1,
            Self::ProcessDaily => 2,
            Self::InterfaceHourly => 3,
            Self::InterfaceDaily => 4,
        }
    }

    pub const fn label(self) -> &'static str {
        match self {
            Self::ClosedFlows => "Closed Flows",
            Self::ProcessHourly => "Proc Hourly",
            Self::ProcessDaily => "Proc Daily",
            Self::InterfaceHourly => "Iface Hourly",
            Self::InterfaceDaily => "Iface Daily",
        }
    }

    pub const fn next(self) -> Self {
        match self {
            Self::ClosedFlows => Self::ProcessHourly,
            Self::ProcessHourly => Self::ProcessDaily,
            Self::ProcessDaily => Self::InterfaceHourly,
            Self::InterfaceHourly => Self::InterfaceDaily,
            Self::InterfaceDaily => Self::ClosedFlows,
        }
    }

    pub const fn prev(self) -> Self {
        match self {
            Self::ClosedFlows => Self::InterfaceDaily,
            Self::ProcessHourly => Self::ClosedFlows,
            Self::ProcessDaily => Self::ProcessHourly,
            Self::InterfaceHourly => Self::ProcessDaily,
            Self::InterfaceDaily => Self::InterfaceHourly,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FlowSortBy {
    TotalBytes,
    DownBytes,
    UpBytes,
    Pid,
    Destination,
    State,
    Protocol,
}

impl FlowSortBy {
    pub const fn cycle(self) -> Self {
        match self {
            Self::TotalBytes => Self::DownBytes,
            Self::DownBytes => Self::UpBytes,
            Self::UpBytes => Self::Pid,
            Self::Pid => Self::Destination,
            Self::Destination => Self::State,
            Self::State => Self::Protocol,
            Self::Protocol => Self::TotalBytes,
        }
    }

    pub const fn label(self) -> &'static str {
        match self {
            Self::TotalBytes => "TOTAL",
            Self::DownBytes => "DOWN",
            Self::UpBytes => "UP",
            Self::Pid => "PID",
            Self::Destination => "DEST",
            Self::State => "STATE",
            Self::Protocol => "PROTO",
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum InterfaceSortBy {
    DownRate,
    UpRate,
    TotalBytes,
    ActiveFlows,
    Name,
}

impl InterfaceSortBy {
    pub const fn cycle(self) -> Self {
        match self {
            Self::DownRate => Self::UpRate,
            Self::UpRate => Self::TotalBytes,
            Self::TotalBytes => Self::ActiveFlows,
            Self::ActiveFlows => Self::Name,
            Self::Name => Self::DownRate,
        }
    }

    pub const fn label(self) -> &'static str {
        match self {
            Self::DownRate => "DOWN/s",
            Self::UpRate => "UP/s",
            Self::TotalBytes => "TOTAL",
            Self::ActiveFlows => "FLOWS",
            Self::Name => "IFACE",
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ActiveModal {
    None,
    Help,
    ProcessDetail(ProcessKey),
    /// Boxed to prevent `clippy::large_enum_variant`.
    FlowDetail(Box<FlowRecord>),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum HistoryLoadStatus {
    NoDatabaseConfigured,
    WaitingForDaemon,
    Idle,
    Loading,
    Loaded,
    Error(String),
}

#[derive(Debug, Clone)]
struct FrozenSnapshot {
    state: NetscopeState,
    uptime_ms: u64,
}

/// Interactive UI controller layered over `netscope_core::state::NetscopeState`.
pub struct App {
    pub state: NetscopeState,
    frozen: Option<FrozenSnapshot>,
    pub active_tab: ActiveTab,
    pub history_section: HistorySection,
    pub sort_by: ProcessSortBy,
    pub flow_sort_by: FlowSortBy,
    pub interface_sort_by: InterfaceSortBy,
    pub sort_dir: SortDirection,
    pub expanded: HashSet<ProcessKey>,
    pub seen_parents: HashSet<ProcessKey>,
    pub selected_process: Option<ProcessKey>,
    pub focused_pane: FocusedPane,
    pub process_table_state: TableState,
    pub flow_table_state: TableState,
    pub flow_explorer_table_state: TableState,
    pub interface_table_state: TableState,
    pub history_table_state: TableState,
    pub search_active: bool,
    pub search_query: String,
    pub hide_zero_processes: bool,
    pub active_modal: ActiveModal,
    pub history: HistoryBundle,
    pub history_status: HistoryLoadStatus,
    history_reload_pending: bool,
    live_ipc_mode: bool,
    pub should_quit: bool,
    connected_uptime_anchor: Option<(Instant, u64)>,
}

impl Default for App {
    fn default() -> Self {
        Self::new()
    }
}

impl App {
    pub fn new() -> Self {
        Self {
            state: NetscopeState::new(),
            frozen: None,
            active_tab: ActiveTab::Live,
            history_section: HistorySection::ClosedFlows,
            sort_by: ProcessSortBy::DownRate,
            flow_sort_by: FlowSortBy::TotalBytes,
            interface_sort_by: InterfaceSortBy::DownRate,
            sort_dir: SortDirection::Descending,
            expanded: HashSet::new(),
            seen_parents: HashSet::new(),
            selected_process: None,
            focused_pane: FocusedPane::Processes,
            process_table_state: TableState::default(),
            flow_table_state: TableState::default(),
            flow_explorer_table_state: TableState::default(),
            interface_table_state: TableState::default(),
            history_table_state: TableState::default(),
            search_active: false,
            search_query: String::new(),
            hide_zero_processes: true,
            active_modal: ActiveModal::None,
            history: HistoryBundle::default(),
            history_status: HistoryLoadStatus::Idle,
            history_reload_pending: false,
            live_ipc_mode: false,
            should_quit: false,
            connected_uptime_anchor: None,
        }
    }

    /// Configures initial history source (`live_ipc = true` loads over daemon UDS RPC on connect;
    /// otherwise `--offline` loads from SQLite if `db_available` is true).
    pub fn configure_history_source(&mut self, live_ipc: bool, db_available: bool) {
        self.live_ipc_mode = live_ipc;
        if live_ipc {
            self.history_status = HistoryLoadStatus::WaitingForDaemon;
            self.history_reload_pending = false;
        } else {
            self.set_database_available(db_available);
        }
    }

    /// Configures initial DB history status (`true` queues an immediate async SQLite load).
    pub fn set_database_available(&mut self, available: bool) {
        if available {
            self.history_status = HistoryLoadStatus::Loading;
            self.history_reload_pending = true;
        } else {
            self.history_status = HistoryLoadStatus::NoDatabaseConfigured;
            self.history_reload_pending = false;
        }
    }

    pub fn take_history_reload_request(&mut self) -> bool {
        let pending = self.history_reload_pending;
        self.history_reload_pending = false;
        pending
    }

    pub fn request_history_reload(&mut self) {
        if !matches!(self.history_status, HistoryLoadStatus::NoDatabaseConfigured) {
            self.history_status = HistoryLoadStatus::Loading;
            self.history_reload_pending = true;
        }
    }

    pub fn apply_history_result(&mut self, result: Result<HistoryBundle, String>) {
        match result {
            Ok(bundle) => {
                self.history = bundle;
                self.history_status = HistoryLoadStatus::Loaded;
            }
            Err(err) => {
                self.history_status = HistoryLoadStatus::Error(err);
            }
        }
    }

    pub fn apply_stream_event(&mut self, event: StreamEvent) {
        match event {
            StreamEvent::HistoryLoaded(bundle) => {
                self.apply_history_result(Ok(bundle));
                return;
            }
            StreamEvent::HistoryFailed(err) => {
                self.apply_history_result(Err(err));
                return;
            }
            ref other => {
                match other {
                    StreamEvent::DaemonConnected(hello) => {
                        self.connected_uptime_anchor = Some((Instant::now(), hello.uptime_ms));
                        if self.live_ipc_mode
                            && matches!(
                                self.history_status,
                                HistoryLoadStatus::Idle
                                    | HistoryLoadStatus::WaitingForDaemon
                                    | HistoryLoadStatus::Error(_)
                            )
                        {
                            self.history_status = HistoryLoadStatus::Loading;
                            self.history_reload_pending = true;
                        }
                    }
                    StreamEvent::StateReset => {
                        self.connected_uptime_anchor = None;
                        self.expanded.clear();
                        self.seen_parents.clear();
                        if self.frozen.is_none() {
                            self.selected_process = None;
                        }
                    }
                    StreamEvent::HealthChanged(health)
                        if !matches!(health, ConnectionHealth::Live) =>
                    {
                        self.connected_uptime_anchor = None;
                    }
                    _ => {}
                }
            }
        }

        self.state.apply_stream_event(event);
        self.auto_expand_new_parents();
    }

    pub fn on_rate_tick(&mut self) {
        self.state.refresh_rates();
    }

    pub const fn is_paused(&self) -> bool {
        self.frozen.is_some()
    }

    pub fn toggle_pause(&mut self) {
        if self.frozen.is_some() {
            self.frozen = None;
        } else {
            self.frozen = Some(FrozenSnapshot {
                state: self.state.clone(),
                uptime_ms: self.live_uptime_ms(),
            });
        }
    }

    pub fn display_state(&self) -> &NetscopeState {
        self.frozen
            .as_ref()
            .map(|f| &f.state)
            .unwrap_or(&self.state)
    }

    pub fn display_uptime_ms(&self) -> u64 {
        self.frozen
            .as_ref()
            .map(|f| f.uptime_ms)
            .unwrap_or_else(|| self.live_uptime_ms())
    }

    /// Computes live daemon uptime by adding elapsed client time since `DAEMON_HELLO`.
    pub fn live_uptime_ms(&self) -> u64 {
        if let Some((since, base_ms)) = self.connected_uptime_anchor {
            let extra = u64::try_from(since.elapsed().as_millis()).unwrap_or(u64::MAX);
            return base_ms.saturating_add(extra);
        }
        self.state.daemon_status().map(|s| s.uptime_ms).unwrap_or(0)
    }

    pub fn active_sort_label(&self) -> &'static str {
        match self.active_tab {
            ActiveTab::Live => sort_label(self.sort_by),
            ActiveTab::Flows => self.flow_sort_by.label(),
            ActiveTab::Interfaces => self.interface_sort_by.label(),
            ActiveTab::History => "SQLITE",
        }
    }

    pub fn normalized_query(&self) -> Option<String> {
        let trimmed = self.search_query.trim();
        if trimmed.is_empty() {
            None
        } else {
            Some(trimmed.to_lowercase())
        }
    }

    pub fn visible_process_rows(&mut self) -> Vec<ProcessTreeRow> {
        let rows = self.filtered_process_rows();
        self.sync_process_selection(&rows);
        rows
    }

    pub fn filtered_process_rows(&self) -> Vec<ProcessTreeRow> {
        let state = self.display_state();
        let needle = self.normalized_query();

        if needle.is_none() && !self.hide_zero_processes {
            return state.build_tree_rows(Some(&self.expanded), self.sort_by, self.sort_dir);
        }

        // Discover visible processes (respecting zero-flow hiding and search ancestors),
        // then render using `self.expanded` so Space/Enter/e/c work uniformly.
        let all_rows = state.build_tree_rows(None, self.sort_by, self.sort_dir);
        let (keep, keep_parents) =
            collect_visible_tree_keys(&all_rows, self.hide_zero_processes, needle.as_deref());

        let mut rows = state.build_tree_rows(Some(&self.expanded), self.sort_by, self.sort_dir);
        rows.retain(|r| keep.contains(&r.summary.info.key));
        for row in &mut rows {
            row.has_children = keep_parents.contains(&row.summary.info.key);
        }
        recompute_last_siblings(&mut rows);
        rows
    }

    pub fn filtered_live_flows(&self) -> Vec<&FlowRecord> {
        let state = self.display_state();
        let mut flows = match self.selected_process {
            Some(proc_key) => state.flows_for_process(proc_key, true),
            None => {
                let mut all: Vec<&FlowRecord> = state.all_flows().collect();
                all.sort_by(|a, b| a.cmp_live_priority(b));
                all
            }
        };

        if let Some(needle) = self.normalized_query() {
            flows.retain(|flow| matches_flow_query(flow, state, &needle));
        }
        flows
    }

    pub fn filtered_explorer_flows(&self) -> Vec<&FlowRecord> {
        let state = self.display_state();
        let needle = self.normalized_query();
        let mut flows: Vec<&FlowRecord> = state
            .all_flows()
            .filter(|flow| {
                needle
                    .as_deref()
                    .is_none_or(|q| matches_flow_query(flow, state, q))
            })
            .collect();

        let sort_by = self.flow_sort_by;
        let sort_dir = self.sort_dir;
        sort_slice(&mut flows, sort_dir, |a, b| {
            let ord = match sort_by {
                FlowSortBy::TotalBytes => a.stats.total_bytes().cmp(&b.stats.total_bytes()),
                FlowSortBy::DownBytes => a.stats.download_bytes.cmp(&b.stats.download_bytes),
                FlowSortBy::UpBytes => a.stats.upload_bytes.cmp(&b.stats.upload_bytes),
                FlowSortBy::Pid => a.key.process.pid.cmp(&b.key.process.pid),
                FlowSortBy::Destination => a
                    .display_destination()
                    .to_lowercase()
                    .cmp(&b.display_destination().to_lowercase()),
                FlowSortBy::State => a.state.to_string().cmp(&b.state.to_string()),
                FlowSortBy::Protocol => a.key.protocol.to_string().cmp(&b.key.protocol.to_string()),
            };
            ord.then_with(|| a.last_seen_ms.cmp(&b.last_seen_ms))
        });

        flows
    }

    pub fn filtered_interface_summaries(&self) -> Vec<InterfaceSummary> {
        let needle = self.normalized_query();
        let mut items: Vec<InterfaceSummary> = self
            .display_state()
            .interface_summaries()
            .into_iter()
            .filter(|iface| {
                needle
                    .as_deref()
                    .is_none_or(|q| iface.interface_name.to_lowercase().contains(q))
            })
            .collect();

        let sort_by = self.interface_sort_by;
        sort_slice(&mut items, self.sort_dir, |a, b| {
            let ord = match sort_by {
                InterfaceSortBy::DownRate => a.rates.download_bps.cmp(&b.rates.download_bps),
                InterfaceSortBy::UpRate => a.rates.upload_bps.cmp(&b.rates.upload_bps),
                InterfaceSortBy::TotalBytes => a.stats.total_bytes().cmp(&b.stats.total_bytes()),
                InterfaceSortBy::ActiveFlows => a.active_flows.cmp(&b.active_flows),
                InterfaceSortBy::Name => a
                    .interface_name
                    .to_lowercase()
                    .cmp(&b.interface_name.to_lowercase()),
            };
            ord.then_with(|| b.interface_name.cmp(&a.interface_name))
        });

        items
    }

    pub fn filtered_history_closed_flows(&self) -> Vec<&FlowRecord> {
        let needle = self.normalized_query();
        let state = self.display_state();
        self.history
            .closed_flows
            .iter()
            .filter(|f| {
                needle
                    .as_deref()
                    .is_none_or(|q| matches_flow_query(f, state, q))
            })
            .collect()
    }

    pub fn filtered_history_process_rollups(&self) -> Vec<&ProcessBandwidthRollup> {
        let source = match self.history_section {
            HistorySection::ProcessHourly => &self.history.process_hourly,
            HistorySection::ProcessDaily => &self.history.process_daily,
            _ => return Vec::new(),
        };
        let needle = self.normalized_query();
        source
            .iter()
            .filter(|r| {
                needle.as_deref().is_none_or(|q| {
                    r.process_name
                        .as_deref()
                        .unwrap_or("")
                        .to_lowercase()
                        .contains(q)
                        || r.process_key
                            .map(|k| k.pid.to_string().contains(q))
                            .unwrap_or(false)
                })
            })
            .collect()
    }

    pub fn filtered_history_interface_rollups(&self) -> Vec<&InterfaceBandwidthRollup> {
        let source = match self.history_section {
            HistorySection::InterfaceHourly => &self.history.interface_hourly,
            HistorySection::InterfaceDaily => &self.history.interface_daily,
            _ => return Vec::new(),
        };
        let needle = self.normalized_query();
        source
            .iter()
            .filter(|r| {
                needle
                    .as_deref()
                    .is_none_or(|q| r.interface_name.to_lowercase().contains(q))
            })
            .collect()
    }

    pub fn sync_live_flow_selection(&mut self, len: usize) {
        sync_index_selection(&mut self.flow_table_state, len);
    }

    pub fn sync_explorer_flow_selection(&mut self, len: usize) {
        sync_index_selection(&mut self.flow_explorer_table_state, len);
    }

    pub fn sync_interface_selection(&mut self, len: usize) {
        sync_index_selection(&mut self.interface_table_state, len);
    }

    pub fn sync_history_selection(&mut self, len: usize) {
        sync_index_selection(&mut self.history_table_state, len);
    }

    pub fn handle_key(&mut self, key: KeyEvent) {
        if key.kind != KeyEventKind::Press {
            return;
        }

        if key.modifiers.contains(KeyModifiers::CONTROL) && key.code == KeyCode::Char('c') {
            self.should_quit = true;
            return;
        }

        if self.active_modal != ActiveModal::None {
            self.handle_modal_key(key.code);
            return;
        }

        if self.search_active {
            self.handle_search_key(key);
            return;
        }

        match key.code {
            KeyCode::Char('q') => self.should_quit = true,
            KeyCode::Esc => {
                if !self.search_query.is_empty() {
                    self.search_query.clear();
                }
            }
            KeyCode::Char('?') => self.active_modal = ActiveModal::Help,
            KeyCode::Char('/') => self.search_active = true,
            KeyCode::Char('p') => self.toggle_pause(),
            KeyCode::Char('1') => self.switch_tab(ActiveTab::Live),
            KeyCode::Char('2') => self.switch_tab(ActiveTab::Flows),
            KeyCode::Char('3') => self.switch_tab(ActiveTab::Interfaces),
            KeyCode::Char('4') => self.switch_tab(ActiveTab::History),
            KeyCode::Tab => self.handle_tab_key(false),
            KeyCode::BackTab => self.handle_tab_key(true),
            KeyCode::Left | KeyCode::Char('[') if self.active_tab == ActiveTab::History => {
                self.history_section = self.history_section.prev();
                self.history_table_state.select(Some(0));
            }
            KeyCode::Right | KeyCode::Char(']') if self.active_tab == ActiveTab::History => {
                self.history_section = self.history_section.next();
                self.history_table_state.select(Some(0));
            }
            KeyCode::Char('r') if self.active_tab == ActiveTab::History => {
                self.request_history_reload();
            }
            KeyCode::Up | KeyCode::Char('k') => self.move_selection(-1),
            KeyCode::Down | KeyCode::Char('j') => self.move_selection(1),
            KeyCode::PageUp => self.move_selection(-10),
            KeyCode::PageDown => self.move_selection(10),
            KeyCode::Enter => self.handle_enter(),
            KeyCode::Char(' ') => {
                if self.active_tab == ActiveTab::Live && self.focused_pane == FocusedPane::Processes
                {
                    self.toggle_selected_expand();
                }
            }
            KeyCode::Char('d') => self.open_detail_for_selection(),
            KeyCode::Char('e') if self.active_tab == ActiveTab::Live => self.expand_all_parents(),
            KeyCode::Char('c') if self.active_tab == ActiveTab::Live => self.expanded.clear(),
            KeyCode::Char('z') if self.active_tab == ActiveTab::Live => {
                self.hide_zero_processes = !self.hide_zero_processes;
            }
            KeyCode::Char('s') => self.cycle_active_sort_column(),
            KeyCode::Char('S') => {
                self.sort_dir = match self.sort_dir {
                    SortDirection::Descending => SortDirection::Ascending,
                    SortDirection::Ascending => SortDirection::Descending,
                };
            }
            _ => {}
        }
    }

    fn handle_modal_key(&mut self, code: KeyCode) {
        match code {
            KeyCode::Esc | KeyCode::Char('q') | KeyCode::Enter => {
                self.active_modal = ActiveModal::None;
            }
            KeyCode::Char('?') if matches!(self.active_modal, ActiveModal::Help) => {
                self.active_modal = ActiveModal::None;
            }
            KeyCode::Char('d')
                if matches!(
                    self.active_modal,
                    ActiveModal::ProcessDetail(_) | ActiveModal::FlowDetail(_)
                ) =>
            {
                self.active_modal = ActiveModal::None;
            }
            _ => {}
        }
    }

    fn handle_search_key(&mut self, key: KeyEvent) {
        match key.code {
            KeyCode::Esc => {
                self.search_query.clear();
                self.search_active = false;
            }
            KeyCode::Enter => {
                self.search_active = false;
            }
            KeyCode::Backspace => {
                self.search_query.pop();
                self.expand_filtered_ancestors();
            }
            KeyCode::Char(ch)
                if !key.modifiers.contains(KeyModifiers::CONTROL)
                    && !key.modifiers.contains(KeyModifiers::ALT) =>
            {
                self.search_query.push(ch);
                self.expand_filtered_ancestors();
            }
            _ => {}
        }
    }

    fn switch_tab(&mut self, tab: ActiveTab) {
        self.active_tab = tab;
        if tab == ActiveTab::History && matches!(self.history_status, HistoryLoadStatus::Idle) {
            self.request_history_reload();
        }
    }

    fn handle_tab_key(&mut self, backwards: bool) {
        match self.active_tab {
            ActiveTab::Live => {
                self.focused_pane = match self.focused_pane {
                    FocusedPane::Processes => FocusedPane::Flows,
                    FocusedPane::Flows => FocusedPane::Processes,
                };
            }
            ActiveTab::History => {
                self.history_section = if backwards {
                    self.history_section.prev()
                } else {
                    self.history_section.next()
                };
                self.history_table_state.select(Some(0));
            }
            ActiveTab::Flows | ActiveTab::Interfaces => {}
        }
    }

    fn handle_enter(&mut self) {
        match self.active_tab {
            ActiveTab::Live if self.focused_pane == FocusedPane::Processes => {
                self.toggle_selected_expand();
            }
            ActiveTab::Live | ActiveTab::Flows | ActiveTab::History => {
                self.open_detail_for_selection();
            }
            ActiveTab::Interfaces => {}
        }
    }

    fn open_detail_for_selection(&mut self) {
        match self.active_tab {
            ActiveTab::Live => match self.focused_pane {
                FocusedPane::Processes => {
                    if let Some(key) = self.selected_process {
                        self.active_modal = ActiveModal::ProcessDetail(key);
                    }
                }
                FocusedPane::Flows => {
                    let flows = self.filtered_live_flows();
                    if let Some(flow) = self.flow_table_state.selected().and_then(|i| flows.get(i))
                    {
                        self.active_modal = ActiveModal::FlowDetail(Box::new((*flow).clone()));
                    }
                }
            },
            ActiveTab::Flows => {
                let flows = self.filtered_explorer_flows();
                if let Some(flow) = self
                    .flow_explorer_table_state
                    .selected()
                    .and_then(|i| flows.get(i))
                {
                    self.active_modal = ActiveModal::FlowDetail(Box::new((*flow).clone()));
                }
            }
            ActiveTab::History => match self.history_section {
                HistorySection::ClosedFlows => {
                    let flows = self.filtered_history_closed_flows();
                    if let Some(flow) = self
                        .history_table_state
                        .selected()
                        .and_then(|i| flows.get(i))
                    {
                        self.active_modal = ActiveModal::FlowDetail(Box::new((*flow).clone()));
                    }
                }
                HistorySection::ProcessHourly | HistorySection::ProcessDaily => {
                    let rows = self.filtered_history_process_rollups();
                    let found_key = self
                        .history_table_state
                        .selected()
                        .and_then(|i| rows.get(i))
                        .and_then(|r| r.process_key)
                        .filter(|&k| self.display_state().process_info(k).is_some());
                    if let Some(key) = found_key {
                        self.active_modal = ActiveModal::ProcessDetail(key);
                    }
                }
                HistorySection::InterfaceHourly | HistorySection::InterfaceDaily => {}
            },
            ActiveTab::Interfaces => {}
        }
    }

    fn auto_expand_new_parents(&mut self) {
        let full_tree =
            self.state
                .build_tree_rows(None, ProcessSortBy::Pid, SortDirection::Ascending);
        for row in full_tree {
            if row.has_children && self.seen_parents.insert(row.summary.info.key) {
                self.expanded.insert(row.summary.info.key);
            }
        }
    }

    fn expand_filtered_ancestors(&mut self) {
        let Some(needle) = self.normalized_query() else {
            return;
        };
        let all_rows = self.display_state().build_tree_rows(
            None,
            ProcessSortBy::Pid,
            SortDirection::Ascending,
        );
        let (_keep, keep_parents) =
            collect_visible_tree_keys(&all_rows, self.hide_zero_processes, Some(&needle));
        self.expanded.extend(keep_parents);
    }

    fn expand_all_parents(&mut self) {
        let full_tree = self.display_state().build_tree_rows(
            None,
            ProcessSortBy::Pid,
            SortDirection::Ascending,
        );
        for row in full_tree {
            if row.has_children {
                self.expanded.insert(row.summary.info.key);
            }
        }
    }

    fn toggle_selected_expand(&mut self) {
        let Some(key) = self.selected_process else {
            return;
        };
        if !self.expanded.remove(&key) {
            self.expanded.insert(key);
        }
    }

    fn move_selection(&mut self, delta: isize) {
        match self.active_tab {
            ActiveTab::Live => match self.focused_pane {
                FocusedPane::Processes => {
                    let rows = self.visible_process_rows();
                    if rows.is_empty() {
                        self.selected_process = None;
                        self.process_table_state.select(None);
                        return;
                    }
                    let current = self.process_table_state.selected().unwrap_or(0);
                    let next = clamp_move(current, delta, rows.len());
                    self.process_table_state.select(Some(next));
                    self.selected_process = Some(rows[next].summary.info.key);
                    self.flow_table_state.select(Some(0));
                }
                FocusedPane::Flows => {
                    let len = self.filtered_live_flows().len();
                    move_table_cursor(&mut self.flow_table_state, delta, len);
                }
            },
            ActiveTab::Flows => {
                let len = self.filtered_explorer_flows().len();
                move_table_cursor(&mut self.flow_explorer_table_state, delta, len);
            }
            ActiveTab::Interfaces => {
                let len = self.filtered_interface_summaries().len();
                move_table_cursor(&mut self.interface_table_state, delta, len);
            }
            ActiveTab::History => {
                let len = match self.history_section {
                    HistorySection::ClosedFlows => self.filtered_history_closed_flows().len(),
                    HistorySection::ProcessHourly | HistorySection::ProcessDaily => {
                        self.filtered_history_process_rollups().len()
                    }
                    HistorySection::InterfaceHourly | HistorySection::InterfaceDaily => {
                        self.filtered_history_interface_rollups().len()
                    }
                };
                move_table_cursor(&mut self.history_table_state, delta, len);
            }
        }
    }

    fn sync_process_selection(&mut self, rows: &[ProcessTreeRow]) {
        if rows.is_empty() {
            self.selected_process = None;
            self.process_table_state.select(None);
            return;
        }

        if let Some(idx) = self
            .selected_process
            .and_then(|sel| rows.iter().position(|r| r.summary.info.key == sel))
        {
            self.process_table_state.select(Some(idx));
            return;
        }

        self.selected_process = Some(rows[0].summary.info.key);
        self.process_table_state.select(Some(0));
    }

    fn cycle_active_sort_column(&mut self) {
        match self.active_tab {
            ActiveTab::Live => {
                self.sort_by = match self.sort_by {
                    ProcessSortBy::DownRate => ProcessSortBy::UpRate,
                    ProcessSortBy::UpRate => ProcessSortBy::TotalBytes,
                    ProcessSortBy::TotalBytes => ProcessSortBy::ActiveFlows,
                    ProcessSortBy::ActiveFlows => ProcessSortBy::Pid,
                    ProcessSortBy::Pid => ProcessSortBy::Name,
                    ProcessSortBy::Name => ProcessSortBy::DownRate,
                };
            }
            ActiveTab::Flows => self.flow_sort_by = self.flow_sort_by.cycle(),
            ActiveTab::Interfaces => self.interface_sort_by = self.interface_sort_by.cycle(),
            ActiveTab::History => {}
        }
    }
}

/// Generic slice sorter applying `dir` uniformly across tabs.
pub fn sort_slice<T, F>(items: &mut [T], dir: SortDirection, mut cmp_fn: F)
where
    F: FnMut(&T, &T) -> Ordering,
{
    items.sort_by(|a, b| {
        let ord = cmp_fn(a, b);
        match dir {
            SortDirection::Ascending => ord,
            SortDirection::Descending => ord.reverse(),
        }
    });
}

fn has_flows_or_bytes(summary: &ProcessSummary) -> bool {
    summary.active_flows > 0
        || summary.idle_flows > 0
        || summary.closed_flows > 0
        || summary.subtree_stats.total_bytes() > 0
}

fn collect_visible_tree_keys(
    all_rows: &[ProcessTreeRow],
    hide_zero_processes: bool,
    needle: Option<&str>,
) -> (HashSet<ProcessKey>, HashSet<ProcessKey>) {
    let parent_map: HashMap<ProcessKey, Option<ProcessKey>> = all_rows
        .iter()
        .map(|r| (r.summary.info.key, r.summary.info.parent))
        .collect();

    let mut keep = HashSet::new();
    for row in all_rows {
        if hide_zero_processes && !has_flows_or_bytes(&row.summary) {
            continue;
        }
        if let Some(q) = needle {
            if !matches_process_query(&row.summary, q) {
                continue;
            }
            let mut curr = Some(row.summary.info.key);
            let mut hops = 0;
            while let Some(key) = curr {
                if hops >= 16 || !keep.insert(key) {
                    break;
                }
                curr = parent_map.get(&key).copied().flatten();
                hops += 1;
            }
        } else {
            keep.insert(row.summary.info.key);
        }
    }

    let keep_parents: HashSet<ProcessKey> = keep
        .iter()
        .filter_map(|k| parent_map.get(k).copied().flatten())
        .filter(|p| keep.contains(p))
        .collect();

    (keep, keep_parents)
}

fn recompute_last_siblings(rows: &mut [ProcessTreeRow]) {
    let mut slice = rows;
    while let Some((row, rest)) = slice.split_first_mut() {
        let mut is_last = true;
        for next in rest.iter() {
            if next.depth < row.depth {
                break;
            }
            if next.depth == row.depth {
                is_last = false;
                break;
            }
        }
        row.is_last_sibling = is_last;
        slice = rest;
    }
}

fn matches_process_query(summary: &ProcessSummary, needle: &str) -> bool {
    summary.info.display_name().to_lowercase().contains(needle)
        || summary.info.key.pid.to_string().contains(needle)
        || summary.info.exe_path.to_lowercase().contains(needle)
        || summary
            .primary_interface
            .as_deref()
            .unwrap_or("")
            .to_lowercase()
            .contains(needle)
}

fn matches_flow_query(flow: &FlowRecord, state: &NetscopeState, needle: &str) -> bool {
    let proc_name = state
        .process_info(flow.key.process)
        .map(|p| p.display_name())
        .unwrap_or("");
    flow.display_destination().to_lowercase().contains(needle)
        || flow.key.local.to_string().to_lowercase().contains(needle)
        || flow
            .key
            .protocol
            .to_string()
            .to_lowercase()
            .contains(needle)
        || flow.state.to_string().to_lowercase().contains(needle)
        || flow.key.process.pid.to_string().contains(needle)
        || proc_name.to_lowercase().contains(needle)
        || flow
            .interface_name
            .as_deref()
            .unwrap_or("")
            .to_lowercase()
            .contains(needle)
}

fn move_table_cursor(state: &mut TableState, delta: isize, len: usize) {
    if len == 0 {
        state.select(None);
        return;
    }
    let current = state.selected().unwrap_or(0);
    let next = clamp_move(current, delta, len);
    state.select(Some(next));
}

fn sync_index_selection(state: &mut TableState, len: usize) {
    if len == 0 {
        state.select(None);
        return;
    }
    let idx = state.selected().unwrap_or(0).min(len - 1);
    state.select(Some(idx));
}

fn clamp_move(current: usize, delta: isize, len: usize) -> usize {
    if delta < 0 {
        current.saturating_sub(delta.unsigned_abs())
    } else {
        current.saturating_add(delta as usize).min(len - 1)
    }
}

pub fn sort_label(sort_by: ProcessSortBy) -> &'static str {
    match sort_by {
        ProcessSortBy::DownRate => "DOWN/s",
        ProcessSortBy::UpRate => "UP/s",
        ProcessSortBy::TotalBytes => "TOTAL",
        ProcessSortBy::ActiveFlows => "FLOWS",
        ProcessSortBy::Pid => "PID",
        ProcessSortBy::Name => "NAME",
    }
}

#[cfg(test)]
mod tests {
    use std::net::{IpAddr, Ipv4Addr};

    use super::*;
    use netscope_core::ipc::{
        FlowChangeType, FlowDeltaFrame, ProcessChangeType, ProcessEventFrame,
    };
    use netscope_core::model::{CloseReason, Endpoint, FlowState, Protocol, TrafficCounters};

    fn key_press(code: KeyCode) -> KeyEvent {
        KeyEvent::new(code, KeyModifiers::NONE)
    }

    fn proc_event(
        seq: u64,
        key: ProcessKey,
        parent: Option<ProcessKey>,
        name: &str,
    ) -> StreamEvent {
        StreamEvent::ProcessEvent(ProcessEventFrame {
            seq,
            change_type: ProcessChangeType::Created,
            key,
            end_time: None,
            parent,
            uid: Some(1000),
            name: String::from(name),
            exe_path: format!("/usr/bin/{name}"),
        })
    }

    fn flow_event(
        seq: u64,
        flow_id: u64,
        key: ProcessKey,
        down_bytes: u64,
        state: FlowState,
    ) -> StreamEvent {
        StreamEvent::FlowDelta(FlowDeltaFrame {
            seq,
            change_type: FlowChangeType::Created,
            flow_id,
            pid: key.pid,
            process_start_time: key.start_time,
            uid: Some(1000),
            source: Endpoint::new(
                IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)),
                40_000 + flow_id as u16,
            ),
            destination: Endpoint::new(IpAddr::V4(Ipv4Addr::new(1, 1, 1, 1)), 443),
            protocol: Protocol::Tcp,
            stats: TrafficCounters {
                upload_bytes: 0,
                download_bytes: down_bytes,
                upload_packets: 1,
                download_packets: 1,
            },
            first_seen_ms: 100,
            last_seen_ms: 200,
            state,
            close_reason: CloseReason::NotClosed,
            hostname: String::new(),
            ifindex: 2,
        })
    }

    #[test]
    fn key_navigation_tracks_selected_process_key() {
        let mut app = App::new();
        let parent = ProcessKey::new(100, 1000);
        let child = ProcessKey::new(101, 2000);

        app.apply_stream_event(proc_event(1, parent, None, "firefox"));
        app.apply_stream_event(proc_event(2, child, Some(parent), "WebContent"));
        app.apply_stream_event(flow_event(3, 1, child, 500, FlowState::Active));

        assert_eq!(app.visible_process_rows().len(), 2);
        assert_eq!(app.selected_process, Some(parent));

        app.handle_key(key_press(KeyCode::Enter));
        assert_eq!(app.visible_process_rows().len(), 1);

        app.handle_key(key_press(KeyCode::Enter));
        app.handle_key(key_press(KeyCode::Down));
        assert_eq!(app.selected_process, Some(child));

        app.handle_key(key_press(KeyCode::Char('s')));
        assert_eq!(app.sort_by, ProcessSortBy::UpRate);

        app.handle_key(key_press(KeyCode::Char('q')));
        assert!(app.should_quit);
    }

    #[test]
    fn search_filter_preserves_parent_ancestors_and_esc_clears() {
        let mut app = App::new();
        let parent = ProcessKey::new(100, 1000);
        let child = ProcessKey::new(101, 2000);

        app.apply_stream_event(proc_event(1, parent, None, "firefox"));
        app.apply_stream_event(proc_event(2, child, Some(parent), "SocketThread"));
        app.apply_stream_event(flow_event(3, 1, child, 500, FlowState::Active));

        // Collapse everything before filtering to confirm search reveals nested matches.
        app.handle_key(key_press(KeyCode::Char('c')));
        assert_eq!(app.visible_process_rows().len(), 1);

        // Type `/sock` + Enter
        app.handle_key(key_press(KeyCode::Char('/')));
        assert!(app.search_active);
        for c in ['s', 'o', 'c', 'k'] {
            app.handle_key(key_press(KeyCode::Char(c)));
        }
        app.handle_key(key_press(KeyCode::Enter));
        assert!(!app.search_active);
        assert_eq!(app.search_query, "sock");

        // Parent `firefox` stays visible & expanded so `SocketThread` appears underneath.
        let rows = app.visible_process_rows();
        assert_eq!(rows.len(), 2);
        assert!(rows[0].has_children);
        assert!(app.expanded.contains(&parent));

        // Pressing Space while filter is active collapses & expands `firefox` cleanly.
        app.handle_key(key_press(KeyCode::Char(' ')));
        assert!(!app.expanded.contains(&parent));
        assert_eq!(app.visible_process_rows().len(), 1);

        app.handle_key(key_press(KeyCode::Char(' ')));
        assert!(app.expanded.contains(&parent));
        assert_eq!(app.visible_process_rows().len(), 2);

        // `Esc` clears search filter
        app.handle_key(key_press(KeyCode::Esc));
        assert!(app.search_query.is_empty());
    }

    #[test]
    fn hides_zero_flow_processes_by_default_and_toggles_with_z() {
        let mut app = App::new();
        assert!(app.hide_zero_processes);

        let empty_daemon = ProcessKey::new(900, 1000);
        let active_proc = ProcessKey::new(3169, 2000);
        let closed_proc = ProcessKey::new(649, 3000);
        let parent_with_empty_child = ProcessKey::new(500, 4000);
        let empty_child = ProcessKey::new(501, 5000);

        app.apply_stream_event(proc_event(1, empty_daemon, None, "avahi-daemon"));
        app.apply_stream_event(proc_event(2, active_proc, None, "sshd"));
        app.apply_stream_event(flow_event(3, 1, active_proc, 1024, FlowState::Active));
        app.apply_stream_event(proc_event(4, closed_proc, None, "systemd-resolve"));
        app.apply_stream_event(flow_event(5, 2, closed_proc, 726, FlowState::Closed));
        app.apply_stream_event(proc_event(6, parent_with_empty_child, None, "parent"));
        app.apply_stream_event(flow_event(
            7,
            3,
            parent_with_empty_child,
            256,
            FlowState::Active,
        ));
        app.apply_stream_event(proc_event(
            8,
            empty_child,
            Some(parent_with_empty_child),
            "idle-worker",
        ));

        // Zero-flow daemons and zero-flow children stay hidden by default.
        let visible = app.visible_process_rows();
        assert_eq!(visible.len(), 3);
        let parent_row = visible
            .iter()
            .find(|r| r.summary.info.key == parent_with_empty_child)
            .unwrap();
        assert!(!parent_row.has_children);

        // Press `z` to reveal all tracked processes including zero-flow ones.
        app.handle_key(key_press(KeyCode::Char('z')));
        assert!(!app.hide_zero_processes);
        let all_rows = app.visible_process_rows();
        assert_eq!(all_rows.len(), 5);
        let parent_row_all = all_rows
            .iter()
            .find(|r| r.summary.info.key == parent_with_empty_child)
            .unwrap();
        assert!(parent_row_all.has_children);

        // Press `z` again to return to hiding zero-flow processes.
        app.handle_key(key_press(KeyCode::Char('z')));
        assert!(app.hide_zero_processes);
        assert_eq!(app.visible_process_rows().len(), 3);
    }

    #[test]
    fn pause_freezes_display_state_while_background_updates_continue() {
        let mut app = App::new();
        let proc_key = ProcessKey::new(500, 1000);

        app.apply_stream_event(StreamEvent::ProcessEvent(ProcessEventFrame {
            seq: 1,
            change_type: ProcessChangeType::Created,
            key: proc_key,
            end_time: None,
            parent: None,
            uid: Some(1000),
            name: String::from("curl"),
            exe_path: String::from("/usr/bin/curl"),
        }));

        // Pause
        app.handle_key(key_press(KeyCode::Char('p')));
        assert!(app.is_paused());
        assert_eq!(app.display_state().flow_counts(), (0, 0, 0));

        // Background IPC flow arrives while paused
        app.apply_stream_event(StreamEvent::FlowDelta(FlowDeltaFrame {
            seq: 2,
            change_type: FlowChangeType::Created,
            flow_id: 1,
            pid: 500,
            process_start_time: 1000,
            uid: Some(1000),
            source: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 41234),
            destination: Endpoint::new(IpAddr::V4(Ipv4Addr::new(1, 1, 1, 1)), 443),
            protocol: Protocol::Tcp,
            stats: TrafficCounters {
                upload_bytes: 100,
                download_bytes: 500,
                upload_packets: 1,
                download_packets: 2,
            },
            first_seen_ms: 100,
            last_seen_ms: 200,
            state: FlowState::Active,
            close_reason: CloseReason::NotClosed,
            hostname: String::from("one.one.one.one"),
            ifindex: 2,
        }));

        // Display remains frozen, background state stays updated
        assert_eq!(app.display_state().flow_counts(), (0, 0, 0));
        assert_eq!(app.state.flow_counts(), (1, 0, 0));

        // Unpause immediately reveals live flow
        app.handle_key(key_press(KeyCode::Char('p')));
        assert!(!app.is_paused());
        assert_eq!(app.display_state().flow_counts(), (1, 0, 0));
    }

    #[test]
    fn tabs_and_modals_route_keys_without_leaking() {
        let mut app = App::new();

        app.handle_key(key_press(KeyCode::Char('?')));
        assert_eq!(app.active_modal, ActiveModal::Help);

        // Pressing '2' while Help modal is open must NOT switch tabs underneath
        app.handle_key(key_press(KeyCode::Char('2')));
        assert_eq!(app.active_tab, ActiveTab::Live);
        assert_eq!(app.active_modal, ActiveModal::Help);

        app.handle_key(key_press(KeyCode::Esc));
        assert_eq!(app.active_modal, ActiveModal::None);

        app.handle_key(key_press(KeyCode::Char('3')));
        assert_eq!(app.active_tab, ActiveTab::Interfaces);

        app.handle_key(key_press(KeyCode::Char('4')));
        assert_eq!(app.active_tab, ActiveTab::History);
        app.handle_key(key_press(KeyCode::Tab));
        assert_eq!(app.history_section, HistorySection::ProcessHourly);
    }

    #[test]
    fn live_flow_pane_always_sorts_by_state_then_total_usage() {
        let mut app = App::new();
        let proc_key = ProcessKey::new(777, 1000);

        app.apply_stream_event(StreamEvent::ProcessEvent(ProcessEventFrame {
            seq: 1,
            change_type: ProcessChangeType::Created,
            key: proc_key,
            end_time: None,
            parent: None,
            uid: Some(1000),
            name: String::from("curl"),
            exe_path: String::from("/usr/bin/curl"),
        }));

        let mut add_flow =
            |seq: u64, flow_id: u64, port: u16, up: u64, down: u64, st: FlowState| {
                app.apply_stream_event(StreamEvent::FlowDelta(FlowDeltaFrame {
                    seq,
                    change_type: FlowChangeType::Created,
                    flow_id,
                    pid: 777,
                    process_start_time: 1000,
                    uid: Some(1000),
                    source: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), port),
                    destination: Endpoint::new(IpAddr::V4(Ipv4Addr::new(1, 1, 1, 1)), 443),
                    protocol: Protocol::Tcp,
                    stats: TrafficCounters {
                        upload_bytes: up,
                        download_bytes: down,
                        upload_packets: 1,
                        download_packets: 1,
                    },
                    first_seen_ms: 10,
                    last_seen_ms: 20,
                    state: st,
                    close_reason: CloseReason::NotClosed,
                    hostname: String::new(),
                    ifindex: 2,
                }));
            };

        add_flow(2, 1, 5001, 10_000, 10_000, FlowState::Closed);
        add_flow(3, 2, 5002, 500, 1_000, FlowState::Idle);
        add_flow(4, 3, 5003, 100, 200, FlowState::Active);
        add_flow(5, 4, 5004, 2_000, 3_000, FlowState::Active);
        add_flow(6, 5, 5005, 4_000, 1_000, FlowState::Idle);

        // Toggle sort keys (`s` / `S`) — Live Monitor flow pane must remain state -> usage sorted.
        app.handle_key(key_press(KeyCode::Char('s')));
        app.handle_key(key_press(KeyCode::Char('S')));

        let all_ports: Vec<u16> = app
            .filtered_live_flows()
            .iter()
            .map(|f| f.key.local.port)
            .collect();
        assert_eq!(all_ports, vec![5004, 5003, 5005, 5002, 5001]);

        app.selected_process = Some(proc_key);
        let proc_ports: Vec<u16> = app
            .filtered_live_flows()
            .iter()
            .map(|f| f.key.local.port)
            .collect();
        assert_eq!(proc_ports, vec![5004, 5003, 5005, 5002, 5001]);
    }

    #[test]
    fn live_ipc_mode_requests_and_applies_history_on_connect() {
        let mut app = App::new();
        app.configure_history_source(true, false);
        assert_eq!(app.history_status, HistoryLoadStatus::WaitingForDaemon);
        assert!(!app.take_history_reload_request());

        app.apply_stream_event(StreamEvent::DaemonConnected(netscope_core::ipc::DaemonHelloFrame {
            instance_id: 9,
            protocol_version: 1,
            schema_version: 4,
            daemon_pid: 123,
            uptime_ms: 1000,
            current_seq: 5,
            active_flow_count: 1,
            is_admin: false,
            client_uid: 1000,
        }));
        assert_eq!(app.history_status, HistoryLoadStatus::Loading);
        assert!(app.take_history_reload_request());
        assert!(!app.take_history_reload_request());

        let bundle = HistoryBundle {
            interface_rollups_restricted: true,
            ..HistoryBundle::default()
        };
        app.apply_stream_event(StreamEvent::HistoryLoaded(bundle));
        assert_eq!(app.history_status, HistoryLoadStatus::Loaded);
        assert!(app.history.interface_rollups_restricted);
    }
}
