use std::collections::HashSet;
use std::time::Instant;

use crossterm::event::{KeyCode, KeyEvent, KeyEventKind, KeyModifiers};
use netscope_core::model::{FlowRecord, ProcessKey};
use netscope_core::state::{
    NetscopeState, ProcessSortBy, ProcessTreeRow, SortDirection, StreamEvent,
};
use ratatui::widgets::TableState;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FocusedPane {
    Processes,
    Flows,
}

/// Interactive UI controller layered over `netscope_core::state::NetscopeState`.
pub struct App {
    pub state: NetscopeState,
    pub sort_by: ProcessSortBy,
    pub sort_dir: SortDirection,
    pub expanded: HashSet<ProcessKey>,
    pub seen_parents: HashSet<ProcessKey>,
    pub selected_process: Option<ProcessKey>,
    pub focused_pane: FocusedPane,
    pub process_table_state: TableState,
    pub flow_table_state: TableState,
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
            sort_by: ProcessSortBy::DownRate,
            sort_dir: SortDirection::Descending,
            expanded: HashSet::new(),
            seen_parents: HashSet::new(),
            selected_process: None,
            focused_pane: FocusedPane::Processes,
            process_table_state: TableState::default(),
            flow_table_state: TableState::default(),
            should_quit: false,
            connected_uptime_anchor: None,
        }
    }

    pub fn apply_stream_event(&mut self, event: StreamEvent) {
        match &event {
            StreamEvent::DaemonConnected(hello) => {
                self.connected_uptime_anchor = Some((Instant::now(), hello.uptime_ms));
            }
            StreamEvent::StateReset => {
                self.connected_uptime_anchor = None;
                self.expanded.clear();
                self.seen_parents.clear();
                self.selected_process = None;
            }
            StreamEvent::HealthChanged(health)
                if !matches!(health, netscope_core::model::ConnectionHealth::Live) =>
            {
                self.connected_uptime_anchor = None;
            }
            _ => {}
        }

        self.state.apply_stream_event(event);
        self.auto_expand_new_parents();
    }

    pub fn on_rate_tick(&mut self) {
        self.state.refresh_rates();
    }

    /// Computes live daemon uptime by adding elapsed client time since `DAEMON_HELLO`.
    pub fn live_uptime_ms(&self) -> u64 {
        if let Some((since, base_ms)) = self.connected_uptime_anchor {
            let extra = u64::try_from(since.elapsed().as_millis()).unwrap_or(u64::MAX);
            return base_ms.saturating_add(extra);
        }
        self.state.daemon_status().map(|s| s.uptime_ms).unwrap_or(0)
    }

    pub fn visible_process_rows(&mut self) -> Vec<ProcessTreeRow> {
        let rows = self
            .state
            .build_tree_rows(Some(&self.expanded), self.sort_by, self.sort_dir);
        self.sync_process_selection(&rows);
        rows
    }

    pub fn visible_flows(&mut self) -> Vec<&FlowRecord> {
        let flows = match self.selected_process {
            Some(proc_key) => self.state.flows_for_process(proc_key, true),
            None => {
                let mut all: Vec<&FlowRecord> = self.state.all_flows().collect();
                all.sort_by(|a, b| {
                    b.stats
                        .total_bytes()
                        .cmp(&a.stats.total_bytes())
                        .then_with(|| b.last_seen_ms.cmp(&a.last_seen_ms))
                });
                all
            }
        };
        sync_index_selection(&mut self.flow_table_state, flows.len());
        flows
    }

    pub fn handle_key(&mut self, key: KeyEvent) {
        if key.kind != KeyEventKind::Press {
            return;
        }

        if key.modifiers.contains(KeyModifiers::CONTROL) && key.code == KeyCode::Char('c') {
            self.should_quit = true;
            return;
        }

        match key.code {
            KeyCode::Char('q') => self.should_quit = true,
            KeyCode::Tab => {
                self.focused_pane = match self.focused_pane {
                    FocusedPane::Processes => FocusedPane::Flows,
                    FocusedPane::Flows => FocusedPane::Processes,
                };
            }
            KeyCode::Up | KeyCode::Char('k') => self.move_selection(-1),
            KeyCode::Down | KeyCode::Char('j') => self.move_selection(1),
            KeyCode::Enter | KeyCode::Char(' ') => {
                if self.focused_pane == FocusedPane::Processes {
                    self.toggle_selected_expand();
                }
            }
            KeyCode::Char('e') => self.expand_all_parents(),
            KeyCode::Char('c') => self.expanded.clear(),
            KeyCode::Char('s') => self.cycle_sort_column(),
            KeyCode::Char('S') => {
                self.sort_dir = match self.sort_dir {
                    SortDirection::Descending => SortDirection::Ascending,
                    SortDirection::Ascending => SortDirection::Descending,
                };
            }
            _ => {}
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

    fn expand_all_parents(&mut self) {
        let full_tree =
            self.state
                .build_tree_rows(None, ProcessSortBy::Pid, SortDirection::Ascending);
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
        match self.focused_pane {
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
                let flow_len = self.visible_flows().len();
                if flow_len == 0 {
                    self.flow_table_state.select(None);
                    return;
                }
                let current = self.flow_table_state.selected().unwrap_or(0);
                let next = clamp_move(current, delta, flow_len);
                self.flow_table_state.select(Some(next));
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

    fn cycle_sort_column(&mut self) {
        self.sort_by = match self.sort_by {
            ProcessSortBy::DownRate => ProcessSortBy::UpRate,
            ProcessSortBy::UpRate => ProcessSortBy::TotalBytes,
            ProcessSortBy::TotalBytes => ProcessSortBy::ActiveFlows,
            ProcessSortBy::ActiveFlows => ProcessSortBy::Pid,
            ProcessSortBy::Pid => ProcessSortBy::Name,
            ProcessSortBy::Name => ProcessSortBy::DownRate,
        };
    }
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
    use super::*;
    use netscope_core::ipc::{ProcessChangeType, ProcessEventFrame};

    fn key_press(code: KeyCode) -> KeyEvent {
        KeyEvent::new(code, KeyModifiers::NONE)
    }

    #[test]
    fn key_navigation_tracks_selected_process_key() {
        let mut app = App::new();
        let parent = ProcessKey::new(100, 1000);
        let child = ProcessKey::new(101, 2000);

        app.apply_stream_event(StreamEvent::ProcessEvent(ProcessEventFrame {
            seq: 1,
            change_type: ProcessChangeType::Created,
            key: parent,
            end_time: None,
            parent: None,
            name: String::from("firefox"),
            exe_path: String::from("/usr/lib/firefox/firefox"),
        }));
        app.apply_stream_event(StreamEvent::ProcessEvent(ProcessEventFrame {
            seq: 2,
            change_type: ProcessChangeType::Created,
            key: child,
            end_time: None,
            parent: Some(parent),
            name: String::from("WebContent"),
            exe_path: String::from("/usr/lib/firefox/firefox"),
        }));

        // Parent should auto-expand once when child arrives -> 2 visible rows
        assert_eq!(app.visible_process_rows().len(), 2);
        assert_eq!(app.selected_process, Some(parent));

        // Pressing Enter collapses parent -> 1 visible row
        app.handle_key(key_press(KeyCode::Enter));
        assert_eq!(app.visible_process_rows().len(), 1);

        // Pressing Enter again expands parent -> 2 visible rows; Down selects child
        app.handle_key(key_press(KeyCode::Enter));
        app.handle_key(key_press(KeyCode::Down));
        assert_eq!(app.selected_process, Some(child));

        // Cycle sort, quit
        app.handle_key(key_press(KeyCode::Char('s')));
        assert_eq!(app.sort_by, ProcessSortBy::UpRate);

        app.handle_key(key_press(KeyCode::Char('q')));
        assert!(app.should_quit);
    }
}
