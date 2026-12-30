# MacBook10,1 Sleep & Wake Investigation (`NOTES.md`)

## 1. Machine & Environment Fingerprint

- **Model / EFI**: `Apple Inc. MacBook10,1` (12-inch, 2017), board `Mac-EE2EBD4B90B839A8`, EFI `529.140.2.0.0` (`06/23/2024`).
- **SoC / Graphics**: Intel Core i5-7Y54 (`0x6/0x8e/0x9`, Kaby Lake-Y / Sunrise Point-LP PCH), `intel_idle` through `C10`, `i915` with `kbl_dmc_ver1_04.bin` (`v1.4`).
- **RAM / Swap**: `8,031,336 kB` (~8 GB) RAM; `/dev/nvme0n1p2` is `4,194,300 kB` (4 GB) swap.
- **Storage**: `0000:01:00.0` (`106b:2003`, Apple S3X NVMe `APPLE SSD AP0512J`, fw `16.14.01`) behind `RP01` `0000:00:1c.0` (`8086:9d10`, `\_SB.PCI0.RP01.SSD0`).
- **Wireless / BT**: Wi-Fi `0000:02:00.0` (`14e4:43a3`, BCM4350C2, `brcmfmac` + `brcmfmac_wcc`, fw `7.35.180.133`) behind `RP09` `0000:00:1d.0` (`\_SB.PCI0.RP09.ARPT`); Bluetooth `BCM2E7C:00` on `ttyS1` (`0000:00:1e.0` `URT0`, `hci_uart` / `btbcm`). User-space daemons: `wpa_supplicant` (`supervise-daemon --respawn-max 5`), `dhcpcd`, `bluetoothd`, `owlyd`.
- **Camera / Input / Audio / Backlight**: FaceTime HD `0000:03:00.0` (`14e4:1570`, `CMRA`) behind `RP10` `0000:00:1d.1` (no Linux driver bound); SPI keyboard/trackpad `spi-APP000D:00` (`SPIT`, GPE `0x17`, `applespi` on `0000:00:1e.3`); audio `0000:00:1f.3` (`snd_hda_intel`) + AKMS `snd_hda_codec_cs420x`; LCD `/sys/class/backlight/acpi_video0` (`0..90`) and keyboard `/sys/class/leds/spi::kbd_backlight` (`0..255`).
- **OS**: Alpine Linux v3.24, kernel `6.18.64-0-lts`, OpenRC, `eudev`, `elogind`, `greetd` + `sway` (`~/.local/bin/clamshell`).

## 2. Crash Forensics & Baseline State

Six logged suspend attempts between Dec 15 and Dec 29 (`elogind` / `e-suspend`) entered S3 and never woke, requiring hard power-off (followed by EXT4 journal recovery and an RTC reset on one boot).

Unmitigated baseline on the live host:
- `/sys/power/mem_sleep`: `s2idle [deep]`
- `d3cold_allowed`: `1` on both `0000:01:00.0` and `0000:00:1c.0`; `nvme0/quirks`: `none`
- `/proc/acpi/wakeup`: `RP01`, `RP09`, `ARPT`, `RP10`, `SPIT`, `XHC1`, `LID0` all `*enabled`

## 3. ACPI & Kernel Root Causes

### S3 (`deep`) Failure & `_PTS`
`FACP` (FADT rev 5, `flags = 0x0000c4a5`) omits bit 21 (`LOW_POWER_S0_IDLE_CAPABLE`), while `SSDT2` (`SsdtS3`) defines `_S3_`, so Linux defaults to `deep`. Linux sets `_OSI("Darwin")` automatically via DMI (`OSDW() == 1`). In DSDT `_PTS(3)`, `OSDW() == 1` skips setting `EC.EWPM` and `EC.EWDK` while still writing `EC.ECSS = 3`. Apple's EFI S3 resume path hangs without macOS `IOKit` / `AppleSMC` state. Meanwhile `SSDT5` (`Xhci`) implements `S0IX` when `SLTP == 0`, so `s2idle` must be used and firmware S3 vetoed.

