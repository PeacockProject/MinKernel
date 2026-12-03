/* qcom_spmi.c — PMIC arbiter (SPMI) reads on Qualcomm MSM SoCs.
 *
 * The arbiter's register windows and the geometry of its APID/channel map are
 * per-SoC; the addresses live in qcom_soc.h.
 *
 *     SM6125: spmi@1c40000 — arbiter v5. Mapping in "cnfg" at core+0x900,
 *             observer channels 0x80 apart, RW channels 0x10000 apart.
 *
 *     MSM8953: spmi@200f000 — arbiter v2/v3. Mapping in "cnfg" at core+0x800,
 *             both observer and RW channels 0x8000 apart with a 0x1000-per-EE
 *             term (pmic_arb_offset_v2 in drivers/spmi/spmi-pmic-arb.c).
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
 * VERIFIED ON HARDWARE (Redmi Note 8): PON PERPH_SUBTYPE reads 0x04
 * (PON_GEN2_PRIMARY), and PON_RT_STS tracks the volume-down key 0x00 -> 0x02.

 */

#include "qcom_spmi.h"
#include "qcom_soc.h"
#include "qcom_uart.h"

#define ARB_CORE        QCOM_SPMI_CORE
#define ARB_CHNLS       QCOM_SPMI_CHNLS
#define ARB_OBSRVR      QCOM_SPMI_OBSRVR
#define ARB_CNFG        QCOM_SPMI_CNFG

/* core */
#define PMIC_ARB_VERSION            0x0000
#define PMIC_ARB_VERSION_V2_MIN     0x20010000U
#define PMIC_ARB_VERSION_V3_MIN     0x30000000U
#define PMIC_ARB_VERSION_V5_MIN     0x50000000U

/* Channel map: one 32-bit PPID entry per APID, in the CORE region. The offset
 * differs by arbiter generation: 0x900 on v5, 0x800 on v2/v3. Using the wrong
 * one shifts the whole table by 64 entries, so lookups "succeed" against the
 * wrong APID and every read lands on an unrelated peripheral. */
#define ARB_REG_CHNL(apid)          (QCOM_SPMI_MAP_OFFSET + 0x4UL * (apid))
/* The APID table has to stay inside the "core" window: the kernel stops its
 * scan at core_size. SM6125 leaves 128 entries above 0x900; MSM8953 leaves 256
 * above 0x800. (The latter is also bounded by the 0x800000 chnls/obsrvr
 * windows, which hold exactly 256 channels at the v2/v3 0x8000 stride.) */
#define MAX_APID                    QCOM_SPMI_MAX_APID

/* Observer channel: base + EE*ee_stride + apid*obs_stride. qcom,ee is 0 on
 * both boards, but the EE term stays explicit: a non-zero EE on another board
 * would silently read another execution environment's channel. */
#define ARB_EE                      0U
#define OBS_CHNL_STRIDE             QCOM_SPMI_OBS_STRIDE
#define OBS_CMD                     0x00
#define OBS_STATUS                  0x08
#define OBS_RDATA0                  0x18

/* Read/write channels. v5 addresses them as 0x10000 * apid with no EE term;
 * v2/v3 use the same 0x8000 * apid + 0x1000 * ee formula as the observer
 * window. Reusing the observer arithmetic on v5 would land on an unrelated
 * peripheral and write to it, which is a far worse failure than a bad read. */
#define RW_CHNL_STRIDE              QCOM_SPMI_RW_STRIDE
#define RW_CMD                      0x00
#define RW_STATUS                   0x08
#define RW_WDATA0                   0x10

#define OPC_EXT_WRITEL              0U   /* extended register write, long addr */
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
/* Ownership table: cnfg + 0x700 + 4*apid, owner in the low 3 bits
 * (pmic_arb_apid_owner_v2, which v5 also uses). */
#define ARB_OWNER_REG(apid)         (0x0700UL + (4UL * (apid)))
#define OWNER_MASK                  0x7U

/* Find the APID for a peripheral, optionally requiring one this EE may WRITE.
 *
 * The subtlety that cost hours: on arbiter v5 a single PPID has MORE THAN ONE
 * APID — one per execution environment — specifically so several EEs can write
 * the same peripheral. _pmic_arb_read_apid_map() walks every entry and keeps
 * the one whose owner matches:
 *
 *     if (!valid || apidd->write_ee == pmic_arb->ee)
 *             bus->ppid_to_apid[ppid] = i | PMIC_ARB_APID_VALID;
 *
 * Returning the FIRST match instead landed on the EE-1-owned channel for PON,
 * whose write aborts the bus. That looked exactly like "this EE is not allowed
 * to write PON" and led to the wrong conclusion that mainline could not do it
 * either — it can, and does, because it selects the EE-0 alias.
 *
 * Reads do not care (the observer channel has no ownership check), so they keep
 * taking the first match. */
