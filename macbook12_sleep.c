// SPDX-License-Identifier: GPL-2.0
/*
 * macbook12_sleep.c - S0ix suspend and platform power driver for MacBook10,1.
 *
 * Vetoes ACPI S3 transitions, keeps the Apple NVMe and RP01 out of D3 so
 * ASPM L1.2 persists, marks EC GPE 0x07 for lid-open wake, powers down the
 * unused FaceTime HD camera (CMRA.CMPE), puts unbound Broadcom Wi-Fi
 * (D3hot) and Bluetooth (BLTH.BTLP) into low power across s2idle, filters
 * spurious wake sources, and exports Package C8-C10 and PCH SLP_S0#
 * telemetry via sysfs.
 *
 * See NOTES.md for the underlying ACPI/EFI analysis.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/pci.h>
#include <linux/pci_regs.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/pm_wakeup.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/version.h>
#include <asm/msr.h>
#include <asm/msr-index.h>

#define PCI_DEVICE_ID_APPLE_NVME_S1X	0x2001
#define PCI_DEVICE_ID_APPLE_NVME_S3X	0x2003
#define PCI_DEVICE_ID_APPLE_NVME_ANS2	0x2005
#define PCI_DEVICE_ID_BCM_FACETIMEHD	0x1570
#define PCI_DEVICE_ID_BCM_4350_WIFI	0x43a3
#define PCI_DEVICE_ID_BCM_43602_WIFI	0x43ba

#define ACPI_PATH_LID0			"\\_SB.LID0"
#define ACPI_PATH_LID0_LID		"\\_SB.LID0._LID"
#define ACPI_PATH_LID0_PSW		"\\_SB.LID0._PSW"
#define ACPI_PATH_SPIT			"\\_SB.PCI0.SPI1.SPIT"
#define ACPI_PATH_EC_GPE		"\\_SB.PCI0.LPCB.EC._GPE"
#define ACPI_PATH_EC_WAKE		"\\_SB.PCI0.LPCB.EC.WAKE"
#define ACPI_PATH_CMRA_CMPE		"\\_SB.PCI0.RP10.CMRA.CMPE"
#define ACPI_PATH_BLTH_BTLP		"\\_SB.PCI0.URT0.BLTH.BTLP"
#define APPLE_DEFAULT_EC_GPE		0x07

/* Intel Sunrise Point-LP PMC (00:1f.2) PWRMBASE + 0x13c (100 us per tick) */
#define PCI_DEVICE_ID_INTEL_SPT_LP_PMC	0x9d21
#define SPT_PMC_PWRMBASE_OFFSET		0x48
#define SPT_PMC_SLP_S0_RES_OFFSET	0x13c
#define SPT_PMC_SLP_S0_STEP_US		100ULL

static inline int mb12_rdmsr64(u32 msr, u64 *val)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
	return rdmsrq_safe(msr, val);
#else
	return rdmsrl_safe(msr, val);
#endif
}

static bool force;
module_param(force, bool, 0444);
MODULE_PARM_DESC(force, "Load even if DMI product name does not match MacBook10,1");

static bool block_s3 = true;
module_param(block_s3, bool, 0644);
MODULE_PARM_DESC(block_s3, "Veto fatal ACPI S3 (deep) suspend entries (default: Y)");

static bool quiesce_pci_wake = true;
module_param(quiesce_pci_wake, bool, 0644);
MODULE_PARM_DESC(quiesce_pci_wake, "Disable spurious PCI/xHCI/Wi-Fi wake sources (default: Y)");

static bool lid_wake = true;
module_param(lid_wake, bool, 0444);
MODULE_PARM_DESC(lid_wake, "Arm Apple SMC/EC runtime GPE 0x07 for automatic lid-open wake in s2idle (default: Y)");

static bool kbd_wake_open = true;
module_param(kbd_wake_open, bool, 0644);
MODULE_PARM_DESC(kbd_wake_open, "Allow Apple SPI keyboard/trackpad wake when lid is open (default: Y)");

static bool kbd_wake_closed;
module_param(kbd_wake_closed, bool, 0644);
MODULE_PARM_DESC(kbd_wake_closed, "Allow Apple SPI keyboard/trackpad wake when lid is closed (default: N)");

static bool camera_power_save = true;
module_param(camera_power_save, bool, 0444);
MODULE_PARM_DESC(camera_power_save, "Power down unused FaceTime HD camera (CMRA.CMPE(0)) to unblock Package C10 (default: Y)");

static bool wifi_s0ix_d3 = true;
module_param(wifi_s0ix_d3, bool, 0644);
MODULE_PARM_DESC(wifi_s0ix_d3, "Transition unbound Broadcom Wi-Fi & RP09 into D3hot/L23 across s2idle (default: Y)");

static bool bt_s0ix_lp = true;
module_param(bt_s0ix_lp, bool, 0644);
MODULE_PARM_DESC(bt_s0ix_lp, "Assert Broadcom Bluetooth low-power GPIO (BLTH.BTLP) across s2idle (default: Y)");

static bool restore_d3_on_unload;
module_param(restore_d3_on_unload, bool, 0644);
MODULE_PARM_DESC(restore_d3_on_unload, "Restore original NVMe/RP01 D3 flags on rmmod (default: N)");

struct pci_bdf {
	u16 domain;
	u8 bus;
	u8 devfn;
	const char *label;
};

