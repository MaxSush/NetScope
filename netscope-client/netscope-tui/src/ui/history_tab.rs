use netscope_core::format::{
    format_bytes, format_timestamp_utc, format_timestamp_utc_i64, truncate_ellipsis,
};
use ratatui::Frame;
use ratatui::layout::{Constraint, Layout, Rect};
use ratatui::style::{Color, Modifier, Style};
use ratatui::text::Line;
use ratatui::widgets::{Block, Borders, Cell, Paragraph, Row, Table, Tabs};

use crate::app::{App, HistoryLoadStatus, HistorySection};
use crate::ui::theme;

pub fn render(frame: &mut Frame<'_>, area: Rect, app: &mut App) {
    let chunks = Layout::vertical([
        Constraint::Length(3), // Sub-view switcher + SQLite status
        Constraint::Min(5),    // Active history table
    ])
    .split(area);

    render_section_bar(frame, chunks[0], app);

    match &app.history_status {
        HistoryLoadStatus::NoDatabaseConfigured => {
            render_message(
                frame,
                chunks[1],
                " History Unavailable ",
                "Neither daemon IPC nor SQLite database is configured.\nStart netscoped (or configure [general].database_path) to inspect closed flows and hourly/daily rollups.",
                Color::Yellow,
            );
            return;
        }
        HistoryLoadStatus::WaitingForDaemon => {
            render_message(
                frame,
                chunks[1],
                " History ",
                "Waiting for daemon connection to load history...",
                Color::Cyan,
            );
            return;
        }
        HistoryLoadStatus::Error(err) => {
            render_message(
                frame,
                chunks[1],
                " History Error ",
                &format!("Failed to load history:\n{err}\n\nPress [r] to retry."),
                Color::Red,
            );
            return;
        }
        _ => {}
    }

    match app.history_section {
        HistorySection::ClosedFlows => render_closed_flows(frame, chunks[1], app),
        HistorySection::ProcessHourly | HistorySection::ProcessDaily => {
            render_process_rollups(frame, chunks[1], app)
        }
        HistorySection::InterfaceHourly | HistorySection::InterfaceDaily => {
            render_interface_rollups(frame, chunks[1], app)
        }
    }
}

fn render_section_bar(frame: &mut Frame<'_>, area: Rect, app: &App) {
    let titles: Vec<Line<'static>> = HistorySection::ALL
        .iter()
        .map(|s| Line::from(format!(" {} ", s.label())))
        .collect();

    let status_note = match &app.history_status {
        HistoryLoadStatus::NoDatabaseConfigured => "Unavailable",
        HistoryLoadStatus::WaitingForDaemon => "Connecting...",
        HistoryLoadStatus::Idle => "Idle",
        HistoryLoadStatus::Loading => "Loading...",
        HistoryLoadStatus::Loaded => "History Ready ([r] Refresh)",
        HistoryLoadStatus::Error(_) => "Error ([r] Retry)",
    };

    let tabs = Tabs::new(titles)
        .select(app.history_section.index())
        .style(theme::inactive_tab_style())
        .highlight_style(theme::active_tab_style())
        .divider(" │ ")
        .block(
            Block::default()
                .borders(Borders::ALL)
                .border_style(theme::border_style(false))
                .title_style(theme::title_style(false))
                .title(format!(" History View ({status_note}) [Tab / ←→] ")),
        );

    frame.render_widget(tabs, area);
}

fn render_closed_flows(frame: &mut Frame<'_>, area: Rect, app: &mut App) {
    let (title, rows, len) = {
        let flows = app.filtered_history_closed_flows();
        let len = flows.len();
        let title = format!(" Recent Closed Flows ({len}) ");
        let rows: Vec<Row<'static>> = flows
            .iter()
            .map(|f| {
                Row::new(vec![
                    Cell::from(f.key.protocol.to_string()),
                    Cell::from(f.key.process.pid.to_string()),
                    Cell::from(truncate_ellipsis(&f.display_destination(), 30)),
                    Cell::from(f.close_reason.to_string()),
                    Cell::from(format_bytes(f.stats.upload_bytes)),
                    Cell::from(format_bytes(f.stats.download_bytes)),
                    Cell::from(format_timestamp_utc(f.last_seen_ms)),
                    Cell::from(f.interface_name.as_deref().unwrap_or("-").to_owned()),
                ])
            })
            .collect();
        (title, rows, len)
    };

    app.sync_history_selection(len);

    let header = Row::new([
        "PROTO",
        "PID",
        "DESTINATION",
        "CLOSE REASON",
        "UP",
        "DOWN",
        "LAST SEEN (UTC)",
        "IFACE",
    ])
    .style(theme::header_row_style());

    let widths = [
        Constraint::Length(7),
        Constraint::Length(7),
        Constraint::Min(20),
        Constraint::Length(19),
        Constraint::Length(11),
        Constraint::Length(11),
        Constraint::Length(24),
        Constraint::Length(10),
    ];

    render_history_table(frame, area, title, header, rows, widths, app);
}