### Apple S3X NVMe (`106b:2003`) & `RP01._PS3`
1. `nvme.ko` `nvme_id_table` sets `driver_data = 0x0` (`quirks = none`) for `106b:2003`.
2. `FACP` sets `NO_ASPM`, so `pcie_aspm_enabled(pdev)` returns `0` in `nvme_suspend()`. Even in `s2idle`, `nvme_suspend()` takes the shutdown path (`nvme_dev_disable(dev, true)`, `CC.SHN = NORMAL`) and returns without `pci_save_state()`, allowing PCI PM to move `01:00.0` and `RP01` (`00:1c.0`) into D3.
3. `\_SB.PCI0.RP01._PS3` has no `_PR3` power resource, so `acpi_dev_pm_explicit_set()` evaluates it for both `D3hot` and `D3cold`. Under `OSDW() == 1`, `RP01._PS3` asserts `PERST#` GPIO `0x02070001` and clears SSD power rail GPIO `0x02040016` without macOS's proprietary `"nvme-LPSR-during-S3-S4"` handoff. (`SSD0._DSM` uses Apple's `DTGP` GUID rather than Microsoft's `StorageD3Enable`, so `nvme.noacpi=1` has no effect.)
4. EFI `529.140.2.0.0` pre-enables PCIe ASPM L1.2, `CLKREQ#`, and LTR on `RP01` and `01:00.0`, and leaves `MSR_PKG_CST_CONFIG_CONTROL` (`0xe2 = 0x40000008`) unlocked for `PC10`. Locking both `106b:2003` and `RP01` in D0 (`PCI_DEV_FLAGS_NO_D3`, `bridge_d3 = false`, `pci_d3cold_disable()`) prevents `RP01._PS3` from running while allowing the link to drop into L1.2 after `CC.SHN = NORMAL`.

### Lid Wake (`EC` GPE `0x07`) & Wakeup Filtering
- Both `EC._PRW` and `LID0._PRW` return `GPE 0x6F`, which the Apple SMC only pulses during S3/S4 (`EC.ECSS >= 3`). In `s2idle` (`EC.ECSS == 0`), lid-open queues `EC._Q20` (`Notify(LID0, 0x80)`) on runtime `GPE 0x07` (`EC._GPE`).
- Because `FACP` lacks `LOW_POWER_S0_IDLE_CAPABLE` and `_LPS0`, `drivers/acpi/x86/s2idle.c` never calls `acpi_ec_mark_gpe_for_wake()`, so `acpi_enable_all_wakeup_gpes()` masks `GPE 0x07` during `s2idle`. Marking `GPE 0x07` wake-capable (`acpi_mark_gpe_for_wake`) and evaluating `\_SB.LID0._PSW(1)` keeps `GPE 0x07` enabled in `s2idle` for automatic lid-open wake.
- `XHC1`, `RP01`, `RP09`, `ARPT`, `RP10`, and `CMRA` wakeups are disabled to prevent bounce-wakes. `SPIT` (`GPE 0x17`) wakeup is disabled when `_LID == 0` (closed) and enabled when `_LID != 0` (open); `.suspend_late` aborts `s2idle` (`-EBUSY`) if a closed-lid suspend sees `_LID` reopen mid-transition.

