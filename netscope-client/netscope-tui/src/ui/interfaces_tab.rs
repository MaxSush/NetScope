use netscope_core::format::{format_bytes, format_rate};
use ratatui::Frame;
use ratatui::layout::{Constraint, Rect};
use ratatui::widgets::{Block, Borders, Cell, Row, Table};

use crate::app::App;
use crate::ui::theme;

pub fn render(frame: &mut Frame<'_>, area: Rect, app: &mut App) {
    let (title, rows, len) = {
        let items = app.filtered_interface_summaries();
        let len = items.len();
        let is_non_admin = app
            .display_state()
            .daemon_status()
            .is_some_and(|s| !s.is_admin);
        let scope_suffix = if is_non_admin {
            " · attributed to this user"
        } else {
            ""
        };
        let title = match app.normalized_query() {
            Some(q) => format!(" Interfaces ({len}){scope_suffix} [filter: {q}] "),
            None => format!(" Interfaces ({len}){scope_suffix} "),
        };

        let rows: Vec<Row<'static>> = items
            .iter()
            .map(|iface| {
                let flow_counts = format!(
                    "{}/{}/{}",
                    iface.active_flows, iface.idle_flows, iface.closed_flows
                );
                let pkt_counts = format!(
                    "{} / {}",
                    iface.stats.upload_packets, iface.stats.download_packets
                );

                Row::new(vec![
                    Cell::from(iface.interface_name.clone()),
                    Cell::from(iface.process_count.to_string()),
                    Cell::from(flow_counts),
                    Cell::from(format_rate(iface.rates.upload_bps)),
                    Cell::from(format_rate(iface.rates.download_bps)),
                    Cell::from(format_bytes(iface.stats.upload_bytes)),
                    Cell::from(format_bytes(iface.stats.download_bytes)),
                    Cell::from(pkt_counts),
                ])
            })
            .collect();
        (title, rows, len)
    };

    app.sync_interface_selection(len);

    let header = Row::new([
        "INTERFACE",
        "PROCS",
        "ACT/IDL/CLS",
        "UP/s",
        "DOWN/s",
        "TOTAL TX",
        "TOTAL RX",
        "PKTS TX/RX",
    ])
    .style(theme::header_row_style());

    let widths = [
        Constraint::Min(14),
        Constraint::Length(7),
        Constraint::Length(13),
        Constraint::Length(12),
        Constraint::Length(12),
        Constraint::Length(12),
        Constraint::Length(12),
        Constraint::Length(18),
    ];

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

    frame.render_stateful_widget(table, area, &mut app.interface_table_state);
}
