pub mod flow_table;
pub mod header;
pub mod history_tab;
pub mod interfaces_tab;
pub mod modals;
pub mod process_table;
pub mod sparkline;
pub mod theme;

use netscope_core::model::ConnectionHealth;
use ratatui::Frame;
use ratatui::layout::{Constraint, Layout, Rect};
use ratatui::text::{Line, Span};
use ratatui::widgets::{Block, Borders, Paragraph, Tabs};

use crate::app::{ActiveTab, App};

pub fn render(frame: &mut Frame<'_>, app: &mut App) {
    let banner = connection_banner(app);
    let show_search = app.search_active || !app.search_query.is_empty();

    let mut constraints = vec![
        Constraint::Length(4), // Status header
    ];
    if banner.is_some() {
        constraints.push(Constraint::Length(1)); // Offline / Reconnect banner
    }
    constraints.push(Constraint::Length(2)); // Top navigation tabs
    constraints.push(Constraint::Min(6)); // Active tab content
    if show_search {
        constraints.push(Constraint::Length(1)); // Live `/` search bar
    }
    constraints.push(Constraint::Length(1)); // Context-sensitive footer

    let chunks = Layout::vertical(constraints).split(frame.area());
    let mut idx = 0;

    header::render(frame, chunks[idx], app);
    idx += 1;

    if let Some((text, is_offline)) = banner {
        let strip = Paragraph::new(text).style(theme::notice_banner_style(is_offline));
        frame.render_widget(strip, chunks[idx]);
        idx += 1;
    }

    render_tab_bar(frame, chunks[idx], app);
    idx += 1;

    let body_area = chunks[idx];
    idx += 1;
    match app.active_tab {
        ActiveTab::Live => render_live_tab(frame, body_area, app),
        ActiveTab::Flows => flow_table::render_explorer(frame, body_area, app),
        ActiveTab::Interfaces => interfaces_tab::render(frame, body_area, app),
        ActiveTab::History => history_tab::render(frame, body_area, app),
    }

    if show_search {
        render_search_bar(frame, chunks[idx], app);
        idx += 1;
    }

    let footer = Paragraph::new(styled_footer_line(footer_text(app))).style(theme::footer_style());
    frame.render_widget(footer, chunks[idx]);

    modals::render(frame, app);
}

fn render_live_tab(frame: &mut Frame<'_>, area: Rect, app: &mut App) {
    let chunks = Layout::vertical([
        Constraint::Length(4), // 60s sparklines
        Constraint::Fill(55),  // Process tree
        Constraint::Fill(45),  // Selected process flows
    ])
    .split(area);

    sparkline::render(frame, chunks[0], app);
    process_table::render(frame, chunks[1], app);
    flow_table::render(frame, chunks[2], app);
}

fn render_tab_bar(frame: &mut Frame<'_>, area: Rect, app: &App) {
    let titles: Vec<Line<'static>> = ActiveTab::ALL
        .iter()
        .map(|tab| Line::from(format!(" {} ", tab.label())))
        .collect();

    let tabs = Tabs::new(titles)
        .select(app.active_tab.index())
        .style(theme::inactive_tab_style())
        .highlight_style(theme::active_tab_style())
        .divider(" │ ")
        .block(
            Block::default()
                .borders(Borders::BOTTOM)
                .border_style(theme::border_style(false)),
        );

    frame.render_widget(tabs, area);
}

fn render_search_bar(frame: &mut Frame<'_>, area: Rect, app: &App) {
    let cursor = if app.search_active { "_" } else { "" };
    let hint = if app.search_active {
        "  (Enter: keep filter  Esc: clear)"
    } else {
        "  (/: edit  Esc: clear)"
    };
    let bar = Paragraph::new(format!(" Filter: {}{cursor}{hint}", app.search_query))
        .style(theme::selected_row_style());
    frame.render_widget(bar, area);
}

fn connection_banner(app: &App) -> Option<(String, bool)> {
    match app.display_state().health() {
        ConnectionHealth::OfflineDbOnly { reason } => Some((
            format!(" OFFLINE DB-ONLY MODE ({reason}) — showing SQLite snapshot & history only "),
            true,
        )),
        ConnectionHealth::Reconnecting {
            attempt,
            last_error,
        } => Some((
            format!(" DAEMON UNREACHABLE (retry #{attempt}): {last_error} "),
            false,
        )),
        ConnectionHealth::Connecting
        | ConnectionHealth::Replaying { .. }
        | ConnectionHealth::Live => None,
    }
}

