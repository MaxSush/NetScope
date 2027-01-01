use netscope_core::format::{format_bytes, format_rate, truncate_ellipsis};
use netscope_core::state::ProcessTreeRow;
use ratatui::Frame;
use ratatui::layout::{Constraint, Rect};
use ratatui::style::Style;
use ratatui::widgets::{Block, Borders, Cell, Row, Table};

use crate::app::{App, FocusedPane};
use crate::ui::theme;

pub fn render(frame: &mut Frame<'_>, area: Rect, app: &mut App) {
    let focused = app.focused_pane == FocusedPane::Processes;
    let rows_data = app.visible_process_rows();

    let header = Row::new([
        "PID",
        "PROCESS",
        "ACT/IDL",
        "UP/s",
        "DOWN/s",
        "TOTAL UP",
        "TOTAL DOWN",
        "IFACE",
    ])
    .style(theme::header_row_style());

    let table_rows: Vec<Row<'static>> = rows_data
        .iter()
        .map(|row| build_row(row, &app.expanded))
        .collect();

    let empty_badge = if app.hide_zero_processes {
        ""
    } else {
        " [all procs]"
    };
    let title = match app.normalized_query() {
        Some(q) => format!(
            " Processes ({}) [filter: {q}]{empty_badge} ",
            rows_data.len()
        ),
        None => format!(" Processes ({}){empty_badge} ", rows_data.len()),
    };

    let widths = [
        Constraint::Length(7),
        Constraint::Min(22),
        Constraint::Length(9),
        Constraint::Length(12),
        Constraint::Length(12),
        Constraint::Length(12),
        Constraint::Length(12),
        Constraint::Length(10),
    ];

    let table = Table::new(table_rows, widths)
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

    frame.render_stateful_widget(table, area, &mut app.process_table_state);
}

fn tree_prefix(
    row: &ProcessTreeRow,
    expanded: &std::collections::HashSet<netscope_core::model::ProcessKey>,
) -> String {
    let indent = if row.depth > 0 {
        let branch = if row.is_last_sibling {
            "└─"
        } else {
            "├─"
        };
        let trailing_space = if row.has_children { "" } else { " " };
        format!(
            "{}{branch}{trailing_space}",
            "  ".repeat(row.depth.saturating_sub(1))
        )
    } else {
        String::new()
    };

    let marker = if row.has_children {
        if expanded.contains(&row.summary.info.key) {
            "▼ "
        } else {
            "▶ "
        }
    } else {
        ""
    };

    format!("{indent}{marker}")
}

fn build_row(
    row: &ProcessTreeRow,
    expanded: &std::collections::HashSet<netscope_core::model::ProcessKey>,
) -> Row<'static> {
    let summary = &row.summary;
    let (stats, rates) = (&summary.subtree_stats, &summary.subtree_rates);
    let prefix = tree_prefix(row, expanded);

    let exit_suffix = if summary.info.is_running() { "" } else { "*" };
    let proc_label = truncate_ellipsis(
        &format!("{prefix}{}{exit_suffix}", summary.info.display_name()),
        32,
    );

    let act_idl = format!("{}/{}", summary.active_flows, summary.idle_flows);
    let iface = summary.primary_interface.as_deref().unwrap_or("-");

    let row_style = if summary.info.is_running() {
        Style::default()
    } else {
        theme::exited_process_style()
    };

    Row::new(vec![
        Cell::from(summary.info.key.pid.to_string()),
        Cell::from(proc_label),
        Cell::from(act_idl),
        Cell::from(format_rate(rates.upload_bps)),
        Cell::from(format_rate(rates.download_bps)),
        Cell::from(format_bytes(stats.upload_bytes)),
        Cell::from(format_bytes(stats.download_bytes)),
        Cell::from(iface.to_owned()),
    ])
    .style(row_style)
}
