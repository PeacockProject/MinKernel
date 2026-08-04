/* qcom_spmi.c — PMIC arbiter (SPMI) reads on SM6125.
 *
 *     spmi@1c40000 { compatible = "qcom,spmi-pmic-arb";
 *         reg = <0x01c40000 0x1100>,    // "core"
 *               <0x01e00000 0x2000000>, // "chnls"
 *               <0x03e00000 0x100000>,  // "obsrvr"
 *               <0x03f00000 0xa0000>,   // "intr"
 *               <0x01c0a000 0x26000>;   // "cnfg"
 *     };
 *
 * You cannot address a PMIC register directly. Each PMIC peripheral has a
 * PPID (sid<<8 | addr>>8), and the arbiter owns a table mapping PPID to an
 * "APID" channel; reads go through the channel, not the PPID. So the sequence
 * is: find our APID by scanning the table, then issue a read command on that
 * channel and collect the result.
 *
 * The table's location and the channel stride differ by arbiter version, which
 * is why the version register is read first rather than assumed. v5 (SDM845
 * era onward, which is what SM6125 reports) keeps the mapping in "cnfg" as one
 * 32-bit PPID per APID, and observer-mode reads live in "obsrvr".
 *
 * READ-ONLY. No writes to the PMIC at all — see the header.
 */

#include "qcom_spmi.h"
#include "qcom_uart.h"

#define ARB_CORE        0x01C40000UL
#define ARB_CHNLS       0x01E00000UL
#define ARB_OBSRVR      0x03E00000UL
#define ARB_CNFG        0x01C0A000UL

/* core */
#define PMIC_ARB_VERSION            0x0000
#define PMIC_ARB_VERSION_V2_MIN     0x20010000U
#define PMIC_ARB_VERSION_V3_MIN     0x30000000U
#define PMIC_ARB_VERSION_V5_MIN     0x50000000U

/* cnfg: one 32-bit PPID entry per APID */
#define ARB_REG_CHNL(apid)          (0x0800 + 0x4 * (apid))
#define MAX_APID                    512U

/* per-channel command/status/data, observer mode */
#define OBS_CHNL_STRIDE             0x80U
#define OBS_CMD                     0x00
#define OBS_STATUS                  0x08
#define OBS_RDATA0                  0x18

#define OPC_EXT_READL               1U   /* extended register read, long addr */
#define STATUS_DONE                 (1U << 0)
#define STATUS_FAILURE              (1U << 1)
#define STATUS_DENIED               (1U << 2)
#define STATUS_DROPPED              (1U << 3)

#define POLL_LIMIT                  100000U

static uint8_t g_ready;
static uint32_t g_version;

static inline uint32_t r32(unsigned long a) { return *(volatile uint32_t *)a; }
static inline void w32(unsigned long a, uint32_t v) { *(volatile uint32_t *)a = v; }

int qcom_spmi_init(void)
{
	if (g_ready != 0U) {
		return 1;
	}
	g_version = r32(ARB_CORE + PMIC_ARB_VERSION);
	if (g_version == 0U || g_version == 0xFFFFFFFFU) {
		uart_puts_all("[mk] spmi: arbiter not responding\r\n");
		return 0;
	}
	if (g_version < PMIC_ARB_VERSION_V2_MIN) {
		/* v1 puts the mapping somewhere else entirely and is not present
		 * on this SoC; refuse rather than read a bogus table. */
		uart_puts_all("[mk] spmi: unsupported arbiter version\r\n");
		return 0;
	}
	g_ready = 1U;
	uart_puts_all("[mk] spmi: arb version=");
	uart_put_hex64(g_version);
	uart_puts_all("\r\n");
	/* The PPID field position differs between arbiter generations, and one
	 * wrong shift means every lookup misses (as it just did). Print a few
	 * live entries so the real encoding is visible rather than assumed. */
	{
		uint32_t k;
		uint32_t shown = 0U;
		/* The channel map lives in a different region depending on
		 * arbiter generation, and reading the wrong one yields a table
		 * of identical values (observed: every entry 0x4) rather than
		 * distinct PPIDs. Print both so the real one is obvious. */
		(void)shown;
		for (k = 0U; k < 4U; k++) {
			uart_puts_all("[mk] spmi: core[");
			uart_put_hex64(k);
			uart_puts_all("]=");
			uart_put_hex64(r32(ARB_CORE + ARB_REG_CHNL(k)));
			uart_puts_all(" cnfg[");
			uart_put_hex64(k);
			uart_puts_all("]=");
			uart_put_hex64(r32(ARB_CNFG + ARB_REG_CHNL(k)));
			uart_puts_all("\r\n");
		}
	}
	return 1;
}

/* Scan the arbiter's PPID table for the channel that owns this peripheral.
 * Linear scan: it runs once per read of a given peripheral, and stage0 reads a
 * couple of registers per boot — not worth caching complexity. */
static int find_apid(uint16_t ppid, uint32_t *out_apid)
{
	uint32_t i;
	for (i = 0U; i < MAX_APID; i++) {
		/* v5 keeps the channel map in "core"; older parts in "cnfg".
		 * Check both rather than branch on a version we have only one
		 * sample of. */
		uint32_t ent = r32(ARB_CORE + ARB_REG_CHNL(i));
		if (ent == 0U || ent == 0xFFFFFFFFU) {
			ent = r32(ARB_CNFG + ARB_REG_CHNL(i));
		}
		/* Entry encodes the PPID in bits 0..15 with a valid bit high up;
		 * an unprogrammed slot reads as 0 or all-ones. */
		if (ent == 0U || ent == 0xFFFFFFFFU) {
			continue;
		}
		/* The PPID sits in bits 19:8, NOT the low 16. Masking the low
		 * half compares against the wrong field and never matches —
		 * which is exactly the "no channel for peripheral" seen on
		 * device. PPID itself is 12 bits: sid(4) << 8 | addr>>8. */
		if ((uint16_t)((ent >> 8) & 0xFFFU) == ppid) {
			*out_apid = i;
			return 1;
		}
	}
	return 0;
}

int qcom_spmi_read8(uint8_t sid, uint16_t addr, uint8_t *out)
{
	uint32_t apid = 0U;
	uint16_t ppid;
	unsigned long chnl;
	uint32_t status;
	uint32_t i;
	uint32_t cmd;

	if (out == 0) {
		return 0;
	}
	if (qcom_spmi_init() == 0) {
		return 0;
	}

	ppid = (uint16_t)((((uint16_t)sid & 0xFU) << 8) | (addr >> 8));
	if (!find_apid(ppid, &apid)) {
		uart_puts_all("[mk] spmi: no channel for peripheral\r\n");
		return 0;
	}

	chnl = ARB_OBSRVR + ((unsigned long)apid * OBS_CHNL_STRIDE);

	/* opcode | sid | address | byte count-1 */
	cmd = (OPC_EXT_READL << 27) |
	      ((uint32_t)(sid & 0xFU) << 20) |
	      ((uint32_t)(addr & 0xFFU) << 4) |
	      0U;
	w32(chnl + OBS_CMD, cmd);

	for (i = 0U; i < POLL_LIMIT; i++) {
		status = r32(chnl + OBS_STATUS);
		if ((status & STATUS_DONE) != 0U) {
			if ((status & (STATUS_FAILURE | STATUS_DENIED |
			               STATUS_DROPPED)) != 0U) {
				return 0;
			}
			*out = (uint8_t)(r32(chnl + OBS_RDATA0) & 0xFFU);
			return 1;
		}
	}
	uart_puts_all("[mk] spmi: read timed out\r\n");
	return 0;
}
