use netscope_core::format::{format_bytes, format_duration_ms, format_rate};
use netscope_core::state::SortDirection;
use ratatui::Frame;
use ratatui::layout::Rect;
use ratatui::style::{Color, Modifier, Style};
use ratatui::text::{Line, Span};
use ratatui::widgets::{Block, Borders, Paragraph};

use crate::app::{App, sort_label};
use crate::ui::theme;

pub fn render(frame: &mut Frame<'_>, area: Rect, app: &App) {
    let health = app.state.health();
    let status = app.state.daemon_status();
    let (active_flows, idle_flows, _closed) = app.state.flow_counts();
    let total_rates = app.state.total_rates();
    let total_stats = app.state.total_stats();

    let pid_text = status
        .map(|s| s.daemon_pid.to_string())
        .unwrap_or_else(|| String::from("-"));
    let uptime_text = format_duration_ms(app.live_uptime_ms());
    let seq_text = status
        .map(|s| format!("#{} (db #{})", s.current_seq, s.committed_watermark))
        .unwrap_or_else(|| String::from("-"));

    let arrow = match app.sort_dir {
        SortDirection::Descending => "▼",
        SortDirection::Ascending => "▲",
    };

    let line1 = Line::from(vec![
        Span::styled(
            " NetScope TUI ",
            Style::default()
                .fg(Color::Cyan)
                .add_modifier(Modifier::BOLD),
        ),
        Span::raw("│ "),
        Span::styled(format!("[{health}]"), theme::health_style(health)),
        Span::raw(format!(
            " │ PID: {pid_text} │ Uptime: {uptime_text} │ Procs: {} │ Flows: {active_flows} act, {idle_flows} idl │ Seq: {seq_text}",
            app.state.process_count(),
        )),
    ]);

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
        Span::raw(format!("   │ Sort: {} {arrow}", sort_label(app.sort_by),)),
    ]);

    let block = Block::default()
        .borders(Borders::ALL)
        .border_style(Style::default().fg(Color::DarkGray));

    let paragraph = Paragraph::new(vec![line1, line2]).block(block);
    frame.render_widget(paragraph, area);
}
