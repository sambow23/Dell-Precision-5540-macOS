# Dell Precision 5540 Fingerprint Reader (Goodix HTK32 `27c6:5395`)

Native macOS userspace driver, pure-C SIFT fingerprint matcher, background unlock daemon, and `sudo` PAM module for the Dell Precision 5540's integrated Goodix HTK32 capacitive fingerprint sensor (`27c6:5395`).

Based on [`hackintosh-user/hack-touchid`](https://github.com/hackintosh-user/hack-touchid) (BSD-3-Clause; see [`hack-touchid/LICENSE.txt`](hack-touchid/LICENSE.txt)) with the Goodix HTK32 backend (`goodix/`):
- **USB / GTLS / GEA capture driver** (`goodix/`): OTP calibration, GTLS handshake, GEA frame decryption, FDT-triggered TX-off reference / TX-on live capture.
- **Pure-C CLAHE + DoG/SIFT + 2D rigid matcher** (`goodix_match.c`): zero external vision dependencies, ~25 ms/frame matching.
- **Background LaunchAgent (`goodix_daemon`)**: lock screen and padlock auto-unlock, sleep/wake recovery, and root-only PAM socket (`/var/run/goodix_pam.sock`).
- **OpenPAM module (`pam_goodix.so`)**: optional fingerprint authentication for local `sudo` via `/etc/pam.d/sudo_local` (safely falls back to password on SSH, non-TTY, timeout, Ctrl-C, or wrong finger).

## Requirements

- Booted with this repo's `EFI/OC/Kexts/USBMap.kext` (`HS07` enabled so `27c6:5395` is visible on USB)
- Xcode Command Line Tools (`xcode-select --install`)
- Homebrew or MacPorts (`libusb` and `openssl@3` — auto-checked/installed by `install.sh`)

## Install & Setup

1. Build and link the CLI (`hack-touchid`):
   ```bash
   cd tools/fingerprint
   ./install.sh
   ```
   Pass `--pam` as well to install `pam_goodix.so` for `sudo`, or `--yes` to auto-install missing Homebrew/MacPorts dependencies.

2. Enroll your fingerprint(s) and deploy the background LaunchAgent:
   ```bash
   sudo hack-touchid
   ```
   Follow the interactive menu to enroll your finger(s), then select **[3] Deploy** to install and start `goodix_daemon`.

3. *(Optional)* Enable fingerprint authentication for `sudo` (if you didn't pass `--pam` in step 1):
   ```bash
   sudo bash tools/fingerprint/hack-touchid/goodix/goodix_pam_install.sh
   ```
   Test in a new terminal (keeping a root shell open just in case):
   ```bash
   sudo -k && sudo true
   ```

## Uninstall

```bash
cd tools/fingerprint
sudo ./uninstall.sh
```
