# Userspace Tools

Companion macOS userspace software for this EFI:

- **[`p5540-pm/`](p5540-pm/README.md)** — Post-boot and post-wake PCIe/PCH power management daemon (`p5540-pm-daemon`), `tbtrtd3` CLI for `TbtRTD3.kext`, and event-driven eGPU disconnect `WindowServer` freeze recovery.
- **[`fingerprint/`](fingerprint/README.md)** — Goodix HTK32 (`27c6:5395`) fingerprint sensor driver, pure-C SIFT matcher, background lock screen/padlock unlock daemon (`goodix_daemon`), and optional `sudo` PAM module (`pam_goodix.so`).

## Quick Install

Install both suites:
```bash
cd tools
./install.sh
```

Options:
- `./install.sh --pm-only` — install only the power management / Thunderbolt tools
- `./install.sh --fp-only` — install only the fingerprint reader tools
- `./install.sh --with-pam` — also enable fingerprint authentication for `sudo` (`/etc/pam.d/sudo_local`)
- `./install.sh --yes` — automatically install missing Homebrew/MacPorts dependencies (`libusb`, `openssl@3`)