### S0ix Blockers (`CMRA`, `RP09`/`ARPT`, `BLTH`, `HDEF`/`XHC1`)
- **FaceTime HD camera (`CMRA` `03:00.0` / `RP10` `00:1d.1`)**: `RP10` lacks `L1SS` (`L1.2`). With no driver bound to `14e4:1570`, `03:00.0` and `RP10` stayed in D0 with 3.3 V camera rail GPIO `0x02000010` active. When unbound, `macbook12_sleep.ko` removes `03:00.0`, evaluates `CMRA.CMPE(0)` (L2/L3 Ready, `RP10` `D3hot`, GPIO `0x02000010` off), and sets `rp10->bridge_d3 = true` (re-asserted on `PM_POST_HIBERNATION`; restored via `CMPE(1)` + PCI rescan on unload).
- **Wi-Fi (`ARPT` `02:00.0` / `RP09` `00:1d.0`)**: `RP09` also lacks `L1SS`. Unloading `brcmfmac` without stopping `owlyd` and `wpa_supplicant` first exhausts `supervise-daemon --respawn-max 5` and leaves `02:00.0` driverless. If `RP09` runtime-suspends while driverless, `RP09._PS3` -> `APPD()` asserts `PERST#`, gates the 100 MHz SRC clock (`PCRO(0xDC, 0x100C)`), rewrites `BNIR`, and wipes `02:00.0` BARs. Keeping `power/control = on` on `RP09` and `ARPT` prevents premature runtime `APPD()`, while `.suspend_late` verifies BARs, saves `02:00.0` state, puts `02:00.0` in `D3hot`, and sets `rp09->bridge_d3 = true` so `RP09._PS3`/`_PS0` run cleanly across `s2idle`, restoring/reprogramming BARs in `.resume_early`.
- **Bluetooth (`BLTH` `URT0`)**: Under `OSDW() == 1`, `BLTH._CRS` returns an empty `EndTag`, hiding GPIO `0x02010002` from `btbcm`. The driver evaluates `BLTH.BTLP(1)` in `.suspend_late` and `BLTH.BTLP(0)` in `.resume_early`.
- **Audio, xHCI, & timers**: `HDEF._PS3` gates the 24 MHz crystal (`XTAL`) and sets `EC.LVME`; `snd_hda_intel power_save=1 power_save_controller=Y` enables this when idle (`cs_4208_resume` handles resume). `XHC1` `power/control = auto` lets `XHC1._PS3` assert `S0IX = 1` when undocked. `kernel.nmi_watchdog = 0` and `vm.dirty_writeback_centisecs = 1500` reduce timer wakeups.

### Hibernation
Configures `suspend-then-hibernate` (`90min` delay) using `HibernateMode=shutdown` (S5 power-off) to avoid Apple's macOS-only S4 vector (`_PTS(4)` / `SleepImage`).

## 4. Architecture (`macbook12-sleep` `0.1.0`)

| Component | Responsibility |
| --- | --- |
| `macbook12_sleep.ko` | DMI gate (`MacBook10,1`, or `force=1`); NVMe + `RP01` D0 lock; S3 veto in `.prepare`; wake policy (`XHC1`/`RP01`/`RP09`/`ARPT`/`RP10`/`CMRA` off, `LID0` + `EC GPE 0x07`, dynamic `SPIT`, lid-reopen abort); `CMRA.CMPE(0)` camera power-off; `ARPT` `D3hot` + BAR repair; `BLTH.BTLP`; `PC8`/`PC9`/`PC10` + `PWRMBASE+0x13c` `SLP_S0#` telemetry in `/sys/kernel/macbook12_sleep/status`. |
| `userspace/99-macbook12-sleep.rules` | PCI `power/control` only: `"on"` for NVMe/`RP01`/`RP09`/`ARPT`, `"auto"` for all other PCI devices. |
| `userspace/macbook12-sleep.{modules-load,modprobe}`, `99-macbook12-sleep.sysctl` | Auto-load `macbook12_sleep`; `snd_hda_intel` runtime PM options; `nmi_watchdog = 0` and `dirty_writeback_centisecs = 1500`. |
| `userspace/10-macbook12-{sleep,lid}.conf` | `systemd` / `elogind` `suspend-then-hibernate` (`SuspendState=freeze`, `HibernateMode=shutdown`, `HibernateDelaySec=90min`). |
| `userspace/macbook12-sleep.hook` | Locks active graphical sessions (`loginctl lock-sessions` + `swaylock`/`waylock`/`gtklock`/`hyprlock`/X11 fallback, waiting for lock readiness before sleep or hibernation); stops/restarts `NetworkManager` and `owlyd`/`wpa_supplicant`/`iwd` (`dhcpcd -n` on OpenRC); unloads/reloads `brcmfmac` with `RP09` rescan fallback; saves/zeros/restores LCD and keyboard backlights; rebinds `applespi` if needed; runs `/etc/macbook12-sleep/hook.local` (example: `hook.local.sway-clamshell`). |
| `userspace/setup-hibernation`, `tools/swap_offset.c` | Reuses `>= MemTotal` swap partition or provisions `/swapfile.hibernate` (`RAM + 1 GiB`) at default priority; resolves `resume_offset` via `btrfs` or `FS_IOC_FIEMAP`. |
| `install.sh`, `uninstall.sh` | Builds module (AKMS/DKMS/Kbuild); installs configs; removes legacy boot services; applies live sysfs/sysctl/udev once; arms `/sys/power/resume[_offset]` once only if swap is active; updates GRUB / `/etc/kernel/cmdline` / initramfs and saves pre-existing tokens in `/etc/macbook12-sleep/cmdline.orig` for rollback. |