static const struct pci_bdf spurious_wake_bdfs[] = {
	{ 0x0000, 0x00, PCI_DEVFN(0x14, 0), "XHC1 (USB-C xHCI)" },
	{ 0x0000, 0x00, PCI_DEVFN(0x1c, 0), "RP01 (NVMe Root Port)" },
	{ 0x0000, 0x00, PCI_DEVFN(0x1d, 0), "RP09 (Wi-Fi Root Port)" },
	{ 0x0000, 0x02, PCI_DEVFN(0x00, 0), "ARPT (Broadcom Wi-Fi)" },
	{ 0x0000, 0x00, PCI_DEVFN(0x1d, 1), "RP10 (Camera Root Port)" },
	{ 0x0000, 0x03, PCI_DEVFN(0x00, 0), "CMRA (FaceTime HD)" },
};

static const u16 apple_nvme_devids[] = {
	PCI_DEVICE_ID_APPLE_NVME_S1X,
	PCI_DEVICE_ID_APPLE_NVME_S3X,
	PCI_DEVICE_ID_APPLE_NVME_ANS2,
};

struct saved_pci_d3 {
	bool captured;
	u16 domain;
	u8 bus;
	u8 devfn;
	pci_dev_flags_t orig_dev_flags;
	bool orig_no_d3cold;
	bool orig_d3cold_allowed;
	bool orig_bridge_d3;
};

struct s0ix_snapshot {
	bool valid;
	u64 boottime_ns;
	u64 tsc;
	u64 pc8;
	u64 pc9;
	u64 pc10;
	u32 slp_s0_ticks;
	bool slp_s0_valid;
};

static struct saved_pci_d3 saved_nvme;
static struct saved_pci_d3 saved_root_port;
static struct s0ix_snapshot pre_s0ix;

static void __iomem *slp_s0_mmio;

static unsigned int s3_blocked_count;
static unsigned int suspend_count;
static unsigned int hibernate_count;
static unsigned int lid_reopen_aborts;
static u64 suspend_enter_ns;
static u64 last_sleep_ms;
static u64 last_s0ix_window_us;
static u64 last_slp_s0_us;
static u32 last_pc8_permille;
static u32 last_pc9_permille;
static u32 last_pc10_permille;
static u32 last_slp_s0_permille;
static int last_pre_wake_reason = -1;
static int last_post_wake_reason = -1;
static int last_lid_open = -1;
static int ec_gpe_num = -1;
static bool ec_gpe_wake_armed;
static bool suspend_started_lid_closed;
static bool camera_powered_off;
static bool wifi_forced_d3;
static bool bt_lp_asserted;
static const char *matched_model = "unknown";

static struct kobject *mb12_kobj;
static struct platform_device *mb12_pdev;

static const struct dmi_system_id mb12_dmi_table[] = {
	{
		.ident = "MacBook10,1",
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Apple Inc."),
			DMI_MATCH(DMI_PRODUCT_NAME, "MacBook10,1"),
		},
	},
	{ }
};
MODULE_DEVICE_TABLE(dmi, mb12_dmi_table);

static int eval_acpi_int_arg(const char *path, u64 val)
{
	union acpi_object arg = {
		.integer = {
			.type = ACPI_TYPE_INTEGER,
			.value = val,
		},
	};
	struct acpi_object_list args = {
		.count = 1,
		.pointer = &arg,
	};
	acpi_status status;

	status = acpi_evaluate_object(NULL, (acpi_string)path, &args, NULL);
	if (ACPI_FAILURE(status)) {
		pr_warn("failed to evaluate %s(%llu): %s\n",
			path, val, acpi_format_exception(status));
		return -EIO;
	}
	return 0;
}

static void lock_one_pci_d3(struct pci_dev *pdev, struct saved_pci_d3 *slot,
			    bool is_bridge, bool log_once)
{
	bool already_locked;

	if (!pdev)
		return;

	if (!slot->captured) {
		slot->captured = true;
		slot->domain = pci_domain_nr(pdev->bus);
		slot->bus = pdev->bus->number;
		slot->devfn = pdev->devfn;
		slot->orig_dev_flags = pdev->dev_flags;
		slot->orig_no_d3cold = pdev->no_d3cold;
		slot->orig_d3cold_allowed = pdev->d3cold_allowed;
		slot->orig_bridge_d3 = pdev->bridge_d3;
	}

	already_locked = (pdev->dev_flags & PCI_DEV_FLAGS_NO_D3) &&
			 !pdev->d3cold_allowed &&
			 pdev->no_d3cold &&
			 (!is_bridge || !pdev->bridge_d3);

	pci_d3cold_disable(pdev);
	pdev->d3cold_allowed = false;
	if (is_bridge)
		pdev->bridge_d3 = false;
	pdev->dev_flags |= PCI_DEV_FLAGS_NO_D3;

	if (log_once || !already_locked)
		pci_info(pdev, "locked in D0\n");
}

static void restore_one_pci_d3(const struct saved_pci_d3 *slot, bool is_bridge)
{
	struct pci_dev *pdev;

	if (!slot->captured)
		return;

	pdev = pci_get_domain_bus_and_slot(slot->domain, slot->bus, slot->devfn);
	if (!pdev)
		return;

	if (!(slot->orig_dev_flags & PCI_DEV_FLAGS_NO_D3))
		pdev->dev_flags &= ~PCI_DEV_FLAGS_NO_D3;
	if (!slot->orig_no_d3cold)
		pci_d3cold_enable(pdev);
	pdev->d3cold_allowed = slot->orig_d3cold_allowed;
	if (is_bridge)
		pdev->bridge_d3 = slot->orig_bridge_d3;

	pci_info(pdev, "restored original D3 flags\n");
	pci_dev_put(pdev);
}

