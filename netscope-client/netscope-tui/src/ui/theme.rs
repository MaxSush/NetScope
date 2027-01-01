use netscope_core::model::{ConnectionHealth, FlowState};
use ratatui::style::{Color, Modifier, Style};

pub fn border_style(focused: bool) -> Style {
    if focused {
        Style::default().fg(Color::Cyan)
    } else {
        Style::default().fg(Color::Reset)
    }
}

/// Style for panel block titles; keeps unfocused panel titles legible on both light and dark themes.
pub fn title_style(focused: bool) -> Style {
    if focused {
        Style::default()
            .fg(Color::Cyan)
            .add_modifier(Modifier::BOLD)
    } else {
        Style::default().fg(Color::Reset)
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
        .remove_modifier(Modifier::DIM)
}

/// Style for exited process rows and closed states; dims the terminal foreground so
/// inactive items stay distinguishable yet legible on both light and dark themes.
pub fn exited_process_style() -> Style {
    Style::default()
        .fg(Color::Reset)
        .add_modifier(Modifier::DIM)
}

/// Style for unselected tab titles and tab dividers; `Color::Reset` adapts to light and dark themes.
pub fn inactive_tab_style() -> Style {
    Style::default().fg(Color::Reset)
}

pub fn active_tab_style() -> Style {
    Style::default()
        .bg(Color::Cyan)
        .fg(Color::Black)
        .add_modifier(Modifier::BOLD)
}

/// Base style for footer hint labels; `Color::Reset` stays legible on both light and dark themes.
pub fn footer_style() -> Style {
    Style::default().fg(Color::Reset)
}

/// Emphasized style for `[key]` tokens in the bottom help bar.
pub fn footer_key_style() -> Style {
    Style::default()
        .fg(Color::Reset)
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
        FlowState::Closed => exited_process_style(),
    }
}