fn footer_text(app: &App) -> &'static str {
    if app.search_active {
        return " Type filter text  [Backspace] Delete  [Enter] Apply Filter  [Esc] Clear & Exit";
    }
    match app.active_tab {
        ActiveTab::Live => {
            " [1-4] Tabs  [↑↓/jk] Move  [Tab] Pane  [Enter/Space] Expand  [d] Detail  [/] Filter  [p] Pause  [s/S] Sort  [?] Help  [q] Quit"
        }
        ActiveTab::Flows => {
            " [1-4] Tabs  [↑↓/jk] Move  [Enter/d] Detail  [/] Filter  [p] Pause  [s/S] Sort  [?] Help  [q] Quit"
        }
        ActiveTab::Interfaces => {
            " [1-4] Tabs  [↑↓/jk] Move  [/] Filter  [p] Pause  [s/S] Sort  [?] Help  [q] Quit"
        }
        ActiveTab::History => {
            " [1-4] Tabs  [Tab/←→] Section  [↑↓/jk] Move  [Enter/d] Detail  [r] Refresh DB  [/] Filter  [?] Help  [q] Quit"
        }
    }
}

fn styled_footer_line(text: &str) -> Line<'static> {
    let base_style = theme::footer_style();
    let key_style = theme::footer_key_style();
    let mut spans = Vec::new();
    let mut rest = text;

    while let Some(open) = rest.find('[') {
        if open > 0 {
            spans.push(Span::styled(rest[..open].to_owned(), base_style));
        }
        if let Some(close) = rest[open..].find(']') {
            let end = open + close + 1;
            spans.push(Span::styled(rest[open..end].to_owned(), key_style));
            rest = &rest[end..];
        } else {
            spans.push(Span::styled(rest[open..].to_owned(), base_style));
            rest = "";
            break;
        }
    }
    if !rest.is_empty() {
        spans.push(Span::styled(rest.to_owned(), base_style));
    }

    Line::from(spans)
}

#[cfg(test)]
mod tests {
    use ratatui::Terminal;
    use ratatui::backend::TestBackend;
    use ratatui::buffer::Buffer;
    use ratatui::style::{Color, Modifier};

    use super::*;

    fn find_text_x(buf: &Buffer, y: u16, needle: &str) -> u16 {
        let needle_chars: Vec<String> = needle.chars().map(|ch| ch.to_string()).collect();
        let width = buf.area.width;
        for start_x in 0..=width.saturating_sub(needle_chars.len() as u16) {
            let matches = needle_chars
                .iter()
                .enumerate()
                .all(|(offset, sym)| buf[(start_x + offset as u16, y)].symbol() == sym);
            if matches {
                return start_x;
            }
        }
        panic!("'{needle}' not found on row {y}");
    }

    fn find_text_pos(buf: &Buffer, needle: &str) -> (u16, u16) {
        let needle_chars: Vec<String> = needle.chars().map(|ch| ch.to_string()).collect();
        let width = buf.area.width;
        for y in 0..buf.area.height {
            for start_x in 0..=width.saturating_sub(needle_chars.len() as u16) {
                let matches = needle_chars
                    .iter()
                    .enumerate()
                    .all(|(offset, sym)| buf[(start_x + offset as u16, y)].symbol() == sym);
                if matches {
                    return (start_x, y);
                }
            }
        }
        panic!("'{needle}' not found in buffer");
    }

