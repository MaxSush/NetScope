use netscope_core::format::{format_bytes, truncate_ellipsis};
use ratatui::Frame;
use ratatui::layout::{Constraint, Rect};
use ratatui::widgets::{Block, Borders, Cell, Row, Table};

use crate::app::{App, FocusedPane};
use crate::ui::theme;

pub fn render(frame: &mut Frame<'_>, area: Rect, app: &mut App) {
    let focused = app.focused_pane == FocusedPane::Flows;
    let selected_proc = app.selected_process;

    let selected_label = selected_proc
        .and_then(|key| {
            app.state
                .process_info(key)
                .map(|p| format!("{} ({})", p.display_name(), key.pid))
        })
        .unwrap_or_else(|| String::from("All Processes"));

    let header = Row::new(["PROTO", "PID", "DESTINATION", "STATE", "UP / DOWN", "IFACE"])
        .style(theme::header_row_style());

    let (title, rows) = {
        let flows = app.visible_flows();
        let title = format!(" Flows: {selected_label} ({}) ", flows.len());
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
        (title, rows)
    };

    let widths = [
        Constraint::Length(7),
        Constraint::Length(7),
        Constraint::Min(24),
        Constraint::Length(8),
        Constraint::Length(24),
        Constraint::Length(10),
    ];

    let table = Table::new(rows, widths)
        .header(header)
        .block(
            Block::default()
                .borders(Borders::ALL)
                .border_style(theme::border_style(focused))
                .title(title),
        )
        .row_highlight_style(theme::selected_row_style())
        .highlight_symbol("▶ ");

    frame.render_stateful_widget(table, area, &mut app.flow_table_state);
}