static int lock_apple_nvme_hierarchy(bool verbose)
{
	struct pci_dev *pdev = NULL;
	int locked = 0;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(apple_nvme_devids); i++) {
		while ((pdev = pci_get_device(PCI_VENDOR_ID_APPLE,
					      apple_nvme_devids[i], pdev))) {
			struct pci_dev *rp = pcie_find_root_port(pdev);

			if (!rp)
				rp = pci_upstream_bridge(pdev);

			lock_one_pci_d3(pdev, &saved_nvme, false, verbose);
			if (rp) {
				lock_one_pci_d3(rp, &saved_root_port, true, verbose);
				if (quiesce_pci_wake && device_can_wakeup(&rp->dev))
					device_set_wakeup_enable(&rp->dev, false);
			}
			locked++;
		}
	}

	return locked;
}

static void power_off_unused_camera(void)
{
	struct pci_dev *rp10;
	struct pci_dev *cmra;

	if (!camera_power_save || camera_powered_off)
		return;

	rp10 = pci_get_domain_bus_and_slot(0x0000, 0x00, PCI_DEVFN(0x1d, 1));
	if (!rp10)
		return;

	cmra = pci_get_domain_bus_and_slot(0x0000, 0x03, PCI_DEVFN(0x00, 0));
	if (!cmra) {
		pci_dev_put(rp10);
		return;
	}

	if (cmra->vendor != PCI_VENDOR_ID_BROADCOM ||
	    cmra->device != PCI_DEVICE_ID_BCM_FACETIMEHD) {
		pci_dev_put(cmra);
		pci_dev_put(rp10);
		return;
	}

	if (cmra->driver) {
		pci_info(cmra, "driver bound; leaving FaceTime HD camera powered\n");
		pci_dev_put(cmra);
		pci_dev_put(rp10);
		return;
	}

	pm_runtime_get_sync(&rp10->dev);

	/*
	 * Remove the unused driverless 03:00.0 PCI device while still in D0,
	 * then invoke Apple's S0ix-aware CMRA.CMPE(0) method, which negotiates
	 * RP10 L2/L3 Ready, puts RP10 into D3hot, and cuts camera 3.3V power
	 * rail GPIO 0x02000010 so RP10 no longer blocks Package C10 / SLP_S0#.
	 */
	pci_stop_and_remove_bus_device_locked(cmra);
	pci_dev_put(cmra);

	if (eval_acpi_int_arg(ACPI_PATH_CMRA_CMPE, 0) == 0) {
		camera_powered_off = true;
		rp10->bridge_d3 = true;
		pr_info("powered down unused FaceTime HD camera (CMRA.CMPE(0), RP10 L23/D3) to unblock Package C10\n");
	}

	pm_runtime_put_sync(&rp10->dev);
	pci_dev_put(rp10);
}

static void restore_unused_camera(void)
{
	struct pci_dev *rp10;

	if (!camera_powered_off)
		return;

	rp10 = pci_get_domain_bus_and_slot(0x0000, 0x00, PCI_DEVFN(0x1d, 1));
	if (!rp10)
		return;

	pm_runtime_get_sync(&rp10->dev);
	pci_set_power_state(rp10, PCI_D0);

	if (eval_acpi_int_arg(ACPI_PATH_CMRA_CMPE, 1) == 0) {
		camera_powered_off = false;
		if (rp10->subordinate) {
			pci_lock_rescan_remove();
			pci_rescan_bus(rp10->subordinate);
			pci_unlock_rescan_remove();
		}
		pr_info("restored FaceTime HD camera power (CMRA.CMPE(1)) and rescanned RP10\n");
	}

	pm_runtime_put(&rp10->dev);
	pci_dev_put(rp10);
}

static bool is_apple_bcm_wifi(const struct pci_dev *pdev)
{
	return pdev &&
	       pdev->vendor == PCI_VENDOR_ID_BROADCOM &&
	       (pdev->device == PCI_DEVICE_ID_BCM_4350_WIFI ||
		pdev->device == PCI_DEVICE_ID_BCM_43602_WIFI);
}

