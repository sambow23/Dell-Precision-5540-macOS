#!/bin/bash
# Builds and installs p5540-pm-daemon, tbtrtd3 CLI, and the LaunchDaemon.
set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
    echo "Please run as root: sudo $0" >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PLIST_LABEL="local.cr.p5540-pm"
PLIST_SRC="${SCRIPT_DIR}/${PLIST_LABEL}.plist"
PLIST_DST="/Library/LaunchDaemons/${PLIST_LABEL}.plist"
BIN_CLI="/usr/local/bin/tbtrtd3"
BIN_DAEMON="/usr/local/libexec/p5540-pm-daemon"

if ! command -v clang >/dev/null 2>&1 || ! SDK="$(xcrun --show-sdk-path 2>/dev/null)"; then
    echo "Error: Xcode Command Line Tools are required to compile the userspace tools." >&2
    echo "Install them with: xcode-select --install" >&2
    exit 1
fi

BUILD_DIR="$(mktemp -d /tmp/p5540-tools.XXXXXX)"
trap 'rm -rf "${BUILD_DIR}"' EXIT

echo "==> Compiling tbtrtd3 and p5540-pm-daemon (x86_64)..."
clang -arch x86_64 -isysroot "${SDK}" -O2 -Wall \
    -framework IOKit -framework CoreFoundation \
    "${SCRIPT_DIR}/tbtrtd3.c" -o "${BUILD_DIR}/tbtrtd3"

clang -arch x86_64 -isysroot "${SDK}" -O2 -Wall \
    -framework IOKit -framework CoreFoundation \
    "${SCRIPT_DIR}/p5540-pm-daemon.c" -o "${BUILD_DIR}/p5540-pm-daemon"

echo "==> Validating LaunchDaemon plist..."
plutil -lint "${PLIST_SRC}"

echo "==> Installing binaries and LaunchDaemon..."
install -d -m 0755 /usr/local/bin /usr/local/libexec /Library/LaunchDaemons
install -o root -g wheel -m 0755 "${BUILD_DIR}/tbtrtd3" "${BIN_CLI}"
install -o root -g wheel -m 0755 "${BUILD_DIR}/p5540-pm-daemon" "${BIN_DAEMON}"
install -o root -g wheel -m 0644 "${PLIST_SRC}" "${PLIST_DST}"

echo "==> Reloading ${PLIST_LABEL} LaunchDaemon..."
launchctl bootout "system/${PLIST_LABEL}" 2>/dev/null || true
launchctl bootstrap system "${PLIST_DST}"

echo ""
echo "Installed successfully:"
echo "  CLI:          ${BIN_CLI}"
echo "  Daemon:       ${BIN_DAEMON}"
echo "  LaunchDaemon: ${PLIST_DST}"
echo "  Log file:     /var/log/p5540-pm.log"
echo ""
echo "Verify with:"
echo "  tbtrtd3 status"
echo "  tail -n 20 /var/log/p5540-pm.log"
