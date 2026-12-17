#!/bin/bash
set -euo pipefail

getent group netscope >/dev/null || groupadd --system netscope
getent passwd netscope >/dev/null || \
    useradd --system --no-create-home --shell /usr/sbin/nologin \
            --gid netscope netscope

install -d -m 0700 -o netscope -g netscope /var/lib/netscope

# /etc/netscope/netscope-config.toml is managed as a Debian package conffile.

echo "NetScope installed."
echo "Unprivileged users can run 'netscope-tui' (isolated per UID via SO_PEERCRED)."
echo "Run 'sudo netscope-tui' to view whole-system telemetry and host-wide interface history."