static bool ensure_wifi_bars_programmed(struct pci_dev *arpt)
{
	u16 vid = 0;
	int i;

	if (!is_apple_bcm_wifi(arpt))
		return false;

	pci_read_config_word(arpt, PCI_VENDOR_ID, &vid);
	if (vid != PCI_VENDOR_ID_BROADCOM) {
		pr_warn("02:00.0 unreadable during BAR check (vid=0x%04x)\n", vid);
		return false;
	}

	for (i = 0; i < PCI_STD_NUM_BARS; i++) {
		unsigned long flags = pci_resource_flags(arpt, i);
		bool is_64 = !!(flags & IORESOURCE_MEM_64) &&
			     (i + 1 < PCI_STD_NUM_BARS);
		pci_bus_addr_t bus_addr;
		u32 reg, bar_lo = 0, bar_hi = 0;
		u32 want_lo, want_hi;

		if (pci_resource_len(arpt, i) == 0 ||
		    pci_resource_start(arpt, i) == 0 ||
		    (flags & IORESOURCE_IO))
			continue;

		reg = PCI_BASE_ADDRESS_0 + i * 4;
		bus_addr = pci_bus_address(arpt, i);
		want_lo = lower_32_bits(bus_addr) & (u32)PCI_BASE_ADDRESS_MEM_MASK;
		want_hi = is_64 ? upper_32_bits(bus_addr) : 0;

		pci_read_config_dword(arpt, reg, &bar_lo);
		if (is_64)
			pci_read_config_dword(arpt, reg + 4, &bar_hi);

		if ((bar_lo & (u32)PCI_BASE_ADDRESS_MEM_MASK) != want_lo ||
		    (is_64 && bar_hi != want_hi)) {
			u32 check_lo = 0, check_hi = 0;

			pci_write_config_dword(arpt, reg,
					       want_lo |
					       (bar_lo & ~(u32)PCI_BASE_ADDRESS_MEM_MASK));
			if (is_64)
				pci_write_config_dword(arpt, reg + 4, want_hi);

			pci_read_config_dword(arpt, reg, &check_lo);
			if (is_64)
				pci_read_config_dword(arpt, reg + 4, &check_hi);

			if ((check_lo & (u32)PCI_BASE_ADDRESS_MEM_MASK) != want_lo ||
			    (is_64 && check_hi != want_hi)) {
				pci_warn(arpt,
					 "BAR%d reprogram mismatch: got 0x%08x_%08x, expected 0x%08x_%08x\n",
					 i, check_hi, check_lo, want_hi, want_lo);
			} else {
				pci_info(arpt,
					 "reprogrammed BAR%d to 0x%08x_%08x (was 0x%08x_%08x)\n",
					 i, check_hi, check_lo, bar_hi, bar_lo);
			}
		}

		if (is_64)
			i++;
	}

	return true;
}

static void verify_unbound_wifi_bars(void)
{
	struct pci_dev *arpt;

	arpt = pci_get_domain_bus_and_slot(0x0000, 0x02, PCI_DEVFN(0x00, 0));
	if (!arpt)
		return;

	if (is_apple_bcm_wifi(arpt) && !arpt->driver) {
		pci_set_power_state(arpt, PCI_D0);
		ensure_wifi_bars_programmed(arpt);
	}
	pci_dev_put(arpt);
}

static void quiesce_unbound_wifi_for_s2idle(void)
{
	struct pci_dev *arpt;
	struct pci_dev *rp09;

	wifi_forced_d3 = false;
	if (!wifi_s0ix_d3)
		return;

	arpt = pci_get_domain_bus_and_slot(0x0000, 0x02, PCI_DEVFN(0x00, 0));
	rp09 = pci_get_domain_bus_and_slot(0x0000, 0x00, PCI_DEVFN(0x1d, 0));

	if (is_apple_bcm_wifi(arpt) && !arpt->driver &&
	    ensure_wifi_bars_programmed(arpt)) {
		pci_save_state(arpt);
		pci_set_power_state(arpt, PCI_D3hot);
		wifi_forced_d3 = true;
	}

	if (rp09)
		rp09->bridge_d3 = true;

	if (arpt)
		pci_dev_put(arpt);
	if (rp09)
		pci_dev_put(rp09);
}

static void restore_unbound_wifi_after_s2idle(void)
{
	struct pci_dev *arpt;

	if (!wifi_forced_d3)
		return;

	arpt = pci_get_domain_bus_and_slot(0x0000, 0x02, PCI_DEVFN(0x00, 0));
	if (is_apple_bcm_wifi(arpt)) {
		pci_set_power_state(arpt, PCI_D0);
		if (arpt->state_saved)
			pci_restore_state(arpt);
		ensure_wifi_bars_programmed(arpt);
	}
	if (arpt)
		pci_dev_put(arpt);
	wifi_forced_d3 = false;
}

static void set_bt_s0ix_low_power(bool enable)
{
	if (enable) {
		if (!bt_s0ix_lp || bt_lp_asserted)
			return;
		if (eval_acpi_int_arg(ACPI_PATH_BLTH_BTLP, 1) == 0)
			bt_lp_asserted = true;
	} else {
		if (!bt_lp_asserted)
			return;
		eval_acpi_int_arg(ACPI_PATH_BLTH_BTLP, 0);
		bt_lp_asserted = false;
	}
}

static void take_s0ix_snapshot(struct s0ix_snapshot *snap)
{
	memset(snap, 0, sizeof(*snap));
	snap->boottime_ns = ktime_get_boottime_ns();

	if (mb12_rdmsr64(MSR_IA32_TSC, &snap->tsc) != 0)
		return;

	mb12_rdmsr64(MSR_PKG_C8_RESIDENCY, &snap->pc8);
	mb12_rdmsr64(MSR_PKG_C9_RESIDENCY, &snap->pc9);
	mb12_rdmsr64(MSR_PKG_C10_RESIDENCY, &snap->pc10);

	if (slp_s0_mmio) {
		snap->slp_s0_ticks = readl(slp_s0_mmio);
		snap->slp_s0_valid = true;
	}
	snap->valid = true;
}

static u32 calc_permille(u64 num, u64 den)
{
	u64 pm;

	if (!den || num == 0)
		return 0;
	pm = div64_u64(num * 1000ULL, den);
	return pm > 1000ULL ? 1000U : (u32)pm;
}

