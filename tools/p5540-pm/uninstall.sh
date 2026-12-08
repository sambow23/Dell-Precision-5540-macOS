#!/bin/bash
# Uninstalls p5540-pm-daemon, tbtrtd3 CLI, and the LaunchDaemon.
set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
    echo "Please run as root: sudo $0" >&2
    exit 1
fi

PLIST_LABEL="local.cr.p5540-pm"
PLIST_DST="/Library/LaunchDaemons/${PLIST_LABEL}.plist"
BIN_CLI="/usr/local/bin/tbtrtd3"
BIN_DAEMON="/usr/local/libexec/p5540-pm-daemon"

echo "==> Stopping ${PLIST_LABEL} LaunchDaemon..."
launchctl bootout "system/${PLIST_LABEL}" 2>/dev/null || true

echo "==> Removing installed files..."
rm -f "${PLIST_DST}" "${BIN_DAEMON}" "${BIN_CLI}"

echo "Uninstalled successfully. (Log file /var/log/p5540-pm.log was left intact.)"
