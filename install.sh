#!/bin/sh
# Distro-independent installer for MacBook 12-inch (MacBook10,1)
# S0ix (Package C10 / SLP_S0#), automatic lid wake, & suspend-then-hibernate.
#
# Supports:
#   - Module managers : AKMS (Alpine), DKMS (Debian/Ubuntu/Fedora/Arch), or Kbuild
#   - Sleep managers  : systemd-logind/systemd-sleep, elogind
#   - Hibernation     : Existing >=RAM swap partition or automatic /swapfile.hibernate
#                       (ext4 / xfs / btrfs)
#   - Bootloaders     : grubby (Fedora/RHEL), update-grub (Debian/Ubuntu),
#                       grub-mkconfig (Alpine/Arch), grub2-mkconfig (Fedora/SUSE),
#                       /etc/kernel/cmdline (systemd-boot), initramfs-tools
#
# Run as root: sudo ./install.sh   (or: doas ./install.sh)

set -eu

MODNAME="macbook12-sleep"
CC_BIN="${CC:-cc}"

if [ "$(id -u)" -ne 0 ]; then
	echo "error: run as root (e.g. sudo ./install.sh or doas ./install.sh)" >&2
	exit 1
fi

DMI_PRODUCT=$(cat /sys/class/dmi/id/product_name 2>/dev/null || echo "unknown")
if [ "$DMI_PRODUCT" != "MacBook10,1" ] && [ "${FORCE:-0}" != "1" ]; then
	echo "error: detected product '$DMI_PRODUCT' (expected MacBook10,1); set FORCE=1 to override" >&2
	exit 1
fi

# An earlier install already put our own tokens on the kernel cmdline
PREV_INSTALL=0
[ -e /etc/modules-load.d/macbook12-sleep.conf ] && PREV_INSTALL=1

SRC_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
MODVER=$(sed -n 's/^PACKAGE_VERSION="\(.*\)"$/\1/p' "$SRC_DIR/dkms.conf")
if [ -z "$MODVER" ]; then
	echo "error: failed to read PACKAGE_VERSION from $SRC_DIR/dkms.conf" >&2
	exit 1
fi
KVER=$(uname -r)

echo "==> [1/7] Building and installing macbook12_sleep ($MODVER) for kernel $KVER"
if command -v akms >/dev/null 2>&1; then
	AKMS_SRC="/usr/src/$MODNAME"
	install -d -m 0755 "$AKMS_SRC"
	install -m 0644 "$SRC_DIR/AKMBUILD" "$AKMS_SRC/AKMBUILD"
	install -m 0644 "$SRC_DIR/Kbuild" "$AKMS_SRC/Kbuild"
	install -m 0644 "$SRC_DIR/Makefile" "$AKMS_SRC/Makefile"
	install -m 0644 "$SRC_DIR/macbook12_sleep.c" "$AKMS_SRC/macbook12_sleep.c"
	akms uninstall -k "$KVER" "$MODNAME" 2>/dev/null || true
	akms unbuild -k "$KVER" "$MODNAME/all" 2>/dev/null || true
	akms install -r -k "$KVER" "$AKMS_SRC"
elif command -v dkms >/dev/null 2>&1; then
	for old in $(dkms status -m "$MODNAME" 2>/dev/null | awk -F'[,:/ ]+' '$1 == "macbook12-sleep" { print $2 }' | sort -u); do
		[ -n "$old" ] || continue
		dkms remove -m "$MODNAME" -v "$old" --all 2>/dev/null || true
		rm -rf "/usr/src/$MODNAME-$old"
	done
	DKMS_SRC="/usr/src/$MODNAME-$MODVER"
	install -d -m 0755 "$DKMS_SRC"
	install -m 0644 "$SRC_DIR/dkms.conf" "$DKMS_SRC/dkms.conf"
	install -m 0644 "$SRC_DIR/Kbuild" "$DKMS_SRC/Kbuild"
	install -m 0644 "$SRC_DIR/Makefile" "$DKMS_SRC/Makefile"
	install -m 0644 "$SRC_DIR/macbook12_sleep.c" "$DKMS_SRC/macbook12_sleep.c"
	dkms add -m "$MODNAME" -v "$MODVER" 2>/dev/null || true
	dkms build -m "$MODNAME" -v "$MODVER" -k "$KVER"
	dkms install -m "$MODNAME" -v "$MODVER" -k "$KVER" --force
