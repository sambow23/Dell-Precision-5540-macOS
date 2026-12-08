#!/bin/bash
#
# goodix_agent_install.sh
#
# Builds goodix_daemon from source, installs it to its fixed system path
# and registers it as a per-user LaunchAgent. Goodix counterpart of
# vfs5011/hack-touchid-agent-install.sh and metallica/metallica_mis_agent_install.sh.
#
# Reuses the same LaunchAgent label (com.hackintosh.vfs5011agent), log path
# and sudoers path so the menu bar status, client [X] Uninstall, and updater
# all keep working transparently.
#
# Run with sudo:   sudo sh goodix/goodix_agent_install.sh
#
set -e

BINARY_PATH="/usr/local/libexec/hack-touchid/goodix_daemon"
LABEL="com.hackintosh.vfs5011agent"
LOG_PATH="/Library/Logs/vfs5011agent.log"
SUDOERS_PATH="/etc/sudoers.d/vfs5011daemon"

OLD_DAEMON_LABEL="com.hackintosh.vfs5011daemon"
OLD_DAEMON_PLIST="/Library/LaunchDaemons/$OLD_DAEMON_LABEL.plist"
OLD_AGENT_PLIST_SYSTEM="/Library/LaunchAgents/$LABEL.plist"

if [ "$(id -u)" -ne 0 ]; then
    echo "This needs root (writes to /etc/sudoers.d and /Library/Logs, bootstraps another user's session). Run with sudo." >&2
    exit 1
fi

# Hardware gate: 27c6 (10182) with PID 5395 (21397), 5385 (21381), or 5335 (21301).
sensor_present_ioreg() {
    ioreg -p IOUSB -l -w0 2>/dev/null | awk '
        function check() {
            if (v == 10182 && (p == 21397 || p == 21381 || p == 21301)) found = 1
        }
        /\+-o / { check(); v = -1; p = -1 }
        /"idVendor" *=/  { sub(/.*= */, ""); v = $1 + 0 }
        /"idProduct" *=/ { sub(/.*= */, ""); p = $1 + 0 }
        END { check(); exit (found ? 0 : 1) }'
}

if [ "${HT_SENSOR_VERIFIED:-0}" != "1" ]; then
    if ! sensor_present_ioreg; then
        echo "Error: No Goodix HTK32 sensor detected on the USB bus (27c6:5395, 27c6:5385 or 27c6:5335)." >&2
        echo "Refusing to install a background service tied to hardware that isn't present." >&2
        exit 1
    fi
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"   # goodix/
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"      # repo root
BUILD_SCRIPT="$ROOT_DIR/scripts/build_goodix_daemon.sh"
BUILT_BINARY="$ROOT_DIR/goodix_daemon"
INSTALL_DIR="$(dirname "$BINARY_PATH")"

if [ ! -f "$BUILD_SCRIPT" ]; then
    echo "Error: $BUILD_SCRIPT not found -- run this from inside the project folder." >&2
    exit 1
fi

echo "Building Goodix agent from source..."
if ! (cd "$ROOT_DIR" && bash ./scripts/build_goodix_daemon.sh > /tmp/goodix_daemon_build.log 2>&1); then
    echo "Error: build failed. See /tmp/goodix_daemon_build.log for the compiler output." >&2
    exit 1
fi

if [ ! -x "$BUILT_BINARY" ]; then
    echo "Error: build_goodix_daemon.sh reported success but $BUILT_BINARY wasn't produced." >&2
    exit 1
fi

mkdir -p "$INSTALL_DIR"

# Remove any other sensor's deployed agent so only one stays deployed.
rm -f "$INSTALL_DIR/vfs5011_daemon" "$INSTALL_DIR/metallica_mis_agent"

cp "$BUILT_BINARY" "$BINARY_PATH"
chown root:wheel "$BINARY_PATH"
chmod 755 "$BINARY_PATH"

for script in "hack-touchid-volume-mount.sh" "hack-touchid-volume-unmount.sh"; do
    if [ ! -f "$ROOT_DIR/vol/$script" ]; then
        echo "Error: $ROOT_DIR/vol/$script not found -- can't deploy a working agent without it." >&2
        exit 1
    fi
    cp "$ROOT_DIR/vol/$script" "$INSTALL_DIR/$script"
    chown root:wheel "$INSTALL_DIR/$script"
    chmod 755 "$INSTALL_DIR/$script"
done

GRANT_SCRIPT="$ROOT_DIR/shared/access/hack-touchid-grant-accessibility.sh"
if [ -x "$GRANT_SCRIPT" ]; then
    echo "Re-granting Accessibility for the freshly built binary..."
    "$GRANT_SCRIPT" "$BINARY_PATH"
