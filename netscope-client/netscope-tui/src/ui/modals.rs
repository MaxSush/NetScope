use netscope_core::format::{format_bytes, format_duration_ms, format_rate, format_timestamp_utc};
use netscope_core::model::{FlowRecord, ProcessKey};
use netscope_core::state::{ProcessSortBy, SortDirection};
use ratatui::Frame;
use ratatui::layout::{Constraint, Flex, Layout, Rect};
use ratatui::style::{Color, Modifier, Style};
use ratatui::text::{Line, Span};
use ratatui::widgets::{Block, Borders, Clear, Paragraph, Wrap};

use crate::app::{ActiveModal, App};
use crate::ui::theme;

pub fn render(frame: &mut Frame<'_>, app: &App) {
    match &app.active_modal {
        ActiveModal::None => {}
        ActiveModal::Help => render_help_modal(frame),
        ActiveModal::ProcessDetail(key) => render_process_detail(frame, app, *key),
        ActiveModal::FlowDetail(flow) => render_flow_detail(frame, app, flow),
    }
}

fn render_help_modal(frame: &mut Frame<'_>) {
    let area = centered_rect(76, 78, frame.area());
    frame.render_widget(Clear, area);

    let key_style = Style::default()
        .fg(Color::Cyan)
        .add_modifier(Modifier::BOLD);
    let head_style = Style::default()
        .fg(Color::Yellow)
        .add_modifier(Modifier::BOLD);

    let lines = vec![
        Line::from(Span::styled("Navigation & Tabs", head_style)),
        kv_line(
            "1 / 2 / 3 / 4",
            "Switch between Live, Flows, Interfaces, and History tabs",
            key_style,
        ),
        kv_line(
            "↑↓ / j k / PgUp Dn",
            "Move row selection up/down",
            key_style,
        ),
        kv_line(
            "Tab / BackTab",
            "Live: switch Processes <-> Flows | History: cycle sub-views",
            key_style,
        ),
        kv_line(
            "← →  or  [ ]",
            "Switch History sub-views (Closed, Hourly, Daily)",
            key_style,
        ),
        Line::raw(""),
        Line::from(Span::styled(
            "Process Tree (Tab 1: Live Monitor)",
            head_style,
        )),
        kv_line(
            "Enter / Space",
            "Expand or collapse selected parent process",
            key_style,
        ),
        kv_line(
            "e / c",
            "Expand all parents / Collapse all parents",
            key_style,
        ),
        Line::raw(""),
        Line::from(Span::styled("Filtering, Sorting & Inspection", head_style)),
        kv_line(
            "/",
            "Start live search filter (Enter keeps filter, Esc clears)",
            key_style,
        ),
        kv_line(
            "s / S",
            "Cycle sort column / Reverse sort direction",
            key_style,
        ),
        kv_line(
            "d  (or Enter)",
            "Open Process/Flow detail inspector modal",
            key_style,
        ),
        kv_line(
            "p",
            "Pause / Freeze UI snapshot while IPC continues in background",
            key_style,
        ),
        kv_line(
            "z",
            "Toggle showing processes with zero flows/bytes (hidden by default)",
            key_style,
        ),
        kv_line("r", "Reload SQLite history (on History tab)", key_style),
        kv_line(
            "? / Esc / q",
            "Close modal / Clear filter / Quit",
            key_style,
        ),
    ];

    let widget = Paragraph::new(lines).wrap(Wrap { trim: false }).block(
        Block::default()
            .borders(Borders::ALL)
            .border_style(theme::modal_border_style())
            .title(" NetScope TUI Help — [Esc / ? / q] Close "),
    );

    frame.render_widget(widget, area);
}

