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

log_info "Configuring flowtail system user and directories"
getent group flowtail >/dev/null || groupadd --system flowtail
getent passwd flowtail >/dev/null || \
    useradd --system --no-create-home --shell /usr/sbin/nologin \
            --gid flowtail flowtail

install -d -m 0700 -o flowtail -g flowtail /var/lib/flowtail
install -d -m 0750 -o flowtail -g flowtail /var/log/flowtail

# /etc/flowtail/flowtail-config.toml is managed as a Debian package conffile.
log_field "System Identity" "flowtail:flowtail"
log_field "State Directory" "/var/lib/flowtail (0700)"
log_field "Log Directory" "/var/log/flowtail (0750)"
log_ok "Run 'flowtail-tui' (per-user) or 'sudo flowtail-tui' (system-wide)"
