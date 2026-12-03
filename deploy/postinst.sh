#!/bin/bash
set -euo pipefail

getent group netscope >/dev/null || groupadd --system netscope
getent passwd netscope >/dev/null || \
    useradd --system --no-create-home --shell /usr/sbin/nologin \
            --gid netscope netscope

install -d -m 0770 -o netscope -g netscope /var/lib/netscope

# /etc/netscope/netscope.toml is managed as a Debian package conffile.

# Desktop group membership is a deliberate configuration step.
# Inform the user rather than silently modifying their account.
echo "To allow your desktop user to connect to NetScope:"
echo "  sudo usermod -aG netscope \$USER"
echo "Then log out and back in."