use netscope_core::format::format_rate;
use ratatui::Frame;
use ratatui::layout::{Constraint, Layout, Rect};
use ratatui::style::{Color, Style};
use ratatui::widgets::{Block, Borders, Sparkline};

use crate::app::App;
use crate::ui::theme;

pub fn render(frame: &mut Frame<'_>, area: Rect, app: &App) {
    let state = app.display_state();
    let history = state.sparkline_history();
    let total_rates = state.total_rates();

    let up_samples: Vec<u64> = history.iter().map(|s| s.total.upload_bps).collect();
    let down_samples: Vec<u64> = history.iter().map(|s| s.total.download_bps).collect();

    let up_peak = up_samples.iter().copied().max().unwrap_or(0);
    let down_peak = down_samples.iter().copied().max().unwrap_or(0);

    let cols =
        Layout::horizontal([Constraint::Percentage(50), Constraint::Percentage(50)]).split(area);

    let up_spark = Sparkline::default()
        .block(
            Block::default()
                .borders(Borders::ALL)
                .border_style(theme::border_style(false))
                .title_style(theme::title_style(false))
                .title(format!(
                    " Upload {} (peak {}) ",
                    format_rate(total_rates.upload_bps),
                    format_rate(up_peak)
                )),
        )
        .data(&up_samples)
        .style(Style::default().fg(Color::LightMagenta));

    let down_spark = Sparkline::default()
        .block(
            Block::default()
                .borders(Borders::ALL)
                .border_style(theme::border_style(false))
                .title_style(theme::title_style(false))
                .title(format!(
                    " Download {} (peak {}) ",
                    format_rate(total_rates.download_bps),
                    format_rate(down_peak)
                )),
        )
        .data(&down_samples)
        .style(Style::default().fg(Color::LightCyan));

    frame.render_widget(up_spark, cols[0]);
    frame.render_widget(down_spark, cols[1]);
}
