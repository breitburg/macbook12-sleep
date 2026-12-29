#!/bin/sh
# Distro-independent uninstaller for MacBook 12-inch sleep, S0ix & hibernation.
# Run as root: sudo ./uninstall.sh   (or: doas ./uninstall.sh)

set -eu

MODNAME="macbook12-sleep"
KVER=$(uname -r)

if [ "$(id -u)" -ne 0 ]; then
	echo "error: run as root (e.g. sudo ./uninstall.sh or doas ./uninstall.sh)" >&2
	exit 1
fi

echo "==> Stopping and removing boot services"
if [ -d /run/systemd/system ] && command -v systemctl >/dev/null 2>&1; then
	systemctl disable --now macbook12-sleep.service 2>/dev/null || true
	rm -f /etc/systemd/system/macbook12-sleep.service
	systemctl daemon-reload 2>/dev/null || true
else
	rm -f /etc/systemd/system/macbook12-sleep.service
fi

if [ -e /etc/init.d/macbook12-sleep ]; then
	if command -v rc-service >/dev/null 2>&1; then
		rc-service -q macbook12-sleep stop 2>/dev/null || true
	fi
	if command -v rc-update >/dev/null 2>&1; then
		rc-update del macbook12-sleep boot >/dev/null 2>&1 || true
	fi
	rm -f /etc/init.d/macbook12-sleep
fi

ORIG_CMDLINE=""
if [ -r /etc/macbook12-sleep/cmdline.orig ]; then
	read -r ORIG_CMDLINE < /etc/macbook12-sleep/cmdline.orig || true
fi

echo "==> Cleaning up hibernation swapfile (if created by macbook12-sleep)"
if [ -r /etc/macbook12-sleep/hibernate.conf ]; then
	# shellcheck disable=SC1091
	. /etc/macbook12-sleep/hibernate.conf
	if [ "${SWAPFILE_CREATED:-0}" = "1" ] && [ -n "${SWAP_PATH:-}" ]; then
		swapoff "$SWAP_PATH" 2>/dev/null || true
		rm -f "$SWAP_PATH"
		if [ -f /etc/fstab ]; then
			TMP_FSTAB=$(mktemp "${TMPDIR:-/tmp}/fstab.XXXXXX")
			awk -v f="$SWAP_PATH" '$1 != f { print }' /etc/fstab > "$TMP_FSTAB"
			cat "$TMP_FSTAB" > /etc/fstab
			rm -f "$TMP_FSTAB"
		fi
		echo "Removed hibernation swapfile $SWAP_PATH"
	fi
fi
rm -rf /etc/macbook12-sleep

if [ -f /etc/initramfs-tools/conf.d/macbook12-sleep-resume ]; then
	rm -f /etc/initramfs-tools/conf.d/macbook12-sleep-resume
	if command -v update-initramfs >/dev/null 2>&1; then
		update-initramfs -u || true
	fi
fi

if [ -f /etc/dracut.conf.d/99-macbook12-sleep.conf ]; then
	rm -f /etc/dracut.conf.d/99-macbook12-sleep.conf
	if command -v dracut >/dev/null 2>&1; then
		dracut -f || true
	fi
fi

echo "==> Unloading and uninstalling macbook12_sleep kernel module"
if [ -d /sys/module/macbook12_sleep ]; then
	if [ -w /sys/module/macbook12_sleep/parameters/restore_d3_on_unload ]; then
		printf 'Y\n' > /sys/module/macbook12_sleep/parameters/restore_d3_on_unload 2>/dev/null || true
	fi
	rmmod macbook12_sleep 2>/dev/null || true
fi

if command -v akms >/dev/null 2>&1; then
	akms uninstall -k all "$MODNAME" 2>/dev/null || true
	akms unbuild -k all "$MODNAME/all" 2>/dev/null || true
fi

if command -v dkms >/dev/null 2>&1; then
	for ver in $(dkms status -m "$MODNAME" 2>/dev/null | awk -F'[,:/ ]+' '$1 == "macbook12-sleep" { print $2 }' | sort -u); do
		[ -n "$ver" ] || continue
		dkms remove -m "$MODNAME" -v "$ver" --all 2>/dev/null || true
	done
fi

rm -rf /usr/src/macbook12-sleep /usr/src/macbook12-sleep-*
rm -f "/lib/modules/$KVER/updates/macbook12_sleep.ko" \
      "/lib/modules/$KVER/kernel/extra/macbook12_sleep.ko" \
      "/lib/modules/$KVER/kernel/extra/macbook12_sleep.ko.gz"
depmod -a "$KVER" 2>/dev/null || true