else
	if [ ! -d "/lib/modules/$KVER/build" ]; then
		echo "error: kernel headers not found at /lib/modules/$KVER/build" >&2
		echo "Install linux-headers / kernel-devel for $KVER and re-run." >&2
		exit 1
	fi
	TMP_BUILD=$(mktemp -d "${TMPDIR:-/tmp}/mb12-kbuild.XXXXXX")
	cp "$SRC_DIR/Kbuild" "$SRC_DIR/Makefile" "$SRC_DIR/macbook12_sleep.c" "$TMP_BUILD/"
	make -C "/lib/modules/$KVER/build" M="$TMP_BUILD" modules
	install -d -m 0755 "/lib/modules/$KVER/updates"
	install -m 0644 "$TMP_BUILD/macbook12_sleep.ko" "/lib/modules/$KVER/updates/macbook12_sleep.ko"
	rm -rf "$TMP_BUILD"
	depmod -a "$KVER"
fi

echo "==> [2/7] Installing module auto-load, modprobe, sysctl, and udev policies"
install -d -m 0755 /etc/modules-load.d /etc/modprobe.d /etc/sysctl.d /etc/udev/rules.d
install -m 0644 "$SRC_DIR/userspace/macbook12-sleep.modules-load" /etc/modules-load.d/macbook12-sleep.conf
install -m 0644 "$SRC_DIR/userspace/macbook12-sleep.modprobe" /etc/modprobe.d/macbook12-sleep.conf
install -m 0644 "$SRC_DIR/userspace/99-macbook12-sleep.sysctl" /etc/sysctl.d/99-macbook12-sleep.conf
install -m 0644 "$SRC_DIR/userspace/99-macbook12-sleep.rules" /etc/udev/rules.d/99-macbook12-sleep.rules

if command -v udevadm >/dev/null 2>&1; then
	udevadm control --reload >/dev/null 2>&1 || true
	udevadm trigger --subsystem-match=pci --action=change >/dev/null 2>&1 || true
fi

echo "==> Reloading macbook12_sleep kernel module"
if [ -d /sys/module/macbook12_sleep ]; then
	rmmod macbook12_sleep 2>/dev/null || true
fi
modprobe macbook12_sleep

echo "==> [3/7] Installing helpers (/usr/lib/macbook12-sleep/)"
install -d -m 0755 /usr/lib/macbook12-sleep
"$CC_BIN" -O2 -Wall -Wextra -o /usr/lib/macbook12-sleep/swap-offset "$SRC_DIR/tools/swap_offset.c"
chmod 0755 /usr/lib/macbook12-sleep/swap-offset
install -m 0755 "$SRC_DIR/userspace/setup-hibernation" /usr/lib/macbook12-sleep/setup-hibernation

echo "==> [4/7] Configuring hibernation swap & physical resume offset"
RESUME_ARG=""
OFFSET_ARG=""
if [ "${DISABLE_HIBERNATION:-0}" != "1" ]; then
	/usr/lib/macbook12-sleep/setup-hibernation
	if [ -r /etc/macbook12-sleep/hibernate.conf ]; then
		# shellcheck disable=SC1091
		. /etc/macbook12-sleep/hibernate.conf
		if [ -n "${RESUME_UUID:-}" ]; then
			RESUME_ARG="resume=UUID=$RESUME_UUID"
		elif [ -n "${RESUME_DEV:-}" ]; then
			RESUME_ARG="resume=$RESUME_DEV"
		fi
		if [ -n "${RESUME_OFFSET:-}" ]; then
			OFFSET_ARG="resume_offset=$RESUME_OFFSET"
		fi

		# An active swap cannot hold a hibernation image signature, so writing
		# /sys/power/resume (which triggers software_resume()) is safe here.
		if [ "${HIBERNATE_ENABLED:-0}" = "1" ] && [ -n "${SWAP_PATH:-}" ] && \
		   awk -v f="$SWAP_PATH" 'NR > 1 && $1 == f { found=1 } END { exit !found }' /proc/swaps 2>/dev/null; then
			want_off="${RESUME_OFFSET:-0}"
			[ -z "$want_off" ] && want_off=0
			cur_off=$(cat /sys/power/resume_offset 2>/dev/null || echo "")
			cur_dev=$(cat /sys/power/resume 2>/dev/null || echo "")
			if [ -w /sys/power/resume_offset ] && [ "$cur_off" != "$want_off" ]; then
				printf '%s\n' "$want_off" > /sys/power/resume_offset 2>/dev/null || true
			fi
			if [ -n "${RESUME_MAJMIN:-}" ] && [ -w /sys/power/resume ] && \
			   { [ "$cur_dev" != "$RESUME_MAJMIN" ] || [ "$cur_off" != "$want_off" ]; }; then
				printf '%s\n' "$RESUME_MAJMIN" > /sys/power/resume 2>/dev/null || true
			fi
		fi
	fi
