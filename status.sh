#!/bin/sh
# Distro-independent read-only status check for MacBook 12-inch S0ix, sleep,
# and suspend-then-hibernate mitigations.
# Safe to run anytime; never triggers sleep or modifies system state.

set -u

OS_NAME="Linux"
if [ -r /etc/os-release ]; then
	OS_NAME=$(awk -F= '$1 == "PRETTY_NAME" { gsub(/"/, "", $2); print $2; exit }' /etc/os-release)
fi

INIT_SYS="standalone"
if [ -d /run/systemd/system ]; then
	INIT_SYS="systemd"
elif [ -d /run/openrc ]; then
	INIT_SYS="openrc"
fi

printf '=== Hardware, OS & Kernel ===\n'
printf 'Product : %s (%s)\n' \
	"$(cat /sys/class/dmi/id/product_name 2>/dev/null || echo unknown)" \
	"$(cat /sys/class/dmi/id/board_name 2>/dev/null || echo unknown)"
printf 'BIOS    : %s\n' "$(cat /sys/class/dmi/id/bios_version 2>/dev/null || echo unknown)"
printf 'OS/Init : %s (%s)\n' "$OS_NAME" "$INIT_SYS"
printf 'Kernel  : %s\n' "$(uname -sr)"
printf 'Cmdline : %s\n' "$(cat /proc/cmdline 2>/dev/null || echo unreadable)"

printf '\n=== Kernel Sleep & Hibernation State ===\n'
printf 'mem_sleep     : %s\n' "$(cat /sys/power/mem_sleep 2>/dev/null || echo unreadable)"
printf 'state         : %s\n' "$(cat /sys/power/state 2>/dev/null || echo unreadable)"
printf 'disk_mode     : %s\n' "$(cat /sys/power/disk 2>/dev/null || echo unreadable)"
printf 'resume_dev    : %s (offset=%s)\n' \
	"$(cat /sys/power/resume 2>/dev/null || echo unreadable)" \
	"$(cat /sys/power/resume_offset 2>/dev/null || echo unreadable)"
printf 'rtc0_wakeup   : %s\n' "$(cat /sys/class/rtc/rtc0/device/power/wakeup 2>/dev/null || echo n/a)"
if [ -r /etc/macbook12-sleep/hibernate.conf ]; then
	awk '/^(SWAP_TYPE|SWAP_PATH|RESUME_DEV|RESUME_MAJMIN|RESUME_UUID|RESUME_OFFSET)=/ { print "  " $0 }' /etc/macbook12-sleep/hibernate.conf
fi
printf 'Active swaps  :\n'
cat /proc/swaps 2>/dev/null || echo "unreadable"

printf '\n=== macbook12_sleep Kernel Driver ===\n'
if [ -r /sys/kernel/macbook12_sleep/status ]; then
	cat /sys/kernel/macbook12_sleep/status
elif [ -d /sys/module/macbook12_sleep ]; then
	echo "loaded (sysfs telemetry unavailable)"
else
	echo "NOT LOADED"
fi

printf '\n=== Lid, EC & Runtime S0ix Power State ===\n'
printf 'ec_no_wakeup      : %s\n' "$(cat /sys/module/acpi/parameters/ec_no_wakeup 2>/dev/null || echo unknown)"
printf 'lid_init_state    : %s\n' "$(cat /sys/module/button/parameters/lid_init_state 2>/dev/null || echo unknown)"
printf 'lid0_wakeup       : %s (wakeup_count=%s active_count=%s)\n' \
	"$(cat /sys/devices/platform/PNP0C0D:00/power/wakeup 2>/dev/null || echo n/a)" \
	"$(cat /sys/devices/platform/PNP0C0D:00/power/wakeup_count 2>/dev/null || echo n/a)" \
	"$(cat /sys/devices/platform/PNP0C0D:00/power/wakeup_active_count 2>/dev/null || echo n/a)"
printf 'ec_gpe07          : %s\n' "$(cat /sys/firmware/acpi/interrupts/gpe07 2>/dev/null || echo unreadable)"
printf 'audio_power_save  : %s (controller=%s hdef_rt=%s)\n' \
	"$(cat /sys/module/snd_hda_intel/parameters/power_save 2>/dev/null || echo n/a)" \
	"$(cat /sys/module/snd_hda_intel/parameters/power_save_controller 2>/dev/null || echo n/a)" \
	"$(cat /sys/bus/pci/devices/0000:00:1f.3/power/runtime_status 2>/dev/null || echo n/a)"
