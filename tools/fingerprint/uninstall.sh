#!/bin/bash
# Uninstalls the Goodix fingerprint LaunchAgent, PAM module, sudoers rule, and CLI link.
set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
    echo "Please run as root: sudo $0" >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SRC_DIR="${SCRIPT_DIR}/hack-touchid"
LABEL="com.hackintosh.vfs5011agent"

if [[ -n "${SUDO_USER:-}" && "${SUDO_USER}" != "root" ]]; then
    CONSOLE_USER="${SUDO_USER}"
else
    CONSOLE_USER="$(stat -f%Su /dev/console)"
fi

if [[ -n "${CONSOLE_USER}" && "${CONSOLE_USER}" != "root" ]]; then
    CONSOLE_UID="$(id -u "${CONSOLE_USER}")"
    CONSOLE_HOME="$(dscl . -read "/Users/${CONSOLE_USER}" NFSHomeDirectory 2>/dev/null | awk '{print $2}')"
    echo "==> Stopping LaunchAgent ${LABEL} for ${CONSOLE_USER}..."
    launchctl bootout "gui/${CONSOLE_UID}/${LABEL}" 2>/dev/null || true
    if [[ -n "${CONSOLE_HOME}" ]]; then
        rm -f "${CONSOLE_HOME}/Library/LaunchAgents/${LABEL}.plist"
    fi
fi

if [[ -f "${SRC_DIR}/goodix/goodix_pam_install.sh" ]]; then
    echo "==> Removing pam_goodix.so from sudo_local..."
    bash "${SRC_DIR}/goodix/goodix_pam_install.sh" --uninstall
fi

echo "==> Removing installed binaries and sudoers rule..."
rm -f /etc/sudoers.d/vfs5011daemon
rm -f /usr/local/bin/hack-touchid
rm -rf /usr/local/libexec/hack-touchid

echo "Uninstalled Goodix fingerprint tools."
echo "(Your encrypted fingerprint volume, if created, was left untouched.)"