static void record_s0ix_residency(const struct s0ix_snapshot *pre,
				  const struct s0ix_snapshot *post)
{
	u64 dtsc;
	u64 win_us;

	if (!pre->valid || !post->valid || post->tsc <= pre->tsc)
		return;

	dtsc = post->tsc - pre->tsc;
	win_us = (post->boottime_ns > pre->boottime_ns) ?
		 div64_u64(post->boottime_ns - pre->boottime_ns, 1000ULL) : 0;
	last_s0ix_window_us = win_us;

	last_pc8_permille = calc_permille(post->pc8 - pre->pc8, dtsc);
	last_pc9_permille = calc_permille(post->pc9 - pre->pc9, dtsc);
	last_pc10_permille = calc_permille(post->pc10 - pre->pc10, dtsc);

	if (pre->slp_s0_valid && post->slp_s0_valid) {
		u32 dticks = post->slp_s0_ticks - pre->slp_s0_ticks;

		last_slp_s0_us = (u64)dticks * SPT_PMC_SLP_S0_STEP_US;
		last_slp_s0_permille = calc_permille(last_slp_s0_us, win_us);
	}
}

static void apply_spurious_pci_wake_policy(bool verbose)
{
	size_t i;

	if (!quiesce_pci_wake)
		return;

	for (i = 0; i < ARRAY_SIZE(spurious_wake_bdfs); i++) {
		const struct pci_bdf *entry = &spurious_wake_bdfs[i];
		struct pci_dev *pdev;

		pdev = pci_get_domain_bus_and_slot(entry->domain, entry->bus,
						   entry->devfn);
		if (!pdev)
			continue;

		if (device_can_wakeup(&pdev->dev) && device_may_wakeup(&pdev->dev)) {
			device_set_wakeup_enable(&pdev->dev, false);
			if (verbose)
				pci_info(pdev, "disabled spurious wakeup on %s\n",
					 entry->label);
		}
		pci_dev_put(pdev);
	}
}

static struct device *find_acpi_physical_dev(const char *path)
{
	struct acpi_device *adev;
	acpi_handle handle;
	acpi_status status;

	status = acpi_get_handle(NULL, (acpi_string)path, &handle);
	if (ACPI_FAILURE(status))
		return NULL;

	adev = acpi_fetch_acpi_dev(handle);
	if (!adev)
		return NULL;

	return acpi_get_first_physical_node(adev);
}

static int read_acpi_int(const char *path, int *out)
{
	unsigned long long val = 0;
	acpi_status status;

	status = acpi_evaluate_integer(NULL, (acpi_string)path, NULL, &val);
	if (ACPI_FAILURE(status))
		return -ENODEV;

	*out = (int)val;
	return 0;
}

static void __init arm_ec_gpe_wake(void)
{
	int gpe = APPLE_DEFAULT_EC_GPE;
	acpi_status status;

	if (read_acpi_int(ACPI_PATH_EC_GPE, &gpe) != 0 || gpe < 0)
		gpe = APPLE_DEFAULT_EC_GPE;
	ec_gpe_num = gpe;

	if (!lid_wake) {
		ec_gpe_wake_armed = false;
		return;
	}

	status = acpi_mark_gpe_for_wake(NULL, (u32)gpe);
	ec_gpe_wake_armed = ACPI_SUCCESS(status);

	if (ACPI_FAILURE(status)) {
		pr_warn("failed to mark EC GPE 0x%02x for wake (%s)\n",
			gpe, acpi_format_exception(status));
	} else {
		pr_info("marked EC runtime GPE 0x%02x for automatic lid-open wake in s2idle\n",
			gpe);
	}
}

static void arm_smc_lid_wake(void)
{
	struct device *lid_dev;

	lid_dev = find_acpi_physical_dev(ACPI_PATH_LID0);
	if (lid_dev && device_can_wakeup(lid_dev))
		device_set_wakeup_enable(lid_dev, lid_wake);

	/* Evaluate \_SB.LID0._PSW(1) -> sets \_SB.PCI0.LPCB.EC.EWLO = 1 */
	eval_acpi_int_arg(ACPI_PATH_LID0_PSW, lid_wake ? 1 : 0);
}

static void configure_spit_wake(bool lid_is_open)
{
	struct device *spit_dev;
	bool allow_wake;

	spit_dev = find_acpi_physical_dev(ACPI_PATH_SPIT);
	if (!spit_dev || !device_can_wakeup(spit_dev))
		return;

	allow_wake = lid_is_open ? kbd_wake_open : kbd_wake_closed;
	device_set_wakeup_enable(spit_dev, allow_wake);
}

static int mb12_prepare(struct device *dev)
{
	/* pm_suspend_target_state is only valid from .prepare onwards */
	if (block_s3 &&
	    (pm_suspend_target_state == PM_SUSPEND_MEM ||
	     pm_suspend_target_state == PM_SUSPEND_STANDBY)) {
		s3_blocked_count++;
		pr_err("blocked fatal firmware sleep state %d (ACPI S3/deep crashes %s; use s2idle/freeze)\n",
		       (__force int)pm_suspend_target_state, matched_model);
		return -EOPNOTSUPP;
	}

	return 0;
}

static int mb12_suspend_late(struct device *dev)
{
	int lid_now = 1;

	if (lid_wake && suspend_started_lid_closed &&
	    read_acpi_int(ACPI_PATH_LID0_LID, &lid_now) == 0 &&
	    lid_now != 0) {
		lid_reopen_aborts++;
		pr_info("lid reopened during suspend transition; aborting s2idle\n");
		return -EBUSY;
	}

	quiesce_unbound_wifi_for_s2idle();
	set_bt_s0ix_low_power(true);
	take_s0ix_snapshot(&pre_s0ix);

	return 0;
}