fi

if [ ! -e /etc/macbook12-sleep/hook.local ]; then
	for clamshell in /home/*/.local/bin/clamshell; do
		if [ -x "$clamshell" ]; then
			install -d -m 0755 /etc/macbook12-sleep
			install -m 0755 "$SRC_DIR/userspace/hook.local.sway-clamshell" /etc/macbook12-sleep/hook.local
			break
		fi
	done
fi

echo "==> [5/7] Installing sleep-then-hibernate configuration and sleep hooks"
if [ -d /run/systemd/system ] || [ -d /etc/systemd ]; then
	install -d -m 0755 /etc/systemd/sleep.conf.d /etc/systemd/logind.conf.d
	install -m 0644 "$SRC_DIR/userspace/10-macbook12-sleep.conf" /etc/systemd/sleep.conf.d/10-macbook12-sleep.conf
	install -m 0644 "$SRC_DIR/userspace/10-macbook12-lid.conf" /etc/systemd/logind.conf.d/10-macbook12-lid.conf

	if [ -d /usr/lib/systemd/system-sleep ] || [ ! -d /lib/systemd/system-sleep ]; then
		SYSD_SLEEP_DIR="/usr/lib/systemd/system-sleep"
	else
		SYSD_SLEEP_DIR="/lib/systemd/system-sleep"
	fi
	install -d -m 0755 "$SYSD_SLEEP_DIR"
	install -m 0755 "$SRC_DIR/userspace/macbook12-sleep.hook" "$SYSD_SLEEP_DIR/macbook12-sleep"

	if [ -d /run/systemd/system ] && command -v systemctl >/dev/null 2>&1; then
		systemctl kill -s HUP systemd-logind.service 2>/dev/null || true
	fi
fi

if [ -d /etc/elogind ] || [ -d /usr/libexec/elogind ] || [ -d /lib/elogind ] || [ -d /usr/lib/elogind ]; then
	install -d -m 0755 /etc/elogind/sleep.conf.d /etc/elogind/logind.conf.d
	install -m 0644 "$SRC_DIR/userspace/10-macbook12-sleep.conf" /etc/elogind/sleep.conf.d/10-macbook12-sleep.conf
	install -m 0644 "$SRC_DIR/userspace/10-macbook12-lid.conf" /etc/elogind/logind.conf.d/10-macbook12-lid.conf

	if [ -d /usr/libexec/elogind ]; then
		ELOGIND_SLEEP_DIR="/usr/libexec/elogind/system-sleep"
	elif [ -d /lib/elogind ]; then
		ELOGIND_SLEEP_DIR="/lib/elogind/system-sleep"
	else
		ELOGIND_SLEEP_DIR="/usr/lib/elogind/system-sleep"
	fi
	install -d -m 0755 "$ELOGIND_SLEEP_DIR"
	install -m 0755 "$SRC_DIR/userspace/macbook12-sleep.hook" "$ELOGIND_SLEEP_DIR/macbook12-sleep"

	if [ ! -d /run/systemd/system ] && command -v rc-service >/dev/null 2>&1 && \
	   rc-service -q elogind status 2>/dev/null; then
		rc-service elogind reload || true
	fi
fi

echo "==> [6/7] Removing legacy boot services and applying live power settings"
if [ -d /run/systemd/system ] && command -v systemctl >/dev/null 2>&1; then
	systemctl disable --now macbook12-sleep.service 2>/dev/null || true
	rm -f /etc/systemd/system/macbook12-sleep.service
	systemctl daemon-reload 2>/dev/null || true
else
	rm -f /etc/systemd/system/macbook12-sleep.service
fi
if [ -e /etc/init.d/macbook12-sleep ]; then
	if command -v rc-update >/dev/null 2>&1; then
		rc-update del macbook12-sleep boot >/dev/null 2>&1 || true
	fi
	rm -f /etc/init.d/macbook12-sleep
fi
rm -f /usr/lib/macbook12-sleep/apply-power

if [ -w /sys/power/mem_sleep ]; then
	printf 's2idle\n' > /sys/power/mem_sleep 2>/dev/null || true
fi
if command -v sysctl >/dev/null 2>&1; then
	sysctl -p /etc/sysctl.d/99-macbook12-sleep.conf >/dev/null 2>&1 || true
fi
if [ -w /sys/module/snd_hda_intel/parameters/power_save ]; then
	printf '1\n' > /sys/module/snd_hda_intel/parameters/power_save 2>/dev/null || true
fi
if [ -w /sys/module/snd_hda_intel/parameters/power_save_controller ]; then
	printf 'Y\n' > /sys/module/snd_hda_intel/parameters/power_save_controller 2>/dev/null || true
fi

echo "==> [7/7] Updating bootloader & initramfs resume parameters"
if [ ! -e /etc/macbook12-sleep/cmdline.orig ]; then
	install -d -m 0755 /etc/macbook12-sleep
	ORIG_CMDLINE=""
	if [ "$PREV_INSTALL" -eq 1 ]; then
		: # existing tokens were written by us, nothing to restore
	elif [ -f /etc/default/grub ]; then
		TARGET_KEY="GRUB_CMDLINE_LINUX_DEFAULT"
		if ! grep -q '^GRUB_CMDLINE_LINUX_DEFAULT="' /etc/default/grub && \
		   grep -q '^GRUB_CMDLINE_LINUX="' /etc/default/grub; then
			TARGET_KEY="GRUB_CMDLINE_LINUX"
		fi
		ORIG_CMDLINE=$(awk -v key="$TARGET_KEY" '
		index($0, key "=\"") == 1 {
			line = substr($0, length(key) + 3)
			sub(/"[[:space:]]*$/, "", line)
			n = split(line, toks, /[[:space:]]+/)
			out = ""
			for (i = 1; i <= n; i++) {
				if (toks[i] ~ /^mem_sleep_default=/ || toks[i] ~ /^resume=/ || toks[i] ~ /^resume_offset=/) {
					out = (out == "" ? toks[i] : out " " toks[i])
				}
			}
			print out
			exit
		}
		' /etc/default/grub)
	elif [ -f /etc/kernel/cmdline ]; then
		ORIG_CMDLINE=$(awk '
		{
			for (i = 1; i <= NF; i++) {
				if ($i ~ /^mem_sleep_default=/ || $i ~ /^resume=/ || $i ~ /^resume_offset=/) {
					out = (out == "" ? $i : out " " $i)
				}
			}
		}
		END { if (out != "") print out }
		' /etc/kernel/cmdline)
	fi
	printf '%s\n' "$ORIG_CMDLINE" > /etc/macbook12-sleep/cmdline.orig
fi

BOOT_ARGS="mem_sleep_default=s2idle"
[ -n "$RESUME_ARG" ] && BOOT_ARGS="$BOOT_ARGS $RESUME_ARG"
[ -n "$OFFSET_ARG" ] && BOOT_ARGS="$BOOT_ARGS $OFFSET_ARG"

# Debian/Ubuntu initramfs-tools support
if [ -d /etc/initramfs-tools/conf.d ] && [ -n "$RESUME_ARG" ]; then
	{
		printf 'RESUME=%s\n' "${RESUME_ARG#resume=}"
		if [ -n "$OFFSET_ARG" ]; then
			printf 'RESUME_OFFSET=%s\n' "${OFFSET_ARG#resume_offset=}"
		fi
	} > /etc/initramfs-tools/conf.d/macbook12-sleep-resume
	if command -v update-initramfs >/dev/null 2>&1; then
		update-initramfs -u || true
	fi
fi

# Fedora/RHEL/openSUSE dracut resume module support
if [ -d /etc/dracut.conf.d ] && command -v dracut >/dev/null 2>&1 && [ -n "$RESUME_ARG" ]; then
	if [ ! -f /etc/dracut.conf.d/99-macbook12-sleep.conf ]; then
		printf 'add_dracutmodules+=" resume "\n' > /etc/dracut.conf.d/99-macbook12-sleep.conf
		dracut -f || true
	fi
fi

GRUBBY_UPDATED=0
if command -v grubby >/dev/null 2>&1 && [ -d /boot/loader/entries ]; then
	grubby --update-kernel=ALL --remove-args="mem_sleep_default resume resume_offset" >/dev/null 2>&1 || true
	if grubby --update-kernel=ALL --args="$BOOT_ARGS" >/dev/null 2>&1; then
		GRUBBY_UPDATED=1
		echo "Updated BLS boot entries via grubby: $BOOT_ARGS"
	fi
fi

if [ -f /etc/default/grub ]; then
	TMP_GRUB=$(mktemp "${TMPDIR:-/tmp}/grub.XXXXXX")
	TARGET_KEY="GRUB_CMDLINE_LINUX_DEFAULT"
	if ! grep -q '^GRUB_CMDLINE_LINUX_DEFAULT="' /etc/default/grub && \
	   grep -q '^GRUB_CMDLINE_LINUX="' /etc/default/grub; then
		TARGET_KEY="GRUB_CMDLINE_LINUX"
	fi

	awk -v key="$TARGET_KEY" -v r_arg="$RESUME_ARG" -v o_arg="$OFFSET_ARG" '
	BEGIN { found = 0 }
	index($0, key "=\"") == 1 {
		found = 1
		line = substr($0, length(key) + 3)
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
		out = (out == "" ? "mem_sleep_default=s2idle" : out " mem_sleep_default=s2idle")
		if (r_arg != "") out = out " " r_arg
		if (o_arg != "") out = out " " o_arg
		print key "=\"" out "\""
		next
	}
	{ print }
	END {
		if (!found) {
			out = "mem_sleep_default=s2idle"
			if (r_arg != "") out = out " " r_arg
			if (o_arg != "") out = out " " o_arg
			print key "=\"" out "\""
		}
	}
	' /etc/default/grub > "$TMP_GRUB"

	if ! cmp -s "$TMP_GRUB" /etc/default/grub; then
		cat "$TMP_GRUB" > /etc/default/grub
		echo "Updated /etc/default/grub with: $BOOT_ARGS"
	fi
	rm -f "$TMP_GRUB"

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

if [ -f /etc/kernel/cmdline ]; then
	TMP_CMD=$(mktemp "${TMPDIR:-/tmp}/cmdline.XXXXXX")
	awk -v add="$BOOT_ARGS" '
	{
		for (i = 1; i <= NF; i++) {
			if ($i ~ /^mem_sleep_default=/ || $i ~ /^resume=/ || $i ~ /^resume_offset=/) continue
			out = (out == "" ? $i : out " " $i)
		}
	}
	END {
		if (add != "") out = (out == "" ? add : out " " add)
		print out
	}
	' /etc/kernel/cmdline > "$TMP_CMD"
	if ! cmp -s "$TMP_CMD" /etc/kernel/cmdline; then
		cat "$TMP_CMD" > /etc/kernel/cmdline
		echo "Updated /etc/kernel/cmdline with: $BOOT_ARGS"
	fi
	rm -f "$TMP_CMD"
fi

echo ""
echo "==> Installation complete (no sleep triggered). Current status:"
"$SRC_DIR/status.sh"
