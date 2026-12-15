pub mod flow_table;
pub mod header;
pub mod process_table;
pub mod sparkline;
pub mod theme;

use ratatui::Frame;
use ratatui::layout::{Constraint, Layout};
use ratatui::style::{Color, Style};
use ratatui::widgets::Paragraph;

use crate::app::App;

pub fn render(frame: &mut Frame<'_>, app: &mut App) {
    let chunks = Layout::vertical([
        Constraint::Length(4), // Status header
        Constraint::Length(4), // 60s sparklines
        Constraint::Fill(55),  // Process table / tree
        Constraint::Fill(45),  // Active flows for selected process
        Constraint::Length(1), // Keybinding footer
    ])
    .split(frame.area());

    header::render(frame, chunks[0], app);
    sparkline::render(frame, chunks[1], app);
    process_table::render(frame, chunks[2], app);
    flow_table::render(frame, chunks[3], app);

    let footer = Paragraph::new(
        " [↑↓/jk] Move  [Tab] Focus Pane  [Enter/Space] Expand  [e/c] Expand/Collapse All  [s/S] Sort  [q] Quit",
    )
        .style(Style::default().fg(Color::DarkGray));
    frame.render_widget(footer, chunks[4]);
}
