#!/bin/bash
# Convenience installer for Dell Precision 5540 macOS userspace tools:
#   - p5540-pm:    Power management daemon, tbtrtd3 CLI, and eGPU WindowServer safeguard
#   - fingerprint: Goodix HTK32 (27c6:5395) driver, matcher, daemon, and optional sudo PAM
#
# Usage:
#   ./install.sh                # install both p5540-pm and fingerprint tools
#   ./install.sh --pm-only      # install only p5540-pm
#   ./install.sh --fp-only      # install only fingerprint tools
#   ./install.sh --with-pam     # also enable pam_goodix.so in /etc/pam.d/sudo_local
#   ./install.sh --yes          # auto-install missing Homebrew/MacPorts deps for fingerprint tools
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DO_PM=1
DO_FP=1
FP_ARGS=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --pm-only)  DO_FP=0; shift ;;
        --fp-only)  DO_PM=0; shift ;;
        --with-pam|--pam) FP_ARGS+=(--pam); shift ;;
        --yes|-y)   FP_ARGS+=(--yes); shift ;;
        --no-pane)  FP_ARGS+=(--no-pane); shift ;;
        -h|--help)  sed -n '2,11p' "$0"; exit 0 ;;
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

if [[ "${DO_PM}" -eq 1 ]]; then
    echo "============================================================"
    echo " Installing Power Management & Thunderbolt Tools (p5540-pm)"
    echo "============================================================"
    run_root bash "${SCRIPT_DIR}/p5540-pm/install.sh"
fi

if [[ "${DO_FP}" -eq 1 ]]; then
    echo ""
    echo "============================================================"
    echo " Installing Fingerprint Reader Tools (Goodix 27c6:5395)"
    echo "============================================================"
    bash "${SCRIPT_DIR}/fingerprint/install.sh" "${FP_ARGS[@]}"
fi