echo "==> Removing udev, modprobe, sysctl, modules-load, and sleep/lid drop-ins"
rm -f /etc/modules-load.d/macbook12-sleep.conf \
      /etc/modprobe.d/macbook12-sleep.conf \
      /etc/sysctl.d/99-macbook12-sleep.conf \
      /etc/udev/rules.d/99-macbook12-sleep.rules \
      /etc/systemd/sleep.conf.d/10-macbook12-sleep.conf \
      /etc/systemd/logind.conf.d/10-macbook12-lid.conf \
      /usr/lib/systemd/system-sleep/macbook12-sleep \
      /lib/systemd/system-sleep/macbook12-sleep \
      /etc/elogind/sleep.conf.d/10-macbook12-sleep.conf \
      /etc/elogind/logind.conf.d/10-macbook12-sleep.conf \
      /etc/elogind/logind.conf.d/10-macbook12-lid.conf \
      /usr/libexec/elogind/system-sleep/macbook12-sleep \
      /lib/elogind/system-sleep/macbook12-sleep \
      /usr/lib/elogind/system-sleep/macbook12-sleep
rm -rf /usr/lib/macbook12-sleep

if command -v udevadm >/dev/null 2>&1; then
	udevadm control --reload >/dev/null 2>&1 || true
fi
if [ -d /run/systemd/system ] && command -v systemctl >/dev/null 2>&1; then
	systemctl kill -s HUP systemd-logind.service 2>/dev/null || true
elif command -v rc-service >/dev/null 2>&1 && rc-service -q elogind status 2>/dev/null; then
	rc-service elogind reload || true
fi

echo "==> Cleaning kernel parameters from bootloader configuration"
GRUBBY_UPDATED=0
if command -v grubby >/dev/null 2>&1 && [ -d /boot/loader/entries ]; then
	if grubby --update-kernel=ALL --remove-args="mem_sleep_default resume resume_offset" >/dev/null 2>&1; then
		GRUBBY_UPDATED=1
		if [ -n "$ORIG_CMDLINE" ]; then
			grubby --update-kernel=ALL --args="$ORIG_CMDLINE" >/dev/null 2>&1 || true
		fi
	fi
fi

if [ -f /etc/default/grub ]; then
	TMP_GRUB=$(mktemp "${TMPDIR:-/tmp}/grub.XXXXXX")
	TARGET_KEY="GRUB_CMDLINE_LINUX_DEFAULT"
	if ! grep -q '^GRUB_CMDLINE_LINUX_DEFAULT="' /etc/default/grub && \
	   grep -q '^GRUB_CMDLINE_LINUX="' /etc/default/grub; then
		TARGET_KEY="GRUB_CMDLINE_LINUX"
	fi

	awk -v target="$TARGET_KEY" -v orig="$ORIG_CMDLINE" '
	/^GRUB_CMDLINE_LINUX(_DEFAULT)?="/ {
		eq = index($0, "=\"")
		key = substr($0, 1, eq - 1)
		line = substr($0, eq + 2)
		sub(/"[[:space:]]*$/, "", line)
		n = split(line, toks, /[[:space:]]+/)
		out = ""
		for (i = 1; i <= n; i++) {
			if (toks[i] == "") continue
			if (toks[i] ~ /^mem_sleep_default=/) continue
			if (toks[i] ~ /^resume=/) continue
			if (toks[i] ~ /^resume_offset=/) continue
			out = (out == "" ? toks[i] : out " " toks[i])
		}
		if (key == target && orig != "") {
			out = (out == "" ? orig : out " " orig)
		}
		print key "=\"" out "\""
		next
	}
	{ print }
	' /etc/default/grub > "$TMP_GRUB"

	if ! cmp -s "$TMP_GRUB" /etc/default/grub; then
		cat "$TMP_GRUB" > /etc/default/grub
		if [ "$GRUBBY_UPDATED" -eq 0 ]; then
			if command -v update-grub >/dev/null 2>&1; then
				update-grub
			elif command -v grub-mkconfig >/dev/null 2>&1 && [ -d /boot/grub ]; then
				grub-mkconfig -o /boot/grub/grub.cfg
			elif command -v grub2-mkconfig >/dev/null 2>&1 && [ -f /boot/grub2/grub.cfg ]; then
				grub2-mkconfig -o /boot/grub2/grub.cfg
			fi
		fi
	fi
	rm -f "$TMP_GRUB"
fi
rm -f /etc/default/grub.bak.macbook12-sleep

if [ -f /etc/kernel/cmdline ]; then
	TMP_CMD=$(mktemp "${TMPDIR:-/tmp}/cmdline.XXXXXX")
	awk -v orig="$ORIG_CMDLINE" '
	{
		for (i = 1; i <= NF; i++) {
			if ($i ~ /^mem_sleep_default=/ || $i ~ /^resume=/ || $i ~ /^resume_offset=/) continue
			out = (out == "" ? $i : out " " $i)
		}
	}
	END {
		if (orig != "") out = (out == "" ? orig : out " " orig)
		print out
	}
	' /etc/kernel/cmdline > "$TMP_CMD"
	if ! cmp -s "$TMP_CMD" /etc/kernel/cmdline; then
		cat "$TMP_CMD" > /etc/kernel/cmdline
	fi
	rm -f "$TMP_CMD"
fi

echo "==> Uninstall complete."