static int mb12_resume_early(struct device *dev)
{
	struct s0ix_snapshot post_s0ix;

	take_s0ix_snapshot(&post_s0ix);
	record_s0ix_residency(&pre_s0ix, &post_s0ix);
	pre_s0ix.valid = false;

	set_bt_s0ix_low_power(false);
	restore_unbound_wifi_after_s2idle();

	return 0;
}

static void reassert_camera_off_after_restore(void)
{
	struct pci_dev *rp10;

	if (!camera_powered_off || !camera_power_save)
		return;

	rp10 = pci_get_domain_bus_and_slot(0x0000, 0x00, PCI_DEVFN(0x1d, 1));
	if (!rp10)
		return;

	/*
	 * Cold EFI boot before hibernation image restore powers camera rail
	 * GPIO 0x02000010 back on while 03:00.0 remains detached in the
	 * restored kernel image. Re-run CMRA.CMPE(0) after PCI restore
	 * completes and let runtime PM settle RP10 cleanly into D3hot/L23.
	 */
	pm_runtime_get_sync(&rp10->dev);
	eval_acpi_int_arg(ACPI_PATH_CMRA_CMPE, 0);
	rp10->bridge_d3 = true;
	pm_runtime_put_sync(&rp10->dev);
	pci_dev_put(rp10);
}

static const struct dev_pm_ops mb12_dev_pm_ops = {
	.prepare = mb12_prepare,
	.suspend_late = mb12_suspend_late,
	.resume_early = mb12_resume_early,
};

static struct platform_driver mb12_pdrv = {
	.driver = {
		.name = "macbook12_sleep",
		.pm = &mb12_dev_pm_ops,
	},
};

static int mb12_pm_notifier_call(struct notifier_block *nb,
				 unsigned long action, void *unused)
{
	int lid_open = 1;
	int wkrs = -1;

	switch (action) {
	case PM_SUSPEND_PREPARE:
		lock_apple_nvme_hierarchy(false);
		apply_spurious_pci_wake_policy(false);
		arm_smc_lid_wake();

		if (read_acpi_int(ACPI_PATH_LID0_LID, &lid_open) == 0)
			last_lid_open = lid_open;
		suspend_started_lid_closed = (lid_open == 0);
		configure_spit_wake(lid_open != 0);

		if (read_acpi_int(ACPI_PATH_EC_WAKE, &wkrs) == 0)
			last_pre_wake_reason = wkrs;

		suspend_enter_ns = ktime_get_boottime_ns();
		pr_info("entering s2idle (lid=%s ec_gpe=0x%02x ec_wake=%d cam_off=%d spit_wake=%d pre_wkrs=%d)\n",
			lid_open ? "open" : "closed",
			ec_gpe_num >= 0 ? ec_gpe_num : APPLE_DEFAULT_EC_GPE,
			ec_gpe_wake_armed,
			camera_powered_off,
			lid_open ? kbd_wake_open : kbd_wake_closed,
			last_pre_wake_reason);
		return NOTIFY_OK;

	case PM_HIBERNATION_PREPARE:
		lock_apple_nvme_hierarchy(false);
		apply_spurious_pci_wake_policy(false);
		arm_smc_lid_wake();
		suspend_enter_ns = ktime_get_boottime_ns();
		pr_info("entering hibernation image snapshot (cam_off=%d)\n",
			camera_powered_off);
		return NOTIFY_OK;

	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		suspend_started_lid_closed = false;
		verify_unbound_wifi_bars();

		if (suspend_enter_ns) {
			u64 now_ns = ktime_get_boottime_ns();

			last_sleep_ms = (now_ns - suspend_enter_ns) / NSEC_PER_MSEC;
			suspend_enter_ns = 0;
		}
		if (action == PM_POST_SUSPEND) {
			suspend_count++;
		} else if (action == PM_POST_HIBERNATION) {
			hibernate_count++;
			reassert_camera_off_after_restore();
		}

		lock_apple_nvme_hierarchy(false);
		apply_spurious_pci_wake_policy(false);
		if (read_acpi_int(ACPI_PATH_LID0_LID, &lid_open) == 0)
			last_lid_open = lid_open;
		if (read_acpi_int(ACPI_PATH_EC_WAKE, &wkrs) == 0)
			last_post_wake_reason = wkrs;

		configure_spit_wake(lid_open != 0);

		pr_info("resumed after %llu ms (lid=%s PC8=%u.%u%% PC9=%u.%u%% PC10=%u.%u%% SLP_S0=%u.%u%% smc_wkrs=0x%02x)\n",
			last_sleep_ms,
			lid_open ? "open" : "closed",
			last_pc8_permille / 10, last_pc8_permille % 10,
			last_pc9_permille / 10, last_pc9_permille % 10,
			last_pc10_permille / 10, last_pc10_permille % 10,
			last_slp_s0_permille / 10, last_slp_s0_permille % 10,
			last_post_wake_reason >= 0 ? last_post_wake_reason : 0xff);
		return NOTIFY_OK;

	default:
		return NOTIFY_DONE;
	}
}

static struct notifier_block mb12_pm_nb = {
	.notifier_call = mb12_pm_notifier_call,
};

