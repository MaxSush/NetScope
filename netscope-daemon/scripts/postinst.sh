#!/bin/bash
set -euo pipefail

C_RESET=""
C_BOLD=""
C_CYAN=""
C_GREEN=""
if [ -t 1 ] && [ -z "${NO_COLOR:-}" ]; then
    C_RESET=$'\033[0m'
    C_BOLD=$'\033[1m'
    C_CYAN=$'\033[36m'
    C_GREEN=$'\033[32m'
fi

log_info() {
    printf '%s==> %s%s\n' "${C_BOLD}${C_CYAN}" "$*" "${C_RESET}"
}

log_field() {
    printf '    %-18s : %s\n' "$1" "$2"
}

log_ok() {
    printf '    %s[OK]%s %s\n' "${C_GREEN}" "${C_RESET}" "$*"
}

log_info "Configuring netscope system user and directories"
getent group netscope >/dev/null || groupadd --system netscope
getent passwd netscope >/dev/null || \
    useradd --system --no-create-home --shell /usr/sbin/nologin \
            --gid netscope netscope

install -d -m 0700 -o netscope -g netscope /var/lib/netscope
install -d -m 0750 -o netscope -g netscope /var/log/netscope

# /etc/netscope/netscope-config.toml is managed as a Debian package conffile.
log_field "System Identity" "netscope:netscope"
log_field "State Directory" "/var/lib/netscope (0700)"
log_field "Log Directory" "/var/log/netscope (0750)"
log_ok "Run 'netscope-tui' (per-user) or 'sudo netscope-tui' (system-wide)"
