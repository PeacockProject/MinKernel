/* stage0.c — Qualcomm SM6125 chainloader entry.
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
#include "mk_boot.h"
#include "mk_fdt.h"
#include "qcom_menu.h"
#include "qcom_usb.h"

#define BOOT_LABEL      "peacock_boot"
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

static int find_boot_partition(uint64_t *out_lba)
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

/* Reset control, taken from trinket.dtsi and drivers/power/reset/msm-poweroff.c
 * rather than guessed:
 *
 *     qcom,msm-imem            reg = <0xc125000 0x1000>
 *     restart_reason@65c       reg = <0x65c 4>        -> 0x0c12565c
 *     qcom,pshold  pshold-base reg = <0x440b000 0x4>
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
#define IMEM_RESTART_REASON   0x0C12565CULL
#define PSHOLD_BASE           0x0440B000ULL
#define RESTART_BOOTLOADER    0x77665500U

/* PM6125 PON, same SID/base the key code already uses. SOFT_RB_SPARE survives
 * the SoC reset that wipes IMEM, which is why ABL trusts it. */
#define PON_SID               0x0U
#define PON_SOFT_RB_SPARE     0x088FU
#define PON_REASON_BOOTLOADER 0x02U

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

static void reboot_to_fastboot(void)
{
	volatile uint32_t *reason =
		(volatile uint32_t *)(uintptr_t)IMEM_RESTART_REASON;
	volatile uint32_t *pshold =
		(volatile uint32_t *)(uintptr_t)PSHOLD_BASE;
	uint8_t rb = 0U;

	uart_puts_all("[mk] rebooting to fastboot\r\n");

	/* THE part that matters. ABL decides on fastboot from PON SOFT_RB_SPARE
	 * alone — mainline writes only this and it works; the IMEM magic below is
	 * downstream belt-and-braces that this ABL ignores.
	 *
	 * GEN2 PON (PM6125 reports subtype 0x04): reason << 1 under mask 0xFE, so
	 * bootloader = 0x02 << 1 = 0x04. Read-modify-write, because bit 0 is not
	 * ours to clear. */
	if (qcom_spmi_read8(PON_SID, PON_SOFT_RB_SPARE, &rb)) {
		rb = (uint8_t)((rb & 0x01U) |
		               ((PON_REASON_BOOTLOADER << 1) & 0xFEU));
		if (qcom_spmi_write8(PON_SID, PON_SOFT_RB_SPARE, rb)) {
			uart_puts_all("[mk] reboot: pon reason set\r\n");
		} else {
			uart_puts_all("[mk] reboot: pon write FAILED\r\n");
		}
	} else {
		uart_puts_all("[mk] reboot: pon read failed\r\n");
	}

	/* Harmless, and keeps a downstream-style bootloader happy too. */
	*reason = RESTART_BOOTLOADER;
	__asm__ volatile("dsb sy" : : : "memory");

	/* One press, not two. The second press existed only to hold the reboot
	 * log on screen long enough to read the SPMI ownership values; those are
	 * known now, so it is just friction. */

	/* PSCI first — the path mainline takes. PS_HOLD is the fallback for
	 * firmware without PSCI, and is known to work here. */
	uart_puts_all("[mk] reboot: PSCI SYSTEM_RESET\r\n");
	psci_system_reset();

	uart_puts_all("[mk] reboot: PSCI returned, dropping PS_HOLD\r\n");
	*pshold = 0U;
	__asm__ volatile("dsb sy" : : : "memory");

	uart_puts_all("[mk] reboot: no reset happened\r\n");
	for (;;) { }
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
	qcom_spmi_dump_owner(0x0U, 0x0800U);
	uart_puts_all("[mk] press POWER to reboot to fastboot\r\n");
	qcom_fb_puts("\r\n  press POWER to reboot to fastboot\r\n");

	for (;;) {
		int pw = qcom_key_power_held();

		if (pw && !prev) {
			reboot_to_fastboot();
		}
		prev = pw;
	}
}

void mk_stage0_main(uint64_t fdt_ptr);

