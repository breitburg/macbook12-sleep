# macbook12-sleep

Linux `s2idle` sleep, lid-open wake, and `suspend-then-hibernate` support for `MacBook10,1` (12-inch MacBook, 2017).

Without mitigation, `MacBook10,1` defaults to ACPI S3 (`deep`), which hangs on Apple's EFI resume path, cuts power to the Apple S3X NVMe controller if `RP01` enters D3, and masks EC runtime GPE `0x07` so opening the lid does not wake `s2idle`.

## What it does

- Vetoes ACPI S3 (`deep`) and sets `mem_sleep_default=s2idle`.
- Locks the Apple NVMe controller and root port `RP01` in `D0` (`PCI_DEV_FLAGS_NO_D3`) so `RP01._PS3` cannot cut SSD power while PCIe ASPM L1.2 stays active.
- Marks EC runtime GPE `0x07` wake-capable and enables `LID0` wakeup for automatic lid-open wake in `s2idle`, while disabling spurious PCIe/xHCI wakeups and lid-closed keyboard wake.
- Powers down the unused FaceTime HD camera (`CMRA.CMPE(0)`), puts unbound Broadcom Wi-Fi (`D3hot`) and Bluetooth (`BLTH.BTLP`) into low power across `s2idle`, and exposes `PC8`/`PC9`/`PC10` and PCH `SLP_S0#` residency telemetry in `/sys/kernel/macbook12_sleep/status`.
- Configures `systemd`/`elogind` `suspend-then-hibernate` (`90min` delay, `HibernateMode=shutdown` S5 power-off) with a hibernation swap partition or `/swapfile.hibernate`, and locks active graphical sessions (`loginctl lock-sessions` with Wayland/X11 locker fallback such as `swaylock`) before sleeping or hibernating.

Tested on `MacBook10,1` with Alpine Linux, GRUB, OpenRC, and `elogind`. Installer and sleep-hook paths for `systemd`, `DKMS`, `btrfs`, `dracut`, `grubby`, and `systemd-boot` are included, and hardware ACPI details are documented in [NOTES.md](NOTES.md).

## Install

Requires kernel headers, `gcc`, and `make`:

```sh
sudo ./install.sh
```

Environment overrides:
- `FORCE=1`: allow installing on DMI models other than `MacBook10,1` (the kernel module also requires `force=1`).
- `DISABLE_HIBERNATION=1`: skip hibernation swap and `resume=` setup.
- Optional `/etc/macbook12-sleep/hook.local`: custom pre/post sleep hook (an example Sway clamshell hook at [userspace/hook.local.sway-clamshell](userspace/hook.local.sway-clamshell) is auto-installed if `~/.local/bin/clamshell` exists).

Check status:

```sh
./status.sh
```

## Uninstall

```sh
sudo ./uninstall.sh
```