fn render_process_rollups(frame: &mut Frame<'_>, area: Rect, app: &mut App) {
    let bucket_col = if app.history_section == HistorySection::ProcessHourly {
        "HOUR (UTC)"
    } else {
        "DAY (UTC)"
    };
    let section_label = app.history_section.label();

    let (title, rows, len) = {
        let items = app.filtered_history_process_rollups();
        let len = items.len();
        let title = format!(" {section_label} Rollups ({len}) ");
        let rows: Vec<Row<'static>> = items
            .iter()
            .map(|r| {
                let pid = r
                    .process_key
                    .map(|k| k.pid.to_string())
                    .unwrap_or_else(|| String::from("-"));
                let name = truncate_ellipsis(r.process_name.as_deref().unwrap_or("<unknown>"), 24);
                let total = r.upload_bytes.saturating_add(r.download_bytes);

                Row::new(vec![
                    Cell::from(format_timestamp_utc_i64(r.bucket_timestamp_ms)),
                    Cell::from(pid),
                    Cell::from(name),
                    Cell::from(r.flow_count.to_string()),
                    Cell::from(format_bytes(r.upload_bytes)),
                    Cell::from(format_bytes(r.download_bytes)),
                    Cell::from(format_bytes(total)),
                ])
            })
            .collect();
        (title, rows, len)
    };

    app.sync_history_selection(len);

    let header = Row::new([bucket_col, "PID", "PROCESS", "FLOWS", "UP", "DOWN", "TOTAL"])
        .style(theme::header_row_style());

    let widths = [
        Constraint::Length(24),
        Constraint::Length(8),
        Constraint::Min(20),
        Constraint::Length(8),
        Constraint::Length(12),
        Constraint::Length(12),
        Constraint::Length(12),
    ];

    render_history_table(frame, area, title, header, rows, widths, app);
}

fn render_interface_rollups(frame: &mut Frame<'_>, area: Rect, app: &mut App) {
    if app.history.interface_rollups_restricted {
        render_message(
            frame,
            area,
            " Interface Rollups (Admin Only) ",
            "System-wide per-interface historical rollups are restricted to root.\nRun `sudo netscope-tui` to view whole-system interface bandwidth history.",
            Color::Yellow,
        );
        return;
    }

    let bucket_col = if app.history_section == HistorySection::InterfaceHourly {
        "HOUR (UTC)"
    } else {
        "DAY (UTC)"
    };
    let section_label = app.history_section.label();

    let (title, rows, len) = {
        let items = app.filtered_history_interface_rollups();
        let len = items.len();
        let title = format!(" {section_label} Rollups ({len}) ");
        let rows: Vec<Row<'static>> = items
            .iter()
            .map(|r| {
                Row::new(vec![
                    Cell::from(format_timestamp_utc_i64(r.bucket_timestamp_ms)),
                    Cell::from(r.interface_name.clone()),
                    Cell::from(format_bytes(r.tx_bytes)),
                    Cell::from(format_bytes(r.rx_bytes)),
                    Cell::from(r.tx_packets.to_string()),
                    Cell::from(r.rx_packets.to_string()),
                ])
            })
            .collect();
        (title, rows, len)
    };

    app.sync_history_selection(len);

    let header = Row::new([
        bucket_col,
        "INTERFACE",
        "TX BYTES",
        "RX BYTES",
        "TX PKTS",
        "RX PKTS",
    ])
    .style(theme::header_row_style());

    let widths = [
        Constraint::Length(24),
        Constraint::Min(14),
        Constraint::Length(12),
        Constraint::Length(12),
        Constraint::Length(12),
        Constraint::Length(12),
    ];

    render_history_table(frame, area, title, header, rows, widths, app);
}

fn render_history_table<const N: usize>(
    frame: &mut Frame<'_>,
    area: Rect,
    title: String,
    header: Row<'static>,
    rows: Vec<Row<'static>>,
    widths: [Constraint; N],
    app: &mut App,
) {
    let table = Table::new(rows, widths)
        .header(header)
        .block(
            Block::default()
                .borders(Borders::ALL)
                .border_style(theme::border_style(true))
                .title_style(theme::title_style(true))
                .title(title),
        )
        .row_highlight_style(theme::selected_row_style())
        .highlight_symbol("▶ ");

    frame.render_stateful_widget(table, area, &mut app.history_table_state);
}

fn render_message(frame: &mut Frame<'_>, area: Rect, title: &str, msg: &str, color: Color) {
    let p = Paragraph::new(msg)
        .style(Style::default().fg(color).add_modifier(Modifier::BOLD))
        .block(
            Block::default()
                .borders(Borders::ALL)
                .border_style(theme::border_style(true))
                .title_style(theme::title_style(true))
                .title(title),
        );
    frame.render_widget(p, area);
}