    #[test]
    fn tab_bar_and_footer_use_theme_adaptive_colors() {
        let mut app = App::new();
        app.active_tab = ActiveTab::History;

        let width = 140;
        let height = 24;
        let mut terminal = Terminal::new(TestBackend::new(width, height)).unwrap();
        terminal.draw(|frame| render(frame, &mut app)).unwrap();

        let buf = terminal.backend().buffer();

        // Top tab bar sits on y = 4 below the 4-row status header.
        let tab_y = 4;
        let live_x = find_text_x(buf, tab_y, "[1] Live Monitor");
        assert_eq!(buf[(live_x, tab_y)].fg, Color::Reset);
        assert_eq!(buf[(live_x, tab_y)].bg, Color::Reset);

        let flows_x = find_text_x(buf, tab_y, "[2] Flows");
        assert_eq!(buf[(flows_x, tab_y)].fg, Color::Reset);

        let history_x = find_text_x(buf, tab_y, "[4] History");
        assert_eq!(buf[(history_x, tab_y)].fg, Color::Black);
        assert_eq!(buf[(history_x, tab_y)].bg, Color::Cyan);
        assert!(buf[(history_x, tab_y)].modifier.contains(Modifier::BOLD));

        // History sub-tab bar title and inactive sections also adapt to terminal foreground.
        let history_title_x = find_text_x(buf, 6, "History View");
        assert_eq!(buf[(history_title_x, 6)].fg, Color::Reset);

        let proc_hourly_x = find_text_x(buf, 7, "Proc Hourly");
        assert_eq!(buf[(proc_hourly_x, 7)].fg, Color::Reset);

        // Footer sits on the bottom row with bold Reset keys and Reset labels.
        let footer_y = height - 1;
        let key_x = find_text_x(buf, footer_y, "[1-4]");
        assert_eq!(buf[(key_x, footer_y)].fg, Color::Reset);
        assert!(buf[(key_x, footer_y)].modifier.contains(Modifier::BOLD));

        let label_x = find_text_x(buf, footer_y, "Refresh DB");
        assert_eq!(buf[(label_x, footer_y)].fg, Color::Reset);
        assert!(!buf[(label_x, footer_y)].modifier.contains(Modifier::BOLD));
    }

    #[test]
    fn live_panels_use_theme_adaptive_unfocused_borders_and_titles() {
        let mut app = App::new();
        let width = 140;
        let height = 24;
        let mut terminal = Terminal::new(TestBackend::new(width, height)).unwrap();
        terminal.draw(|frame| render(frame, &mut app)).unwrap();

        let buf = terminal.backend().buffer();

        // Status header unfocused border uses Color::Reset.
        assert_eq!(buf[(0, 0)].fg, Color::Reset);

        // Sparkline boxes and titles sit on y = 6 below the 4-row header + 2-row tab bar.
        let up_x = find_text_x(buf, 6, "Upload");
        let down_x = find_text_x(buf, 6, "Download");
        assert_eq!(buf[(0, 6)].fg, Color::Reset);
        assert_eq!(buf[(up_x, 6)].fg, Color::Reset);
        assert_eq!(buf[(down_x, 6)].fg, Color::Reset);

        // Processes pane is focused by default (Cyan border + bold Cyan title),
        // while Flows pane is unfocused (Reset border + Reset title).
        let (proc_title_x, proc_y) = find_text_pos(buf, "Processes (");
        assert!(proc_y >= 10);
        assert_eq!(buf[(0, proc_y)].fg, Color::Cyan);
        assert_eq!(buf[(proc_title_x, proc_y)].fg, Color::Cyan);
        assert!(
            buf[(proc_title_x, proc_y)]
                .modifier
                .contains(Modifier::BOLD)
        );

        let (flows_title_x, flows_y) = find_text_pos(buf, "Flows: All Processes");
        assert!(flows_y > proc_y);
        assert_eq!(buf[(0, flows_y)].fg, Color::Reset);
        assert_eq!(buf[(flows_title_x, flows_y)].fg, Color::Reset);

        // Switching pane focus flips borders & titles cleanly.
        app.focused_pane = crate::app::FocusedPane::Flows;
        terminal.draw(|frame| render(frame, &mut app)).unwrap();
        let buf = terminal.backend().buffer();
        assert_eq!(buf[(0, proc_y)].fg, Color::Reset);
        assert_eq!(buf[(proc_title_x, proc_y)].fg, Color::Reset);
        assert_eq!(buf[(0, flows_y)].fg, Color::Cyan);
        assert_eq!(buf[(flows_title_x, flows_y)].fg, Color::Cyan);
        assert!(
            buf[(flows_title_x, flows_y)]
                .modifier
                .contains(Modifier::BOLD)
        );
    }

