# Userspace Power Management & Thunderbolt Tools

## Components

- **`p5540-pm-daemon`** (`/usr/local/libexec/p5540-pm-daemon`): LaunchDaemon that runs at boot and after S3 sleep/wake to apply safe platform power-management states via `TbtRTD3.kext`, plus an event-driven eGPU disconnect `WindowServer` recovery safeguard.
  - **Post-boot & post-wake PM:** powers down unused `SAT0` (`sat0-off`), places the disabled NVIDIA `PEG0` bridge in `D3hot` (`peg0-d3`), enables NVMe `L1.2` substates (`nvme-l1ss`), and enables Thunderbolt `RTD3`/`D3cold` (`autowake 1`, `autoidle 30`).
  - **eGPU disconnect safeguard:** listens on `IOAccelerator` `IONotificationPort` events. If a removable/tunnelled eGPU terminates (outside sleep/shutdown), waits 13 seconds and checks `WindowServer` logs once for CoreDisplay's `"has become stuck"` unreadiness watchdog; only if triggered, restarts `WindowServer` to drop cleanly to the login screen instead of leaving the internal display frozen.

## Requirements

- Booted with `TbtRTD3.kext` enabled in OpenCore (`EFI/OC/config.plist`)
- Xcode Command Line Tools (`xcode-select --install`)

## Install

```bash
cd tools/p5540-pm
sudo ./install.sh
```

## Uninstall

```bash
cd tools/p5540-pm
sudo ./uninstall.sh
```

## Usage & Troubleshooting

- Check Thunderbolt / PM state:
  ```bash
  tbtrtd3 status
  tbtrtd3 audit
  ```
- View daemon logs:
  ```bash
  tail -f /var/log/p5540-pm.log
  ```
- Escape hatches / bypass flags:
  - Disable all daemon PM & recovery actions: `sudo touch /etc/p5540-pm.disable`
  - Disable only the eGPU `WindowServer` auto-recovery check: `sudo touch /etc/p5540-pm.no-ws-recover`
  - Disable `TbtRTD3.kext` at boot: add `-tbtrtd3_off` to OpenCore `boot-args`
