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
 *
 * KNOWN BUG — reads land on the WRONG PERIPHERAL.
 *
 * On device this returns plausible, varied, repeatable data, so the arbiter is
 * responding and the channel lookup finds an apid. But the values are not the
 * PON's: reading pon@800 + 0x05 (PERPH_SUBTYPE) gives 0x09, and the vendor
 * driver (ginkgo-kernel drivers/input/misc/qpnp-power-on.c) defines the only
 * valid subtypes as 0x01..0x05. PERPH_TYPE came back 0x16.
 *
 * That is why key state never made sense in either polarity: RT_STS read a
 * steady 0x02 with nothing pressed, which cannot be reconciled with the vendor
 * driver's mapping (KPDPWR_N = BIT(0), RESIN_N = BIT(1), set = pressed).
 *
 * So the remaining error is in addressing, not polarity. Suspects, in order:
 *   1. The command's address field. This sends (addr & 0xFF) << 4 on the
 *      assumption that the channel already selects the peripheral. If the
 *      hardware instead wants the full 16-bit address, every read lands at the
 *      right offset in the wrong peripheral — which matches the symptom.
 *   2. The observer channel base/stride. 0x1000 was inferred from the window
 *      size rather than confirmed; a wrong base with a valid-looking status
 *      register would read exactly like this.
 *   3. The PPID decode. (ent >> 8) & 0xFFF produced a table that looks correct
 *      (0x004, 0x008, 0x060, 0x070, 0x204, 0x208 — plausible peripherals), but
 *      "looks plausible" is what got us here.
 *
 * Resolve by reading the PMIC-ARB v5 documentation or Linux's
 * drivers/spmi/spmi-pmic-arb.c properly, rather than another guess. Verify with
 * PERPH_SUBTYPE == 0x01..0x05 before trusting any key state again.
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
#define OBS_CHNL_STRIDE             0x1000U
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
/* Per-channel offset in the observer region. Determined once by probe rather
 * than assumed: the wrong stride lands on a register that happens to read as
 * "done" with zero data, which for active-low keys reports every button held —
 * a wrong answer that looks like a right one. */
static unsigned long g_obs_stride = OBS_CHNL_STRIDE;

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
	uart_puts_all("[mk] spmi: arb v=");
	uart_put_hex64(g_version);
	uart_puts_all("\r\n");
	return 1;
}

/* Scan the arbiter's PPID table for the channel that owns this peripheral.
 * Linear scan: it runs once per read of a given peripheral, and stage0 reads a
 * couple of registers per boot — not worth caching complexity. */
static int find_apid(uint16_t ppid, uint32_t *out_apid)
{
	uint32_t i;
	for (i = 0U; i < MAX_APID; i++) {
		/* core only. Falling back to cnfg matched an unrelated table and
		 * produced a bogus channel whose reads return 0x00 — which, for
		 * active-low keys, reports every button held. A wrong answer is
		 * worse than no answer here. */
		uint32_t ent = r32(ARB_CORE + ARB_REG_CHNL(i));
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

/* Validate the read path against registers with known-good values instead of
 * sweeping strides. Every SPMI peripheral reports PERPH_TYPE at base+0x04 and
 * PERPH_SUBTYPE at base+0x05; PON reads type 0x01. If those come back right the
 * transport works and any wrong key state is a bit-mapping question — if they
 * read 0x00 like everything else, the transport is what is broken.
 *
 * (The previous version swept candidate strides, including 0x10000, which for
 * apid 0x41 addresses 0x410000 — outside the 0x100000 observer window. That
 * aborted the CPU and hung the phone. Do not probe past the window.) */
void qcom_spmi_probe_stride(uint8_t sid, uint16_t addr)
{
	uint8_t v;
	uint16_t base = (uint16_t)(addr & 0xFF00U);

	if (qcom_spmi_init() == 0) {
		return;
	}
	uart_puts_all("[mk] spmi: stride=");
	uart_put_hex64(g_obs_stride);
	uart_puts_all("\r\n");

	v = 0xEEU;
	uart_puts_all("[mk] spmi: PERPH_TYPE(exp 0x01)=");
	if (qcom_spmi_read8(sid, (uint16_t)(base + 0x04U), &v)) {
		uart_put_hex64(v);
	} else {
		uart_puts_all("READ-FAILED");
	}
	uart_puts_all("\r\n");

	v = 0xEEU;
	uart_puts_all("[mk] spmi: PERPH_SUBTYPE=");
	if (qcom_spmi_read8(sid, (uint16_t)(base + 0x05U), &v)) {
		uart_put_hex64(v);
	} else {
		uart_puts_all("READ-FAILED");
	}
	uart_puts_all("\r\n");

	v = 0xEEU;
	uart_puts_all("[mk] spmi: RT_STS(exp nonzero)=");
	if (qcom_spmi_read8(sid, addr, &v)) {
		uart_put_hex64(v);
	} else {
		uart_puts_all("READ-FAILED");
	}
	uart_puts_all("\r\n");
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

	chnl = ARB_OBSRVR + ((unsigned long)apid * g_obs_stride);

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