    #[test]
    fn exited_processes_and_closed_flows_use_theme_adaptive_dim_style() {
        use std::net::{IpAddr, Ipv4Addr};

        use netscope_core::ipc::{
            FlowChangeType, FlowDeltaFrame, ProcessChangeType, ProcessEventFrame,
        };
        use netscope_core::model::{
            CloseReason, Endpoint, FlowState, ProcessKey, Protocol, TrafficCounters,
        };
        use netscope_core::state::StreamEvent;

        let mut app = App::new();
        let running = ProcessKey::new(101, 1000);
        let exited = ProcessKey::new(202, 2000);

        app.apply_stream_event(StreamEvent::ProcessEvent(ProcessEventFrame {
            seq: 1,
            change_type: ProcessChangeType::Created,
            key: running,
            end_time: None,
            parent: None,
            uid: Some(1000),
            name: String::from("alive-proc"),
            exe_path: String::from("/usr/bin/alive-proc"),
        }));
        app.apply_stream_event(StreamEvent::FlowDelta(FlowDeltaFrame {
            seq: 2,
            change_type: FlowChangeType::Created,
            flow_id: 1,
            pid: running.pid,
            process_start_time: running.start_time,
            uid: Some(1000),
            source: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 40001),
            destination: Endpoint::new(IpAddr::V4(Ipv4Addr::new(1, 1, 1, 1)), 443),
            protocol: Protocol::Tcp,
            stats: TrafficCounters {
                upload_bytes: 500,
                download_bytes: 2000,
                upload_packets: 2,
                download_packets: 3,
            },
            first_seen_ms: 100,
            last_seen_ms: 200,
            state: FlowState::Active,
            close_reason: CloseReason::NotClosed,
            hostname: String::new(),
            ifindex: 2,
        }));