void mk_stage0_main(uint64_t fdt_ptr)
{
	uint64_t boot_lba = 0ULL;

	mk_stage0_uart_init();

	/* Clear ABL's splash and post the first band immediately: if you see a
	 * black screen with one white stripe, entry.S, the stack, BSS and C are
	 * all working — which a frozen Redmi logo could never tell you. */
	qcom_fb_init((const void *)(uintptr_t)fdt_ptr);
	qcom_fb_clear(0x00000000U);
	uart_puts_all("mk stage0: alive (entry, stack, bss, C ok)\r\n");
	uart_puts_all("\r\n[mk] stage0 (SM6125/trinket) entered, fdt=0x");
	uart_puthex64_all(fdt_ptr);
	uart_puts_all("\r\n");

	/* Inherit ABL's cmdline so mk_boot can decide what to keep. This is the
	 * whole reason for a second stage: ABL appends Android-shaped arguments
	 * that a mainline kernel does not want, and here we get to choose. */
	mk_stage0_qcom_set_abl_bootargs(
		mk_fdt_find_chosen_string((const void *)(uintptr_t)fdt_ptr,
		                          "bootargs"));

	if (!mk_stage0_storage_init()) {
		uart_puts_all("[mk] emmc: FAILED - controller not responding\r\n");
		return;
	}
	uart_puts_all("emmc: controller ok\r\n");

	/* Key probe first: USB poll loop exits on POWER, so SPMI must be up. */
	if (!qcom_spmi_init()) {
		uart_puts_all("keys: SPMI ARBITER NOT RESPONDING\r\n");
	} else {
		int up = qcom_key_volup_held();
		int dn = qcom_key_voldown_held();
		int pw = qcom_key_power_held();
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

	/* USB gadget / fastboot bring-up. Handoff §6.1 XferNotReady status
	 * path is the current work item. POWER exits the poll loop to the menu.
	 * UART is the debug channel — watch /tmp/uart-live.log. */
#define USB_ENABLE 1
#if USB_ENABLE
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

			/* No iteration limit. This is fastboot: the device stays here until the user
	 * asks it to leave (POWER), not until an arbitrary counter runs out. The
	 * old bound expired while the host was still working and dropped the
	 * session into the menu mid-enumeration. */
	for (tries = 0U; ; tries++) {
				int pw;

				/* Liveness. The D-cache is off, so everything runs at
				 * DRAM speed and "MARK-D never printed" may just mean
				 * "still going". A counter separates slow from hung. */
				if ((tries & 0xFFU) == 0U) {
					qcom_usb_show_progress(tries);
				}
				if (0) {
					uart_puts_all("[mk] loop=0x");
					uart_puthex64_all(tries);
					uart_puts_all("\r\n");
				}

				(void)qcom_usb_poll_events();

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

	/* Both halves exist now — framebuffer out, PMIC keys in — so the
	 * bootloader can ask instead of guessing. The timeout is in polls rather
	 * than seconds; see qcom_menu.c for why there is no real clock here. */
	uart_puts_all("[mk] MARK-F entering menu\r\n");
	{
		menu_action_t act = qcom_menu_run(36U);

		if (act == MENU_RECOVERY) {
			qcom_fb_clear(0x00000000U);
			uart_puts_all("[mk] recovery selected (PRP not installed yet)\r\n");
			wait_power_then_fastboot();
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

	if (!find_boot_partition(&boot_lba)) {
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
	mk_boot_linux(fdt_ptr, boot_lba);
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
	uart_puts_all("\r\n[mk] *** EXCEPTION ***\r\n[mk] ESR=0x");
	uart_puthex64_all(esr);
	uart_puts_all("  EC=0x");
	uart_puthex64_all((esr >> 26) & 0x3FU);
	uart_puts_all("\r\n[mk] FAR=0x");
	uart_puthex64_all(far);
	uart_puts_all("\r\n[mk] ELR=0x");
	uart_puthex64_all(elr);
	uart_puts_all("\r\n");

	/* Reboot rather than park.
	 *
	 * Both debug channels (UART and framebuffer) die at the same instant
	 * once the USB controller is running, so "the phone stopped printing"
	 * cannot distinguish a CPU stalled on a bus access from a CPU that took
	 * an abort into a handler whose own UART writes go nowhere. A reset is
	 * the one signal that survives a dead UART: if the device reboots where
	 * it used to freeze, the freeze was an exception, and ESR/FAR above are
	 * the answer. If it still freezes, the CPU never got here and the stall
	 * is in hardware -- an access that never returns. */
	__asm__ volatile(
		"mov x0, #0x0009\n"
		"movk x0, #0x8400, lsl #16\n"
		"smc #0\n"
		: : : "x0", "x1", "x2", "x3", "memory");
}
