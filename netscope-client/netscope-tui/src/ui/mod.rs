pub mod flow_table;
pub mod header;
pub mod history_tab;
pub mod interfaces_tab;
pub mod modals;
pub mod process_table;
pub mod sparkline;
pub mod theme;

use netscope_core::model::ConnectionHealth;
use ratatui::Frame;
use ratatui::layout::{Constraint, Layout, Rect};
use ratatui::style::{Color, Style};
use ratatui::text::Line;
use ratatui::widgets::{Block, Borders, Paragraph, Tabs};

use crate::app::{ActiveTab, App};

pub fn render(frame: &mut Frame<'_>, app: &mut App) {
    let banner = connection_banner(app);
    let show_search = app.search_active || !app.search_query.is_empty();

    let mut constraints = vec![
        Constraint::Length(4), // Status header
    ];
    if banner.is_some() {
        constraints.push(Constraint::Length(1)); // Offline / Reconnect banner
    }
    constraints.push(Constraint::Length(2)); // Top navigation tabs
    constraints.push(Constraint::Min(6)); // Active tab content
    if show_search {
        constraints.push(Constraint::Length(1)); // Live `/` search bar
    }
    constraints.push(Constraint::Length(1)); // Context-sensitive footer

    let chunks = Layout::vertical(constraints).split(frame.area());
    let mut idx = 0;

    header::render(frame, chunks[idx], app);
    idx += 1;

    if let Some((text, is_offline)) = banner {
        let strip = Paragraph::new(text).style(theme::notice_banner_style(is_offline));
        frame.render_widget(strip, chunks[idx]);
        idx += 1;
    }

    render_tab_bar(frame, chunks[idx], app);
    idx += 1;

    let body_area = chunks[idx];
    idx += 1;
    match app.active_tab {
        ActiveTab::Live => render_live_tab(frame, body_area, app),
        ActiveTab::Flows => flow_table::render_explorer(frame, body_area, app),
        ActiveTab::Interfaces => interfaces_tab::render(frame, body_area, app),
        ActiveTab::History => history_tab::render(frame, body_area, app),
    }

    if show_search {
        render_search_bar(frame, chunks[idx], app);
        idx += 1;
    }

    let footer = Paragraph::new(footer_text(app)).style(Style::default().fg(Color::DarkGray));
    frame.render_widget(footer, chunks[idx]);

    modals::render(frame, app);
}

fn render_live_tab(frame: &mut Frame<'_>, area: Rect, app: &mut App) {
    let chunks = Layout::vertical([
        Constraint::Length(4), // 60s sparklines
        Constraint::Fill(55),  // Process tree
        Constraint::Fill(45),  // Selected process flows
    ])
    .split(area);

    sparkline::render(frame, chunks[0], app);
    process_table::render(frame, chunks[1], app);
    flow_table::render(frame, chunks[2], app);
}

fn render_tab_bar(frame: &mut Frame<'_>, area: Rect, app: &App) {
    let titles: Vec<Line<'static>> = ActiveTab::ALL
        .iter()
        .map(|tab| Line::from(format!(" {} ", tab.label())))
        .collect();

    let tabs = Tabs::new(titles)
        .select(app.active_tab.index())
        .style(Style::default().fg(Color::Gray))
        .highlight_style(theme::active_tab_style())
        .divider(" │ ")
        .block(
            Block::default()
                .borders(Borders::BOTTOM)
                .border_style(Style::default().fg(Color::DarkGray)),
        );

    frame.render_widget(tabs, area);
}

fn render_search_bar(frame: &mut Frame<'_>, area: Rect, app: &App) {
    let cursor = if app.search_active { "_" } else { "" };
    let hint = if app.search_active {
        "  (Enter: keep filter  Esc: clear)"
    } else {
        "  (/: edit  Esc: clear)"
    };
    let bar = Paragraph::new(format!(" Filter: {}{cursor}{hint}", app.search_query))
        .style(theme::selected_row_style());
    frame.render_widget(bar, area);
}

fn connection_banner(app: &App) -> Option<(String, bool)> {
    match app.display_state().health() {
        ConnectionHealth::OfflineDbOnly { reason } => Some((
            format!(" OFFLINE DB-ONLY MODE ({reason}) — showing SQLite snapshot & history only "),
            true,
        )),
        ConnectionHealth::Reconnecting {
            attempt,
            last_error,
        } => Some((
            format!(" DAEMON UNREACHABLE (retry #{attempt}): {last_error} "),
            false,
        )),
        ConnectionHealth::Connecting
        | ConnectionHealth::Replaying { .. }
        | ConnectionHealth::Live => None,
    }
}

fn footer_text(app: &App) -> &'static str {
    if app.search_active {
        return " Type filter text  [Backspace] Delete  [Enter] Apply Filter  [Esc] Clear & Exit";
    }
    match app.active_tab {
        ActiveTab::Live => {
            " [1-4] Tabs  [↑↓/jk] Move  [Tab] Pane  [Enter/Space] Expand  [d] Detail  [/] Filter  [p] Pause  [s/S] Sort  [?] Help  [q] Quit"
        }
        ActiveTab::Flows => {
            " [1-4] Tabs  [↑↓/jk] Move  [Enter/d] Detail  [/] Filter  [p] Pause  [s/S] Sort  [?] Help  [q] Quit"
        }
        ActiveTab::Interfaces => {
            " [1-4] Tabs  [↑↓/jk] Move  [/] Filter  [p] Pause  [s/S] Sort  [?] Help  [q] Quit"
        }
        ActiveTab::History => {
            " [1-4] Tabs  [Tab/←→] Section  [↑↓/jk] Move  [Enter/d] Detail  [r] Refresh DB  [/] Filter  [?] Help  [q] Quit"
        }
    }
}
