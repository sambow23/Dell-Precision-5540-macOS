#!/bin/bash
# Builds and installs Goodix HTK32 (27c6:5395) fingerprint tools (hack-touchid fork)
# for the Dell Precision 5540.
#
# Usage:
#   ./install.sh                # build client, daemon, and PAM module + link /usr/local/bin/hack-touchid
#   ./install.sh --pam          # also install pam_goodix.so and enable it in /etc/pam.d/sudo_local
#   ./install.sh --yes          # auto-install missing Homebrew/MacPorts deps (libusb, openssl@3)
#   ./install.sh --no-pane      # skip building the optional System Settings preference pane
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SRC_DIR="${SCRIPT_DIR}/hack-touchid"

INSTALL_PAM=0
PREP_ARGS=(--sensor goodix)

while [[ $# -gt 0 ]]; do
    case "$1" in
        --pam)      INSTALL_PAM=1; shift ;;
        --yes|-y)   PREP_ARGS+=(--yes); shift ;;
        --no-pane)  PREP_ARGS+=(--no-pane); shift ;;
        -h|--help)  sed -n '2,10p' "$0"; exit 0 ;;
        *) echo "Unknown option: $1 (try --help)" >&2; exit 2 ;;
    esac
done

run_root() {
    if [[ "${EUID}" -eq 0 ]]; then
        "$@"
    else
        sudo "$@"
    fi
}

if [[ ! -x "${SRC_DIR}/prep_and_build.sh" ]]; then
    echo "Error: ${SRC_DIR}/prep_and_build.sh not found." >&2
    exit 1
fi

echo "==> Building hack-touchid + goodix_daemon + pam_goodix.so (sensor: goodix)..."
(cd "${SRC_DIR}" && ./prep_and_build.sh "${PREP_ARGS[@]}")

echo "==> Linking /usr/local/bin/hack-touchid..."
run_root install -d -m 0755 /usr/local/bin
run_root ln -sfn "${SRC_DIR}/hack-touchid" /usr/local/bin/hack-touchid

if [[ "${INSTALL_PAM}" -eq 1 ]]; then
    echo "==> Installing pam_goodix.so for sudo authentication..."
    run_root bash "${SRC_DIR}/goodix/goodix_pam_install.sh"
fi

echo ""
echo "Fingerprint software built and linked:"
echo "  CLI:    /usr/local/bin/hack-touchid -> ${SRC_DIR}/hack-touchid"
echo "  Daemon: ${SRC_DIR}/goodix_daemon"
echo "  PAM:    ${SRC_DIR}/pam_goodix.so"
echo ""
echo "Next steps:"
echo "  1. Run 'sudo hack-touchid' to enroll your fingerprint(s) and select [3] Deploy"
echo "     to install and start the background LaunchAgent (goodix_daemon)."
if [[ "${INSTALL_PAM}" -eq 0 ]]; then
    echo "  2. (Optional) Enable fingerprint auth for sudo:"
    echo "     sudo bash \"${SRC_DIR}/goodix/goodix_pam_install.sh\""
fi