static int find_apid_ex(uint16_t ppid, uint32_t *out_apid, int need_write)
{
	uint32_t i;
	int have_any = 0;
	int have_owned = 0;
	uint32_t first = 0U;

	for (i = 0U; i < MAX_APID; i++) {
		uint32_t ent = r32(ARB_CORE + ARB_REG_CHNL(i));

		if (ent == 0U || ent == 0xFFFFFFFFU) {
			continue;
		}
		if ((uint16_t)((ent >> 8) & 0xFFFU) != ppid) {
			continue;
		}
		if (have_any == 0) {
			first = i;
			have_any = 1;
		}
		if (need_write == 0) {
			*out_apid = i;
			return 1;
		}
		if ((r32(ARB_CNFG + ARB_OWNER_REG(i)) & OWNER_MASK) == ARB_EE) {
			/* Keep the last EE-owned alias, matching the kernel. */
			*out_apid = i;
			have_owned = 1;
		}
	}

	if (have_owned) {
		return 1;
	}
	if (have_any) {
		/* No alias for this EE. Hand back the first so the caller can
		 * report it rather than silently doing nothing. */
		*out_apid = first;
		return need_write ? 0 : 1;
	}
	return 0;
}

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

	chnl = ARB_OBSRVR + (QCOM_SPMI_EE_STRIDE * ARB_EE) +
	       ((unsigned long)apid * g_obs_stride);

	/* opcode | sid | address | byte count-1 */
	/* v5 uses the v2 command format: opcode, register offset, byte count.
	 * The SID is NOT in the command — the channel already selects the
	 * peripheral, and setting those bits addresses something else. */
	cmd = (OPC_EXT_READL << 27) | ((uint32_t)(addr & 0xFFU) << 4) | 0U;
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

/* Write path. Deliberately narrow: this exists so the bootloader can leave a
 * restart reason in the PMIC and reboot into fastboot, which is the difference
 * between a test cycle costing seconds and costing a ten-second force-off.
 *
 * DOES NOT WORK ON A RETAIL ginkgo, kept for reference and for boards where the
 * EE does own the channel. Tested against PON SOFT_RB_SPARE (0x88F): the CPU
 * hangs on the channel access itself, before any status poll, so there is no
 * error to report — the bus aborts.
 *
 * The cause is ownership. pmic_arb_offset_v5() rejects a write when
 * apid_data[apid].write_ee != ee, and TZ/ABL owns the PON channel on a retail
 * phone. Unlike a denied transaction, an access to an unowned channel does not
 * set STATUS_DENIED; it wedges, exactly as the 0x410000 observer-stride probe
 * did. Verify ownership before calling this on a new board. */
/* Report the APID for a peripheral and which EE owns writes to it.
 *
 * From spmi-pmic-arb.c: pmic_arb_apid_owner_v2() reads cnfg + 0x700 + 4*apid,
 * and SPMI_OWNERSHIP_PERIPH2OWNER() takes the low three bits. pmic_arb_offset_v5()
 * refuses a write when that owner is not our EE.
 *
 * This exists because "the write hung" has two very different causes — a channel
 * this EE may not write, or a wrong address — and they need opposite fixes.
 * Mainline drives this exact register (the ginkgo DTS has pon@800 with
 * mode-bootloader), so if the owner turns out to be EE 0 then the transport here
 * is what is wrong, not the permissions. */
void qcom_spmi_dump_owner(uint8_t sid, uint16_t addr)
{
	uint32_t apid = 0U;
	uint16_t ppid;
	uint32_t own;

	if (qcom_spmi_init() == 0) {
		return;
	}
	ppid = (uint16_t)((((uint16_t)sid & 0xFU) << 8) | (addr >> 8));
	if (!find_apid(ppid, &apid)) {
		uart_puts_all("[mk] spmi: owner: no apid\r\n");
		return;
	}
	own = r32(ARB_CNFG + ARB_OWNER_REG(apid));

	{
		uint32_t wapid = 0U;
		if (find_apid_ex(ppid, &wapid, 1)) {
			uart_puts_all("[mk] spmi: writable apid=");
			uart_put_hex64(wapid);
			uart_puts_all(" owner=");
			uart_put_hex64(r32(ARB_CNFG + ARB_OWNER_REG(wapid))
			               & OWNER_MASK);
			uart_puts_all("\r\n");
		} else {
			uart_puts_all("[mk] spmi: NO writable apid for EE0\r\n");
		}
	}

	uart_puts_all("[mk] spmi: apid=");
	uart_put_hex64(apid);
	uart_puts_all(" ownreg=");
	uart_put_hex64(own);
	uart_puts_all(" write_ee=");
	uart_put_hex64(own & 0x7U);
	uart_puts_all(" (ours=0)\r\n");
}

int qcom_spmi_write8(uint8_t sid, uint16_t addr, uint8_t val)
{
	uint32_t apid = 0U;
	uint16_t ppid;
	unsigned long chnl;
	uint32_t status;
	uint32_t i;
	uint32_t cmd;

	if (qcom_spmi_init() == 0) {
		return 0;
	}

	ppid = (uint16_t)((((uint16_t)sid & 0xFU) << 8) | (addr >> 8));
	if (!find_apid_ex(ppid, &apid, 1)) {
		uart_puts_all("[mk] spmi: no writable channel for this EE\r\n");
		return 0;
	}

#if QCOM_SPMI_LEGACY_ARB
	chnl = ARB_CHNLS + (QCOM_SPMI_EE_STRIDE * ARB_EE) +
	       ((unsigned long)apid * RW_CHNL_STRIDE);
#else
	chnl = ARB_CHNLS + ((unsigned long)apid * RW_CHNL_STRIDE);
#endif

	/* Data first, then the command starts the transaction. */
	w32(chnl + RW_WDATA0, (uint32_t)val);
	cmd = (OPC_EXT_WRITEL << 27) | ((uint32_t)(addr & 0xFFU) << 4) | 0U;
	w32(chnl + RW_CMD, cmd);

	for (i = 0U; i < POLL_LIMIT; i++) {
		status = r32(chnl + RW_STATUS);
		if ((status & STATUS_DONE) != 0U) {
			if ((status & (STATUS_FAILURE | STATUS_DENIED |
			               STATUS_DROPPED)) != 0U) {
				uart_puts_all("[mk] spmi: write rejected st=");
				uart_put_hex64(status);
				uart_puts_all("\r\n");
				return 0;
			}
			return 1;
		}
	}
	uart_puts_all("[mk] spmi: write timed out\r\n");
	return 0;
}
