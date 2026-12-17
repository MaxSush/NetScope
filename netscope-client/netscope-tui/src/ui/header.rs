use netscope_core::format::{format_bytes, format_duration_ms, format_rate};
use netscope_core::net::{current_euid, format_session_scope};
use netscope_core::state::SortDirection;
use ratatui::Frame;
use ratatui::layout::Rect;
use ratatui::style::{Color, Modifier, Style};
use ratatui::text::{Line, Span};
use ratatui::widgets::{Block, Borders, Paragraph};

use crate::app::App;
use crate::ui::theme;

pub fn render(frame: &mut Frame<'_>, area: Rect, app: &App) {
    let state = app.display_state();
    let health = state.health();
    let status = state.daemon_status();
    let (active_flows, idle_flows, _closed) = state.flow_counts();
    let total_rates = state.total_rates();
    let total_stats = state.total_stats();

    let pid_text = status
        .map(|s| s.daemon_pid.to_string())
        .unwrap_or_else(|| String::from("-"));
    let uptime_text = format_duration_ms(app.display_uptime_ms());
    let seq_text = status
        .map(|s| format!("#{} (db #{})", s.current_seq, s.committed_watermark))
        .unwrap_or_else(|| String::from("-"));

    let arrow = match app.sort_dir {
        SortDirection::Descending => "▼",
        SortDirection::Ascending => "▲",
    };

    let (is_admin, scope_uid) = status
        .map(|s| (s.is_admin, s.client_uid))
        .unwrap_or_else(|| {
            let euid = current_euid();
            (euid == 0, euid)
        });
    let scope_label = format_session_scope(is_admin, scope_uid);
    let scope_style = if is_admin {
        Style::default()
            .fg(Color::Green)
            .add_modifier(Modifier::BOLD)
    } else {
        Style::default()
            .fg(Color::Yellow)
            .add_modifier(Modifier::BOLD)
    };

    let mut line1_spans = vec![
        Span::styled(
            " NetScope TUI ",
            Style::default()
                .fg(Color::Cyan)
                .add_modifier(Modifier::BOLD),
        ),
        Span::raw("│ "),
        Span::styled(format!("[{health}]"), theme::health_style(health)),
        Span::raw(" "),
        Span::styled(format!("[{scope_label}]"), scope_style),
    ];

    if app.is_paused() {
        line1_spans.push(Span::raw(" "));
        line1_spans.push(Span::styled(" [PAUSED] ", theme::paused_badge_style()));
    }

    line1_spans.push(Span::raw(format!(
        " │ PID: {pid_text} │ Uptime: {uptime_text} │ Procs: {} │ Flows: {active_flows} act, {idle_flows} idl │ Seq: {seq_text}",
        state.process_count(),
    )));

    let filter_badge = app
        .normalized_query()
        .map(|q| format!(" │ Filter: \"{q}\""))
        .unwrap_or_default();

    let line2 = Line::from(vec![
        Span::raw(" Total: "),
        Span::styled("UP ", Style::default().fg(Color::LightMagenta)),
        Span::styled(
            format!(
                "{} ({})",
                format_rate(total_rates.upload_bps),
                format_bytes(total_stats.upload_bytes)
            ),
            Style::default().add_modifier(Modifier::BOLD),
        ),
        Span::raw("   "),
        Span::styled("DOWN ", Style::default().fg(Color::LightCyan)),
        Span::styled(
            format!(
                "{} ({})",
                format_rate(total_rates.download_bps),
                format_bytes(total_stats.download_bytes)
            ),
            Style::default().add_modifier(Modifier::BOLD),
        ),
        Span::raw(format!(
            "   │ Sort: {} {arrow}{filter_badge}",
            app.active_sort_label(),
        )),
    ]);

    let block = Block::default()
        .borders(Borders::ALL)
        .border_style(Style::default().fg(Color::DarkGray));

    let paragraph = Paragraph::new(vec![Line::from(line1_spans), line2]).block(block);
    frame.render_widget(paragraph, area);
}