fn render_process_detail(frame: &mut Frame<'_>, app: &App, key: ProcessKey) {
    let area = centered_rect(76, 72, frame.area());
    frame.render_widget(Clear, area);

    let state = app.display_state();
    let label_style = Style::default()
        .fg(Color::Cyan)
        .add_modifier(Modifier::BOLD);

    let maybe_row = state
        .build_tree_rows(None, ProcessSortBy::Pid, SortDirection::Ascending)
        .into_iter()
        .find(|r| r.summary.info.key == key);

    let lines = if let Some(row) = maybe_row {
        let s = &row.summary;
        let info = &s.info;
        let status = match info.end_time {
            None => String::from("RUNNING"),
            Some(end_ms) => format!("EXITED ({})", format_timestamp_utc(end_ms)),
        };
        let parent_text = info
            .parent
            .map(|p| {
                let pname = state
                    .process_info(p)
                    .map(|pi| pi.display_name().to_owned())
                    .unwrap_or_else(|| String::from("unknown"));
                format!("{pname} ({})", p.pid)
            })
            .unwrap_or_else(|| String::from("-"));

        let uid_text = info
            .uid
            .map(|u| match netscope_core::net::resolve_username(u) {
                Some(name) => format!("{name} ({u})"),
                None => u.to_string(),
            })
            .unwrap_or_else(|| String::from("unknown"));

        vec![
            kv_line("Process Name", info.display_name(), label_style),
            kv_line("PID", &info.key.pid.to_string(), label_style),
            kv_line("Owner UID", &uid_text, label_style),
            kv_line(
                "Start Time",
                &format_timestamp_utc(info.key.start_time),
                label_style,
            ),
            kv_line("Status", &status, label_style),
            kv_line("Parent Process", &parent_text, label_style),
            kv_line(
                "Executable Path",
                if info.exe_path.is_empty() {
                    "<unavailable>"
                } else {
                    &info.exe_path
                },
                label_style,
            ),
            kv_line(
                "Primary Iface",
                s.primary_interface.as_deref().unwrap_or("-"),
                label_style,
            ),
            kv_line(
                "Flows (Act/Idl/Cls)",
                &format!("{} / {} / {}", s.active_flows, s.idle_flows, s.closed_flows),
                label_style,
            ),
            Line::raw(""),
            kv_line(
                "Direct (Self) Rates",
                &format!(
                    "UP {}   DOWN {}",
                    format_rate(s.self_rates.upload_bps),
                    format_rate(s.self_rates.download_bps)
                ),
                label_style,
            ),
            kv_line(
                "Direct (Self) Totals",
                &format!(
                    "UP {} ({} pkts)   DOWN {} ({} pkts)",
                    format_bytes(s.self_stats.upload_bytes),
                    s.self_stats.upload_packets,
                    format_bytes(s.self_stats.download_bytes),
                    s.self_stats.download_packets
                ),
                label_style,
            ),
            kv_line(
                "Subtree Rates",
                &format!(
                    "UP {}   DOWN {}",
                    format_rate(s.subtree_rates.upload_bps),
                    format_rate(s.subtree_rates.download_bps)
                ),
                label_style,
            ),
            kv_line(
                "Subtree Totals",
                &format!(
                    "UP {} ({} pkts)   DOWN {} ({} pkts)",
                    format_bytes(s.subtree_stats.upload_bytes),
                    s.subtree_stats.upload_packets,
                    format_bytes(s.subtree_stats.download_bytes),
                    s.subtree_stats.download_packets
                ),
                label_style,
            ),
        ]
    } else {
        vec![Line::from(format!(
            "Process {} is no longer in current state.",
            key.pid
        ))]
    };

    let widget = Paragraph::new(lines).wrap(Wrap { trim: false }).block(
        Block::default()
            .borders(Borders::ALL)
            .border_style(theme::modal_border_style())
            .title(" Process Detail — [Esc / d / q] Close "),
    );

    frame.render_widget(widget, area);
}

fn render_flow_detail(frame: &mut Frame<'_>, app: &App, initial: &FlowRecord) {
    let area = centered_rect(76, 72, frame.area());
    frame.render_widget(Clear, area);

    let state = app.display_state();
    // Refresh from current state when available so live flows update inside the modal.
    let flow = state.flow(&initial.key).unwrap_or(initial);
    let label_style = Style::default()
        .fg(Color::Cyan)
        .add_modifier(Modifier::BOLD);

    let proc_label = state
        .process_info(flow.key.process)
        .map(|p| format!("{} ({})", p.display_name(), flow.key.process.pid))
        .unwrap_or_else(|| flow.key.process.pid.to_string());
    let age_ms = flow.last_seen_ms.saturating_sub(flow.first_seen_ms);
    let db_id = flow
        .db_flow_id
        .map(|id| id.to_string())
        .unwrap_or_else(|| String::from("-"));
    let ipc_id = flow
        .ipc_flow_id
        .map(|id| id.to_string())
        .unwrap_or_else(|| String::from("-"));

    let lines = vec![
        kv_line("Process", &proc_label, label_style),
        kv_line("Protocol", &flow.key.protocol.to_string(), label_style),
        kv_line("State", &flow.state.to_string(), label_style),
        kv_line("Close Reason", &flow.close_reason.to_string(), label_style),
        kv_line("Local Endpoint", &flow.key.local.to_string(), label_style),
        kv_line("Remote Endpoint", &flow.key.remote.to_string(), label_style),
        kv_line(
            "Resolved Hostname",
            flow.hostname.as_deref().unwrap_or("-"),
            label_style,
        ),
        kv_line(
            "Interface",
            &format!(
                "{} (ifindex={})",
                flow.interface_name.as_deref().unwrap_or("-"),
                flow.ifindex
            ),
            label_style,
        ),
        kv_line(
            "Upload",
            &format!(
                "{} ({} packets)",
                format_bytes(flow.stats.upload_bytes),
                flow.stats.upload_packets
            ),
            label_style,
        ),
        kv_line(
            "Download",
            &format!(
                "{} ({} packets)",
                format_bytes(flow.stats.download_bytes),
                flow.stats.download_packets
            ),
            label_style,
        ),
        kv_line(
            "First Seen",
            &format_timestamp_utc(flow.first_seen_ms),
            label_style,
        ),
        kv_line(
            "Last Seen",
            &format_timestamp_utc(flow.last_seen_ms),
            label_style,
        ),
        kv_line("Flow Duration", &format_duration_ms(age_ms), label_style),
        kv_line(
            "DB / IPC Flow IDs",
            &format!("db={db_id}   ipc={ipc_id}"),
            label_style,
        ),
    ];

    let widget = Paragraph::new(lines).wrap(Wrap { trim: false }).block(
        Block::default()
            .borders(Borders::ALL)
            .border_style(theme::modal_border_style())
            .title(" Flow Detail — [Esc / d / q] Close "),
    );

    frame.render_widget(widget, area);
}

fn kv_line(key: &str, val: &str, key_style: Style) -> Line<'static> {
    Line::from(vec![
        Span::styled(format!("  {key:<22} "), key_style),
        Span::raw(val.to_owned()),
    ])
}

fn centered_rect(percent_x: u16, percent_y: u16, area: Rect) -> Rect {
    let vertical = Layout::vertical([Constraint::Percentage(percent_y)])
        .flex(Flex::Center)
        .split(area);
    Layout::horizontal([Constraint::Percentage(percent_x)])
        .flex(Flex::Center)
        .split(vertical[0])[0]
}
