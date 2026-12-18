/* stage0.c — Qualcomm chainloader entry (SM6125 and MSM8953).
 *
 * ABL hands us control with the ARM64 Linux boot protocol: x0 = FDT. From
 * there the job is small and fixed:
 *
 *     find peacock_boot  ->  ext2  ->  extlinux.conf  ->  patch FDT  ->  jump
 *
 * Everything after "find" is mk_boot.c, carried over from the MediaTek port.
 * This file is only the part that differs: locating the partition, on a disk
 * whose layout PRP created.
 *
 * PRP does NOT repartition the phone. It writes a NESTED GPT inside one
 * existing container partition (userdata), so the stock table — modem, persist,
 * vendor and the rest — survives untouched. That means the scan has two levels:
 * the real GPT at LBA 1, and then a nested GPT at the start of each top-level
 * partition. peacock_boot lives in the second on a normal install; the
 * top-level pass exists for a device partitioned the conventional way.
 */

#include <stdint.h>

#include "qcom_compat.h"
#include "qcom_storage.h"
#include "qcom_uart.h"
#include "qcom_fb.h"
#include "qcom_keys.h"
#include "qcom_spmi.h"
#include "qcom_soc.h"
#include "mk_boot.h"
#include "mk_fdt.h"
#include "qcom_menu.h"
#include "qcom_usb.h"

#ifndef MK_DEVICE_BOOT_LABEL
#define MK_DEVICE_BOOT_LABEL "peacock_boot"
#endif
#ifndef MK_DEVICE_NAME
#define MK_DEVICE_NAME "unknown"
#endif

#define BOOT_LABEL      MK_DEVICE_BOOT_LABEL
#define GPT_SIG         "EFI PART"
#define GPT_HDR_LBA     1U
/* A nested table cannot be searched forever; PRP puts boot first, so a handful
 * of entries is plenty and a corrupt table cannot spin us. */
#define MAX_ENTRIES     128U

static uint8_t g_sector[512];
static uint8_t g_entry_sector[512];