## 5. Dated Observations (`2026-12-29`)

- **Initial `s2idle` cycles (`MacBook10,1`, `6.18.64-0-lts`)**:
  - Cycle 1: `suspend_count=1`, `last_sleep_ms=39193` (power-button wake prior to `GPE 0x07` fix). `nvme0` remained `live` in `D0`, `acpi_video0` restored to `90/90`, `brcmfmac` reloaded cleanly, `applespi` and `cs420x` remained functional.
  - Cycle 2 (with `GPE 0x07` armed): `suspend_count=1`, `last_sleep_ms=4404`, `wakeup_active_count=3`; undocked lid-close/lid-open woke automatically without pressing the power button.
- **Unmeasured S0ix residency**: Deep S0ix residency (`last_pc10_pct`, `last_slp_s0_pct`) has **not** yet been measured after a sleep cycle. Hardware `C10` entries (`1.53M+`) were observed at runtime, and the `PC8`/`PC9`/`PC10` and `SLP_S0#` telemetry in `/sys/kernel/macbook12_sleep/status` was added to measure post-sleep residency in subsequent testing. Actual power draw (mW/W) in `s2idle` or with `CMPE(0)` has not been measured.

## 6. Deployment & Verification

There is no boot service; kernel module parameters, `udev`, `sysctl`, `modprobe`, and kernel cmdline (`mem_sleep_default=s2idle resume=...`) persist configuration across boots.

1. **Install** (applies live settings without triggering sleep):
   ```sh
   doas ./install.sh
   ```
2. **Verify pre-sleep state**:
   ```sh
   ./status.sh
   ```
   Check: `mem_sleep` is `[s2idle] deep`; `nvme_no_d3=1` and `rp01_no_d3=1`; `ec_gpe_wake_armed=1`; `camera_powered_off=1`; `XHC1`/`ARPT`/`RP01`/`RP09`/`RP10` are `*disabled` and `LID0` is `*enabled` in `/proc/acpi/wakeup`.
3. **Test sleep/wake & inspect residency**:
   Close the lid undocked for 15–30 seconds, open it, then check:
   ```sh
   cat /sys/kernel/macbook12_sleep/status
   doas dmesg | grep -E "macbook12_sleep|PM: suspend|nvme|applespi|brcmfmac"
   ```
4. **Uninstall**: `doas ./uninstall.sh`

## 7. Known Limitations & Open Questions

- **Post-sleep S0ix residency unmeasured**: `last_pc10_pct` and `last_slp_s0_pct` still need to be captured across a real `s2idle` cycle, and power consumption has not been measured.
- **`RP01` D0 lock may be redundant**: Locking `RP01` (`00:1c.0`) is kept defensively; `PCI_DEV_FLAGS_NO_D3` on the NVMe endpoint (`106b:2003`) alone likely prevents root-port D3 via `skip_bus_pm`.
- **`brcmfmac` unload**: Unloading `brcmfmac` in `macbook12-sleep.hook` might be unnecessary if `owlyd` is stopped (untested).
- **Hibernation swap size**: `setup-hibernation` creates `/swapfile.hibernate` (`RAM + 1 GiB`) when no `>= MemTotal` partition exists, though the existing 4 GiB swap partition (`/dev/nvme0n1p2`) might suffice because Linux `image_size` defaults to ~2/5 RAM.
- **Test coverage**: Only tested on `MacBook10,1` with Alpine Linux, GRUB, OpenRC, and `elogind`. `systemd`, `DKMS`, `btrfs`, `dracut`, `grubby`, and `systemd-boot` paths are untested on hardware.
- **Upstream candidates**: A PCI `PCI_DEV_FLAGS_NO_D3` quirk for `106b:2003` and an ACPI EC GPE wake DMI quirk for `MacBook10,1`.
