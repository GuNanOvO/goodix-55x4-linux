# Goodix 55x4 Fingerprint Driver for Linux

[![CI](https://github.com/GuNanOvO/goodix-55x4-linux/actions/workflows/build.yml/badge.svg)](https://github.com/GuNanOvO/goodix-55x4-linux/actions/workflows/build.yml)

Linux driver for the Goodix 55x4 series fingerprint sensors — the `27c6:5584` / `27c6:55a4` / `27c6:55b4` USB modules found in many Lenovo ThinkBook, ThinkPad, IdeaPad, and DIY modules.

Built on the work of [TheWeirdDev/libfprint](https://github.com/TheWeirdDev/libfprint), [jedbillyb/libfprint](https://github.com/jedbillyb/libfprint/tree/goodix-55b4-fixes), and [mpi3d/goodix-fp-dump](https://github.com/mpi3d/goodix-fp-dump).

[中文文档](docs/README_CN.md) · [Build Guide](docs/BUILDING.md) · [Technical Details](docs/TECHNICAL.md) · [Security](docs/SECURITY.md) · [RE Notes](docs/RE_NOTES.md)

---

## The Problem

Goodix does not provide Linux drivers. Their sensors ship firmware configured for Windows-only use (Intel SGX-based PSK provisioning, Windows Biometric Driver Interface). The distribution libfprint used during this adaptation did not support the 55x4 family; this repository supplies the experimental community driver.

## The Solution

This driver replaces the system libfprint with a patched build that:

| Capability | Detail |
|------------|--------|
| **Hardware detection** | Recognizes sensors by USB ID (`27c6:5584`, `27c6:55a4`, `27c6:55b4`) |
| **Firmware acceptance** | Accepts `GF3268_RTSEC_APP_*` and `GF3208_RTSEC_APP_*` (`10041`, `10056`, and stock Lenovo `10062`+ without flashing) |
| **PSK auto-provision** | Detects Windows-provisioned sensors, writes the community key on first use, and verifies read-back |
| **TLS cipher & handshake fix** | Works with OpenSSL 3.x (scoped to the sensor socketpair) and skips `0xd4` on firmware `>= 10060` |
| **Per-sensor FDT thresholds** | Learns per-zone finger-detect thresholds from each sensor's `FDT_MODE` reply (`base >> 1`) with a host-side blank-frame check |
| **OpenCV 4 / 5 support** | Builds against `opencv4` or `opencv5` pkg-config names (including Arch Linux) |
| **Dual-boot safe** | Optional systemd service auto-calibrates PSK when switching from Windows to Linux |
| **Warm TLS sessions** | Avoids repeated TLS handshakes across healthy verify retries |

## Supported Hardware

| USB ID | Chip / Firmware | Tested On |
|--------|-----------------|-----------|
| `27c6:55a4` | GF3208 / GF3268, `GF3268_RTSEC_APP_10041` & stock `GF3208`/`GF3268_RTSEC_APP_10062` (no flash) | Debian forky/sid, Lenovo ThinkBook 16 G4+ IAP |
| `27c6:55b4` | GF3268, `GF3268_RTSEC_APP_10041` / `10042` / `10056` | Void Linux, Lenovo IdeaPad Flex 5; Fedora 44, Lenovo IdeaPad Flex 5 14 ([#2](https://github.com/GuNanOvO/goodix-55x4-linux/issues/2)); Linux Mint 22, Lenovo ThinkPad L490 ([#3](https://github.com/GuNanOvO/goodix-55x4-linux/issues/3)) |
| `27c6:5584` | GF3208, `GF3208_RTSEC_APP_10042` (no flash) | Ubuntu 26.04.1 LTS, Lenovo IdeaPad 530S-14IKB ([#5](https://github.com/GuNanOvO/goodix-55x4-linux/issues/5)) |

> **Known limitation — firmware `GF3268_RTSEC_APP_10024`:** Sensors running `GF3268_RTSEC_APP_10024` (with `MILAN_RTSEC_IAP_10013`, reported on `27c6:55b4` in Lenovo IdeaPad C340-14API and XiaoXinAir-14API 2019) are **currently unsupported** because PSK provisioning (`0xe0`) times out without updating the sensor key. Do not flash firmware blindly; see [#1](https://github.com/GuNanOvO/goodix-55x4-linux/issues/1) for investigation status and diagnostic details.

## Install

### Quick: Pre-built .deb

> **Note:** Release artifacts are automatically built by GitHub Actions and are **not GPG-signed**. For production or security-sensitive environments, consider building from source. SHA256 checksums are provided on the release page for verification.

```bash
# Download the ubuntu-24.04 .deb and SHA256SUMS from the same release first.
sha256sum -c SHA256SUMS  # verify integrity
sudo dpkg -i goodix-gf32xx-driver_*.deb
sudo apt install --fix-broken -y   # pull missing deps if any
```

Download assets from [Releases](https://github.com/GuNanOvO/goodix-55x4-linux/releases). CI builds for Ubuntu 24.04 only. Use source builds on Debian, Arch, or other distributions. The .deb contains the runtime library; it does not replace distribution development headers or GIR files.

### From Source

```bash
git clone https://github.com/GuNanOvO/goodix-55x4-linux.git
cd goodix-55x4-linux
sudo ./tools/install.sh
```

The install script handles dependencies, builds the driver, and installs udev rules. It also installs the optional PSK helper without enabling it. The driver already provisions PSK on activation. To opt into the boot helper, run `sudo env INSTALL_PSK_SERVICE=1 ./tools/install.sh`.

See [BUILDING.md](docs/BUILDING.md) for manual steps and Arch Linux instructions.

### One-time: Firmware Flash (Optional — Usually Not Needed on 10062+)

> **Note:** Sensors already on `GF3208`/`GF3268_RTSEC_APP_10062` (or `10056`) work **without flashing firmware**. Only try flashing if your sensor runs an incompatible firmware revision, and do **not** flash `10024` blindly (see [#1](https://github.com/GuNanOvO/goodix-55x4-linux/issues/1)).

> **Warning:** The firmware flashing tool runs third-party Python code with root privileges via USB. Review the source at [mpi3d/goodix-fp-dump](https://github.com/mpi3d/goodix-fp-dump) before execution. The tool backs up your current firmware automatically before flashing.

If your sensor has never been touched by this driver before, you may need to flash community firmware **once**. This is required because the sensor's on-chip firmware dictates the expected PSK and protocol version.

```bash
git clone --recurse-submodules https://github.com/mpi3d/goodix-fp-dump.git
cd goodix-fp-dump
python3 -m venv .venv && source .venv/bin/activate
pip install pyusb crcmod python-periphery spidev
sudo systemctl stop fprintd
python3 -c "import driver_55x4; driver_55x4.main(0x55a4)"
sudo systemctl start fprintd
```

The tool backs up your current firmware before flashing. After this one-time step, the PSK auto-provision handles all future scenarios.

## Usage

```bash
# Install fprintd if missing
sudo apt install -y fprintd libpam-fprintd

# Enroll a finger
fprintd-enroll -f right-index-finger $USER

# Verify
fprintd-verify $USER
#   verify-match     → correct finger
#   verify-no-match  → wrong finger (expected)

# Enable system-wide fingerprint auth (sudo / login / lockscreen)
sudo pam-auth-update
# Check "Fingerprint authentication" → OK
```

On KDE, the lock screen uses a separate `kde-fingerprint` PAM stack. Keep its `kde` password stack separate to avoid duplicate device claims. Settings in `common-auth` do not automatically control the dedicated fingerprint stack.

## What the Source Installer Installs

| File | Purpose |
|------|---------|
| `/usr/lib/x86_64-linux-gnu/libfprint-2.so*` | Patched libfprint with goodixtls55x4 driver |
| `/etc/udev/rules.d/99-goodix-fp.rules` | USB device permissions (`0660`, group `plugdev`, for `27c6:5584`/`55a4`/`55b4`) |
| `/usr/local/bin/goodix-psk-autofix` | PSK detection and auto-repair script |
| `/etc/systemd/system/goodix-psk-autofix.service` | Optional; runs before `fprintd.service` when explicitly enabled |

## Dual-Boot

Switching between Windows and Linux rewrites the PSK. This driver handles it automatically:

```
First fingerprint activation after boot
  → driver reads sensor PSK hash
  → mismatch? driver writes the community key
  → TLS connection and fingerprint capture start
```

The optional boot helper performs this check earlier and verifies the written hash. Windows may provision its own PSK again when it uses the sensor.

## Troubleshooting

### "failed to claim device: The device has already been opened"

Another process has the device locked. Usually fprintd itself.

```bash
sudo systemctl restart fprintd
```

### fprintd-list shows no device

Check USB visibility:

```bash
lsusb -d 27c6:
# Expected: "Shenzhen Goodix Technology Co.,Ltd. Goodix FingerPrint Device"
```

If the device is visible but fprintd doesn't see it, the udev rules may not be loaded:

```bash
sudo udevadm control --reload-rules && sudo udevadm trigger
```

### Enroll hangs / no finger detection

The finger-detect thresholds are per-sensor: the driver reads the measured per-zone base from the sensor's own FDT_MODE reply and derives the thresholds from it, so a unit whose baseline differs from the reference unit should no longer report a finger on an empty plate or hang in the FDT cycle. Two environment variables help when diagnosing a unit (set them in the fprintd service environment):

- `GOODIX55X4_FDT_LEARN=0` — keep the compiled-in threshold tables instead of learning them from the sensor.
- `GOODIX55X4_TOUCH_DIFF=<n>` — mean per-pixel difference from the calibration background a frame needs before it is accepted as a touch (default 300).

The `G_MESSAGES_DEBUG=all` fprintd log reports what was learned (`FDT thresholds learned from sensor: ...`) or why a reply was rejected.

If the device still doesn't see a finger, run the [goodix-fp-dump](https://github.com/mpi3d/goodix-fp-dump) `run_55a4.py` script to verify the sensor can capture images, then open an issue with that log.

### "Device reported an error: Cannot run while suspended"

The sensor overheated or timed out. Wait 30 seconds and retry.

## Modifications

This driver is forked from `TheWeirdDev/libfprint` (`55b4-experimental`) and incorporates 14 commits from [PR #3](https://github.com/TheWeirdDev/libfprint/pull/3) (jedbillyb):

- PSK auto-reprovision (write on mismatch, skip on match)
- PSK write framing fix (uninitialized struct → explicit payload)
- Firmware version prefix matching (`GF3268_RTSEC_APP_*`)
- OpenSSL 3.x PSK cipher enablement
- Payload size fixes for multiple commands
- TLS warm-session caching
- sigfm matching threshold tuning

Plus our additions: image routing fix (cmd `0xd0` acceptance), udev rules, PSK auto-fix systemd service, CI/CD pipeline.

Full technical documentation in [TECHNICAL.md](docs/TECHNICAL.md).

## Security

The community PSK is hardcoded and public. The TLS channel encrypts transport using a public key; it is not a strong host authentication boundary. This driver matches fingerprints on the host using SIGFM/OpenCV. Templates are stored by fprintd at `/var/lib/fprint/` (0600), not managed as MCU templates by this driver. The OpenSSL `@SECLEVEL=0` configuration is scoped to the in-process sensor socketpair and does not affect any other TLS usage on the system.

See [SECURITY.md](docs/SECURITY.md) for full details.

## License

LGPL-2.1

## Acknowledgments

This project stands on the work of:

- [TheWeirdDev/libfprint](https://github.com/TheWeirdDev/libfprint) — original goodixtls driver
- [jedbillyb/libfprint](https://github.com/jedbillyb/libfprint/tree/goodix-55b4-fixes) — PSK reprovisioning, OpenSSL fixes, firmware matching
- [mpi3d/goodix-fp-dump](https://github.com/mpi3d/goodix-fp-dump) — firmware flashing & PSK provisioning tool
- [goodix-fp-linux-dev](https://github.com/goodix-fp-linux-dev) — community firmware maintenance