static int mem_eq(const uint8_t *a, const char *b, uint32_t n)
{
	uint32_t i;
	for (i = 0U; i < n; i++) {
		if (a[i] != (uint8_t)b[i]) {
			return 0;
		}
	}
	return 1;
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
	return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

/* GPT names are UTF-16LE. Every label we look for is ASCII, so compare the low
 * byte of each unit and require the high byte to be zero — that rejects a
 * non-ASCII name rather than matching it by accident. */
static int name_is(const uint8_t *name72, const char *want)
{
	uint32_t i;
	for (i = 0U; i < 36U; i++) {
		uint8_t lo = name72[i * 2U];
		uint8_t hi = name72[i * 2U + 1U];
		char c = want[i];
		if (hi != 0U) {
			return 0;
		}
		if ((char)lo != c) {
			return 0;
		}
		if (c == '\0') {
			return 1;
		}
	}
	return 1;
}

/* Scan one GPT whose header sits at base_lba + 1. Entry LBAs in a nested table
 * are relative to the container, so the caller's base is added back on.
 * Returns 1 and sets *out_lba when the label is found. */
static int scan_gpt(uint64_t base_lba, const char *label, uint64_t *out_lba)
{
	uint64_t entries_lba;
	uint32_t n_entries;
	uint32_t entry_size;
	uint32_t i;

	if (!mk_stage0_storage_read_sector(base_lba + GPT_HDR_LBA, g_sector)) {
		return 0;
	}
	if (!mem_eq(g_sector, GPT_SIG, 8U)) {
		return 0;
	}

	entries_lba = rd64(g_sector + 72);
	n_entries   = rd32(g_sector + 80);
	entry_size  = rd32(g_sector + 84);

	if (entry_size == 0U || entry_size > 512U) {
		return 0;
	}
	if (n_entries > MAX_ENTRIES) {
		n_entries = MAX_ENTRIES;
	}

	for (i = 0U; i < n_entries; i++) {
		uint32_t per_sector = 512U / entry_size;
		uint64_t lba = base_lba + entries_lba + (i / per_sector);
		uint32_t off = (i % per_sector) * entry_size;
		const uint8_t *e;

		if (!mk_stage0_storage_read_sector(lba, g_entry_sector)) {
			return 0;
		}
		e = g_entry_sector + off;

		/* An all-zero type GUID marks an unused entry. */
		if (rd64(e) == 0ULL && rd64(e + 8) == 0ULL) {
			continue;
		}
		if (name_is(e + 56, label)) {
			*out_lba = base_lba + rd64(e + 32);
			return 1;
		}
	}
	return 0;
}

int mk_find_boot_partition(uint64_t *out_lba)
{
	uint64_t entries_lba;
	uint32_t n_entries;
	uint32_t entry_size;
	uint32_t i;

	/* Level 1: a conventionally partitioned disk. */
	if (scan_gpt(0ULL, BOOT_LABEL, out_lba)) {
		uart_puts_all("[mk] found " BOOT_LABEL " in the top-level GPT\r\n");
		return 1;
	}

	/* Level 2: the normal PeacockOS layout — a nested GPT inside a
	 * container partition. Walk the real table and probe each partition's
	 * first sectors for a table of our own. */
	if (!mk_stage0_storage_read_sector(GPT_HDR_LBA, g_sector)) {
		return 0;
	}
	if (!mem_eq(g_sector, GPT_SIG, 8U)) {
		uart_puts_all("[mk] no GPT at LBA1\r\n");
		return 0;
	}
	entries_lba = rd64(g_sector + 72);
	n_entries   = rd32(g_sector + 80);
	entry_size  = rd32(g_sector + 84);
	if (entry_size == 0U || entry_size > 512U) {
		return 0;
	}
	if (n_entries > MAX_ENTRIES) {
		n_entries = MAX_ENTRIES;
	}

	for (i = 0U; i < n_entries; i++) {
		uint32_t per_sector = 512U / entry_size;
		uint64_t lba = entries_lba + (i / per_sector);
		uint32_t off = (i % per_sector) * entry_size;
		const uint8_t *e;
		uint64_t part_lba;

		if (!mk_stage0_storage_read_sector(lba, g_entry_sector)) {
			return 0;
		}
		e = g_entry_sector + off;
		if (rd64(e) == 0ULL && rd64(e + 8) == 0ULL) {
			continue;
		}
		part_lba = rd64(e + 32);
		if (part_lba == 0ULL) {
			continue;
		}
		if (scan_gpt(part_lba, BOOT_LABEL, out_lba)) {
			uart_puts_all("[mk] found " BOOT_LABEL
			              " in a nested GPT at 0x");
			uart_puthex64_all(part_lba);
			uart_puts_all("\r\n");
			return 1;
		}
	}
	return 0;
}

/* Look up a partition in the real (top-level) GPT only. The daisy recovery
 * region is carved out of boot_a and needs the container's start and size;
 * ginkgo's recovery partition also lives here, outside the nested Peacock
 * table. */
int mk_find_top_partition(const char *label, uint64_t *out_lba,
                          uint64_t *out_count)
{
	uint64_t entries_lba;
	uint32_t n_entries;
	uint32_t entry_size;
	uint32_t i;

	if (label == 0 || out_lba == 0 || out_count == 0) {
		return 0;
	}
	if (!mk_stage0_storage_read_sector(GPT_HDR_LBA, g_sector)) {
		return 0;
	}
	if (!mem_eq(g_sector, GPT_SIG, 8U)) {
		return 0;
	}

	entries_lba = rd64(g_sector + 72);
	n_entries   = rd32(g_sector + 80);
	entry_size  = rd32(g_sector + 84);

	if (entry_size == 0U || entry_size > 512U) {
		return 0;
	}
	if (n_entries > MAX_ENTRIES) {
		n_entries = MAX_ENTRIES;
	}

	for (i = 0U; i < n_entries; i++) {
		uint32_t per_sector = 512U / entry_size;
		uint64_t lba = entries_lba + (i / per_sector);
		uint32_t off = (i % per_sector) * entry_size;
		const uint8_t *e;
		uint64_t first;
		uint64_t last;

		if (!mk_stage0_storage_read_sector(lba, g_entry_sector)) {
			return 0;
		}
		e = g_entry_sector + off;
		if (rd64(e) == 0ULL && rd64(e + 8) == 0ULL) {
			continue;
		}
		if (!name_is(e + 56, label)) {
			continue;
		}

		first = rd64(e + 32);
		last  = rd64(e + 40);
		if (last < first) {
			return 0;
		}
		*out_lba = first;
		*out_count = last - first + 1ULL;
		return 1;
	}
	return 0;
}

int mk_recovery_region(uint64_t *out_lba, uint64_t *out_size)
{
#if defined(MK_DEVICE_RECOVERY_OFFSET) && defined(MK_DEVICE_RECOVERY_SIZE)
	uint64_t boot_lba = 0ULL;
	uint64_t boot_count = 0ULL;
	uint64_t offset = (uint64_t)MK_DEVICE_RECOVERY_OFFSET;
	uint64_t size = (uint64_t)MK_DEVICE_RECOVERY_SIZE;
	uint64_t total;

	if (out_lba == 0 || out_size == 0) {
		return 0;
	}
	if (!mk_find_top_partition("boot_a", &boot_lba, &boot_count)) {
		uart_puts_all("[mk] recovery: boot_a not found\r\n");
		return 0;
	}
	if ((offset % 512ULL) != 0ULL || (size % 512ULL) != 0ULL) {
		uart_puts_all("[mk] recovery: offset/size not sector aligned\r\n");
		return 0;
	}
	if (boot_count > (UINT64_MAX / 512ULL)) {
		return 0;
	}
	total = boot_count * 512ULL;
	if (offset > total || size > (total - offset)) {
		uart_puts_all("[mk] recovery: boot_a too small (bytes=0x");
		uart_puthex64_all(total);
		uart_puts_all(")\r\n");
		return 0;
	}

	*out_lba = boot_lba + (offset / 512ULL);
	*out_size = size;
	return 1;
#else
	uint64_t part_lba = 0ULL;
	uint64_t part_count = 0ULL;

	if (out_lba == 0 || out_size == 0) {
		return 0;
	}
	if (!mk_find_top_partition("recovery", &part_lba, &part_count)) {
		uart_puts_all("[mk] recovery: recovery partition not found\r\n");
		return 0;
	}
	if (part_count > (UINT64_MAX / 512ULL)) {
		return 0;
	}
	*out_lba = part_lba;
	*out_size = part_count * 512ULL;
	return 1;
#endif
}

/* Reset control. Addresses are per-SoC and live in qcom_soc.h.
 *
 * SM6125 (trinket.dtsi + drivers/power/reset/msm-poweroff.c):
 *     qcom,msm-imem            reg = <0xc125000 0x1000>
 *     restart_reason@65c       reg = <0x65c 4>        -> 0x0c12565c
 *     qcom,pshold  pshold-base reg = <0x440b000 0x4>
 *
 * MSM8953:
 *     restart_reason@65c       reg = <0x65c 4>        -> 0x0860065c
 *     qcom,pshold  pshold-base reg = <0x4ab000 0x4>
 *
 * msm_restart_prepare() writes 0x77665500 for "bootloader", then the reset is
 * simply __raw_writel(0, msm_ps_hold) — dropping PS_HOLD cuts the rail and the
 * SoC restarts.
 *
 * The IMEM word ALONE was tried first and was not enough — this ABL rebooted
 * normally. The vendor driver also calls qpnp_pon_set_restart_reason(), which
 * puts the reason in the PMIC where it survives the SoC reset that clears IMEM,
 * and that is what ABL actually consults on this device. Both are written now;
 * see reboot_to_fastboot(). */
#define IMEM_RESTART_REASON   QCOM_IMEM_RESTART_REASON
#define PSHOLD_BASE           QCOM_PSHOLD_BASE
#define RESTART_BOOTLOADER    QCOM_RESTART_BOOTLOADER

/* PMIC PON, same SID/base the key code already uses. SOFT_RB_SPARE survives
 * the SoC reset that wipes IMEM, which is why ABL trusts it. The reason shift
 * is GEN1 (2) on PM8953 and GEN2 (1) on PM6125. */
#define PON_SID               QCOM_PON_SID
#define PON_SOFT_RB_SPARE     QCOM_PON_SOFT_RB_SPARE
#define PON_REASON_BOOTLOADER QCOM_PON_REASON_BOOTLOADER
#define PON_REASON_SHIFT      QCOM_PON_REASON_SHIFT
#define PON_REASON_MASK       QCOM_PON_REASON_MASK

/* Block until POWER is pressed (release first, so the press that got us here
 * does not count twice). */
static void wait_power_press(void);
static __attribute__((unused)) void wait_power_press(void)
{
	int prev;

	while (qcom_key_power_held()) {
		/* wait for release */
	}
	prev = 0;
	for (;;) {
		int pw = qcom_key_power_held();
		if (pw && !prev) {
			return;
		}
		prev = pw;
	}
}

/* PSCI SYSTEM_RESET. This is what mainline actually uses on ginkgo: sm6125.dtsi
 * declares psci { compatible = "arm,psci-1.0"; method = "smc"; } and there is no
 * qcom,pshold node at all, so psci_sys_reset() is the registered handler. We are
 * at EL2, so an SMC reaches EL3 firmware directly. */
#define PSCI_SYSTEM_RESET     0x84000009UL

static void psci_system_reset(void)
{
	register uint64_t x0 __asm__("x0") = PSCI_SYSTEM_RESET;
	register uint64_t x1 __asm__("x1") = 0UL;
	register uint64_t x2 __asm__("x2") = 0UL;
	register uint64_t x3 __asm__("x3") = 0UL;

	__asm__ volatile("smc #0"
	                 : "+r"(x0)
	                 : "r"(x1), "r"(x2), "r"(x3)
	                 : "memory");
}

/* Program the fastboot restart reason WITHOUT resetting, so the USB command
 * can report whether it actually landed.
 *
 * THE part that matters is PON SOFT_RB_SPARE: ABL reads it to decide between
 * normal boot and fastboot. The IMEM word is downstream belt-and-braces.
 * GEN2 PON (PM6125) shifts by 1 under mask 0xFE; GEN1 PON (PM8953,
 * "qcom,pm8916-pon") shifts by 2 under mask 0xFC. Read-modify-write, because
 * the low bits are not ours to clear.
 *
 * Returns 1 only if the PMIC value reads back correctly. */
int mk_set_fastboot_reason_shift(unsigned shift, unsigned mask)
{
	volatile uint32_t *reason =
		(volatile uint32_t *)(uintptr_t)IMEM_RESTART_REASON;
	uint8_t rb = 0U;
	uint8_t want = 0U;
	uint8_t got = 0U;
	uint8_t m = (uint8_t)mask;
	int ok = 0;

	uart_puts_all("[mk] restart: setting fastboot reason (shift ");
	uart_puthex64_all(shift);
	uart_puts_all(")\r\n");

	if (!qcom_spmi_read8(PON_SID, PON_SOFT_RB_SPARE, &rb)) {
		uart_puts_all("[mk] restart: pon read failed\r\n");
	} else {
		want = (uint8_t)((rb & (uint8_t)~m) |
		                 ((uint8_t)(PON_REASON_BOOTLOADER << shift) & m));
		uart_puts_all("[mk] restart: pon spare 0x");
		uart_puthex64_all(rb);
		uart_puts_all(" -> 0x");
		uart_puthex64_all(want);
		uart_puts_all("\r\n");

		if (!qcom_spmi_write8(PON_SID, PON_SOFT_RB_SPARE, want)) {
			uart_puts_all("[mk] restart: pon write FAILED\r\n");
		} else if (!qcom_spmi_read8(PON_SID, PON_SOFT_RB_SPARE, &got)) {
			uart_puts_all("[mk] restart: pon readback failed\r\n");
		} else if ((got & m) != (want & m)) {
			uart_puts_all("[mk] restart: pon readback 0x");
			uart_puthex64_all(got);
			uart_puts_all(" MISMATCH\r\n");
		} else {
			uart_puts_all("[mk] restart: pon reason verified 0x");
			uart_puthex64_all(got);
			uart_puts_all("\r\n");
			ok = 1;
		}
	}

	*reason = RESTART_BOOTLOADER;
	__asm__ volatile("dsb sy" : : : "memory");
	return ok;
}

int mk_set_fastboot_reason(void)
{
	return mk_set_fastboot_reason_shift(PON_REASON_SHIFT, PON_REASON_MASK);
}

/* Raw PON register access for the USB diagnostics. Read-only. */
int mk_pon_read(uint16_t addr, uint8_t *out)
{
	return qcom_spmi_read8(PON_SID, addr, out);
}

uint32_t mk_imem_reason(void)
{
	return *(volatile uint32_t *)(uintptr_t)IMEM_RESTART_REASON;
}

static uint64_t g_stage0_fdt;

uint64_t mk_stage0_fdt_ptr(void)
{
	return g_stage0_fdt;
}

#if defined(MK_SOC_MSM8953)
/* Coarse busy-wait; only used for the PMIC's 500 us reset-disable gap. */
static void spin_us(uint32_t us)
{
	volatile uint32_t i;

	for (i = 0U; i < (us * 200U); i++) {
	}
}

/* Configure what dropping PS_HOLD does, exactly like stock Android's
 * qpnp_pon_system_pwr_off(): disable the S2 reset, wait 500 us, set the reset
 * type, re-enable. Without this the PMIC performs whatever reset type was
 * left behind by ABL -- and a reset that resets the PON peripheral discards
 * the reason that was just written.
 *
 * PM8953 PON subtypes 1/2 with revision 0 are GEN1 V1 (reset-enable lives in
 * PS_HOLD_RESET_CTL); otherwise the enable lives in PS_HOLD_RESET_CTL2.
 * Mirrors qpnp_pon_reset_config() from the daisy kernel. */
static void mk_pshold_configure(uint8_t type)
{
	uint8_t subtype = 0U;
	uint8_t rev = 0xFFU;
	uint8_t ctl = 0U;
	uint8_t ctl2 = 0U;
	int v1 = 0;

	if (qcom_spmi_read8(PON_SID, QCOM_PON_PERPH_SUBTYPE, &subtype) &&
	    qcom_spmi_read8(PON_SID, QCOM_PON_REVISION2, &rev) &&
	    (subtype == 0x01U || subtype == 0x02U) && rev == 0U) {
		v1 = 1;
	}

	uart_puts_all("[mk] restart: pon subtype=0x");
	uart_puthex64_all(subtype);
	uart_puts_all(" rev2=0x");
	uart_puthex64_all(rev);
	uart_puts_all(v1 ? " (GEN1 V1)\r\n" : " (GEN1 V2+)\r\n");

	if (v1) {
		if (!qcom_spmi_read8(PON_SID, QCOM_PON_PS_HOLD_RESET_CTL,
		                     &ctl)) {
			return;
		}
		(void)qcom_spmi_write8(PON_SID, QCOM_PON_PS_HOLD_RESET_CTL,
		        (uint8_t)(ctl & (uint8_t)~QCOM_PON_RESET_ENABLE));
		spin_us(500U);
		ctl = (uint8_t)((ctl & (uint8_t)~QCOM_PON_RESET_TYPE_MASK) |
		                (type & QCOM_PON_RESET_TYPE_MASK) |
		                QCOM_PON_RESET_ENABLE);
		(void)qcom_spmi_write8(PON_SID, QCOM_PON_PS_HOLD_RESET_CTL, ctl);
	} else {
		(void)qcom_spmi_read8(PON_SID, QCOM_PON_PS_HOLD_RESET_CTL2,
		                      &ctl2);
		(void)qcom_spmi_write8(PON_SID, QCOM_PON_PS_HOLD_RESET_CTL2,
		        (uint8_t)(ctl2 & (uint8_t)~QCOM_PON_RESET_ENABLE));
		spin_us(500U);
		(void)qcom_spmi_read8(PON_SID, QCOM_PON_PS_HOLD_RESET_CTL,
		                      &ctl);
		(void)qcom_spmi_write8(PON_SID, QCOM_PON_PS_HOLD_RESET_CTL,
		        (uint8_t)((ctl & (uint8_t)~QCOM_PON_RESET_TYPE_MASK) |
		                  (type & QCOM_PON_RESET_TYPE_MASK)));
		/* Masked write in stock: enable S2 without disturbing any
		 * other CTL2 bits that were already programmed. */
		(void)qcom_spmi_write8(PON_SID, QCOM_PON_PS_HOLD_RESET_CTL2,
		        (uint8_t)(ctl2 | QCOM_PON_RESET_ENABLE));
	}

	(void)qcom_spmi_read8(PON_SID, QCOM_PON_PS_HOLD_RESET_CTL, &ctl);
	(void)qcom_spmi_read8(PON_SID, QCOM_PON_PS_HOLD_RESET_CTL2, &ctl2);
	uart_puts_all("[mk] restart: ctl=0x");
	uart_puthex64_all(ctl);
	uart_puts_all(" ctl2=0x");
	uart_puthex64_all(ctl2);
	uart_puts_all("\r\n");
}
#endif /* MK_SOC_MSM8953 */

/* Stock reset path on this SoC: dropping PS_HOLD cuts the APSS rail while the
 * PMIC keeps its spare register. This is what Android's reboot uses. */
void mk_reset_pshold(void)
{
	volatile uint32_t *pshold =
		(volatile uint32_t *)(uintptr_t)PSHOLD_BASE;

	uart_puts_all("[mk] restart: dropping PS_HOLD\r\n");
	*pshold = 0U;
	__asm__ volatile("dsb sy" : : : "memory");
	for (;;) {
		__asm__ volatile("wfe");
	}
}

/* Configure the PS_HOLD reset type first (MSM8953), then drop PS_HOLD. */
void mk_reset_pshold_cfg(uint8_t type)
{
#if defined(MK_SOC_MSM8953)
	mk_pshold_configure(type);
#else
	(void)type;
#endif
	mk_reset_pshold();
}

/* Kept separate for hardware experiments: on daisy this returns without
 * resetting or resets in a way ABL treats as a normal boot. */
void mk_reset_psci(void)
{
	uart_puts_all("[mk] restart: PSCI SYSTEM_RESET\r\n");
	psci_system_reset();
	uart_puts_all("[mk] restart: PSCI returned\r\n");
}

void mk_reboot_to_fastboot(void)
{
	(void)mk_set_fastboot_reason();

#if defined(MK_SOC_MSM8953)
	/* Daisy's stock reboot writes the reason, programs PS_HOLD for a hard
	 * reset, then drops it. Do the same instead of relying on whatever
	 * reset type ABL left in the PMIC. */
	mk_pshold_configure(QCOM_PON_PSHOLD_HARD_RESET);
	mk_reset_pshold();
#else
	psci_system_reset();
	mk_reset_pshold();
#endif
}

/* Plain restart: same PS_HOLD drop, no reason word, so ABL boots normally. */
static void reboot_normal(void)
{
	volatile uint32_t *pshold =
		(volatile uint32_t *)(uintptr_t)PSHOLD_BASE;

	uart_puts_all("[mk] rebooting\r\n");
	*pshold = 0U;
	__asm__ volatile("dsb sy" : : : "memory");
	for (;;) { }
}

/* Park on a dead end, but give the power key a job: a phone with no PeacockOS
 * on it would otherwise sit here until a ten-second force-off, and every test
 * cycle needs fastboot back anyway. Edge-detected, so a key still held from
 * getting here does not count as a press. */
static void wait_power_then_fastboot(void)
{
	int prev = qcom_key_power_held();

	/* Printed HERE, not during early boot: the menu clears the screen, so
	 * anything logged before it is gone by the time there is something to
	 * read. This is the screen that stays. */
	qcom_spmi_dump_owner(QCOM_PON_SID, QCOM_PON_BASE);
	uart_puts_all("[mk] press POWER to reboot to fastboot\r\n");
	qcom_fb_puts("\r\n  press POWER to reboot to fastboot\r\n");

	for (;;) {
		int pw = qcom_key_power_held();

		pet_wdt();
		if (pw && !prev) {
			mk_reboot_to_fastboot();
		}
		prev = pw;
	}
}

/* Boot the PRP Android boot image from the recovery region. On any
 * failure, park with the POWER-to-fastboot hint. Does not return on success. */
static void boot_recovery(uint64_t fdt_ptr)
{
	uint64_t rec_lba = 0ULL;
	uint64_t rec_size = 0ULL;

	mk_ui_boot_status("BOOTING PRP");
	if (mk_recovery_region(&rec_lba, &rec_size)) {
		uart_puts_all("[mk] recovery: booting PRP lba=0x");
		uart_puthex64_all(rec_lba);
		uart_puts_all(" size=0x");
		uart_puthex64_all(rec_size);
		uart_puts_all("\r\n");
		mk_boot_android(fdt_ptr, rec_lba, rec_size);
		uart_puts_all("[mk] recovery: boot failed\r\n");
	} else {
		uart_puts_all("[mk] recovery: no recovery image\r\n");
	}
	wait_power_then_fastboot();
}

void mk_stage0_main(uint64_t fdt_ptr);

void mk_stage0_main(uint64_t fdt_ptr)
{
	uint64_t boot_lba = 0ULL;

	g_stage0_fdt = fdt_ptr;

#if defined(MK_PROGRESS_TEST)
	/* Step 1/8: C is running. Persistent, no delay loop. */
	qcom_fb_progress(1U);
#endif
#if defined(MK_STEP_DIGIT_TEST)
	/* Step 1: C is running. */
	qcom_fb_step_digit(1U);
#endif

#if defined(MK_C_STAGE_PAINT_TEST)
	/* Change 3: first C statement. A full 16 MiB fill forces writeback
	 * even with the D-cache left on, so this proves the `bl
	 * mk_stage0_main`, the stack and the C prologue all worked. White. */
	{
		volatile uint64_t *p =
			(volatile uint64_t *)(uintptr_t)0x90000000ULL;
		uint64_t i;

		for (i = 0U; i < 0x200000ULL; i++) {
			p[i] = 0xFFFFFFFFFFFFFFFFULL;
		}
		__asm__ volatile("dsb sy" : : : "memory");
	}
#endif

#if defined(MK_C_STAGE_PAINT_TEST)
	c_stage_hold();
#endif

#if defined(MK_BOOT_LIVENESS_TEST)
	/* Debug-only: stock ABL shuts the display down before jumping, so a
	 * silent screen proves nothing. Spin on the arch timer for ten seconds
	 * and then reset the SoC. A self-reboot means entry.S, the stack, BSS
	 * and C all executed; a frozen fastboot logo means we never got here.
	 *
	 * Deliberately touches no hardware: no framebuffer, no UART, no eMMC,
	 * so none of those can be blamed for a hang. */
	{
		uint64_t freq;
		uint64_t now;
		uint64_t deadline;

		__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
		if (freq == 0ULL) {
			freq = 19200000ULL;
		}
		__asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
		deadline = now + (freq * 10ULL);
		do {
			__asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
		} while (now < deadline);

		psci_system_reset();
		*((volatile uint32_t *)(uintptr_t)PSHOLD_BASE) = 0U;
		__asm__ volatile("dsb sy" : : : "memory");
		for (;;) {
			__asm__ volatile("wfe");
		}
	}
#endif

#if defined(MK_SOC_MSM8953)
	/* On daisy the retail unit exposes no UART and the framebuffer is the
	 * only console we can rely on. Bring it up FIRST: if the BLSP UART
	 * clock/pin setup is what wedges the SoC, this still gets a line on
	 * screen and names the last completed step.
	 *
	 * qcom_fb_init() now prefers the live MDP5 scanout pipe over any FDT
	 * simplefb, matching lk2nd's cont-splash driver. That is what makes
	 * the console follow the buffer the bootloader is actually scanning
	 * in fastboot mode instead of the address frozen into the DTB. */
	qcom_fb_init((const void *)(uintptr_t)fdt_ptr);

#if defined(MK_PROGRESS_TEST)
	/* Step 6/8: qcom_fb_init returned. */
	qcom_fb_progress(6U);
#endif
#if defined(MK_STEP_DIGIT_TEST)
	/* Step 6: qcom_fb_init returned. */
	qcom_fb_step_digit(6U);
#endif

#if defined(MK_C_STAGE_PAINT_TEST)
	/* Change 6: qcom_fb_init returned. Gray. */
	{
		volatile uint64_t *p =
			(volatile uint64_t *)(uintptr_t)0x90000000ULL;
		uint64_t i;

		for (i = 0U; i < 0x200000ULL; i++) {
			p[i] = 0x8080808080808080ULL;
		}
		__asm__ volatile("dsb sy" : : : "memory");
	}
	c_stage_hold();
#endif

#if defined(MK_C_SCREEN_TEST)
	/* Bring-up proof that C is running when the entry cache-off is
	 * skipped: cover the whole panel cyan. The fill exceeds any L2, so
	 * most of it reaches DRAM even with the D-cache left on. */
	qcom_fb_clear(FB_CYAN);
#endif

	/* Unmissable proof of life before any risky init: a cyan strip across
	 * the top. If the phone responds but this is absent, the problem is
	 * display geometry/scanout, not a stuck CPU. */
	qcom_fb_fill_rect(0U, 0U, qcom_fb_width(), 24U, FB_CYAN);

#if defined(MK_PROGRESS_TEST)
	/* Step 7/8: the first real framebuffer draw (cyan strip) returned. */
	qcom_fb_progress(7U);
#endif
#if defined(MK_STEP_DIGIT_TEST)
	/* Step 7: the first real framebuffer draw (cyan strip) returned. */
	qcom_fb_step_digit(7U);
#endif

	uart_puts_all("\r\n[mk] fb: ");
	uart_puts_all(qcom_fb_origin());
	uart_puts_all(" base=0x");
	uart_puthex64_all(qcom_fb_base());
	uart_puts_all(" ");
	uart_puthex64_all(qcom_fb_width());
	uart_puts_all("x");
	uart_puthex64_all(qcom_fb_height());
	uart_puts_all("x");
	uart_puthex64_all(qcom_fb_bpp());
	uart_puts_all(" stride=0x");
	uart_puthex64_all(qcom_fb_stride());
	uart_puts_all("\r\n");
	uart_puts_all("[mk] sctlr=");
	uart_puthex64_all(qcom_sctlr());
	uart_puts_all(" wdt_en=");
	uart_puthex64_all(mk_wdt_enabled());
	uart_puts_all("\r\n");
	pet_wdt();

	/* Deliberately NO full-screen clear here. It painted 7.4 MB uncached
	 * before the first checkpoint, which erased the lines above and made a
	 * hang inside the clear look identical to a hang before it. The menu
	 * clears when it is reached; until then every glyph paints its own
	 * black cell, which stays readable over ABL's splash. */
	uart_puts_all("[mk] uart1: init...\r\n");
	mk_stage0_uart_init();
	uart_puts_all("[mk] uart1: returned\r\n");

#if defined(MK_PROGRESS_TEST)
	/* Step 8/8: UART init returned. */
	qcom_fb_progress(8U);
#endif
#if defined(MK_STEP_DIGIT_TEST)
	/* Step 8: UART init returned. */
	qcom_fb_step_digit(8U);
#endif
#else
	mk_stage0_uart_init();

	/* Clear ABL's splash and post the first band immediately: if you see a
	 * black screen with one white stripe, entry.S, the stack, BSS and C are
	 * all working — which a frozen Redmi logo could never tell you. */
	qcom_fb_init((const void *)(uintptr_t)fdt_ptr);
	qcom_fb_clear(0x00000000U);
	uart_puts_all("mk stage0: alive (entry, stack, bss, C ok)\r\n");
#endif
	uart_puts_all("\r\n[mk] " MK_DEVICE_NAME " stage0 (" QCOM_SOC_NAME
	              ") entered, fdt=0x");
	uart_puthex64_all(fdt_ptr);
	uart_puts_all("\r\n");

	/* Inherit ABL's cmdline so mk_boot can decide what to keep. This is the
	 * whole reason for a second stage: ABL appends Android-shaped arguments
	 * that a mainline kernel does not want, and here we get to choose. */
	mk_stage0_qcom_set_abl_bootargs(
		mk_fdt_find_chosen_string((const void *)(uintptr_t)fdt_ptr,
		                          "bootargs"));

	uart_puts_all("[mk] emmc: init...\r\n");
	if (!mk_stage0_storage_init()) {
		uart_puts_all("[mk] emmc: FAILED - controller not responding\r\n");
		return;
	}
	uart_puts_all("emmc: controller ok\r\n");
	{
		/* Diagnostic: prove whether the card answers at all before USB
		 * bring-up. A failure here means ABL handed off a controller
		 * whose card is not selected/powered; a success followed by
		 * CMD17 timeouts from the menu points at USB init. The first
		 * eight bytes are printed because a command can complete while
		 * the data path is still wrong (bus width/timing): a correct
		 * GPT header starts with "EFI PART". */
		uint8_t sec[512];
		uint64_t sig = 0ULL;
		uint32_t si;

		if (mk_stage0_storage_read_sector(1ULL, sec)) {
			for (si = 0U; si < 8U; si++) {
				sig |= (uint64_t)sec[si] << (si * 8U);
			}
			uart_puts_all("[mk] emmc: selftest ok sig=");
			uart_puthex64_all(sig);
			uart_puts_all("\r\n");
		} else {
			uart_puts_all("[mk] emmc: selftest FAILED before USB\r\n");
		}
	}

	/* Key probe first: USB poll loop exits on POWER, so SPMI must be up. */
	uart_puts_all("[mk] spmi: init...\r\n");
	if (!qcom_spmi_init()) {
		uart_puts_all("keys: SPMI ARBITER NOT RESPONDING\r\n");
	} else {
		int up;
		int dn;
		int pw;

		uart_puts_all("keys: probe...\r\n");
		up = qcom_key_volup_held();
		dn = qcom_key_voldown_held();
		pw = qcom_key_power_held();
		{
			uint8_t sub = 0U;
			uart_puts_all("keys: PON_SUBTYPE(want 01-05)=");
			if (qcom_spmi_read8(0x0U, 0x0805U, &sub)) {
				uart_put_hex64(sub);
			} else {
				uart_puts_all("READ-FAILED");
			}
			uart_puts_all("\r\n");
		}
		{
			uint8_t rt = 0U;
			uint8_t gp = 0U;
			(void)qcom_keys_raw(&rt, &gp);
			uart_puts_all("keys: RT_STS=");
			uart_put_hex64(rt);
			uart_puts_all(" volupGPIO=");
			uart_put_hex64(gp);
			uart_puts_all("\r\n");
		}
		uart_puts_all("keys: held =");
		if (up) { uart_puts_all(" VOL_UP"); }
		if (dn) { uart_puts_all(" VOL_DOWN"); }
		if (pw) { uart_puts_all(" POWER"); }
		if (!up && !dn && !pw) { uart_puts_all(" none"); }
		uart_puts_all("\r\n");
	}

	/* USB gadget / fastboot bring-up. Both ginkgo (sm6125) and daisy
	 * (msm8953) link the dwc3 backend; profiles that leave
	 * MK_DEVICE_HAS_FASTBOOT_USB unset skip this block entirely. */
#if defined(MK_DEVICE_HAS_FASTBOOT_USB)
	uart_puts_all("[mk] usb: last step before reset = 0x");
	uart_puthex64_all(qcom_usb_last_step());
	uart_puts_all("\r\n");
	uart_puts_all("[mk] wdt: EN=0x");
	uart_puthex64_all(mk_wdt_enabled());
	uart_puts_all(" (ABL leaves it running; stage0 must pet it)\r\n");
	uart_puts_all("[mk] MARK-A usb block entered\r\n");
	if (qcom_usb_probe()) {
		uart_puts_all("[mk] MARK-B probe ok\r\n");
		if (qcom_usb_start_device()) {
			uart_puts_all("[mk] MARK-C device started\r\n");
			uint32_t tries;
			/* Do NOT read the power key here. This is an SPMI
			 * transaction issued immediately after RUN_STOP, i.e. with
			 * the USB block live, and it is the only thing between
			 * MARK-C (which always prints) and the loop (which never
			 * reports). Assume not-held instead. */
			int prev_pw = 0;

			/* Screen quiet: FB draws miss USB control deadlines. */
			qcom_fb_set_quiet(1);

			/* Fastboot window, not a parking lot. The menu drains
			 * USB events too, so once the host has configured the
			 * device there is nothing left for this loop to do;
			 * staying here only hides the menu until someone presses
			 * Power.
			 *
			 * Without a host, leave after a bounded number of polls.
			 * This is a counter rather than a timeout because there is
			 * no clock here; the bound is generous so it cannot expire
			 * in the middle of real enumeration. */
			for (tries = 0U; ; tries++) {
				int pw;

				/* Liveness. The D-cache is off, so everything runs at
				 * DRAM speed and "MARK-D never printed" may just mean
				 * "still going". A counter separates slow from hung. */
				if ((tries & 0xFFU) == 0U) {
					qcom_usb_show_progress(tries);
				}

				(void)qcom_usb_poll_events();

				if (qcom_usb_boot_requested()) {
					uart_puts_all("[mk] usb: boot requested\r\n");
					break;
				}

#if defined(MK_USB_AUTO_EXIT)
				if (qcom_usb_bulk_ready()) {
					uart_puts_all("[mk] usb: configured; menu handoff at 0x");
					uart_puthex64_all(tries);
					uart_puts_all("\r\n");
					break;
				}
				if (tries >= 2000000U) {
					uart_puts_all("[mk] usb: no fastboot host; menu handoff at 0x");
					uart_puthex64_all(tries);
					uart_puts_all("\r\n");
					break;
				}
#endif

				/* Poll the power key rarely: it is an SPMI transaction
				 * on a different bus, issued while USB DMA is live, and
				 * running it every pass is both slow and a needless
				 * source of bus contention. */
				if ((tries & 0x3FFU) == 0U) {
					pw = qcom_key_power_held();
					if (pw && !prev_pw) {
						break;
					}
					prev_pw = pw;
				}
			}

			qcom_fb_set_quiet(0);
			uart_puts_all("[mk] MARK-D poll loop exited\r\n");
			qcom_usb_dump_trace();
		}
	}
	uart_puts_all("[mk] MARK-E usb block exited\r\n");
#endif

#if defined(MK_DEVICE_HAS_FASTBOOT_USB)
	/* The host can ask for recovery explicitly ("oem recovery" or
	 * "fastboot reboot recovery") after flashing it. Honour that before
	 * showing the menu, which would otherwise need a key press. */
	if (qcom_usb_recovery_requested()) {
		uart_puts_all("[mk] usb: recovery requested\r\n");
		boot_recovery(fdt_ptr);
	}
#endif

	/* Both halves exist now — framebuffer out, PMIC keys in — so the
	 * bootloader can ask instead of guessing. The timeout is in polls rather
	 * than seconds; see qcom_menu.c for why there is no real clock here.
	 * "oem boot" over USB skips the menu entirely for chainload tests. */
	uart_puts_all("[mk] MARK-F entering menu\r\n");
#if defined(MK_DEVICE_HAS_FASTBOOT_USB)
	if (!qcom_usb_boot_requested())
#endif
	{
#if defined(MK_DEVICE_HAS_FASTBOOT_USB)
		/* Poll-tick countdown, not seconds. Profiles that are still
		 * bringing up the payload behind the default entry override
		 * this with MENU_TIMEOUT_USB=0xFFFFFFFF to wait for a key. */
#ifndef MK_MENU_TIMEOUT_USB
#define MK_MENU_TIMEOUT_USB 36U
#endif
		menu_action_t act = qcom_menu_run(MK_MENU_TIMEOUT_USB);
#else
		/* Without a USB backend, delay_poll() is just 2000 stub
		 * calls and 36 ticks elapse in milliseconds — the menu
		 * flashes up and auto-boots before anyone can look at it.
		 * Devices whose only diagnostic is the screen get a dwell a
		 * human can actually see. */
		menu_action_t act = qcom_menu_run(30000U);
#endif

		if (act == MENU_RECOVERY) {
			boot_recovery(fdt_ptr);
		}
		if (act == MENU_REBOOT) {
			qcom_fb_clear(0x00000000U);
			reboot_normal();
		}
		if (act == MENU_POWEROFF) {
			/* A real power off needs a PMIC write, and qcom_spmi.c is
			 * read-only. Offer the honest thing instead of pretending:
			 * park, and let POWER get back to fastboot. */
			qcom_fb_clear(0x00000000U);
			uart_puts_all("[mk] power off needs a PMIC write path — not yet\r\n");
			wait_power_then_fastboot();
		}
	}

	if (!mk_find_boot_partition(&boot_lba)) {
		uart_puts_all("[mk] " BOOT_LABEL " not found; is PeacockOS installed?\r\n");
		wait_power_then_fastboot();
		/* Yellow, not red: the eMMC read path WORKED, there is simply no
		 * PeacockOS on this phone yet. Distinguishing these two is the
		 * whole reason for the bands. */
		return;
	}


	uart_puts_all("[mk] booting from lba=0x");
	uart_puthex64_all(boot_lba);
	uart_puts_all("\r\n");

	/* Does not return on success. If it returns, the boot failed and the
	 * caller (entry.S) parks — a wedged phone is recoverable with fastboot,
	 * a half-booted one is not. */
	mk_ui_boot_status("BOOTING PEACOCKOS");
#if defined(MK_DEVICE_HAS_FASTBOOT_USB)
	{
		const char *override_path = qcom_usb_boot_kernel_path();

		if (override_path != 0) {
			mk_boot_linux_file(fdt_ptr, boot_lba, override_path);
		} else {
			mk_boot_linux(fdt_ptr, boot_lba);
		}
	}
#else
	mk_boot_linux(fdt_ptr, boot_lba);
#endif
	uart_puts_all("[mk] handoff returned — boot failed\r\n");
}

/* Called from the exception vectors in entry.S.
 *
 * Prints and parks. Previously VBAR_EL2 still pointed at ABL's table, so a
 * fault jumped into firmware that had already been torn down — the CPU simply
 * stopped and every hardware bug looked like "it hangs". ESR names the class
 * (0x25 = data abort, 0x2f = SError), FAR the address that faulted. */
void mk_stage0_fault(uint64_t esr, uint64_t far, uint64_t elr);

void mk_stage0_fault(uint64_t esr, uint64_t far, uint64_t elr)
{
	/* The handler itself prints through the framebuffer, which is exactly
	 * the thing most likely to be at fault when a bad scanout address is
	 * being drawn to. A second fault on the same EL re-enters this
	 * function; without this guard it recurses until the stack dies and
	 * the reset below is never reached, turning "we took an abort" back
	 * into "the phone froze". One attempt at diagnostics, then reset. */
	static volatile uint32_t in_fault;

	if (in_fault == 0U) {
		in_fault = 1U;

		/* Exceptions are the one thing that must reach the screen even
		 * with the console mirror off (the mirror is off because each
		 * line flushes the framebuffer and stalls USB). */
		qcom_fb_set_console_mirror(1);

		uart_puts_all("\r\n[mk] *** EXCEPTION ***\r\n[mk] ESR=0x");
		uart_puthex64_all(esr);
		uart_puts_all("  EC=0x");
		uart_puthex64_all((esr >> 26) & 0x3FU);
		uart_puts_all("\r\n[mk] FAR=0x");
		uart_puthex64_all(far);
		uart_puts_all("\r\n[mk] ELR=0x");
		uart_puthex64_all(elr);
		uart_puts_all("\r\n");

		/* An exception that prints and resets within a few
		 * milliseconds is indistinguishable from a freeze with no
		 * diagnostics at all. Mark it in red and sit here long
		 * enough to read or photograph the registers above. The
		 * spin touches only the stack; if the fault came from a
		 * bad framebuffer, the red bar itself faults and the
		 * guard at the top sends us straight to reset. */
		qcom_fb_fill_rect(0U, 0U, qcom_fb_width(), 24U, FB_RED);
		{
			volatile uint32_t spin;

			for (spin = 0U; spin < 60000000U; spin++) {
				if ((spin & 0xFFFFFU) == 0U) {
					pet_wdt();
				}
			}
		}
	}

	/* Reboot rather than park.
	 *
	 * Both debug channels (UART and framebuffer) die at the same instant
	 * once the USB controller is running, so "the phone stopped printing"
	 * cannot distinguish a CPU stalled on a bus access from a CPU that took
	 * an abort into a handler whose own UART writes go nowhere. A reset is
	 * the one signal that survives a dead UART: if the device reboots where
	 * it used to freeze, the freeze was an exception, and ESR/FAR above are
	 * the answer. If it still freezes, the CPU never got here and the stall
	 * is in hardware -- an access that never returns.
	 *
	 * PSCI first, then the same PS_HOLD drop reboot_normal() uses. Without
	 * the fallback, a PSCI that returns (or an SMC that never resets)
	 * turned every fault back into the silent wfe loop this handler exists
	 * to eliminate. */
	psci_system_reset();

	*((volatile uint32_t *)(uintptr_t)PSHOLD_BASE) = 0U;
	__asm__ volatile("dsb sy" : : : "memory");

	for (;;) {
		__asm__ volatile("wfe");
	}
}