printf 'xhci_runtime_pm   : ctl=%s rt=%s\n' \
	"$(cat /sys/bus/pci/devices/0000:00:14.0/power/control 2>/dev/null || echo n/a)" \
	"$(cat /sys/bus/pci/devices/0000:00:14.0/power/runtime_status 2>/dev/null || echo n/a)"
wifi_drv="absent"
if [ -d /sys/bus/pci/devices/0000:02:00.0 ]; then
	drv_link=$(readlink /sys/bus/pci/devices/0000:02:00.0/driver 2>/dev/null || echo "")
	if [ -n "$drv_link" ]; then
		wifi_drv="${drv_link##*/}"
	else
		wifi_drv="unbound"
	fi
fi
printf 'rp09_wifi_port    : state=%s ctl=%s rt=%s wifi_dev=(state=%s ctl=%s drv=%s)\n' \
	"$(cat /sys/bus/pci/devices/0000:00:1d.0/power_state 2>/dev/null || echo n/a)" \
	"$(cat /sys/bus/pci/devices/0000:00:1d.0/power/control 2>/dev/null || echo n/a)" \
	"$(cat /sys/bus/pci/devices/0000:00:1d.0/power/runtime_status 2>/dev/null || echo n/a)" \
	"$(cat /sys/bus/pci/devices/0000:02:00.0/power_state 2>/dev/null || echo n/a)" \
	"$(cat /sys/bus/pci/devices/0000:02:00.0/power/control 2>/dev/null || echo n/a)" \
	"$wifi_drv"
printf 'rp10_camera_port  : state=%s rt=%s cam_dev=%s\n' \
	"$(cat /sys/bus/pci/devices/0000:00:1d.1/power_state 2>/dev/null || echo n/a)" \
	"$(cat /sys/bus/pci/devices/0000:00:1d.1/power/runtime_status 2>/dev/null || echo n/a)" \
	"$([ -d /sys/bus/pci/devices/0000:03:00.0 ] && echo present || echo powered-off)"
printf 'nmi_watchdog      : %s (dirty_writeback_cs=%s)\n' \
	"$(cat /proc/sys/kernel/nmi_watchdog 2>/dev/null || echo n/a)" \
	"$(cat /proc/sys/vm/dirty_writeback_centisecs 2>/dev/null || echo n/a)"

printf '\n=== Apple S3X NVMe & RP01 Power State ===\n'
for bdf in 0000:00:1c.0 0000:01:00.0; do
	if [ -d "/sys/bus/pci/devices/$bdf" ]; then
		printf '%s (%s:%s): power_state=%s d3cold_allowed=%s wakeup=%s\n' \
			"$bdf" \
			"$(cat "/sys/bus/pci/devices/$bdf/vendor" 2>/dev/null)" \
			"$(cat "/sys/bus/pci/devices/$bdf/device" 2>/dev/null)" \
			"$(cat "/sys/bus/pci/devices/$bdf/power_state" 2>/dev/null)" \
			"$(cat "/sys/bus/pci/devices/$bdf/d3cold_allowed" 2>/dev/null)" \
			"$(cat "/sys/bus/pci/devices/$bdf/power/wakeup" 2>/dev/null || echo n/a)"
	fi
done

printf '\n=== ACPI Wakeup Table (/proc/acpi/wakeup) ===\n'
cat /proc/acpi/wakeup 2>/dev/null || echo "unreadable"

printf '\n=== Installed Integration Files ===\n'
for f in \
	/usr/lib/macbook12-sleep/setup-hibernation \
	/usr/lib/macbook12-sleep/swap-offset \
	/etc/macbook12-sleep/hibernate.conf \
	/etc/macbook12-sleep/hook.local \
	/etc/macbook12-sleep/cmdline.orig \
	/etc/modules-load.d/macbook12-sleep.conf \
	/etc/modprobe.d/macbook12-sleep.conf \
	/etc/sysctl.d/99-macbook12-sleep.conf \
	/etc/udev/rules.d/99-macbook12-sleep.rules \
	/usr/src/macbook12-sleep/AKMBUILD \
	/usr/src/macbook12-sleep-*/dkms.conf \
	/etc/systemd/sleep.conf.d/10-macbook12-sleep.conf \
	/etc/systemd/logind.conf.d/10-macbook12-lid.conf \
	/usr/lib/systemd/system-sleep/macbook12-sleep \
	/etc/elogind/sleep.conf.d/10-macbook12-sleep.conf \
	/etc/elogind/logind.conf.d/10-macbook12-lid.conf \
	/usr/libexec/elogind/system-sleep/macbook12-sleep
do
	if [ -e "$f" ]; then
		printf '[PRESENT] %s\n' "$f"
	fi
done
