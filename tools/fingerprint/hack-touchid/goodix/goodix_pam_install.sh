#!/bin/bash
#
# goodix_pam_install.sh
#
# Installs (or uninstalls with --uninstall) pam_goodix.so into
# /usr/local/lib/pam/pam_goodix.so and enables it in /etc/pam.d/sudo_local
# so local `sudo` prompts can authenticate via Goodix HTK32 (goodix_daemon).
#
# Safe by construction:
#   - Uses `auth sufficient` in /etc/pam.d/sudo_local (never modifies /etc/pam.d/sudo)
#   - pam_goodix.so returns PAM_IGNORE on SSH, non-TTY stdin, daemon down,
#     Ctrl-C, timeout, or wrong finger -> always falls back to password
#
# Usage:
#   sudo sh goodix/goodix_pam_install.sh              # install & enable
#   sudo sh goodix/goodix_pam_install.sh --uninstall  # disable & remove
#
set -e

PAM_DIR="/usr/local/lib/pam"
PAM_MODULE="$PAM_DIR/pam_goodix.so"
SUDO_LOCAL="/etc/pam.d/sudo_local"
SUDO_LOCAL_TEMPLATE="/etc/pam.d/sudo_local.template"
PAM_LINE="auth       sufficient     $PAM_MODULE"

if [ "$(id -u)" -ne 0 ]; then
    echo "This needs root (writes to $PAM_DIR and $SUDO_LOCAL). Run with sudo." >&2
    exit 1
fi

if [ "${1:-}" = "--uninstall" ]; then
    if [ -f "$SUDO_LOCAL" ]; then
        TMP="$(mktemp)"
        grep -vF "$PAM_MODULE" "$SUDO_LOCAL" > "$TMP" || true
        mv "$TMP" "$SUDO_LOCAL"
        chown root:wheel "$SUDO_LOCAL"
        chmod 444 "$SUDO_LOCAL"
        echo "Removed $PAM_MODULE from $SUDO_LOCAL"
    fi
    rm -f "$PAM_MODULE"
    echo "Removed $PAM_MODULE"
    exit 0
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

echo "Building pam_goodix.so..."
(cd "$ROOT_DIR" && bash ./scripts/build_goodix_pam.sh)

mkdir -p "$PAM_DIR"
cp "$ROOT_DIR/pam_goodix.so" "$PAM_MODULE"
chown root:wheel "$PAM_MODULE"
chmod 644 "$PAM_MODULE"
codesign --force --sign - "$PAM_MODULE" >/dev/null 2>&1 || true

if [ ! -f "$SUDO_LOCAL" ]; then
    if [ -f "$SUDO_LOCAL_TEMPLATE" ]; then
        cp "$SUDO_LOCAL_TEMPLATE" "$SUDO_LOCAL"
    else
        printf '# sudo_local: local config file which survives system update and is included for sudo\n' > "$SUDO_LOCAL"
    fi
fi

if ! grep -qF "$PAM_MODULE" "$SUDO_LOCAL"; then
    TMP="$(mktemp)"
    # Prepend our sufficient line after leading comments (or at the top)
    {
        cat "$SUDO_LOCAL"
        printf '\n%s\n' "$PAM_LINE"
    } > "$TMP"
    mv "$TMP" "$SUDO_LOCAL"
fi
chown root:wheel "$SUDO_LOCAL"
chmod 444 "$SUDO_LOCAL"

echo ""
echo "Installed: $PAM_MODULE"
echo "Enabled in: $SUDO_LOCAL"
echo ""
echo "Make sure the updated goodix_daemon is deployed too (re-run [3] Deploy in hack-touchid,"
echo "or run: sudo sh goodix/goodix_agent_install.sh)."
echo ""
echo "Test in a NEW terminal (keep one root shell open just in case):"
echo "  sudo -k && sudo true"