else
    echo "Warning: $GRANT_SCRIPT not found -- Accessibility was NOT (re-)granted." >&2
fi

if [ -n "$SUDO_USER" ] && [ "$SUDO_USER" != "root" ]; then
    CONSOLE_USER="$SUDO_USER"
else
    CONSOLE_USER="$(stat -f%Su /dev/console)"
fi
if [ -z "$CONSOLE_USER" ] || [ "$CONSOLE_USER" = "root" ]; then
    echo "Error: could not determine the logged-in console user (got: '$CONSOLE_USER')." >&2
    exit 1
fi
CONSOLE_UID="$(id -u "$CONSOLE_USER")"
CONSOLE_HOME="$(dscl . -read "/Users/$CONSOLE_USER" NFSHomeDirectory 2>/dev/null | awk '{print $2}')"
if [ -z "$CONSOLE_HOME" ] || [ ! -d "$CONSOLE_HOME" ]; then
    echo "Error: could not resolve home directory for $CONSOLE_USER." >&2
    exit 1
fi
PLIST_PATH="$CONSOLE_HOME/Library/LaunchAgents/$LABEL.plist"
echo "Console user: $CONSOLE_USER (uid $CONSOLE_UID, home $CONSOLE_HOME)"

echo "Removing any existing registrations..."
launchctl bootout "gui/$CONSOLE_UID/$LABEL" 2>/dev/null || true
if [ -f "$OLD_DAEMON_PLIST" ]; then
    launchctl bootout system "$OLD_DAEMON_PLIST" 2>/dev/null || true
    rm -f "$OLD_DAEMON_PLIST"
fi
if [ -f "$OLD_AGENT_PLIST_SYSTEM" ]; then
    rm -f "$OLD_AGENT_PLIST_SYSTEM"
fi

echo "Adding scoped NOPASSWD sudo rule for $CONSOLE_USER -> this binary only..."
ESCAPED_PATH=$(printf '%s' "$BINARY_PATH" | sed 's/ /\\ /g')
TMP_SUDOERS="$(mktemp)"
cat > "$TMP_SUDOERS" <<SUDOERS
# Allows goodix_daemon (running as a LaunchAgent, console user) to
# self-elevate to root non-interactively via execvp("sudo", argv[0]),
# with NO arguments and NO other commands. Managed by
# goodix_agent_install.sh -- safe to delete if this project is removed.
$CONSOLE_USER ALL=(root) NOPASSWD: $ESCAPED_PATH
Defaults!$ESCAPED_PATH !requiretty
SUDOERS

if visudo -c -f "$TMP_SUDOERS" >/dev/null 2>&1; then
    cp "$TMP_SUDOERS" "$SUDOERS_PATH"
    chown root:wheel "$SUDOERS_PATH"
    chmod 440 "$SUDOERS_PATH"
    rm -f "$TMP_SUDOERS"
    echo "Sudoers rule installed at $SUDOERS_PATH"
else
    echo "Error: generated sudoers file failed validation -- NOT installing it." >&2
    exit 1
fi

touch "$LOG_PATH"
chown "$CONSOLE_USER:staff" "$LOG_PATH"
chmod 644 "$LOG_PATH"

echo "Installing LaunchAgent pointing at: $BINARY_PATH"
mkdir -p "$CONSOLE_HOME/Library/LaunchAgents"
cat > "$PLIST_PATH" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>$LABEL</string>
    <key>ProgramArguments</key>
    <array>
        <string>$BINARY_PATH</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>StandardOutPath</key>
    <string>$LOG_PATH</string>
    <key>StandardErrorPath</key>
    <string>$LOG_PATH</string>
</dict>
</plist>
PLIST

chown "$CONSOLE_USER" "$PLIST_PATH"
chmod 644 "$PLIST_PATH"

if ! plutil -lint "$PLIST_PATH" >/dev/null 2>&1; then
    echo "Error: generated plist failed validation." >&2
    exit 1
fi

launchctl bootstrap "gui/$CONSOLE_UID" "$PLIST_PATH"

sleep 1
STATE="$(launchctl print "gui/$CONSOLE_UID/$LABEL" 2>/dev/null | awk -F'= ' '/state =/{print $2; exit}')"

if [ "$STATE" = "running" ]; then
    echo ""
    echo "Installed and running: $LABEL in gui/$CONSOLE_UID (running as $CONSOLE_USER, self-elevating via sudo)"
    echo "Logs: $LOG_PATH"
    echo ""
    echo "Now lock the screen and touch the sensor. Watch the log with:"
    echo "  tail -f $LOG_PATH"
else
    echo "" >&2
    echo "Warning: agent did not reach 'running' state (state=$STATE)." >&2
    exit 1
fi
