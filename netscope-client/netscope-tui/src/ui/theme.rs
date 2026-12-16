use netscope_core::model::{ConnectionHealth, FlowState};
use ratatui::style::{Color, Modifier, Style};

pub fn border_style(focused: bool) -> Style {
    if focused {
        Style::default().fg(Color::Cyan)
    } else {
        Style::default().fg(Color::DarkGray)
    }
}

pub fn header_row_style() -> Style {
    Style::default()
        .fg(Color::Yellow)
        .add_modifier(Modifier::BOLD)
}

pub fn selected_row_style() -> Style {
    Style::default()
        .bg(Color::Gray)
        .fg(Color::Black)
        .add_modifier(Modifier::BOLD)
}

pub fn active_tab_style() -> Style {
    Style::default()
        .bg(Color::Cyan)
        .fg(Color::Black)
        .add_modifier(Modifier::BOLD)
}

pub fn paused_badge_style() -> Style {
    Style::default()
        .bg(Color::Yellow)
        .fg(Color::Black)
        .add_modifier(Modifier::BOLD)
}

pub fn notice_banner_style(is_offline: bool) -> Style {
    let bg = if is_offline {
        Color::Red
    } else {
        Color::Yellow
    };
    let fg = if is_offline {
        Color::White
    } else {
        Color::Black
    };
    Style::default().bg(bg).fg(fg).add_modifier(Modifier::BOLD)
}

pub fn modal_border_style() -> Style {
    Style::default()
        .fg(Color::Yellow)
        .add_modifier(Modifier::BOLD)
}

pub fn health_style(health: &ConnectionHealth) -> Style {
    match health {
        ConnectionHealth::Live => Style::default()
            .fg(Color::Green)
            .add_modifier(Modifier::BOLD),
        ConnectionHealth::Connecting | ConnectionHealth::Replaying { .. } => Style::default()
            .fg(Color::Yellow)
            .add_modifier(Modifier::BOLD),
        ConnectionHealth::Reconnecting { .. } => Style::default()
            .fg(Color::LightRed)
            .add_modifier(Modifier::BOLD),
        ConnectionHealth::OfflineDbOnly { .. } => {
            Style::default().fg(Color::Red).add_modifier(Modifier::BOLD)
        }
    }
}

pub fn flow_state_style(state: FlowState) -> Style {
    match state {
        FlowState::Active => Style::default().fg(Color::Green),
        FlowState::Idle => Style::default().fg(Color::Yellow),
        FlowState::Closed => Style::default().fg(Color::DarkGray),
    }
}