static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	struct pci_dev *nvme_dev = NULL;
	struct pci_dev *rp_dev = NULL;
	struct s0ix_snapshot now_snap;
	int lid_now = -1;
	int wkrs_now = -1;
	ssize_t len = 0;

	if (saved_nvme.captured)
		nvme_dev = pci_get_domain_bus_and_slot(saved_nvme.domain,
						       saved_nvme.bus,
						       saved_nvme.devfn);
	if (saved_root_port.captured)
		rp_dev = pci_get_domain_bus_and_slot(saved_root_port.domain,
						     saved_root_port.bus,
						     saved_root_port.devfn);

	read_acpi_int(ACPI_PATH_LID0_LID, &lid_now);
	read_acpi_int(ACPI_PATH_EC_WAKE, &wkrs_now);
	take_s0ix_snapshot(&now_snap);

	len += sysfs_emit_at(buf, len, "model=%s\n", matched_model);
	len += sysfs_emit_at(buf, len, "block_s3=%d\n", block_s3);
	len += sysfs_emit_at(buf, len, "s3_blocked_count=%u\n", s3_blocked_count);
	len += sysfs_emit_at(buf, len, "suspend_count=%u\n", suspend_count);
	len += sysfs_emit_at(buf, len, "hibernate_count=%u\n", hibernate_count);
	len += sysfs_emit_at(buf, len, "lid_reopen_aborts=%u\n", lid_reopen_aborts);
	len += sysfs_emit_at(buf, len, "last_sleep_ms=%llu\n", last_sleep_ms);
	len += sysfs_emit_at(buf, len, "last_s0ix_window_us=%llu\n", last_s0ix_window_us);
	len += sysfs_emit_at(buf, len, "last_pc8_pct=%u.%u\n",
			     last_pc8_permille / 10, last_pc8_permille % 10);
	len += sysfs_emit_at(buf, len, "last_pc9_pct=%u.%u\n",
			     last_pc9_permille / 10, last_pc9_permille % 10);
	len += sysfs_emit_at(buf, len, "last_pc10_pct=%u.%u\n",
			     last_pc10_permille / 10, last_pc10_permille % 10);
	len += sysfs_emit_at(buf, len, "last_slp_s0_us=%llu\n", last_slp_s0_us);
	len += sysfs_emit_at(buf, len, "last_slp_s0_pct=%u.%u\n",
			     last_slp_s0_permille / 10, last_slp_s0_permille % 10);
	if (now_snap.valid) {
		len += sysfs_emit_at(buf, len, "total_pc8_cycles=%llu\n", now_snap.pc8);
		len += sysfs_emit_at(buf, len, "total_pc9_cycles=%llu\n", now_snap.pc9);
		len += sysfs_emit_at(buf, len, "total_pc10_cycles=%llu\n", now_snap.pc10);
	}
	if (now_snap.slp_s0_valid) {
		len += sysfs_emit_at(buf, len, "total_slp_s0_us=%llu\n",
				     (u64)now_snap.slp_s0_ticks * SPT_PMC_SLP_S0_STEP_US);
	}
	len += sysfs_emit_at(buf, len, "camera_powered_off=%d\n", camera_powered_off);
	len += sysfs_emit_at(buf, len, "wifi_s0ix_d3=%d\n", wifi_s0ix_d3);
	len += sysfs_emit_at(buf, len, "bt_s0ix_lp=%d\n", bt_s0ix_lp);
	len += sysfs_emit_at(buf, len, "lid_open=%d\n", lid_now);
	len += sysfs_emit_at(buf, len, "lid_wake=%d\n", lid_wake);
	len += sysfs_emit_at(buf, len, "ec_gpe=0x%02x\n",
			     ec_gpe_num >= 0 ? ec_gpe_num : APPLE_DEFAULT_EC_GPE);
	len += sysfs_emit_at(buf, len, "ec_gpe_wake_armed=%d\n", ec_gpe_wake_armed);
	len += sysfs_emit_at(buf, len, "smc_wkrs_now=%d\n", wkrs_now);
	len += sysfs_emit_at(buf, len, "last_pre_wkrs=%d\n", last_pre_wake_reason);
	len += sysfs_emit_at(buf, len, "last_post_wkrs=%d\n", last_post_wake_reason);

	if (nvme_dev) {
		u32 l1ss = 0;
		int off = pci_find_ext_capability(nvme_dev, PCI_EXT_CAP_ID_L1SS);

		if (off)
			pci_read_config_dword(nvme_dev, off + PCI_L1SS_CTL1, &l1ss);
		len += sysfs_emit_at(buf, len,
				     "nvme_bdf=%s\nnvme_no_d3=%d\nnvme_no_d3cold=%d\nnvme_d3cold_allowed=%d\nnvme_l1ss_ctl1=0x%08x\n",
				     pci_name(nvme_dev),
				     !!(nvme_dev->dev_flags & PCI_DEV_FLAGS_NO_D3),
				     nvme_dev->no_d3cold,
				     nvme_dev->d3cold_allowed,
				     l1ss);
		pci_dev_put(nvme_dev);
	} else {
		len += sysfs_emit_at(buf, len, "nvme_bdf=none\n");
	}

	if (rp_dev) {
		u32 l1ss = 0;
		int off = pci_find_ext_capability(rp_dev, PCI_EXT_CAP_ID_L1SS);

		if (off)
			pci_read_config_dword(rp_dev, off + PCI_L1SS_CTL1, &l1ss);
		len += sysfs_emit_at(buf, len,
				     "rp01_bdf=%s\nrp01_no_d3=%d\nrp01_no_d3cold=%d\nrp01_d3cold_allowed=%d\nrp01_bridge_d3=%d\nrp01_l1ss_ctl1=0x%08x\n",
				     pci_name(rp_dev),
				     !!(rp_dev->dev_flags & PCI_DEV_FLAGS_NO_D3),
				     rp_dev->no_d3cold,
				     rp_dev->d3cold_allowed,
				     rp_dev->bridge_d3,
				     l1ss);
		pci_dev_put(rp_dev);
	} else {
		len += sysfs_emit_at(buf, len, "rp01_bdf=none\n");
	}

	return len;
}

