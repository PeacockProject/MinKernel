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

	/* Key probe, in words rather than colour: which key is held is exactly
	 * the kind of thing a colour code cannot convey to every reader, and a
	 * sentence says what a stripe cannot. */
	if (!qcom_spmi_init()) {
		uart_puts_all("keys: SPMI ARBITER NOT RESPONDING\r\n");
	} else {
		/* Sample all three FIRST: each read may log, and interleaving
		 * those logs into a half-printed line is how the last run came
		 * out unreadable. */
		int up = qcom_key_volup_held();
		int dn = qcom_key_voldown_held();
		int pw = qcom_key_power_held();
		{
			/* Acceptance test for the SPMI addressing: PON's
			 * PERPH_SUBTYPE must read 0x01..0x05 (vendor driver
			 * qpnp-power-on.c). Anything else means we are reading
			 * the wrong peripheral again and no key state below is
			 * trustworthy, however plausible it looks. */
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

	if (!find_boot_partition(&boot_lba)) {
		uart_puts_all("[mk] " BOOT_LABEL " not found; is PeacockOS installed?\r\n");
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