        app.apply_stream_event(StreamEvent::ProcessEvent(ProcessEventFrame {
            seq: 3,
            change_type: ProcessChangeType::Created,
            key: exited,
            end_time: Some(500),
            parent: None,
            uid: Some(1000),
            name: String::from("done-proc"),
            exe_path: String::from("/usr/bin/done-proc"),
        }));
        app.apply_stream_event(StreamEvent::FlowDelta(FlowDeltaFrame {
            seq: 4,
            change_type: FlowChangeType::Created,
            flow_id: 2,
            pid: exited.pid,
            process_start_time: exited.start_time,
            uid: Some(1000),
            source: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 40002),
            destination: Endpoint::new(IpAddr::V4(Ipv4Addr::new(9, 9, 9, 9)), 443),
            protocol: Protocol::Tcp,
            stats: TrafficCounters {
                upload_bytes: 200,
                download_bytes: 300,
                upload_packets: 1,
                download_packets: 1,
            },
            first_seen_ms: 100,
            last_seen_ms: 200,
            state: FlowState::Idle,
            close_reason: CloseReason::NotClosed,
            hostname: String::new(),
            ifindex: 2,
        }));
        app.apply_stream_event(StreamEvent::FlowDelta(FlowDeltaFrame {
            seq: 5,
            change_type: FlowChangeType::Created,
            flow_id: 3,
            pid: exited.pid,
            process_start_time: exited.start_time,
            uid: Some(1000),
            source: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 40003),
            destination: Endpoint::new(IpAddr::V4(Ipv4Addr::new(8, 8, 8, 8)), 443),
            protocol: Protocol::Tcp,
            stats: TrafficCounters {
                upload_bytes: 100,
                download_bytes: 200,
                upload_packets: 1,
                download_packets: 1,
            },
            first_seen_ms: 100,
            last_seen_ms: 200,
            state: FlowState::Closed,
            close_reason: CloseReason::TcpFin,
            hostname: String::new(),
            ifindex: 2,
        }));

        // Select the running process (`alive-proc`) first so `done-proc*` renders unselected.
        let rows = app.visible_process_rows();
        let running_idx = rows
            .iter()
            .position(|r| r.summary.info.key == running)
            .unwrap();
        let exited_idx = rows
            .iter()
            .position(|r| r.summary.info.key == exited)
            .unwrap();
        app.selected_process = Some(running);
        app.process_table_state.select(Some(running_idx));

        let width = 140;
        let height = 28;
        let mut terminal = Terminal::new(TestBackend::new(width, height)).unwrap();
        terminal.draw(|frame| render(frame, &mut app)).unwrap();

        let buf = terminal.backend().buffer();
        let (done_x, done_y) = find_text_pos(buf, "done-proc*");
        assert_eq!(buf[(done_x, done_y)].fg, Color::Reset);
        assert!(buf[(done_x, done_y)].modifier.contains(Modifier::DIM));

        let (alive_x, alive_y) = find_text_pos(buf, "alive-proc");
        assert_eq!(buf[(alive_x, alive_y)].fg, Color::Black);
        assert_eq!(buf[(alive_x, alive_y)].bg, Color::Gray);
        assert!(!buf[(alive_x, alive_y)].modifier.contains(Modifier::DIM));

        // Now select the exited process: row 0 in Flows (`IDLE`, 500 B) is highlighted,
        // while row 1 (`CLOSED`, 300 B) renders unselected with `Color::Reset` + `DIM`.
        app.selected_process = Some(exited);
        app.process_table_state.select(Some(exited_idx));
        app.flow_table_state.select(Some(0));
        terminal.draw(|frame| render(frame, &mut app)).unwrap();

        let buf = terminal.backend().buffer();
        let (done_sel_x, done_sel_y) = find_text_pos(buf, "done-proc*");
        assert_eq!(buf[(done_sel_x, done_sel_y)].fg, Color::Black);
        assert_eq!(buf[(done_sel_x, done_sel_y)].bg, Color::Gray);
        assert!(
            !buf[(done_sel_x, done_sel_y)]
                .modifier
                .contains(Modifier::DIM)
        );

        let (closed_x, closed_y) = find_text_pos(buf, "CLOSED");
        assert_eq!(buf[(closed_x, closed_y)].fg, Color::Reset);
        assert!(buf[(closed_x, closed_y)].modifier.contains(Modifier::DIM));

        // Selecting the `CLOSED` flow row clears `DIM` cleanly as well.
        app.flow_table_state.select(Some(1));
        terminal.draw(|frame| render(frame, &mut app)).unwrap();

        let buf = terminal.backend().buffer();
        let (closed_sel_x, closed_sel_y) = find_text_pos(buf, "CLOSED");
        assert_eq!(buf[(closed_sel_x, closed_sel_y)].fg, Color::Black);
        assert_eq!(buf[(closed_sel_x, closed_sel_y)].bg, Color::Gray);
        assert!(
            !buf[(closed_sel_x, closed_sel_y)]
                .modifier
                .contains(Modifier::DIM)
        );
    }

    #[test]
    fn expandable_child_branches_join_disclosure_arrow_without_gap() {
        use std::net::{IpAddr, Ipv4Addr};

        use netscope_core::ipc::{
            FlowChangeType, FlowDeltaFrame, ProcessChangeType, ProcessEventFrame,
        };
        use netscope_core::model::{
            CloseReason, Endpoint, FlowState, ProcessKey, Protocol, TrafficCounters,
        };
        use netscope_core::state::StreamEvent;

        let mut app = App::new();
        let root = ProcessKey::new(1338, 1000);
        let expanded_child = ProcessKey::new(4533, 2000);
        let grandchild = ProcessKey::new(4578, 3000);
        let collapsed_child = ProcessKey::new(4705, 4000);
        let collapsed_leaf = ProcessKey::new(4753, 5000);

        let mut seq = 1u64;
        for (key, parent, bytes) in [
            (root, None, 100u64),
            (expanded_child, Some(root), 300u64),
            (grandchild, Some(expanded_child), 200u64),
            (collapsed_child, Some(root), 250u64),
            (collapsed_leaf, Some(collapsed_child), 150u64),
        ] {
            app.apply_stream_event(StreamEvent::ProcessEvent(ProcessEventFrame {
                seq,
                change_type: ProcessChangeType::Created,
                key,
                end_time: None,
                parent,
                uid: Some(0),
                name: String::from("sshd"),
                exe_path: String::from("/usr/sbin/sshd"),
            }));
            seq += 1;
            app.apply_stream_event(StreamEvent::FlowDelta(FlowDeltaFrame {
                seq,
                change_type: FlowChangeType::Created,
                flow_id: seq,
                pid: key.pid,
                process_start_time: key.start_time,
                uid: Some(0),
                source: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 22),
                destination: Endpoint::new(
                    IpAddr::V4(Ipv4Addr::new(10, 0, 2, 2)),
                    50000 + seq as u16,
                ),
                protocol: Protocol::Tcp,
                stats: TrafficCounters {
                    upload_bytes: bytes,
                    download_bytes: bytes,
                    upload_packets: 1,
                    download_packets: 1,
                },
                first_seen_ms: 100,
                last_seen_ms: 200,
                state: FlowState::Active,
                close_reason: CloseReason::NotClosed,
                hostname: String::new(),
                ifindex: 2,
            }));
            seq += 1;
        }

        // Collapse `collapsed_child` so we verify both `├─▼ sshd` and `└─▶ sshd` prefixes.
        app.expanded.remove(&collapsed_child);

        let width = 140;
        let height = 28;
        let mut terminal = Terminal::new(TestBackend::new(width, height)).unwrap();
        terminal.draw(|frame| render(frame, &mut app)).unwrap();

        let buf = terminal.backend().buffer();
        let _ = find_text_pos(buf, "▼ sshd");
        let _ = find_text_pos(buf, "├─▼ sshd");
        let _ = find_text_pos(buf, "  └─ sshd");
        let _ = find_text_pos(buf, "└─▶ sshd");
    }
}