static struct kobj_attribute status_attr = __ATTR_RO(status);

static struct attribute *mb12_attrs[] = {
	&status_attr.attr,
	NULL,
};

static const struct attribute_group mb12_attr_group = {
	.attrs = mb12_attrs,
};

static void __init map_slp_s0_counter(void)
{
	struct pci_dev *pmc;
	u32 base = 0;

	pmc = pci_get_device(PCI_VENDOR_ID_INTEL,
			     PCI_DEVICE_ID_INTEL_SPT_LP_PMC, NULL);
	if (!pmc)
		return;

	pci_read_config_dword(pmc, SPT_PMC_PWRMBASE_OFFSET, &base);
	pci_dev_put(pmc);

	base &= ~0xfffU;
	if (!base)
		return;

	slp_s0_mmio = ioremap((resource_size_t)base + SPT_PMC_SLP_S0_RES_OFFSET,
			      sizeof(u32));
}

static int __init macbook12_sleep_init(void)
{
	const struct dmi_system_id *dmi;
	int lid_open = 1;
	int locked;
	int ret;

	dmi = dmi_first_match(mb12_dmi_table);
	if (!dmi) {
		if (!force) {
			pr_info("unsupported system (pass force=1 to override)\n");
			return -ENODEV;
		}
		matched_model = "forced";
	} else {
		matched_model = dmi->ident;
	}

	map_slp_s0_counter();

	locked = lock_apple_nvme_hierarchy(true);
	apply_spurious_pci_wake_policy(true);
	power_off_unused_camera();
	arm_ec_gpe_wake();
	arm_smc_lid_wake();

	if (read_acpi_int(ACPI_PATH_LID0_LID, &lid_open) == 0) {
		last_lid_open = lid_open;
		configure_spit_wake(lid_open != 0);
	}

	ret = platform_driver_register(&mb12_pdrv);
	if (ret) {
		pr_err("failed to register platform driver: %d\n", ret);
		goto err_cleanup_hw;
	}

	mb12_pdev = platform_device_register_simple("macbook12_sleep",
						    PLATFORM_DEVID_NONE,
						    NULL, 0);
	if (IS_ERR(mb12_pdev)) {
		ret = PTR_ERR(mb12_pdev);
		mb12_pdev = NULL;
		pr_err("failed to register platform device: %d\n", ret);
		goto err_unreg_pdrv;
	}

	ret = register_pm_notifier(&mb12_pm_nb);
	if (ret) {
		pr_err("failed to register PM notifier: %d\n", ret);
		goto err_unreg_pdev;
	}

	mb12_kobj = kobject_create_and_add("macbook12_sleep", kernel_kobj);
	if (mb12_kobj) {
		if (sysfs_create_group(mb12_kobj, &mb12_attr_group)) {
			kobject_put(mb12_kobj);
			mb12_kobj = NULL;
		}
	}

	pr_info("loaded for %s (locked_nvme=%d cam_off=%d ec_gpe=0x%02x ec_wake=%d slp_s0_telemetry=%d)\n",
		matched_model, locked, camera_powered_off,
		ec_gpe_num >= 0 ? ec_gpe_num : APPLE_DEFAULT_EC_GPE,
		ec_gpe_wake_armed, !!slp_s0_mmio);
	return 0;

err_unreg_pdev:
	platform_device_unregister(mb12_pdev);
	mb12_pdev = NULL;
err_unreg_pdrv:
	platform_driver_unregister(&mb12_pdrv);
err_cleanup_hw:
	restore_unused_camera();
	if (slp_s0_mmio) {
		iounmap(slp_s0_mmio);
		slp_s0_mmio = NULL;
	}
	return ret;
}

static void __exit macbook12_sleep_exit(void)
{
	if (mb12_kobj) {
		sysfs_remove_group(mb12_kobj, &mb12_attr_group);
		kobject_put(mb12_kobj);
		mb12_kobj = NULL;
	}

	unregister_pm_notifier(&mb12_pm_nb);

	if (mb12_pdev) {
		platform_device_unregister(mb12_pdev);
		mb12_pdev = NULL;
	}
	platform_driver_unregister(&mb12_pdrv);

	set_bt_s0ix_low_power(false);
	restore_unbound_wifi_after_s2idle();
	restore_unused_camera();

	if (restore_d3_on_unload) {
		restore_one_pci_d3(&saved_nvme, false);
		restore_one_pci_d3(&saved_root_port, true);
	}

	if (slp_s0_mmio) {
		iounmap(slp_s0_mmio);
		slp_s0_mmio = NULL;
	}

	pr_info("unloaded\n");
}

module_init(macbook12_sleep_init);
module_exit(macbook12_sleep_exit);

MODULE_AUTHOR("Ilia Breitburg <me@breitburg.com>");
MODULE_DESCRIPTION("S0ix suspend and platform power driver for MacBook10,1");
MODULE_LICENSE("GPL");
