use netscope_core::format::{format_bytes, truncate_ellipsis};
use ratatui::Frame;
use ratatui::layout::{Constraint, Rect};
use ratatui::widgets::{Block, Borders, Cell, Row, Table};

use crate::app::{App, FocusedPane};
use crate::ui::theme;

/// Renders the bottom Flows pane on the Live tab (scoped to selected process subtree).
pub fn render(frame: &mut Frame<'_>, area: Rect, app: &mut App) {
    let focused = app.focused_pane == FocusedPane::Flows;
    let selected_proc = app.selected_process;

    let (title, rows, len) = {
        let state = app.display_state();
        let selected_label = selected_proc
            .and_then(|key| {
                state
                    .process_info(key)
                    .map(|p| format!("{} ({})", p.display_name(), key.pid))
            })
            .unwrap_or_else(|| String::from("All Processes"));

        let flows = app.filtered_live_flows();
        let len = flows.len();
        let title = match app.normalized_query() {
            Some(q) => format!(" Flows: {selected_label} ({len}) [filter: {q}] "),
            None => format!(" Flows: {selected_label} ({len}) "),
        };
        let rows: Vec<Row<'static>> = flows
            .iter()
            .map(|flow| {
                let dest = truncate_ellipsis(&flow.display_destination(), 36);
                let up_down = format!(
                    "{} / {}",
                    format_bytes(flow.stats.upload_bytes),
                    format_bytes(flow.stats.download_bytes)
                );
                let iface = flow.interface_name.as_deref().unwrap_or("-");

                Row::new(vec![
                    Cell::from(flow.key.protocol.to_string()),
                    Cell::from(flow.key.process.pid.to_string()),
                    Cell::from(dest),
                    Cell::from(flow.state.to_string()).style(theme::flow_state_style(flow.state)),
                    Cell::from(up_down),
                    Cell::from(iface.to_owned()),
                ])
            })
            .collect();
        (title, rows, len)
    };

    app.sync_live_flow_selection(len);

    let widths = [
        Constraint::Length(7),
        Constraint::Length(7),
        Constraint::Min(24),
        Constraint::Length(8),
        Constraint::Length(24),
        Constraint::Length(10),
    ];

    let header = Row::new(["PROTO", "PID", "DESTINATION", "STATE", "UP / DOWN", "IFACE"])
        .style(theme::header_row_style());

    let table = Table::new(rows, widths)
        .header(header)
        .block(
            Block::default()
                .borders(Borders::ALL)
                .border_style(theme::border_style(focused))
                .title_style(theme::title_style(focused))
                .title(title),
        )
        .row_highlight_style(theme::selected_row_style())
        .highlight_symbol("▶ ");

    frame.render_stateful_widget(table, area, &mut app.flow_table_state);
}

/// Renders the full-screen `[2] Flows` Explorer tab across all tracked flows.
pub fn render_explorer(frame: &mut Frame<'_>, area: Rect, app: &mut App) {
    let (title, rows, len) = {
        let state = app.display_state();
        let flows = app.filtered_explorer_flows();
        let len = flows.len();
        let title = match app.normalized_query() {
            Some(q) => format!(" All Flows ({len}) [filter: {q}] "),
            None => format!(" All Flows ({len}) "),
        };

        let rows: Vec<Row<'static>> = flows
            .iter()
            .map(|flow| {
                let proc_name = state
                    .process_info(flow.key.process)
                    .map(|p| truncate_ellipsis(p.display_name(), 18))
                    .unwrap_or_else(|| String::from("-"));
                let local = truncate_ellipsis(&flow.key.local.to_string(), 22);
                let dest = truncate_ellipsis(&flow.display_destination(), 32);
                let iface = flow.interface_name.as_deref().unwrap_or("-");

                Row::new(vec![
                    Cell::from(flow.key.protocol.to_string()),
                    Cell::from(flow.key.process.pid.to_string()),
                    Cell::from(proc_name),
                    Cell::from(local),
                    Cell::from(dest),
                    Cell::from(flow.state.to_string()).style(theme::flow_state_style(flow.state)),
                    Cell::from(format_bytes(flow.stats.upload_bytes)),
                    Cell::from(format_bytes(flow.stats.download_bytes)),
                    Cell::from(iface.to_owned()),
                ])
            })
            .collect();
        (title, rows, len)
    };

    app.sync_explorer_flow_selection(len);

    let widths = [
        Constraint::Length(7),
        Constraint::Length(7),
        Constraint::Length(18),
        Constraint::Length(22),
        Constraint::Min(22),
        Constraint::Length(8),
        Constraint::Length(11),
        Constraint::Length(11),
        Constraint::Length(10),
    ];

    let header = Row::new([
        "PROTO",
        "PID",
        "PROCESS",
        "LOCAL",
        "DESTINATION",
        "STATE",
        "UP",
        "DOWN",
        "IFACE",
    ])
    .style(theme::header_row_style());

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

    frame.render_stateful_widget(table, area, &mut app.flow_explorer_table_state);
}
