/* qcom_usb.c — USB (dwc3) bring-up for fastboot on SM6125.
 *
 * Hardware, from the ginkgo mainline DTS:
 *
 *     usb@4ef8800  qcom,sm6125-dwc3   reg 0x04ef8800 0x400    (QSCRATCH wrapper)
 *       usb@4e00000  snps,dwc3        reg 0x04e00000 0xcd00   (controller core)
 *     phy@1613000  qcom,sm6115-qusb2-phy  reg 0x01613000 0x180
 *
 * Two facts shape the whole job:
 *
 *   maximum-speed = "high-speed"  — USB 2.0 only. No SuperSpeed, so there is no
 *   PIPE PHY, no SS link training, and none of the U1/U2 power-state handling
 *   that makes dwc3 gadget code so large.
 *
 *   ABL runs its OWN fastboot. That means the clocks, the PHY and quite possibly
 *   the controller are already initialised when we take over — so before writing
 *   a clock-controller driver, it is worth simply LOOKING. This file starts as a
 *   probe for exactly that reason: a read of GSNPSID either returns the Synopsys
 *   ID (0x5533xxxx) and the block is alive, or it returns garbage and we know we
 *   own the whole clock/PHY bring-up.
 *
 * entry.S disables the data cache before USB starts. DMA buffers use
 * physical addresses and the barriers in dma_clean/dma_inval below.
 *
 * NOTE: reads are NOT safe on an unpowered block. The first version of this
 * file probed GSNPSID before touching the clock controller and hung the phone —
 * an access to a collapsed power domain aborts the bus whether it is a read or
 * a write. qcom_gcc_usb_enable() has to run first, always.
 */

#include "qcom_usb.h"
#include "mk_winusb.h"
#include "qcom_soc.h"
#include "qcom_uart.h"
#include "qcom_gcc.h"
#include "qcom_fb.h"
#include "qcom_compat.h"
#include "qcom_storage.h"
#include "mk_common.h"
#include "mk_ext2.h"
#include "mk_boot.h"

/* Lightweight in-flight trace.
 *
 * uart_puts_all() mirrors to qcom_fb_puts(), which flushes the ENTIRE 10 MB
 * framebuffer out of cache — tens of milliseconds, far beyond what a USB
 * control transfer can absorb. qcom_fb_puts_at() flushes only the single text
 * row it touched, ~70x cheaper, and is not gated by quiet mode. That makes it
 * usable from inside the event path, where ordinary logging is not.
 *
 * The row shows the last step reached, so a wedge is readable off a frozen
 * screen instead of needing the code to survive long enough to print. */
/* In-memory trace.
 *
 * The GENI UART wedges when the USB block is active — the log ends mid-string
 * with garbage ("ta:") that exists nowhere in the image, i.e. an aborted
 * transmit, after which the console is dead and the CPU carries on invisibly.
 * poll_tx_done() is bounded so it cannot hang us, but it also cannot report
 * anything once wedged.
 *
 * So: record into RAM during the USB window, print afterwards. No UART traffic
 * at all while transfers are in flight, which also removes it as a suspect for
 * the millisecond deadlines. */
#define USB_TRACE_MAX 192U
static uint32_t g_trace[USB_TRACE_MAX];
static uint32_t g_trace_n;

/* Progress marker in IMEM.
 *
 * The UART wedges once USB is active and the in-RAM trace is useless if we
 * never reach the dump — which is the case, because the CPU stalls on a
 * register access inside the poll loop and MARK-D never prints.
 *
 * IMEM survives a warm reset. Stamp the step here before each risky access;
 * when the watchdog resets the phone, the NEXT boot reads it back and tells us
 * exactly which access never returned. 0x0c125000 is qcom,msm-imem; +0x6a0 is
 * well clear of restart_reason at +0x65c. */
#define IMEM_MK_STEP 0x0C1256A0UL

static void mark_step(uint32_t code)
{
	/* Disabled: this wrote IMEM on every poll pass. The marker never
	 * survived a power-cycle (read back as garbage, not our magic), so it
	 * bought nothing, and IMEM is TZ/ABL territory -- an MMIO write there in
	 * the hot loop is a plausible bus stall we do not need. */
	(void)code;
}

uint32_t qcom_usb_last_step(void);

uint32_t qcom_usb_last_step(void)
{
#if defined(MK_SOC_MSM8953)
	/* Do NOT touch 0x0C1256A0 here: that is trinket's IMEM. On msm8953
	 * the address does not decode, and reading it raises a synchronous
	 * external abort (ESR 0x96000010, DFSC 0x10, FAR 0xC1256A0) before
	 * USB probing even starts. mark_step() is disabled, so there is no
	 * stamp to read back on either SoC anyway. */
	return 0U;
#else
	return *(volatile uint32_t *)IMEM_MK_STEP;
#endif
}

static void trace(uint32_t tag, uint32_t val)
{
	if (g_trace_n + 1U < USB_TRACE_MAX) {
		g_trace[g_trace_n++] = tag;
		g_trace[g_trace_n++] = val;
	}
}

void qcom_usb_dump_trace(void);

void qcom_usb_dump_trace(void)
{
	uint32_t i;

	uart_puts_all("[mk] usb: --- trace ---\r\n");
	for (i = 0U; i + 1U < g_trace_n; i += 2U) {
		uart_puts_all("[mk] usb:  ");
		uart_put_hex64(g_trace[i]);
		uart_puts_all(" ");
		uart_put_hex64(g_trace[i + 1U]);
		uart_puts_all("\r\n");
	}
	uart_puts_all("[mk] usb: --- end ---\r\n");
}

/* Show a label plus a 32-bit value on the trace row. The copy loop stalling is
 * only possible if an address is bad, so the addresses have to be visible. */
static void usb_step_hex(const char *what, uint32_t v)
{
	static const char HEXD[16] = {'0','1','2','3','4','5','6','7',
	                              '8','9','a','b','c','d','e','f'};
	char buf[12];
	uint32_t i;

	for (i = 0U; i < 8U; i++) {
		buf[i] = HEXD[(v >> ((7U - i) * 4U)) & 0xFU];
	}
	buf[8] = '\0';
	/* NO framebuffer writes on the USB path. Proven by bisection: every
	 * "freeze" we chased through this file was the CPU dying inside a
	 * qcom_fb_puts_at() call, not in the USB logic around it. Replacing the
	 * markers in ep0_handle_setup() with UART made the code walk straight
	 * past the points it had died at for the whole session. Whatever the
	 * display path does once the USB controller is running DMA, it is not
	 * survivable -- so this helper keeps its formatting and emits nothing. */
	(void)what;
	(void)buf;
}

void qcom_usb_show_progress(uint32_t n)
{
	static const char HEXD[16] = {'0','1','2','3','4','5','6','7',
	                              '8','9','a','b','c','d','e','f'};
	char buf[10];
	uint32_t i;

	for (i = 0U; i < 8U; i++) {
		buf[i] = HEXD[(n >> ((7U - i) * 4U)) & 0xFU];
	}
	buf[8] = '\0';
	(void)buf;   /* see usb_step_hex(): the framebuffer is off-limits here */
}

static void usb_step(const char *what)
{
	pet_wdt();
	/* Safe again: fb_flush_range() no longer issues dc civac (that was what
	 * froze us right after SETUP — cache maintenance on Device-mapped
	 * framebuffer memory). This writes glyphs to one text row and nothing
	 * else, touches neither the UART nor the bus the USB block is using,
	 * and is the only channel that still works once GENI TX wedges. */
	(void)what;  /* see usb_step_hex(): the framebuffer is off-limits here */
}

/* Per-SoC addresses live in qcom_soc.h; the controller/wrapper register
 * offsets are the same Synopsys/Qualcomm layout on both parts. */
#define DWC3_BASE          QCOM_USB_DWC3_BASE
#define QSCRATCH_BASE      QCOM_USB_QSCRATCH_BASE
#define QUSB2_PHY_BASE     QCOM_USB_QUSB2_PHY_BASE

/* Global registers, offsets straight out of drivers/usb/dwc3/core.h. */
#define DWC3_GCTL          0xC110
#define DWC3_GSTS          0xC118
#define DWC3_GSNPSID       0xC120
#define DWC3_GUSB2PHYCFG0  0xC200
#define GUSB2PHYCFG_SUSPHY     (1U << 6)
#define GUSB2PHYCFG_ENBLSLPM   (1U << 8)
#define DWC3_GEVNTADRLO0   0xC400
#define DWC3_GEVNTADRHI0   0xC404
#define DWC3_GEVNTSIZ0     0xC408
#define DWC3_GEVNTCOUNT0   0xC40C
#define DWC3_DCFG          0xC700
#define DWC3_DCTL          0xC704
#define DWC3_DEVTEN        0xC708
#define DWC3_DALEPENA      0xC720
#define DWC3_DSTS          0xC70C

/* GSNPSID carries the core identity in the top 16 bits. Synopsys parts read
 * 0x5533xxxx (DWC_usb3) or 0x3331xxxx (DWC_usb31); anything else means we are
 * not looking at a powered dwc3. */
#define DWC3_GSNPSID_ID_MASK   0xFFFF0000U
#define DWC3_GSNPSID_USB3      0x55330000U
#define DWC3_GSNPSID_USB31     0x33310000U

/* Bits, from drivers/usb/dwc3/core.h. */
#define DWC3_GCTL_CORESOFTRESET   (1U << 11)
#define DWC3_GCTL_PRTCAPDIR_SHIFT 12
#define DWC3_GCTL_PRTCAP_MASK     (3U << 12)
#define DWC3_GCTL_PRTCAP_DEVICE   (2U << 12)
#define DWC3_GCTL_SCALEDOWN_MASK  (3U << 4)
#define DWC3_GCTL_DISSCRAMBLE     (1U << 3)

#define DWC3_DCTL_RUN_STOP        (1U << 31)
#define DWC3_DCTL_CSFTRST         (1U << 30)

#define DWC3_DCFG_HIGHSPEED       (0U << 0)
#define DWC3_DCFG_DEVADDR_MASK    (0x7FU << 3)

#define DWC3_GEVNTSIZ_INTMASK     (1U << 31)
#define DWC3_GEVNTCOUNT_MASK      0xFFFCU

/* Device event enables. THE CORE POSTS NOTHING UNLESS THESE ARE SET.
 *
 * This is why the previous build saw the link go ON/SUSPEND (which the hardware
 * tracks in DSTS regardless) while the event buffer stayed empty forever, and
 * why I was about to go and blame the SMMU. dwc3_gadget_enable_irq() sets these
 * and nothing works without it.
 *
 * Everything except Start/End-of-Frame, matching the driver: SOF at 8 kHz would
 * swamp a polling loop for no benefit. */
#define DWC3_DEVTEN_DISCONNEVTEN  (1U << 0)
#define DWC3_DEVTEN_USBRSTEN      (1U << 1)
#define DWC3_DEVTEN_CONNECTDONEEN (1U << 2)
#define DWC3_DEVTEN_ULSTCNGEN     (1U << 3)
#define DWC3_DEVTEN_WKUPEVTEN     (1U << 4)
#define DWC3_DEVTEN_U3L2L1SUSPEN  (1U << 6)
#define DWC3_DEVTEN_ERRTICERREN   (1U << 9)
#define DWC3_DEVTEN_CMDCMPLTEN    (1U << 10)
#define DWC3_DEVTEN_EVNTOVERFLOWEN (1U << 11)

/* Event buffer. dwc3 writes 4-byte events here and we drain them; 4 KiB is far
 * more than a bootloader will ever have outstanding. Must be physically
 * contiguous and aligned — it is DMA, written by the controller, not the CPU,
 * which is also why it is read back with cache maintenance below. */
#define EVT_BUF_BYTES             4096U
static uint32_t g_evt_buf[EVT_BUF_BYTES / 4] __attribute__((aligned(4096)));
static uint32_t g_evt_pos;
/* Printing is the slowest thing here (uncached framebuffer), so cap it: a host
 * retrying enumeration generates events faster than we can draw them. */
static uint32_t g_evt_printed;
void qcom_usb_handle_event(uint32_t evt);
void qcom_usb_ep0_init(void);

/* Cache maintenance for DMA. 64-byte lines on this part; buffers below are
 * aligned and padded to that so a maintenance op cannot catch a neighbour. */
#define DMA_LINE 64UL

/* No-ops now: entry.S clears SCTLR_EL2.C, so all Normal memory is
 * Non-cacheable and DMA is coherent by construction. The dc cvac/ivac versions
 * of these hung the CPU — under ABL's page tables the memory type of our BSS is
 * unknown, and cache maintenance on Device memory is not architecturally
 * guaranteed. A barrier is all that is required. */
static void dma_clean(const void *p, uint32_t len)
{
	(void)p; (void)len;
	__asm__ volatile("dsb sy" : : : "memory");
}

/* Invalidate, NOT clean+invalidate: civac would write our stale copy back over
 * data the controller just DMA'd in. */
static void dma_inval(const void *p, uint32_t len)
{
	(void)p; (void)len;
	__asm__ volatile("dsb sy" : : : "memory");
}

static inline uint32_t r32(unsigned long a)
{
	return *(volatile uint32_t *)a;
}

static inline void w32(unsigned long a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
	__asm__ volatile("dsb sy" : : : "memory");
}

static void put_reg(const char *name, unsigned long addr)
{
	uart_puts_all(name);
	uart_puts_all("=0x");
	uart_put_hex64(r32(addr));
	uart_puts_all("\r\n");
}

int qcom_usb_probe(void)
{
	uint32_t id;

	/* Power and clocks FIRST. The previous version read GSNPSID straight away
	 * and hung: an access to a collapsed power domain aborts on the bus, so
	 * "read-only is safe" is simply not true here. */
	if (!qcom_gcc_usb_enable()) {
		uart_puts_all("[mk] usb: no power to the USB island\r\n");
		return 0;
	}

#if !defined(MK_SOC_MSM8953)
	/* SMMU state for OUR stream, printed while the UART still works.
	 *
	 * The phone HARD-RESETS during USB (ABL logs PONReason HARD_RESET), which
	 * on Qualcomm is what an unrecoverable NoC error escalates to. dwc3 is
	 * behind apps_smmu with StreamID 0x100 (DT: iommus = <&apps_smmu 0x100 0>),
	 * so a DMA to an address the SMMU will not translate is the obvious
	 * candidate. Offsets from drivers/iommu/arm/arm-smmu/arm-smmu.h:
	 *   sCR0 GR0+0x00 (CLIENTPD bit0, USFCFG bit10), ID0 GR0+0x20 (NUMSMRG 7:0)
	 *   SMR(n) GR0+0x800+4n (VALID bit31, MASK 31:16, ID 15:0)
	 *   S2CR(n) GR0+0xC00+4n (TYPE 17:16: 0=TRANS 1=BYPASS 2=FAULT)
	 *   sGFSR GR0+0x48, sGFSYNR0/1/2 GR0+0x50/54/58
	 */
	{
		unsigned long gr0 = 0x0C600000UL;
		uint32_t scr0 = r32(gr0 + 0x00U);
		uint32_t id0  = r32(gr0 + 0x20U);
		uint32_t nsmr = id0 & 0xFFU;
		uint32_t i;

		uart_puts_all("[mk] smmu: sCR0=0x");
		uart_puthex64_all(scr0);
		uart_puts_all(" CLIENTPD=");
		uart_puthex64_all(scr0 & 1U);
		uart_puts_all(" USFCFG=");
		uart_puthex64_all((scr0 >> 10) & 1U);
		uart_puts_all(" nSMR=0x");
		uart_puthex64_all(nsmr);
		uart_puts_all("\r\n[mk] smmu: sGFSR=0x");
		uart_puthex64_all(r32(gr0 + 0x48U));
		uart_puts_all(" SYNR1=0x");
		uart_puthex64_all(r32(gr0 + 0x54U));
		uart_puts_all("\r\n");

		if (nsmr > 128U) {
			nsmr = 128U;
		}
		for (i = 0U; i < nsmr; i++) {
			uint32_t smr = r32(gr0 + 0x800U + (4U * i));
			uint32_t sid;
			uint32_t msk;

			if ((smr & 0x80000000U) == 0U) {
				continue;
			}
			sid = smr & 0xFFFFU;
			msk = (smr >> 16) & 0x7FFFU;
			if (((0x100U & ~msk) != (sid & ~msk))) {
				continue;
			}
			uart_puts_all("[mk] smmu: SID 0x100 matches SMR[");
			uart_puthex64_all(i);
			uart_puts_all("] S2CR=0x");
			uart_puthex64_all(r32(gr0 + 0xC00U + (4U * i)));
			uart_puts_all(" TYPE=");
			uart_puthex64_all((r32(gr0 + 0xC00U + (4U * i)) >> 16) & 3U);
			uart_puts_all("\r\n");

			/* DO NOT write S2CR. Verified on hardware: writing
			 * (1<<16) to request BYPASS reads back as 0x00020000,
			 * i.e. TYPE=2 = FAULT -- the write is transformed, not
			 * applied, and the USB block then dies immediately after
			 * this point instead of reaching device init. SMMU global
			 * registers are frequently secure-only on Qualcomm.
			 *
			 * Leave the stream as ABL configured it (TYPE=0,
			 * TRANSLATION via context bank 1). Note event-buffer DMA
			 * DOES work under that mapping, so ABL's tables evidently
			 * cover DRAM and the SMMU may not be the fault at all.
			 * Never touch sCR0.CLIENTPD -- it bypasses every master. */


		}
	}
#endif /* !MK_SOC_MSM8953 — msm8953 dwc3 has no iommus in its DTS */

	uart_puts_all("[mk] usb: probing dwc3 at 0x");
	uart_put_hex64(DWC3_BASE);
	uart_puts_all("\r\n");

	id = r32(DWC3_BASE + DWC3_GSNPSID);
	uart_puts_all("[mk] usb: GSNPSID=0x");
	uart_put_hex64(id);
	uart_puts_all("\r\n");

	if ((id & DWC3_GSNPSID_ID_MASK) != DWC3_GSNPSID_USB3 &&
	    (id & DWC3_GSNPSID_ID_MASK) != DWC3_GSNPSID_USB31) {
		/* Reads as 0 or all-ones when the block is unclocked or held in
		 * reset. Either way we cannot skip the clock/PHY work. */
		uart_puts_all("[mk] usb: no dwc3 signature — block unclocked "
		              "or in reset\r\n");
		return 0;
	}

	uart_puts_all("[mk] usb: dwc3 alive, revision 0x");
	uart_put_hex64(id & 0xFFFFU);
	uart_puts_all("\r\n");

	/* State ABL left behind. DSTS bits 0..2 are the link state and bit 3 the
	 * device controller halted flag; DCFG's low 3 bits are the assigned
	 * device address, which is non-zero only if a host has enumerated us —
	 * i.e. if ABL's fastboot was actually talking to a PC. */
	put_reg("[mk] usb: GCTL       ", DWC3_BASE + DWC3_GCTL);
	put_reg("[mk] usb: GSTS       ", DWC3_BASE + DWC3_GSTS);
	put_reg("[mk] usb: GUSB2PHYCFG", DWC3_BASE + DWC3_GUSB2PHYCFG0);
	put_reg("[mk] usb: DCFG       ", DWC3_BASE + DWC3_DCFG);
	put_reg("[mk] usb: DCTL       ", DWC3_BASE + DWC3_DCTL);
	put_reg("[mk] usb: DSTS       ", DWC3_BASE + DWC3_DSTS);

	/* The QSCRATCH wrapper is Qualcomm's glue around the Synopsys core. If it
	 * reads back too, the whole USB island is clocked and the remaining work
	 * is gadget-side rather than power-side. */
	uart_puts_all("[mk] usb: QSCRATCH+0x00=0x");
	uart_put_hex64(r32(QSCRATCH_BASE));
	uart_puts_all("\r\n");

#if !defined(MK_SOC_MSM8953)
	/* PHY registers are only meaningful once its own clocks are up; reading
	 * is still safe on SM6125 and a plausible value is a good sign. On
	 * MSM8953 the AHB2PHY bridge is not open until qcom_usb_phy_init()
	 * configures it, so the first PHY access belongs there. */
	uart_puts_all("[mk] usb: QUSB2 PHY+0x00=0x");
	uart_put_hex64(r32(QUSB2_PHY_BASE));
	uart_puts_all("\r\n");
#endif

	return 1;
}

/* Bring the controller up in device mode and start it.
 *
 * Order matters and is the driver's, not invented: soft-reset the core, select
 * the device port capability, hand it an event buffer, then set RUN_STOP. The
 * event buffer has to exist BEFORE the core runs — dwc3 posts the USB reset and
 * connection events into it the instant a host starts talking, and with no
 * buffer programmed those writes go to address zero.
 *
 * Returns 1 if the core started. */
/* QUSB2 PHY bring-up.
 *
 * Straight out of qusb2_phy_init() in drivers/phy/qualcomm/phy-qcom-qusb2.c,
 * using the sm6115 config that ginkgo's "qcom,sm6115-qusb2-phy" selects. The
 * tuning values are that SoC's table verbatim — they are silicon calibration,
 * not something to derive or approximate.
 *
 * Note the register layout: sm6115_phy_cfg uses msm8996_regs_layout, NOT the v2
 * layout, so PORT_TUNE1 is at 0x80 rather than 0x240. Picking the wrong table
 * writes tuning values into unrelated registers.
 *
 * The DTS also lists vdd / vdda-pll / vdda-phy-dpdm regulators. Those are PMIC
 * rails and we have no write path to the PMIC (the arbiter refuses writes to
 * channels this EE does not own). ABL powers them for its own fastboot, so the
 * bet is that they are still up. If the PLL never locks, that is the first
 * thing to suspect. */
#define QUSB2_PLL_TEST         0x04
#define QUSB2_PLL_TUNE         0x08
#define QUSB2_PLL_USER_CTL1    0x0C
#define QUSB2_PLL_USER_CTL2    0x10
#define QUSB2_PLL_PWR_CTRL     0x18
#define QUSB2_PLL_AUTOPGM_CTL1 0x1C
#define QUSB2_PLL_STATUS       0x38
#define QUSB2_PORT_TUNE1       0x80
#define QUSB2_PORT_TUNE2       0x84
#define QUSB2_PORT_TUNE3       0x88
#define QUSB2_PORT_TUNE4       0x8C
#define QUSB2_PORT_TEST2       0x9C
#define QUSB2_PORT_POWERDOWN   0xB4
#define QUSB2_INTR_CTRL        0xBC

#define QUSB2_CLK_REF_SEL      (1U << 7)
#define QUSB2_PLL_LOCKED       (1U << 5)
#define QUSB2_CLAMP_N_EN       (1U << 5)
#define QUSB2_FREEZIO_N        (1U << 1)
#define QUSB2_POWER_DOWN       (1U << 0)

/* Block reset lives in GCC on both SoCs; only the offset differs
 * (gcc-sm6125.c GCC_QUSB2PHY_PRIM_BCR vs gcc-msm8953.c GCC_QUSB2_PHY_BCR). */

static void udelay_rough(uint32_t us)
{
	/* Uncalibrated, and deliberately generous: the driver asks for 100us and
	 * 150us waits, and overshooting costs nothing here. */
	volatile uint32_t i;
	for (i = 0U; i < (us * 200U); i++) {
	}
}

int qcom_usb_phy_init(void)
{
	uint32_t i;

	uart_puts_all("[mk] usb: initialising QUSB2 PHY\r\n");

	/* Block reset: assert, wait, release. */
	w32(QCOM_GCC_BASE + QCOM_GCC_QUSB2_PHY_BCR, 1U);
	udelay_rough(100U);
	w32(QCOM_GCC_BASE + QCOM_GCC_QUSB2_PHY_BCR, 0U);
	udelay_rough(100U);

#if defined(MK_SOC_MSM8953)
	{
		uint32_t tcsr;
		uint32_t pll_test;

		/* The PHY hangs off AHB2PHY on MSM8953. Open the bridge before
		 * any PHY register access; lk2nd's qusb2_phy_reset() writes
		 * 0x11 right after the block reset. */
		w32(QCOM_USB_AHB2PHY_TOP_CFG, QCOM_USB_AHB2PHY_WAIT_STATE);

		/* Both must have bit 0 set: phy_cfg_ahb clocks the register
		 * window, qusb_ref is the PHY reference clock. */
		uart_puts_all("[mk] usb: gcc phy_ahb=0x");
		uart_put_hex64(r32(QCOM_GCC_BASE + QCOM_GCC_USB_PHY_CFG_AHB_CBCR));
		uart_puts_all(" qusb_ref=0x");
		uart_put_hex64(r32(QCOM_GCC_BASE + QCOM_GCC_QUSB_REF_CBCR));
		uart_puts_all(" ahb2phy=0x");
		uart_put_hex64(r32(QCOM_USB_AHB2PHY_TOP_CFG));
		uart_puts_all("\r\n");

		/* msm8953 branch of lk2nd's qusb2_phy_reset(): 0x23 is
		 * CLAMP_N_EN | FREEZIO_N | POWER_DOWN. Linux saves PLL_TEST
		 * before configuration so the ref-clock bit can be applied
		 * to the reset value rather than to a half-written reg. */
		w32(QUSB2_PHY_BASE + QUSB2_PORT_POWERDOWN, 0x23U);
		pll_test = r32(QUSB2_PHY_BASE + QUSB2_PLL_TEST);

		w32(QUSB2_PHY_BASE + QUSB2_PORT_TUNE1, 0xF8U);
		w32(QUSB2_PHY_BASE + QUSB2_PORT_TUNE2, 0xB3U);
		w32(QUSB2_PHY_BASE + QUSB2_PORT_TUNE3, 0x83U);
		w32(QUSB2_PHY_BASE + QUSB2_PORT_TUNE4, 0xC0U);
		w32(QUSB2_PHY_BASE + QUSB2_PLL_TUNE, 0x30U);
		w32(QUSB2_PHY_BASE + QUSB2_PLL_USER_CTL1, 0x79U);
		w32(QUSB2_PHY_BASE + QUSB2_PLL_USER_CTL2, 0x21U);
		w32(QUSB2_PHY_BASE + QUSB2_PORT_TEST2, 0x14U);
		w32(QUSB2_PHY_BASE + QUSB2_PLL_AUTOPGM_CTL1, 0x9FU);
		w32(QUSB2_PHY_BASE + QUSB2_PLL_PWR_CTRL, 0x00U);

		/* Enable the PHY: clear POWER_DOWN, keep CLAMP_N_EN -> 0x22. */
		w32(QUSB2_PHY_BASE + QUSB2_PORT_POWERDOWN, 0x22U);
		udelay_rough(150U);

		/* The reference-clock scheme is board-dependent. 0x193F044 is
		 * tcsr_phy_clk_scheme_sel in msm8953.dtsi; bit 0 set means
		 * single-ended (drive PLL_TEST.CLK_REF_SEL), clear means
		 * differential (leave it clear). lk2nd reads this exact bit;
		 * hardcoding single-ended is only safe on boards that use it. */
		tcsr = r32(0x0193F044UL);
		uart_puts_all("[mk] usb: tcsr_phy_clk_scheme_sel=0x");
		uart_put_hex64(tcsr);
		uart_puts_all("\r\n");

		if ((tcsr & 1U) != 0U) {
			pll_test |= QUSB2_CLK_REF_SEL;
		} else {
			pll_test &= ~QUSB2_CLK_REF_SEL;
		}
		w32(QUSB2_PHY_BASE + QUSB2_PLL_TEST, pll_test);
		(void)r32(QUSB2_PHY_BASE + QUSB2_PLL_TEST);

		/* Readbacks: if TUNE1 does not come back 0xf8 the PHY AHB
		 * window is not decoding at all, which is a different bug from
		 * a PLL that is merely unlocked. */
		uart_puts_all("[mk] usb: phy tune1=0x");
		uart_put_hex64(r32(QUSB2_PHY_BASE + QUSB2_PORT_TUNE1));
		uart_puts_all(" powerdown=0x");
		uart_put_hex64(r32(QUSB2_PHY_BASE + QUSB2_PORT_POWERDOWN));
		uart_puts_all(" plltest=0x");
		uart_put_hex64(r32(QUSB2_PHY_BASE + QUSB2_PLL_TEST));
		uart_puts_all("\r\n");

		udelay_rough(100U);
	}
#else
	{
		uint32_t pll_test;

		/* Disable the PHY while it is configured. */
		w32(QUSB2_PHY_BASE + QUSB2_PORT_POWERDOWN,
		    r32(QUSB2_PHY_BASE + QUSB2_PORT_POWERDOWN) |
		    (QUSB2_CLAMP_N_EN | QUSB2_FREEZIO_N | QUSB2_POWER_DOWN));

		/* has_pll_test: keep the reset value so the clock-scheme bit
		 * can be applied to it later rather than to a half-written
		 * register. */
		pll_test = r32(QUSB2_PHY_BASE + QUSB2_PLL_TEST);

		/* sm6115_init_tbl, verbatim. */
		w32(QUSB2_PHY_BASE + QUSB2_PORT_TUNE1, 0xF8U);
		w32(QUSB2_PHY_BASE + QUSB2_PORT_TUNE2, 0x53U);
		w32(QUSB2_PHY_BASE + QUSB2_PORT_TUNE3, 0x81U);
		w32(QUSB2_PHY_BASE + QUSB2_PORT_TUNE4, 0x17U);
		w32(QUSB2_PHY_BASE + QUSB2_PLL_TUNE, 0x30U);
		w32(QUSB2_PHY_BASE + QUSB2_PLL_USER_CTL1, 0x79U);
		w32(QUSB2_PHY_BASE + QUSB2_PLL_USER_CTL2, 0x21U);
		w32(QUSB2_PHY_BASE + QUSB2_PORT_TEST2, 0x14U);
		w32(QUSB2_PHY_BASE + QUSB2_PLL_AUTOPGM_CTL1, 0x9FU);
		w32(QUSB2_PHY_BASE + QUSB2_PLL_PWR_CTRL, 0x00U);

		/* Enable the PHY: clear POWER_DOWN only, leaving the other
		 * bits. */
		w32(QUSB2_PHY_BASE + QUSB2_PORT_POWERDOWN,
		    r32(QUSB2_PHY_BASE + QUSB2_PORT_POWERDOWN) &
		    ~QUSB2_POWER_DOWN);
		udelay_rough(150U);

		/* se_clk_scheme_default is true for sm6115, so single-ended
		 * ref clock. */
		pll_test |= QUSB2_CLK_REF_SEL;
		w32(QUSB2_PHY_BASE + QUSB2_PLL_TEST, pll_test);
	}
#endif

	/* Clear any latched interrupts before the link comes up. */
	w32(QUSB2_PHY_BASE + QUSB2_INTR_CTRL, 0x00U);

	/* PLL lock is the pass/fail for the whole sequence. */
	for (i = 0U; i < 200000U; i++) {
		if ((r32(QUSB2_PHY_BASE + QUSB2_PLL_STATUS) &
		     QUSB2_PLL_LOCKED) != 0U) {
			uart_puts_all("[mk] usb: PHY PLL locked\r\n");
			return 1;
		}
	}

	uart_puts_all("[mk] usb: PHY PLL DID NOT LOCK, status=0x");
	uart_put_hex64(r32(QUSB2_PHY_BASE + QUSB2_PLL_STATUS));
	uart_puts_all("\r\n");
	return 0;
}

/* QSCRATCH — the Qualcomm wrapper around the Synopsys core.
 *
 * THIS is what was missing. The core came up, the PHY PLL locked, and the link
 * still read state 4 (DISCONNECTED) because nothing had told the controller
 * that VBUS is present. dwc3-qcom.c does it in dwc3_qcom_vbus_override_enable():
 * without LANE0_PWR_PRESENT and UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL the core
 * believes there is no host on the other end and never asserts the D+ pull-up,
 * no matter how healthy the PHY is.
 *
 * We drive the override unconditionally rather than reading a VBUS comparator:
 * a bootloader that is running fastboot is by definition cabled to a host, and
 * the ID/VBUS plumbing needs PMIC access we do not have.
 *
 * The DTS also sets qcom,select-utmi-as-pipe-clk, so dwc3_qcom_select_utmi_clk()
 * applies: there is no SuperSpeed PIPE PHY on this design and the core has to be
 * told to clock from UTMI instead of waiting for a PIPE clock that never comes. */
#define QSCRATCH_GENERAL_CFG   0x08
#define PIPE_UTMI_CLK_SEL      (1U << 0)
#define PIPE3_PHYSTATUS_SW     (1U << 3)
#define PIPE_UTMI_CLK_DIS      (1U << 8)

#define QSCRATCH_HS_PHY_CTRL   0x10
#define VBUSVLDEXT0            (1U << 13)
#define UTMI_OTG_VBUS_VALID    (1U << 20)
#define SW_SESSVLD_SEL         (1U << 28)

#define QSCRATCH_HS_PHY_CTRL_COMMON 0xEC
#define VBUSVLDEXTSEL0         (1U << 12)

#define QSCRATCH_SS_PHY_CTRL   0x30
#define LANE0_PWR_PRESENT      (1U << 24)

static void qscratch_setbits(uint32_t off, uint32_t bits)
{
	w32(QSCRATCH_BASE + off, r32(QSCRATCH_BASE + off) | bits);
}

static void qscratch_clrbits(uint32_t off, uint32_t bits)
{
	w32(QSCRATCH_BASE + off, r32(QSCRATCH_BASE + off) & ~bits);
}

void qcom_usb_qscratch_init(void)
{
	uart_puts_all("[mk] usb: QSCRATCH: UTMI clock + VBUS override\r\n");

	/* select_utmi_clk, in the driver's order and with its waits. */
	qscratch_setbits(QSCRATCH_GENERAL_CFG, PIPE_UTMI_CLK_DIS);
	udelay_rough(200U);
	qscratch_setbits(QSCRATCH_GENERAL_CFG,
	                 PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW);
	udelay_rough(200U);
	qscratch_clrbits(QSCRATCH_GENERAL_CFG, PIPE_UTMI_CLK_DIS);

	/* vbus_override_enable: tell the core a host is attached. */
#if defined(MK_SOC_MSM8953)
	/* lk2nd's usb_wrapper_vbus_override() for msm8953 also selects the
	 * external VBUS comparator and drives VBUSVLDEXT0. This port is
	 * high-speed only, so SS_PHY_CTRL.LANE0_PWR_PRESENT is left alone. */
	qscratch_setbits(QSCRATCH_HS_PHY_CTRL_COMMON, VBUSVLDEXTSEL0);
	qscratch_setbits(QSCRATCH_HS_PHY_CTRL, VBUSVLDEXT0);
	qscratch_setbits(QSCRATCH_HS_PHY_CTRL,
	                 UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL);
#else
	qscratch_setbits(QSCRATCH_SS_PHY_CTRL, LANE0_PWR_PRESENT);
	qscratch_setbits(QSCRATCH_HS_PHY_CTRL,
	                 UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL);
#endif

	/* Mask + clear wrapper power-event IRQs so a stale GIC config cannot
	 * fire into our EL2 vectors (handoff §6.5). DAIF is masked too. */
	w32(QSCRATCH_BASE + 0x5CU, 0U);                 /* PWR_EVNT_IRQ_MASK */
	w32(QSCRATCH_BASE + 0x58U, 0xFFFFFFFFU);        /* PWR_EVNT_IRQ_STAT clear */

	uart_puts_all("[mk] usb: QSCRATCH HS_PHY_CTRL=0x");
	uart_put_hex64(r32(QSCRATCH_BASE + QSCRATCH_HS_PHY_CTRL));
	uart_puts_all(" SS_PHY_CTRL=0x");
	uart_put_hex64(r32(QSCRATCH_BASE + QSCRATCH_SS_PHY_CTRL));
	uart_puts_all("\r\n");
}

int qcom_usb_start_device(void)
{
	uint32_t reg;
	uint32_t i;

	uart_puts_all("[mk] usb: starting device mode\r\n");

	/* PHY first. Without it the core runs but never drives D+, which shows up
	 * as DSTS link state 4 (DISCONNECTED) and no events however long you
	 * wait — exactly what the previous build did. */
	(void)qcom_usb_phy_init();

	/* Wrapper AFTER the PHY and BEFORE the core runs: the VBUS override has to
	 * be set when RUN_STOP asserts, or the core samples "no session" and stays
	 * disconnected. */
	qcom_usb_qscratch_init();

	/* Core soft reset. DCTL.CSFTRST self-clears when the reset completes. */
	w32(DWC3_BASE + DWC3_DCTL, r32(DWC3_BASE + DWC3_DCTL) | DWC3_DCTL_CSFTRST);
	for (i = 0U; i < 200000U; i++) {
		if ((r32(DWC3_BASE + DWC3_DCTL) & DWC3_DCTL_CSFTRST) == 0U) {
			break;
		}
	}
	if (i == 200000U) {
		uart_puts_all("[mk] usb: core soft reset never completed\r\n");
		return 0;
	}
	uart_puts_all("[mk] usb: core soft reset done\r\n");

	/* Port capability = device. GSTS already reported device mode, but ABL's
	 * value is not something to rely on once we have reset the core. */
	reg = r32(DWC3_BASE + DWC3_GCTL);
	reg &= ~DWC3_GCTL_PRTCAP_MASK;
	reg |= DWC3_GCTL_PRTCAP_DEVICE;
	reg &= ~DWC3_GCTL_SCALEDOWN_MASK;   /* no clock scaling: not simulation */
	reg &= ~DWC3_GCTL_DISSCRAMBLE;
	w32(DWC3_BASE + DWC3_GCTL, reg);

	/* Event buffer, before the core can generate anything. */
	for (i = 0U; i < (EVT_BUF_BYTES / 4U); i++) {
		g_evt_buf[i] = 0U;
	}
	g_evt_pos = 0U;
	/* Those zeroing stores are dirty lines; if they are written back later
	 * they land on top of events the controller has since DMA'd here. */
	dma_clean(g_evt_buf, EVT_BUF_BYTES);

	w32(DWC3_BASE + DWC3_GEVNTADRLO0,
	    (uint32_t)((uint64_t)(uintptr_t)g_evt_buf & 0xFFFFFFFFU));
	w32(DWC3_BASE + DWC3_GEVNTADRHI0,
	    (uint32_t)(((uint64_t)(uintptr_t)g_evt_buf >> 32) & 0xFFFFFFFFU));
	/* INTMASK set: we poll the buffer rather than take interrupts, and there
	 * is no GIC set up here to take them with. */
	w32(DWC3_BASE + DWC3_GEVNTSIZ0, DWC3_GEVNTSIZ_INTMASK | EVT_BUF_BYTES);
	/* Write-to-decrement: writing 0 clears nothing. Read and write back to
	 * flush events ABL may have left pending (core.c:576). */
	w32(DWC3_BASE + DWC3_GEVNTCOUNT0, r32(DWC3_BASE + DWC3_GEVNTCOUNT0));

	uart_puts_all("[mk] usb: event buffer at 0x");
	uart_put_hex64((uint64_t)(uintptr_t)g_evt_buf);
	uart_puts_all("\r\n");

	/* Device config: high speed, address 0 until the host assigns one. */
	reg = r32(DWC3_BASE + DWC3_DCFG);
	reg &= ~DWC3_DCFG_DEVADDR_MASK;
	reg &= ~0x7U;
	reg |= DWC3_DCFG_HIGHSPEED;
	w32(DWC3_BASE + DWC3_DCFG, reg);

	/* Initial clear; dep_cmd also clears around every command because the
	 * core re-sets these after suspend (evt 0x30601). */
	{
		uint32_t phycfg = r32(DWC3_BASE + DWC3_GUSB2PHYCFG0);
		phycfg &= ~(GUSB2PHYCFG_SUSPHY | GUSB2PHYCFG_ENBLSLPM);
		w32(DWC3_BASE + DWC3_GUSB2PHYCFG0, phycfg);
		uart_puts_all("[mk] usb: GUSB2PHYCFG=0x");
		uart_put_hex64(r32(DWC3_BASE + DWC3_GUSB2PHYCFG0));
		uart_puts_all("\r\n");
	}

	/* Enable device event reporting. Without this the core generates no
	 * events at all and the event buffer stays empty no matter how healthy
	 * the link is — the failure looks identical to broken DMA. Revision here
	 * is 3.30a, so U3L2L1SUSPEN applies and ULSTCNGEN does not. */
	w32(DWC3_BASE + DWC3_DEVTEN,
	    DWC3_DEVTEN_DISCONNEVTEN | DWC3_DEVTEN_USBRSTEN |
	    DWC3_DEVTEN_CONNECTDONEEN | DWC3_DEVTEN_WKUPEVTEN |
	    DWC3_DEVTEN_U3L2L1SUSPEN | DWC3_DEVTEN_ERRTICERREN |
	    DWC3_DEVTEN_CMDCMPLTEN | DWC3_DEVTEN_EVNTOVERFLOWEN);

	uart_puts_all("[mk] usb: DEVTEN=0x");
	uart_put_hex64(r32(DWC3_BASE + DWC3_DEVTEN));
	uart_puts_all("\r\n");

	/* EP0 BEFORE RUN_STOP. Asserting the pull-up first advertises a device
	 * with no control endpoint, so the host's very first SETUP has nowhere to
	 * go — a guaranteed -110 regardless of anything else. Linux configures
	 * endpoints then calls run_stop last (gadget.c:2786). */
	qcom_usb_ep0_init();

	/* Run. This is what asserts the D+ pull-up, so from here a connected host
	 * sees a device attach and starts the reset/enumeration dance. */
	w32(DWC3_BASE + DWC3_DCTL, r32(DWC3_BASE + DWC3_DCTL) | DWC3_DCTL_RUN_STOP);

	uart_puts_all("[mk] usb: RUN_STOP set, DSTS=0x");
	uart_put_hex64(r32(DWC3_BASE + DWC3_DSTS));
	uart_puts_all("\r\n");
	return 1;
}

/* DSTS USBLNKST (bits 21:18). 4 = DISCONNECTED, 14 = RESET, 0 = ON. Watching
 * this change is how you tell "the host is talking to us" from "nothing is
 * plugged in", without needing the event decode to be correct first. */
uint32_t qcom_usb_link_state(void)
{
	return (r32(DWC3_BASE + DWC3_DSTS) >> 18) & 0xFU;
}

/* qcom_usb_poll_events is defined after EP0 state (needs g_ep0_state / TRBs). */

/* ------------------------------------------------------------------------
 * EP0: endpoint commands, TRBs, and enough of the standard requests to
 * enumerate.
 *
 * Physical endpoint numbering is (logical << 1) | direction, so EP0-OUT is 0
 * and EP0-IN is 1. Every command goes through the DEPCMD block for that
 * endpoint: write the parameters, then write the command with CMDACT set and
 * poll until the hardware clears it.
 * ------------------------------------------------------------------------ */

#define DWC3_DEP_BASE(n)        (0xC800U + ((n) * 0x10U))
#define DEPCMDPAR2              0x00U
#define DEPCMDPAR1              0x04U
#define DEPCMDPAR0              0x08U
#define DEPCMD                  0x0CU

#define DEPCMD_CMDACT           (1U << 10)
#define DEPCMD_SETEPCONFIG      0x01U
#define DEPCMD_SETTRANSFRESOURCE 0x02U
#define DEPCMD_SETSTALL         0x04U
#define DEPCMD_STARTTRANSFER    0x06U
#define DEPCMD_DEPSTARTCFG      0x09U
#define DEPCMD_STATUS(x)        (((x) >> 12) & 0xFU)
#define DEPCMD_GET_RSC_IDX(x)   (((x) >> 16) & 0x7FU)
#define DEPCMD_ENDTRANSFER      0x08U
#define DEPCMD_PARAM(x)         ((x) << 16)
#define DEPCMD_HIPRI_FORCERM    (1U << 11)

/* Transfer resource index returned by STARTTRANSFER; ENDTRANSFER needs it as a
 * handle. Without capturing it there is no way to stop an active transfer,
 * which the databook requires on USB reset (gadget.c:4155).
 *
 * EP0-OUT always returns rsc_idx 0, so zero is NOT "no transfer" — track
 * activity with g_xfer_active. Calling ENDTRANSFER on an idle EP0 was arming
 * SETUP into a broken endpoint (no XferComplete ever arrived). */
/* Four physical endpoints now, not two: ep0/ep1 are control OUT/IN, ep2/ep3
 * are the fastboot bulk OUT/IN pair (USB endpoint 1, both directions).
 * Physical number is (usb_ep << 1) | is_in. */
static uint8_t g_rsc_idx[4];
static uint8_t g_xfer_active[4];

#define DEPCFG_EP_TYPE(n)       (((n) & 0x3U) << 1)
#define DEPCFG_MAX_PACKET(n)    (((n) & 0x7FFU) << 3)
#define DEPCFG_FIFO_NUMBER(n)   (((n) & 0x1FU) << 17)  /* TX FIFO for IN eps */
#define DEPCFG_ACTION_INIT      (0U << 30)
#define DEPCFG_ACTION_MODIFY    (2U << 30)
#define DEPCFG_XFER_COMPLETE_EN (1U << 8)
#define DEPCFG_XFER_NOT_READY_EN (1U << 10)
#define DEPCFG_EP_NUMBER(n)     (((n) & 0x1FU) << 25)

#define TRB_CTRL_HWO            (1U << 0)
#define TRB_CTRL_LST            (1U << 1)
#define TRB_CTRL_CSP            (1U << 3)   /* continue on short packet */
#define TRB_CTRL_ISP_IMI        (1U << 10)  /* Linux always sets this on EP0 */
#define TRB_CTRL_IOC            (1U << 11)
#define TRB_CTRL_TRBCTL(n)      (((n) & 0x3FU) << 4)
#define TRBCTL_CONTROL_SETUP    TRB_CTRL_TRBCTL(2)
#define TRBCTL_CONTROL_STATUS2  TRB_CTRL_TRBCTL(3)  /* 2-stage (no data) */
#define TRBCTL_CONTROL_STATUS3  TRB_CTRL_TRBCTL(4)  /* 3-stage (with data) */
#define TRBCTL_CONTROL_DATA     TRB_CTRL_TRBCTL(5)
#define TRBCTL_NORMAL           TRB_CTRL_TRBCTL(1)

/* TRBs are read by the controller via DMA, so they must be 16-byte aligned and
 * in memory it can reach. */
typedef struct {
	uint32_t bpl;
	uint32_t bph;
	uint32_t size;
	uint32_t ctrl;
} dwc3_trb_t;

/* Endpoint event layout: bit0 = 0 marks an endpoint event, bits 5:1 the
 * physical endpoint, bits 9:6 the event type, bits 15:12 status. */
#define DEPEVT_XFERCOMPLETE     1U
#define DEPEVT_XFERNOTREADY     3U
#define DEPEVT_STATUS_BUSERR    (1U << 0)
/* Within XferNotReady (core.h): low 2 bits of status are the control phase. */
#define DEPEVT_STATUS_CONTROL_DATA    1U
#define DEPEVT_STATUS_CONTROL_STATUS  2U
#define DEPEVT_STATUS_CONTROL_PHASE(s) ((s) & 3U)

/*
 * Linux uses ONE TRB pool for both physical ep0 and ep1 control transfers;
 * STARTTRANSFER always points at that pool base (ep0.c:start_trans). Separate
 * IN/OUT TRBs are legal in the databook but were still hanging on DATA for us —
 * match Linux exactly: one TRB, reused after SETUP completes.
 */
/* One TRB per PHYSICAL endpoint, not one for the whole of EP0.
 *
 * ep0 (OUT) and ep1 (IN) are separate endpoints and can each have a transfer
 * descriptor live at the same time -- a control transfer routinely has the
 * data stage running on ep1 while ep0 is being re-armed for the next SETUP.
 * Sharing a single TRB meant ep0_out_start() overwrote the descriptor ep1 was
 * still referencing. That is why enumeration died immediately after
 * SET_ADDRESS: the re-arm scribbled on the status TRB, no SETUP was ever
 * armed, the host saw silence at the new address and reset the bus. */
static dwc3_trb_t g_ep0_trb __attribute__((aligned(64)));   /* ep0: SETUP/STATUS-OUT */
static dwc3_trb_t g_ep1_trb __attribute__((aligned(64)));   /* ep1: DATA-IN/STATUS-IN */
static dwc3_trb_t g_ep2_trb __attribute__((aligned(64)));   /* ep2: bulk OUT */
static dwc3_trb_t g_ep3_trb __attribute__((aligned(64)));   /* ep3: bulk IN  */

/* Fastboot commands are at most 64 bytes, but a bulk OUT transfer must be a
 * multiple of the 512-byte max packet or the core reports a short-packet
 * error, so the receive buffer is one full packet. */
#define BULK_MPS 512U
#define FB_DOWNLOAD_CHUNK (64U * 1024U)

static struct {
	uint8_t *buf;
	uint32_t size;
} g_bulk_out;
static uint8_t g_bulk_out_buf[BULK_MPS] __attribute__((aligned(64)));
static uint8_t g_bulk_in_buf[BULK_MPS] __attribute__((aligned(64)));

/* Fastboot download staging. On daisy, 32 MiB at 0x52000000 sits exactly
 * between the initrd load area (0x50000000..0x52000000) and the FDT copy
 * (0x54000000). ginkgo's PRP image is ~38 MiB, so it stages in the free 64 MiB
 * below the 0x5c000000 framebuffer. */
#if defined(MK_SOC_MSM8953)
#define FB_DOWNLOAD_ADDR 0x52000000UL
#define FB_DOWNLOAD_MAX  (32U * 1024U * 1024U)
#else
#define FB_DOWNLOAD_ADDR 0x58000000UL
#define FB_DOWNLOAD_MAX  (64U * 1024U * 1024U)
#endif
_Static_assert(FB_DOWNLOAD_ADDR % BULK_MPS == 0U &&
               FB_DOWNLOAD_MAX % BULK_MPS == 0U, "unaligned download region");
#define FB_SPARSE_MAGIC  0xED26FF3AU

static uint32_t g_fb_download_expected;
static uint32_t g_fb_download_received;
static uint32_t g_fb_download_staged;
static uint8_t  g_fb_download_active;
static uint8_t  g_fb_download_zlp;
static volatile uint8_t g_recovery_request;
static uint8_t g_bulk_ready;
/* A configured bulk pair does not imply completion of the EP0 status
 * transaction. Keep polling through follow-up Windows descriptor requests. */
static uint32_t g_ep0_quiet_polls;
#define EP0_SETTLE_POLLS 65536U
static uint8_t g_ep0_trb_pad[48] __attribute__((used));
static uint8_t g_setup_buf[64] __attribute__((aligned(64)));
static uint8_t g_ep0_data[256] __attribute__((aligned(64)));

/* Control-transfer state machine, matching Linux ep0.c programming model:
 *
 *   DATA phase  — started immediately after SETUP (never wait for XferNotReady
 *                 DATA; back-to-back SETUPs never generate that event).
 *   STATUS phase — started only on XferNotReady(STATUS). Guessing the status
 *                 stage from the request type was the #1 remaining bug.
 *
 *   GET_DESCRIPTOR : SETUP -> DATA(IN,ep1) -> [XNR STATUS] -> STATUS(OUT,ep0)
 *   SET_ADDRESS    : SETUP ->                 [XNR STATUS] -> STATUS(IN, ep1)
 */
#define EP0_WAIT_SETUP          0U
#define EP0_DATA_IN             1U
#define EP0_WAIT_NRDY_STATUS    2U  /* data done / 2-stage: wait for XNR STATUS */
#define EP0_STATUS_OUT          3U
#define EP0_STATUS_IN           4U

static uint32_t g_ep0_state;
static uint8_t g_pending_addr;
static uint8_t g_three_stage;   /* 1 if SETUP had a data stage */
static uint8_t g_ep0_expect_in; /* 1 if data stage is IN (device->host) */

/* USB device descriptor. VID/PID are Google's fastboot pair so the host-side
 * fastboot tool recognises us without extra udev rules. */
static const uint8_t DEV_DESC[18] = {
	18, 1,
	0x00, 0x02,
	0, 0, 0,
	64,
	0xD1, 0x18,
	0xE0, 0x4E,
	0x20, 0x04,
	1, 2, 3,          /* iManufacturer, iProduct, iSerialNumber */
	1
};

/* String descriptors.
 *
 * Without these the host has no serial to show and `fastboot devices` prints
 * ???????????? -- it had nothing to print, which is not a communication
 * failure. USB strings are UTF-16LE behind a 2-byte header (length, type 3),
 * so the ASCII below is expanded on the fly rather than stored twice.
 */
static const char STR_MFR[]     = "MinKernel";
static const char STR_PRODUCT[] = "MinKernel";

/* One fixed serial for now. Two units of the same model will report the same
 * value -- fine for a single phone on the bench, wrong the moment two are
 * attached. The real fix is reading the SoC serial out of SMEM. */
#if defined(MK_SOC_MSM8953)
static const char STR_SERIAL[]  = "MinKernel-msm8953";
#else
static const char STR_SERIAL[]  = "MinKernel-ginkgo";
#endif

/* Index 0 is the language ID list; 0x0409 is en-US. */
static const uint8_t STR_LANGID[4] = { 4, 3, 0x09, 0x04 };

/* Expand ASCII into a UTF-16LE string descriptor. Returns its total length, or
 * 0 for an index we do not publish (the caller then stalls the request). */
static uint32_t build_string_desc(uint32_t index, uint8_t *out)
{
	const char *src;
	uint32_t n = 0U;
	uint32_t i;

	if (index == 0U) {
		for (i = 0U; i < sizeof(STR_LANGID); i++) {
			out[i] = STR_LANGID[i];
		}
		return (uint32_t)sizeof(STR_LANGID);
	}
	if (index == 1U) {
		src = STR_MFR;
	} else if (index == 2U) {
		src = STR_PRODUCT;
	} else if (index == 3U) {
		src = STR_SERIAL;
	} else {
		return 0U;
	}

	while (src[n] != '\0') {
		n++;
	}
	if ((2U + (n * 2U)) > 250U) {
		n = (250U - 2U) / 2U;
	}
	out[0] = (uint8_t)(2U + (n * 2U));
	out[1] = 3U;
	for (i = 0U; i < n; i++) {
		out[2U + (i * 2U)] = (uint8_t)src[i];
		out[3U + (i * 2U)] = 0U;
	}
	return 2U + (n * 2U);
}

static const uint8_t CFG_DESC[32] = {
	9, 2, 32, 0, 1, 1, 0, 0x80, 0xFA,
	9, 4, 0, 0, 2, 0xFF, 0x42, 0x03, 0,
	7, 5, 0x81, 2, 0x00, 0x02, 0,
	7, 5, 0x01, 2, 0x00, 0x02, 0
};

static void ep0_end_transfer(uint32_t ep);

/* SUSPHY/ENBLSLPM: see GUSB2PHYCFG_* at top — cleared around every DEPCMD. */

static int dep_cmd(uint32_t ep, uint32_t cmd, uint32_t p0, uint32_t p1,
                   uint32_t p2)
{
	uint32_t i;
	uint32_t phycfg;
	uint32_t reg;
	uint32_t st;

	/* Linux gadget.c:325–350 / DWC3 3.30a §3.2.2: SUSPHY or ENBLSLPM set
	 * means endpoint commands never complete. After bus suspend the core
	 * re-sets them; DTS has dis_*_quirk so we leave them permanently clear
	 * rather than restore. */
	phycfg = r32(DWC3_BASE + DWC3_GUSB2PHYCFG0);
	if ((phycfg & (GUSB2PHYCFG_SUSPHY | GUSB2PHYCFG_ENBLSLPM)) != 0U) {
		w32(DWC3_BASE + DWC3_GUSB2PHYCFG0,
		    phycfg & ~(GUSB2PHYCFG_SUSPHY | GUSB2PHYCFG_ENBLSLPM));
	}

	w32(DWC3_BASE + DWC3_DEP_BASE(ep) + DEPCMDPAR2, p2);
	w32(DWC3_BASE + DWC3_DEP_BASE(ep) + DEPCMDPAR1, p1);
	w32(DWC3_BASE + DWC3_DEP_BASE(ep) + DEPCMDPAR0, p0);
	w32(DWC3_BASE + DWC3_DEP_BASE(ep) + DEPCMD, cmd | DEPCMD_CMDACT);
	mark_step(0x31U);

	for (i = 0U; i < 5000U; i++) {
		reg = r32(DWC3_BASE + DWC3_DEP_BASE(ep) + DEPCMD);
		if ((reg & DEPCMD_CMDACT) == 0U) {
			st = DEPCMD_STATUS(reg);
			if (st != 0U) {
				uart_puts_all("[mk] usb: DEPCMD err st=0x");
				uart_put_hex64(st);
				uart_puts_all(" ep=0x");
				uart_put_hex64(ep);
				uart_puts_all("\r\n");
				return 0;
			}
			return 1;
		}
	}
	trace(0x05U, (ep << 16) | (cmd & 0xFFU));
	return 0;
}

static void queue_trb(uint32_t ep, dwc3_trb_t *trb, const void *buf,
                      uint32_t len, uint32_t trbctl)
{
	trb->bpl = (uint32_t)((uint64_t)(uintptr_t)buf);
	trb->bph = (uint32_t)(((uint64_t)(uintptr_t)buf) >> 32);
	trb->size = len;
	/* Match dwc3_ep0_prepare_one_trb: HWO|ISP_IMI|IOC|LST. */
	trb->ctrl = trbctl | TRB_CTRL_HWO | TRB_CTRL_ISP_IMI |
	            TRB_CTRL_LST | TRB_CTRL_IOC;
	dma_clean(trb, sizeof(*trb));
	if (len != 0U) {
		dma_clean(buf, len);
	}

	/* Let the core settle before starting a new transfer.
	 *
	 * This delay is not cosmetic. The build that printed a verbose UART dump
	 * per SETUP enumerated as far as SET_ADDRESS; cutting that output down to
	 * one short line made it stall two steps EARLIER, at the first
	 * GET_DESCRIPTOR. The only thing the removed prints contributed was time,
	 * so the controller needs some between the SETUP transfer completing and
	 * the next STARTTRANSFER. Relying on however many microseconds the UART
	 * happened to burn is not a design; this is.
	 */
	/* Limit the enumeration delay to control transfers on Daisy.
	 * Preserve the original timing on other SoCs. */
#if defined(MK_SOC_MSM8953)
	if (ep < 2U)
#endif
	{
		volatile uint32_t spin;
		for (spin = 0U; spin < 3000U; spin++) {
		}
	}

	/* Never STARTTRANSFER over a live transfer on this ep. */
	if (ep < 4U && g_xfer_active[ep] != 0U) {
		ep0_end_transfer(ep);
	}

	if (dep_cmd(ep, DEPCMD_STARTTRANSFER,
	            (uint32_t)(((uint64_t)(uintptr_t)trb) >> 32),
	            (uint32_t)((uint64_t)(uintptr_t)trb), 0U) && ep < 4U) {
		g_rsc_idx[ep] = (uint8_t)DEPCMD_GET_RSC_IDX(
			r32(DWC3_BASE + DWC3_DEP_BASE(ep) + DEPCMD));
		g_xfer_active[ep] = 1U;
	} else if (ep < 4U) {
		g_xfer_active[ep] = 0U;
		uart_puts_all("[mk] usb: STARTTRANSFER failed ep=");
		uart_put_hex64(ep);
		uart_puts_all("\r\n");
	}
}

static void ep0_end_transfer(uint32_t ep)
{
	if (ep >= 4U || g_xfer_active[ep] == 0U) {
		return;
	}
	(void)dep_cmd(ep, DEPCMD_ENDTRANSFER | DEPCMD_HIPRI_FORCERM |
	              DEPCMD_PARAM((uint32_t)g_rsc_idx[ep]), 0U, 0U, 0U);
	g_rsc_idx[ep] = 0U;
	g_xfer_active[ep] = 0U;
}

void qcom_usb_bulk_rx(const uint8_t *buf, uint32_t len);

static void bulk_ep_init(void);
static void bulk_out_arm(void);

static void ep0_out_start(void)
{
	/* The databook requires ending any active transfer before starting a new
	 * one on the same endpoint (gadget.c:4155). Re-arming over a live
	 * transfer is what leaves the core in a state where the next command
	 * returns NO_RESOURCE. */
	/* ENDTRANSFER only when something is actually running.
	 *
	 * queue_trb() already guards this call with g_xfer_active; this one did
	 * not, so every re-arm issued ENDTRANSFER against an endpoint whose
	 * transfer had already been retired by XferComplete. Ending a transfer
	 * that is not active leaves ep0 not listening: the STARTTRANSFER that
	 * follows reports success, but the next SETUP is never delivered. That
	 * is the failure right after SET_ADDRESS -- the address is programmed
	 * correctly (DCFG reads back the right DEVADDR) and the host's
	 * GET_DESCRIPTOR to the new address simply goes unanswered until it
	 * gives up and resets the bus. */
	if (g_xfer_active[0] != 0U) {
		ep0_end_transfer(0U);
	}
	g_ep0_state = EP0_WAIT_SETUP;
	g_three_stage = 0U;
	g_ep0_expect_in = 0U;
	/* Separate setup buffer — self-referential TRB (Linux style) left
	 * bpl/bph as the TRB address after "complete" on this silicon
	 * (usb9 saw setup pkt=40 e0 19 40 = &g_trb_out). */
	queue_trb(0U, &g_ep0_trb, g_setup_buf, 8U, TRBCTL_CONTROL_SETUP);
	uart_puts_all("[mk] usb: SETUP armed act=");
	uart_put_hex64(g_xfer_active[0]);
	uart_puts_all("\r\n");
}

/* Issue the status-stage TRB. Direction and TRB type come from the SETUP that
 * started this transfer — not from guessing at XferNotReady time. */
static void ep0_do_control_status(void)
{
	uint32_t trbctl = g_three_stage ? TRBCTL_CONTROL_STATUS3
	                                : TRBCTL_CONTROL_STATUS2;

	usb_step("status");
	uart_puts_all("[mk] usb: ST3=");
	uart_put_hex64(g_three_stage);
	uart_puts_all(" in=");
	uart_put_hex64(g_ep0_expect_in);
	uart_puts_all("\r\n");
	if (g_three_stage && g_ep0_expect_in) {
		/* Data was IN → status is OUT on ep0. */
		g_ep0_state = EP0_STATUS_OUT;
		queue_trb(0U, &g_ep0_trb, g_ep0_data, 0U, trbctl);
	} else {
		/* 2-stage, or 3-stage data OUT → status is IN on ep1. */
		g_ep0_state = EP0_STATUS_IN;
		queue_trb(1U, &g_ep1_trb, g_ep0_data, 0U, trbctl);
	}
}

static void ep0_handle_setup(void)
{
	uint8_t bmreq = g_setup_buf[0];
	uint8_t breq  = g_setup_buf[1];
	uint16_t wval = (uint16_t)(g_setup_buf[2] | (g_setup_buf[3] << 8));
	uint16_t wlen = (uint16_t)(g_setup_buf[6] | (g_setup_buf[7] << 8));
	const uint8_t *src = 0;
	uint32_t len = 0U;
	uint32_t i;

	/*
	 * CRITICAL PATH: do not call uart between parse and STARTTRANSFER.
	 * Host control deadlines are ms-scale; GENI TX can also wedge if we
	 * keep issuing M_CMDs while the USB block is thrashing the bus.
	 * (Hang after "hsetup" was either SUSPHY CMDACT or UART-on-the-path.)
	 */
	if (wlen == 0U) {
		g_three_stage = 0U;
		g_ep0_expect_in = 0U;
	} else {
		g_three_stage = 1U;
		g_ep0_expect_in = (bmreq & 0x80U) != 0U ? 1U : 0U;
	}

	/* UART is alive here (the loop has been printing for 28k iterations), so
	 * dump the actual SETUP bytes and step through this function. The
	 * framebuffer markers were too coarse to pin the death. */
	/* Keep this path nearly silent. The GENI TX path wedges when it is driven
	 * hard (that is the truncated "ta:" we kept seeing), and every byte printed
	 * here is printed while the controller is mid-transfer. One compact line
	 * per SETUP is enough to follow enumeration. */
	uart_puts_all("[mk] S bmreq=");
	uart_puthex64_all(bmreq);
	uart_puts_all(" breq=");
	uart_puthex64_all(breq);
	uart_puts_all(" wval=");
	uart_puthex64_all(wval);
	uart_puts_all(" wlen=");
	uart_puthex64_all(wlen);
	uart_puts_all("\r\n");

	trace(0x02U, (uint32_t)g_setup_buf[0] | ((uint32_t)g_setup_buf[1] << 8) |
	             ((uint32_t)g_setup_buf[2] << 16) | ((uint32_t)g_setup_buf[3] << 24));
	trace(0x03U, (uint32_t)g_setup_buf[4] | ((uint32_t)g_setup_buf[5] << 8) |
	             ((uint32_t)g_setup_buf[6] << 16) | ((uint32_t)g_setup_buf[7] << 24));

	len = mk_os_descriptor(bmreq, breq, wval,
			g_setup_buf[4] | (g_setup_buf[5] << 8), &src);
	if (len != 0U) {
		/* Microsoft OS descriptor selected above. */
	} else if (bmreq == 0x80U && breq == 8U) { /* GET_CONFIGURATION */
		g_ep0_data[0] = g_bulk_ready;
		src = g_ep0_data;
		len = 1U;
	} else if (bmreq == 0x81U && breq == 10U) { /* GET_INTERFACE */
		g_ep0_data[0] = 0U;
		src = g_ep0_data;
		len = 1U;
	} else if (bmreq >= 0x80U && bmreq <= 0x82U && breq == 0U) {
		/* GET_STATUS: bus-powered, no remote wakeup or halted pipes. */
		g_ep0_data[0] = g_ep0_data[1] = 0U;
		src = g_ep0_data;
		len = 2U;
	} else if (bmreq == 0x80U && breq == 6U) { /* GET_DESCRIPTOR */
		uint8_t type = (uint8_t)(wval >> 8);
		if (type == 1U) {
			src = DEV_DESC;
			len = 18U;
		} else if (type == 2U) {
			src = CFG_DESC;
			len = 32U;
		} else if (type == 3U) {          /* STRING */
			/* Built into g_ep0_data directly; the copy below is a
			 * self-copy in that case, which is harmless. */
			uint32_t slen = build_string_desc(wval & 0xFFU,
			                                  g_ep0_data);
			if (slen != 0U) {
				src = g_ep0_data;
				len = slen;
			}
		}
	} else if (bmreq == 0U && breq == 5U) {                /* SET_ADDRESS */
		/* Program DCFG NOW, on the SETUP -- not after the status stage.
		 *
		 * This is what dwc3_ep0_set_address() does (ep0.c): the address
		 * is written the moment the request is decoded, and the
		 * controller takes care of completing the status transaction at
		 * the old address. Deferring it to ep0_complete_status() looked
		 * safer but is what stalled enumeration here: DCFG read back the
		 * correct DEVADDR, yet the host's GET_DESCRIPTOR to the new
		 * address was never delivered and it reset the bus instead. */
		uint32_t dcfg = r32(DWC3_BASE + DWC3_DCFG);

		dcfg &= ~DWC3_DCFG_DEVADDR_MASK;
		dcfg |= ((uint32_t)(wval & 0x7FU)) << 3;
		w32(DWC3_BASE + DWC3_DCFG, dcfg);
		g_pending_addr = 0U;
		uart_puts_all("[mk] usb: addr now 0x");
		uart_put_hex64(wval & 0x7FU);
		uart_puts_all("\r\n");
	} else if (bmreq == 0U && breq == 9U) {                /* SET_CONFIGURATION */
		/* Bring the bulk pair up here, before the status stage. The
		 * host may start sending a fastboot command as soon as it sees
		 * status complete, so the OUT transfer has to be armed first. */
		uart_puts_all("[mk] usb: SET_CONFIG cfg=0x");
		uart_put_hex64(wval & 0xFFU);
		uart_puts_all("\r\n");
		if ((wval & 0xFFU) != 0U) {
			bulk_ep_init();
		}
	}

	/* An unhandled data request has no status stage until DATA finishes.
	 * Reject it and accept another SETUP instead of waiting forever. */
	if (g_three_stage && (!src || !g_ep0_expect_in)) {
		(void)dep_cmd(0U, DEPCMD_SETSTALL, 0U, 0U, 0U);
		ep0_out_start();
		return;
	}
	if (g_three_stage != 0U) {
		if (len > wlen) {
			len = wlen;
		}
		usb_step_hex("len", len);
		usb_step_hex("src", (uint32_t)(uint64_t)(uintptr_t)src);
		usb_step_hex("dst", (uint32_t)(uint64_t)(uintptr_t)g_ep0_data);
		for (i = 0U; i < len; i++) {
			g_ep0_data[i] = src[i];
			uart_puts_all(".");
		}
		uart_puts_all("\r\n");
		g_ep0_state = EP0_DATA_IN;
		usb_step("data-arm");
		/* Same TRB slot Linux uses; STARTTRANSFER on physical ep1. */
		queue_trb(1U, &g_ep1_trb, g_ep0_data, len, TRBCTL_CONTROL_DATA);
		uart_puts_all("[mk] usb: DATA ok\r\n");
		return;
	}

	g_ep0_state = EP0_WAIT_NRDY_STATUS;
	uart_puts_all("[mk] usb: wait ST\r\n");
}

/* full != 0 is the one-time bring-up: start a new configuration, configure and
 * enable the endpoints. full == 0 is what CONNECT DONE needs — a MODIFY of the
 * existing config only.
 *
 * Re-running the full sequence on every event is what stalled the bus. Linux
 * issues DEPSTARTCFG once (gadget.c:553), skips SETTRANSFRESOURCE when the
 * resource is already allocated (gadget.c:526) and skips DALEPENA when the
 * endpoint is already enabled (gadget.c:939); on connect-done it does nothing
 * but SETEPCONFIG with ACTION_MODIFY (gadget.c:4302). Repeating the whole
 * thing while a transfer is live wedges the core, and the next register access
 * then hangs with no abort to report. */
void qcom_usb_ep0_init_full(int full);

void qcom_usb_ep0_init(void)
{
	qcom_usb_ep0_init_full(1);
}

void qcom_usb_ep0_init_full(int full)
{
	uint32_t action = full ? DEPCFG_ACTION_INIT : DEPCFG_ACTION_MODIFY;
	/* OUT (ep0): no FIFO number. IN (ep1): TX FIFO 0 (number>>1). */
	uint32_t p0_out = DEPCFG_EP_TYPE(0U) | DEPCFG_MAX_PACKET(64U) | action;
	uint32_t p0_in = p0_out | DEPCFG_FIFO_NUMBER(0U);
	uint32_t p1 = DEPCFG_XFER_COMPLETE_EN | DEPCFG_XFER_NOT_READY_EN;

	if (full) {
		/* DEPSTARTCFG once, resource index 0 in DEPCMD[31:16] (param). */
		(void)dep_cmd(0U, DEPCMD_DEPSTARTCFG | DEPCMD_PARAM(0U),
		              0U, 0U, 0U);
	}

	(void)dep_cmd(0U, DEPCMD_SETEPCONFIG, p0_out, p1 | DEPCFG_EP_NUMBER(0U), 0U);
	(void)dep_cmd(1U, DEPCMD_SETEPCONFIG, p0_in, p1 | DEPCFG_EP_NUMBER(1U), 0U);

	if (full) {
		(void)dep_cmd(0U, DEPCMD_SETTRANSFRESOURCE, 1U, 0U, 0U);
		(void)dep_cmd(1U, DEPCMD_SETTRANSFRESOURCE, 1U, 0U, 0U);

		/* Endpoints do nothing until they are enabled here. Without
		 * DALEPENA the armed SETUP TRB never completes. */
		w32(DWC3_BASE + DWC3_DALEPENA, (1U << 0) | (1U << 1));

		ep0_out_start();
		uart_puts_all("[mk] usb: EP0 armed\r\n");
	} else {
		uart_puts_all("[mk] usb: EP0 modify (connect-done)\r\n");
	}
}

static void ep0_complete_status(void)
{
	/* SET_ADDRESS takes effect only after the status stage completes —
	 * applying it earlier makes the host's status transaction miss. */
	if (g_pending_addr != 0U) {
		uint32_t reg = r32(DWC3_BASE + DWC3_DCFG);
		reg &= ~DWC3_DCFG_DEVADDR_MASK;
		reg |= ((uint32_t)g_pending_addr) << 3;
		w32(DWC3_BASE + DWC3_DCFG, reg);
		uart_puts_all("[mk] usb: addr set to ");
		uart_put_hex64(g_pending_addr);
		uart_puts_all(" DCFG=");
		uart_put_hex64(r32(DWC3_BASE + DWC3_DCFG));
		uart_puts_all(" DSTS=");
		uart_put_hex64(r32(DWC3_BASE + DWC3_DSTS));
		uart_puts_all("\r\n");
		g_pending_addr = 0U;
	}
	uart_puts_all("[mk] usb: xfer done\r\n");
	ep0_out_start();
}

/* Commands use scratch. During a download let DWC3 fill the staging
 * region directly, up to 128 packets per completion. DWC3 OUT lengths
 * must span whole packets. Rounding the last request up stays inside
 * FB_DOWNLOAD_MAX because the start and capacity are packet aligned.
 * If a short packet leaves an unaligned offset, fall back to scratch. */
static void bulk_out_arm(void)
{
	g_bulk_out.buf = g_bulk_out_buf;
	g_bulk_out.size = BULK_MPS;
#if defined(MK_SOC_MSM8953)
	if (g_fb_download_active != 0U &&
	    g_fb_download_received % BULK_MPS == 0U) {
		uint32_t left = g_fb_download_expected - g_fb_download_received;

		g_bulk_out.buf = (uint8_t *)(uintptr_t)FB_DOWNLOAD_ADDR +
		                 g_fb_download_received;
		g_bulk_out.size = left >= FB_DOWNLOAD_CHUNK ? FB_DOWNLOAD_CHUNK :
		                  (left + BULK_MPS - 1U) & ~(BULK_MPS - 1U);
	}
#endif
	queue_trb(2U, &g_ep2_trb, g_bulk_out.buf, g_bulk_out.size, TRBCTL_NORMAL);
}

void qcom_usb_bulk_send(const void *buf, uint32_t len);

void qcom_usb_bulk_send(const void *buf, uint32_t len)
{
	uint32_t i;
	const uint8_t *p = (const uint8_t *)buf;

	if (len > BULK_MPS) {
		len = BULK_MPS;
	}
	for (i = 0U; i < len; i++) {
		g_bulk_in_buf[i] = p[i];
	}
	queue_trb(3U, &g_ep3_trb, g_bulk_in_buf, len, TRBCTL_NORMAL);
}

/* SET_CONFIGURATION: bring up the fastboot bulk pair.
 *
 * Physical endpoints 2 and 3 are USB endpoint 1 OUT and IN -- the two the
 * config descriptor advertises (0x01 and 0x81), bulk, 512 bytes at high speed.
 * DEPSTARTCFG carries resource index 2 for the non-EP0 configuration
 * (gadget.c:553: XferRscIdx 2 for anything past the control endpoints); using 0
 * here would restart the control endpoints' configuration instead. */
static void bulk_ep_init(void)
{
	uint32_t p0 = DEPCFG_EP_TYPE(2U) | DEPCFG_MAX_PACKET(BULK_MPS) |
	              DEPCFG_ACTION_INIT;
	uint32_t p1 = DEPCFG_XFER_COMPLETE_EN | DEPCFG_XFER_NOT_READY_EN;

	if (g_bulk_ready != 0U) {
		return;
	}

	(void)dep_cmd(2U, DEPCMD_DEPSTARTCFG | DEPCMD_PARAM(2U), 0U, 0U, 0U);

	/* OUT first. TX FIFO number applies to IN endpoints only; ep3 uses
	 * FIFO 1 (dep->number >> 1). */
	(void)dep_cmd(2U, DEPCMD_SETEPCONFIG, p0,
	              p1 | DEPCFG_EP_NUMBER(2U), 0U);
	(void)dep_cmd(3U, DEPCMD_SETEPCONFIG, p0 | DEPCFG_FIFO_NUMBER(1U),
	              p1 | DEPCFG_EP_NUMBER(3U), 0U);

	(void)dep_cmd(2U, DEPCMD_SETTRANSFRESOURCE, 1U, 0U, 0U);
	(void)dep_cmd(3U, DEPCMD_SETTRANSFRESOURCE, 1U, 0U, 0U);

	/* Keep ep0/ep1 enabled -- this is a read-modify-write, not a reset. */
	w32(DWC3_BASE + DWC3_DALEPENA,
	    r32(DWC3_BASE + DWC3_DALEPENA) | (1U << 2) | (1U << 3));

	g_bulk_ready = 1U;
	uart_puts_all("[mk] usb: bulk endpoints up\r\n");
	bulk_out_arm();
}

/* Minimal fastboot command handling.
 *
 * The protocol is plain text over the bulk pair: the host writes a command,
 * the device replies with a 4-byte tag plus payload -- OKAY, INFO, FAIL or
 * DATA. Enough is implemented here to prove the endpoints work end to end;
 * the real command set belongs above this layer.
 */
static int cmd_is(const uint8_t *buf, uint32_t len, const char *pfx)
{
	uint32_t i = 0U;

	while (pfx[i] != '\0') {
		if (i >= len || buf[i] != (uint8_t)pfx[i]) {
			return 0;
		}
		i++;
	}
	return 1;
}

/* Copy a single path argument after a command. Leading spaces/tabs are
 * skipped; the path ends at whitespace or the end of the packet. Returns the
 * copied length, or 0 when the argument is missing or too long for dst. */
static uint32_t cmd_copy_path(char *dst, uint32_t dst_size,
			      const uint8_t *buf, uint32_t len, uint32_t off)
{
	uint32_t n = 0U;

	while (off < len && (buf[off] == ' ' || buf[off] == '\t')) {
		off++;
	}
	while (off < len) {
		uint8_t c = buf[off];

		if (c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
		    c == '\0') {
			break;
		}
		if (n + 1U >= dst_size) {
			dst[0] = '\0';
			return 0U;
		}
		dst[n++] = (char) c;
		off++;
	}
	dst[n] = '\0';
	return n;
}

/* A fastboot response is exactly "TAG" + payload, with NO length prefix.
 * android-tools fastboot reads a packet into a 256-byte buffer and takes
 * everything after the 4-byte tag as the value (HandleResponse():
 * input.substr(strlen("OKAY"))). An earlier version prepended a big-endian
 * u32 length here; the host then saw a value starting with NUL bytes and
 * printed getvar results as empty, while a custom parser that expected the
 * length made the wire format look correct. Keep every packet <= 256 bytes. */
#define FB_RESPONSE_MAX 256U
static uint32_t fb_strlen(const char *s)
{
	uint32_t n = 0U;

	while (s != 0 && s[n] != '\0') {
		n++;
	}
	return n;
}

/* Send one packet and wait for the controller to consume the TRB. The host
 * reads a response before sending the next command, so this normally returns
 * almost immediately. Without the wait, a multi-packet dump would overwrite
 * g_ep3_trb while the previous packet is still on the wire. */
static int fb_send_packet(const char *tag, const uint8_t *payload, uint32_t len)
{
	uint8_t out[BULK_MPS];
	uint32_t n = 0U;
	uint32_t i;

	/* The host's response buffer is 256 bytes including the 4-byte tag. */
	if (len > (FB_RESPONSE_MAX - 4U)) {
		len = FB_RESPONSE_MAX - 4U;
	}

	for (i = 0U; i < 4U; i++) {
		out[n++] = (uint8_t)tag[i];
	}
	for (i = 0U; i < len; i++) {
		out[n++] = payload[i];
	}

	qcom_usb_bulk_send(out, n);

	for (i = 0U; i < 2000000U; i++) {
		if ((g_ep3_trb.ctrl & TRB_CTRL_HWO) == 0U) {
			break;
		}
		pet_wdt();
	}
	g_xfer_active[3] = 0U;
	g_rsc_idx[3] = 0U;
	uart_puts_all("[mk] usb: reply ");
	uart_puts_all(tag);
	uart_puts_all((i < 2000000U) ? " consumed\r\n" : " TRB TIMEOUT\r\n");
	return (i < 2000000U) ? 1 : 0;
}

static void fb_reply(const char *tag, const char *msg)
{
	(void)fb_send_packet(tag, (const uint8_t *)msg, fb_strlen(msg));
}

/* Dump the in-RAM console ring as INFO packets. This is the reason USB is
 * worth having on a device with no test points: every line that reached the
 * screen is available to the host instead of being photographed. */
static void fb_log_dump(void)
{
	uint32_t total = mk_log_total();
	uint32_t off = 0U;
	/* 240 + 4-byte tag fits the host's 256-byte packet buffer with room
	 * to spare; larger chunks would be truncated by fastboot's Read(). */
	char chunk[240];
	int ok = 1;

	if (total > MK_LOG_RING_SIZE) {
		off = total - MK_LOG_RING_SIZE;
	}

	while (ok && off < total) {
		uint32_t n = mk_log_read(off, chunk, (uint32_t)sizeof(chunk));

		if (n == 0U) {
			break;
		}
		ok = fb_send_packet("INFO", (const uint8_t *)chunk, n);
		off += n;
	}

	fb_reply("OKAY", "");
}

/* Bumped on every command received. The menu watches this so its timeout does
 * not fire out from under an active fastboot session. */
static uint32_t g_cmd_count;
static volatile uint8_t g_boot_request;
static char g_boot_kernel_path[256];

uint32_t qcom_usb_cmd_count(void);

uint32_t qcom_usb_cmd_count(void)
{
	return g_cmd_count;
}

int qcom_usb_bulk_ready(void)
{
	return g_bulk_ready && g_xfer_active[2] &&
	       g_ep0_state == EP0_WAIT_SETUP && g_xfer_active[0] &&
	       g_ep0_quiet_polls >= EP0_SETTLE_POLLS;
}

int qcom_usb_boot_requested(void)
{
	return (g_boot_request != 0U) ? 1 : 0;
}

/* Optional kernel file selected by "oem boot /path". NULL/empty means use the
 * kernel named in extlinux.conf. */
const char *qcom_usb_boot_kernel_path(void)
{
	return (g_boot_kernel_path[0] != '\0') ? g_boot_kernel_path : 0;
}

int qcom_usb_recovery_requested(void)
{
	return (g_recovery_request != 0U) ? 1 : 0;
}

/* Bounded text builders for the PON/IMEM diagnostic replies. fastboot's host
 * buffer is 256 bytes including the tag, so keep every line below that. */
static uint32_t dbg_str(char *dst, uint32_t off, const char *s)
{
	while (*s != '\0' && off < (FB_RESPONSE_MAX - 4U)) {
		dst[off++] = *s++;
	}
	return off;
}

static uint32_t dbg_hex8(char *dst, uint32_t off, uint8_t v)
{
	static const char hx[] = "0123456789abcdef";

	dst[off++] = hx[(v >> 4) & 0xFU];
	dst[off++] = hx[v & 0xFU];
	return off;
}

static uint32_t dbg_hex16(char *dst, uint32_t off, uint16_t v)
{
	off = dbg_hex8(dst, off, (uint8_t)(v >> 8));
	return dbg_hex8(dst, off, (uint8_t)v);
}

static uint32_t dbg_hex32(char *dst, uint32_t off, uint32_t v)
{
	off = dbg_hex16(dst, off, (uint16_t)(v >> 16));
	return dbg_hex16(dst, off, (uint16_t)v);
}

/* Ramoops survives a reset in DRAM; scan its region for the kernel's own
 * text. It is the only way to see why a chainloaded kernel reset without
 * bringing USB back up. */
static int mem_prefix_eq(const volatile uint8_t *p, const char *s)
{
	uint32_t i = 0U;

	while (s[i] != '\0') {
		if (p[i] != (uint8_t)s[i]) {
			return 0;
		}
		i++;
	}
	return 1;
}

static void dump_ramoops_text(const volatile uint8_t *p, uint64_t addr,
                              uint32_t len)
{
	char line[68];
	uint32_t o = 0U;
	uint32_t i;

	uart_puts_all("[mk] ramoops: text at 0x");
	uart_puthex64_all(addr);
	uart_puts_all("\r\n");

	for (i = 0U; i < len; i++) {
		uint8_t c = p[i];

		if (c == '\n' || o >= sizeof(line) - 1U) {
			line[o] = '\0';
			uart_puts_all(line);
			uart_puts_all("\r\n");
			o = 0U;
		}
		if (c == '\n') {
			continue;
		}
		line[o++] = (c >= 32U && c < 127U) ? (char)c : '.';
	}
	if (o != 0U) {
		line[o] = '\0';
		uart_puts_all(line);
		uart_puts_all("\r\n");
	}
}

static void scan_ramoops(void)
{
	static const char *const needles[] = {
		"Linux version",
		"Kernel panic",
		"Unable to handle",
	};
	uint64_t base = 0x9ff00000ULL;
	/* The console zone is 512 KB; a full uncached scan starves the USB
	 * event loop long enough for the host to reset the port. The log is
	 * written from the start of the zone on a fresh pstore, so 64 KB is
	 * enough to find the first boot messages. */
	uint32_t span = 0x10000U;
	uint32_t n;

	for (n = 0U; n < sizeof(needles) / sizeof(needles[0]); n++) {
		uint32_t i;
		uint32_t nlen = 0U;

		while (needles[n][nlen] != '\0') {
			nlen++;
		}
		for (i = 0U; i + nlen < span; i++) {
			const volatile uint8_t *p =
				(const volatile uint8_t *)(uintptr_t)
				(base + i);

			if (mem_prefix_eq(p, needles[n])) {
				dump_ramoops_text(p, base + i, 1200U);
				break;
			}
		}
	}
}

/* Parse a hex number from a length-delimited byte string. Advances *off past
 * the token and returns 1 on success. */
static int parse_hex_token(const uint8_t *buf, uint32_t len, uint32_t *off,
                           uint32_t *out)
{
	uint32_t v = 0U;
	uint32_t n = 0U;

	while (*off < len && buf[*off] == ' ') {
		(*off)++;
	}
	while (*off < len) {
		uint8_t c = buf[*off];
		uint32_t d;

		if (c >= '0' && c <= '9') {
			d = (uint32_t)(c - '0');
		} else if (c >= 'a' && c <= 'f') {
			d = (uint32_t)(c - 'a') + 10U;
		} else if (c >= 'A' && c <= 'F') {
			d = (uint32_t)(c - 'A') + 10U;
		} else {
			break;
		}
		v = (v << 4) | d;
		(*off)++;
		n++;
	}
	if (n == 0U) {
		return 0;
	}
	while (*off < len && buf[*off] == ' ') {
		(*off)++;
	}
	*out = v;
	return 1;
}

static void hexdump_mem(uint32_t addr, uint32_t len)
{
	static const char hx[] = "0123456789abcdef";
	const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)addr;
	uint32_t off;

	for (off = 0U; off < len; off += 16U) {
		char line[96];
		uint32_t o = 0U;
		uint32_t i;

		line[o++] = hx[(addr >> 28) & 0xFU];
		line[o++] = hx[(addr >> 24) & 0xFU];
		line[o++] = hx[(addr >> 20) & 0xFU];
		line[o++] = hx[(addr >> 16) & 0xFU];
		line[o++] = hx[(addr >> 12) & 0xFU];
		line[o++] = hx[(addr >> 8) & 0xFU];
		line[o++] = hx[(addr >> 4) & 0xFU];
		line[o++] = hx[addr & 0xFU];
		line[o++] = ':';
		for (i = 0U; i < 16U; i++) {
			uint8_t c = p[off + i];

			line[o++] = ' ';
			line[o++] = hx[(c >> 4) & 0xFU];
			line[o++] = hx[c & 0xFU];
			if (i == 7U) {
				line[o++] = ' ';
			}
		}
		line[o++] = '\0';
		uart_puts_all(line);
		uart_puts_all("\r\n");
		addr += 16U;
	}
}


/* Begin a fastboot download. The host sends exactly this many bytes as bulk
 * OUT packets and then waits for OKAY; the data is staged in DRAM until a
 * flash command consumes it. */
static void fb_download_begin(uint32_t bytes)
{
	char hex[8];
	uint32_t shift;
	uint32_t o = 0U;

	if (bytes > FB_DOWNLOAD_MAX) {
		fb_reply("FAIL", "data too large");
		return;
	}

	g_fb_download_expected = bytes;
	g_fb_download_received = 0U;
	g_fb_download_zlp = 0U;

	for (shift = 28U; shift <= 28U; shift -= 4U) {
		uint32_t v = (bytes >> shift) & 0xFU;

		hex[o++] = (char)((v < 10U) ? ('0' + v) : ('a' + (v - 10U)));
		if (shift == 0U) {
			break;
		}
	}
	(void)fb_send_packet("DATA", (const uint8_t *)hex, 8U);

	if (bytes == 0U) {
		g_fb_download_active = 0U;
		fb_reply("OKAY", "");
		return;
	}
	g_fb_download_active = 1U;
}

#ifdef MK_DAISY_VERSION
/* Only the boot_a prefix belongs to stage0. The remainder contains PRP.
 * Validate the complete staged image before the first storage command. */
#define MK_PAGE 2048U
#define MK_VERSION_OFFSET (MK_PAGE + 72U)
static char installed_version[16] = MK_DAISY_VERSION;

static int valid_version(const uint8_t *v)
{
	unsigned dots = 0, digits = 0;

	for (unsigned i = 0; i < sizeof(installed_version); ++i) {
		if (v[i] >= '0' && v[i] <= '9') {
			digits++;
		} else if (v[i] == '.' && digits) {
			dots++;
			digits = 0;
		} else {
			return !v[i] && dots == 2 && digits;
		}
	}
	return 0;
}

_Static_assert(MK_DEVICE_RECOVERY_OFFSET == 0x00800000U, "check daisy update layout");

static int daisy_image_valid(const uint8_t *src, uint32_t size)
{
	uint32_t kernel, dtb, i, bit;
	uint32_t crc = UINT32_MAX;

	if (size < 3U * MK_PAGE || size > MK_DEVICE_RECOVERY_OFFSET ||
	    size % MK_PAGE || !cmd_is(src, size, "ANDROID!") ||
	    le32_read(src + 36) != MK_PAGE || le32_read(src + 40) != 0U ||
	    le32_read(src + 12) != 0x80008000U || le32_read(src + 16) != 1U ||
	    le32_read(src + 24) != 0U ||
	    le32_read(src + MK_PAGE + 56) != 0x644d5241U ||
	    !cmd_is(src + MK_PAGE + 64, 8U, "MKDSYv1:") ||
	    !valid_version(src + MK_VERSION_OFFSET))
		return 0;
	kernel = le32_read(src + 8);
	dtb = le32_read(src + MK_PAGE + 44);
	if (kernel <= size - 3U * MK_PAGE || kernel > size - 2U * MK_PAGE ||
	    dtb < 96U || dtb > kernel - 40U ||
	    le32_read(src + MK_PAGE + dtb) != 0xedfe0dd0U)
		return 0;
	/* CRC32 covers the header, payload and padding, with its slot zeroed. */
	for (i = 0; i < size; ++i) {
		if (i < MK_PAGE - 4U || i >= MK_PAGE)
			crc ^= src[i];
		for (bit = 0; bit < 8U; ++bit)
			crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
		if ((i & 0xffffU) == 0U)
			pet_wdt();
	}
	return ~crc == le32_read(src + MK_PAGE - 4U);
}

static void fb_flash_minkernel(void)
{
	const uint8_t *src = (const uint8_t *)(uintptr_t)FB_DOWNLOAD_ADDR;
	uint32_t size = g_fb_download_staged;
	uint64_t lba, count;
	static uint8_t verify[4096] __attribute__((aligned(64)));

	g_fb_download_staged = 0U;
	if (!daisy_image_valid(src, size)) {
		fb_reply("FAIL", "invalid daisy MinKernel image or checksum");
		return;
	}
	if (!mk_find_top_partition("boot_a", &lba, &count) || lba == 0 ||
	    count < (MK_DEVICE_RECOVERY_OFFSET + MK_DEVICE_RECOVERY_SIZE) / 512ULL ||
	    lba > UINT64_MAX - count) {
		fb_reply("FAIL", "invalid boot_a layout");
		return;
	}
	if (!mk_stage0_storage_write_sectors(lba, src, size / 512U) ||
	    !mk_stage0_storage_flush()) {
		fb_reply("FAIL", "MinKernel write failed; do not reboot");
		return;
	}
	for (uint32_t off = 0; off < size; off += sizeof(verify)) {
		uint32_t n = size - off;
		if (n > sizeof(verify))
			n = sizeof(verify);
		if (!mk_stage0_storage_read_sectors(lba + off / 512U, verify, n / 512U)) {
			fb_reply("FAIL", "MinKernel readback failed; do not reboot");
			return;
		}
		for (uint32_t j = 0; j < n; ++j) {
			if (verify[j] != src[off + j]) {
				fb_reply("FAIL", "MinKernel mismatch; do not reboot");
				return;
			}
		}
		pet_wdt();
	}
	mk_memcpy((uint8_t *)installed_version, src + MK_VERSION_OFFSET, sizeof(installed_version));
	fb_reply("OKAY", "");
}
#endif

/* Write the staged download to the recovery region: daisy's pseudo region
 * inside boot_a, or ginkgo's top-level recovery partition. Sparse images are
 * rejected rather than misinterpreted -- PRP ships a plain Android boot image. */
static void fb_flash_recovery(void)
{
	const uint8_t *src = (const uint8_t *)(uintptr_t)FB_DOWNLOAD_ADDR;
	uint64_t lba = 0ULL;
	uint64_t region_size = 0ULL;
	uint32_t staged = g_fb_download_staged;
	uint32_t sectors;
	uint32_t tail;

	if (staged == 0U) {
		fb_reply("FAIL", "no image downloaded");
		return;
	}
	if (le32_read(src) == FB_SPARSE_MAGIC) {
		fb_reply("FAIL", "sparse images unsupported");
		return;
	}
	if (!mk_recovery_region(&lba, &region_size)) {
		fb_reply("FAIL", "recovery region unavailable");
		return;
	}
	if ((uint64_t)staged > region_size) {
		fb_reply("FAIL", "image too large for recovery region");
		return;
	}

	uart_puts_all("[mk] fastboot: flash recovery lba=0x");
	uart_puthex64_all(lba);
	uart_puts_all(" bytes=0x");
	uart_puthex64_all(staged);
	uart_puts_all("\r\n");

	sectors = staged / 512U;
	tail = staged % 512U;

	if (sectors != 0U &&
	    !mk_stage0_storage_write_sectors(lba, src, sectors)) {
		fb_reply("FAIL", "write failed");
		return;
	}
	if (tail != 0U) {
		uint8_t sec[512];

		mk_memset(sec, 0, (uint32_t)sizeof(sec));
		mk_memcpy(sec, src + (uint64_t)sectors * 512U, tail);
		if (!mk_stage0_storage_write_sector(lba + sectors, sec)) {
			fb_reply("FAIL", "write failed");
			return;
		}
	}
	if (!mk_stage0_storage_flush()) {
		fb_reply("FAIL", "flush failed");
		return;
	}

	g_fb_download_staged = 0U;
	uart_puts_all("[mk] fastboot: recovery write complete\r\n");
	fb_reply("OKAY", "");
}

void qcom_usb_bulk_rx(const uint8_t *buf, uint32_t len)
{
	uint32_t i;

	g_cmd_count++;

	/* A download turns every bulk OUT packet into image bytes. Stay quiet
	 * per packet: printing 40k command lines to the UART would take longer
	 * than the transfer itself. */
	if (g_fb_download_active != 0U) {
		uint32_t remaining = g_fb_download_expected - g_fb_download_received;

		/* A zero-length packet terminates a transfer whose length is an
		 * exact multiple of the bulk max packet. The expected size is
		 * already known, so it carries no information. */
		if (len == 0U) {
			return;
		}
		if (len > remaining) {
			g_fb_download_active = 0U;
			g_fb_download_staged = 0U;
			fb_reply("FAIL", "download overrun");
			return;
		}
		/* Only the scratch path still needs a CPU copy. */
		if (buf == g_bulk_out_buf) {
			mk_memcpy((uint8_t *)(uintptr_t)FB_DOWNLOAD_ADDR +
			          g_fb_download_received, buf, len);
		}
		g_fb_download_received += len;
		pet_wdt();
		if (g_fb_download_received == g_fb_download_expected) {
			g_fb_download_active = 0U;
			g_fb_download_staged = g_fb_download_received;
			/* A length that is an exact multiple of the bulk max
			 * packet can be terminated by a zero-length packet.
			 * Allow exactly one to be swallowed before the next
			 * command. */
			g_fb_download_zlp = 1U;
			fb_reply("OKAY", "");
		}
		return;
	}

	/* Swallow the optional terminating zero-length packet, but never let
	 * it fall through as an empty command: that would queue a FAIL reply
	 * which the host reads as the answer to its next command. */
	if (g_fb_download_zlp != 0U) {
		g_fb_download_zlp = 0U;
		if (len == 0U) {
			return;
		}
	}

	/* Diagnostic: the fastboot loop keeps the framebuffer quiet during
	 * enumeration (draws there previously broke control transfers). Once
	 * a bulk command has actually arrived, enumeration is over, so turn
	 * the screen back on; from here every event and reply result is
	 * visible instead of lost with the CPU. */
	qcom_fb_set_quiet(0);

	{
		/* uart_puts_all() is the only sink available, so NUL-terminate
		 * a bounded copy rather than emitting byte by byte. */
		char cmd[65];
		uint32_t n = (len > 64U) ? 64U : len;

		for (i = 0U; i < n; i++) {
			cmd[i] = (buf[i] >= 0x20U && buf[i] < 0x7FU)
			         ? (char)buf[i] : '.';
		}
		cmd[n] = '\0';
		uart_puts_all("[mk] fastboot: \"");
		uart_puts_all(cmd);
		uart_puts_all("\"\r\n");
	}

	#ifdef MK_DAISY_VERSION
	if (cmd_is(buf, len, "getvar:minkernel-version")) {
		fb_reply("OKAY", installed_version);
	} else if (cmd_is(buf, len, "getvar:version-bootloader")) {
		fb_reply("OKAY", MK_DAISY_VERSION);
	} else if (cmd_is(buf, len, "getvar:minkernel-device")) {
		fb_reply("OKAY", "daisy");
	} else if (cmd_is(buf, len, "getvar:partition-size:minkernel")) {
		fb_reply("OKAY", "0x00800000");
	} else if (cmd_is(buf, len, "getvar:partition-type:minkernel")) {
		fb_reply("OKAY", "raw");
	} else if (cmd_is(buf, len, "getvar:has-slot:minkernel") ||
	           cmd_is(buf, len, "getvar:is-logical:minkernel")) {
		fb_reply("OKAY", "no");
	} else if (len == sizeof("flash:minkernel") - 1U && cmd_is(buf, len, "flash:minkernel")) {
		fb_flash_minkernel();
	} else
#endif
	if (cmd_is(buf, len, "getvar:version")) {
		fb_reply("OKAY", "0.4");
	} else if (cmd_is(buf, len, "getvar:product")) {
		/* Deliberately NOT plain "ginkgo": ABL's own fastboot answers
		 * getvar:product with exactly that, and getvar:version with
		 * "0.4", so identical replies make it impossible to tell from
		 * the host whether stage0 or ABL is answering -- which has
		 * already caused a working run to be misread as a failing one.
		 * The device-side UART log is the real evidence; this just
		 * makes the host side unambiguous too. */
		fb_reply("OKAY", "MinKernel");
	} else if (cmd_is(buf, len, "getvar:serialno")) {
		fb_reply("OKAY", STR_SERIAL);
	} else if (cmd_is(buf, len, "getvar:max-download-size")) {
		/* fastboot parses these as C integers: without the 0x prefix
		 * "02000000" is decimal 2000000, and the host sparsifies the
		 * image into 2 MB chunks. Report the staging buffer cap, not
		 * ABL's much larger 0x1fe00000. */
		char line[16];
		uint32_t o;

		line[0] = '0';
		line[1] = 'x';
		o = dbg_hex32(line, 2U, FB_DOWNLOAD_MAX);
		line[o] = '\0';
		fb_reply("OKAY", line);
	} else if (cmd_is(buf, len, "getvar:partition-size:recovery")) {
		uint64_t lba = 0ULL;
		uint64_t size = 0ULL;

		if (mk_recovery_region(&lba, &size) && size <= 0xFFFFFFFFULL) {
			char line[16];
			uint32_t o;

			line[0] = '0';
			line[1] = 'x';
			o = dbg_hex32(line, 2U, (uint32_t)size);
			line[o] = '\0';
			fb_reply("OKAY", line);
		} else {
			fb_reply("OKAY", "");
		}
	} else if (cmd_is(buf, len, "getvar:partition-type:recovery")) {
		fb_reply("OKAY", "raw");
	} else if (cmd_is(buf, len, "getvar:has-slot:recovery")) {
		fb_reply("OKAY", "no");
	} else if (cmd_is(buf, len, "getvar:is-logical:recovery")) {
		fb_reply("OKAY", "no");
	} else if (cmd_is(buf, len, "getvar:slot-count")) {
		fb_reply("OKAY", "0");
	} else if (cmd_is(buf, len, "getvar:is-userspace")) {
		fb_reply("OKAY", "no");
	} else if (cmd_is(buf, len, "download:")) {
		uint32_t off = 9U;
		uint32_t bytes = 0U;

		g_fb_download_staged = 0U;
		if (!parse_hex_token(buf, len, &off, &bytes)) {
			fb_reply("FAIL", "bad download size");
		} else {
			fb_download_begin(bytes);
		}
	} else if (len == 14U && cmd_is(buf, len, "flash:recovery")) {
		fb_flash_recovery();
	} else if (cmd_is(buf, len, "flash:")) {
		fb_reply("FAIL", "unsupported stage0 flash target");
	} else if (cmd_is(buf, len, "erase:recovery")) {
		/* Nothing to erase: an empty region fails the ANDROID! magic
		 * check and the menu falls back to fastboot. Report success so
		 * scripts that erase first keep moving. */
		fb_reply("OKAY", "");
	} else if (cmd_is(buf, len, "oem set-fastboot-g2")) {
		/* Experiment: encode the same reason with the GEN2 shift/width
		 * (PM6125 style) in case ABL expects a different layout than
		 * the PM8953 driver advertises. Must be tested before the
		 * shorter prefix below, which would otherwise match it. */
		int ok = mk_set_fastboot_reason_shift(1U, 0xFEU);

		fb_reply("OKAY", (ok != 0) ? "1" : "0");
	} else if (cmd_is(buf, len, "oem set-fastboot")) {
		/* Write-only half of reboot-bootloader: reports whether the PMIC
		 * reason read back correctly, then stays alive for "oem log". */
		int ok = mk_set_fastboot_reason();

		fb_reply("OKAY", (ok != 0) ? "1" : "0");
	} else if (cmd_is(buf, len, "oem pon")) {
		/* Everything the daisy PON stores about the previous boot, so
		 * one command answers whether ABL read-and-scrubbed the
		 * reason, never read it, or the PMIC lost it in the reset. */
		uint8_t sub = 0U, rev = 0U, r1 = 0U, w1 = 0U, w2 = 0U;
		uint8_t p1 = 0U, p2 = 0U, sp = 0U, ctl = 0U, ctl2 = 0U;
		char line[FB_RESPONSE_MAX];
		uint32_t o = 0U;

		(void)mk_pon_read(QCOM_PON_PERPH_SUBTYPE, &sub);
		(void)mk_pon_read(QCOM_PON_REVISION2, &rev);
		(void)mk_pon_read(QCOM_PON_REASON1, &r1);
		(void)mk_pon_read(QCOM_PON_WARMBOOT_STATUS1, &w1);
		(void)mk_pon_read(QCOM_PON_WARMBOOT_STATUS2, &w2);
		(void)mk_pon_read(QCOM_PON_POFF_REASON1, &p1);
		(void)mk_pon_read(QCOM_PON_POFF_REASON2, &p2);
		(void)mk_pon_read(QCOM_PON_SOFT_RB_SPARE, &sp);
		(void)mk_pon_read(QCOM_PON_PS_HOLD_RESET_CTL, &ctl);
		(void)mk_pon_read(QCOM_PON_PS_HOLD_RESET_CTL2, &ctl2);

		o = dbg_str(line, o, "sub=0x");
		o = dbg_hex8(line, o, sub);
		o = dbg_str(line, o, " rev2=0x");
		o = dbg_hex8(line, o, rev);
		o = dbg_str(line, o, " reason=0x");
		o = dbg_hex8(line, o, r1);
		o = dbg_str(line, o, " warm=0x");
		o = dbg_hex8(line, o, w1);
		o = dbg_hex8(line, o, w2);
		o = dbg_str(line, o, " poff=0x");
		o = dbg_hex8(line, o, p1);
		o = dbg_hex8(line, o, p2);
		o = dbg_str(line, o, " spare=0x");
		o = dbg_hex8(line, o, sp);
		o = dbg_str(line, o, " ctl=0x");
		o = dbg_hex8(line, o, ctl);
		o = dbg_str(line, o, " ctl2=0x");
		o = dbg_hex8(line, o, ctl2);
		o = dbg_str(line, o, " imem=0x");
		o = dbg_hex32(line, o, mk_imem_reason());
		line[o] = '\0';

		(void)fb_send_packet("INFO", (const uint8_t *)line, o);
		fb_reply("OKAY", "");
	} else if (cmd_is(buf, len, "oem imem")) {
		char line[16];
		uint32_t o = dbg_hex32(line, 0U, mk_imem_reason());

		line[o] = '\0';
		fb_reply("OKAY", line);
	} else if (cmd_is(buf, len, "oem emmc-reinit-full")) {
		/* Re-identify the card after resetting the whole host. More
		 * invasive than the soft variant but recovers a controller left
		 * in an unknown mode by the bootloader. */
		int ok = mk_stage0_storage_reinit(1);

		mk_stage0_storage_dump("after-full");
		fb_reply("OKAY", (ok != 0) ? "1" : "0");
	} else if (cmd_is(buf, len, "oem emmc-reinit")) {
		/* Re-run CMD0/1/2/3/7/16 without resetting the host, then dump
		 * the result. This is the variant that should be harmless to a
		 * controller ABL left correctly configured. */
		int ok = mk_stage0_storage_reinit(0);

		mk_stage0_storage_dump("after-soft");
		fb_reply("OKAY", (ok != 0) ? "1" : "0");
	} else if (cmd_is(buf, len, "oem emmc")) {
		/* Read-only controller + card state. CMD17 stalling on a clocked
		 * card usually means ABL left the card deselected; CMD13 says
		 * which RCA answers and what state the card is in. */
		mk_stage0_storage_dump("now");
		mk_stage0_storage_probe_card();
		fb_reply("OKAY", "see oem log");
	} else if (len == 16U && cmd_is(buf, len, "oem installedprp")) {
		/* Report the PRP version marker at the end of the recovery
		 * boot image. Read-only: never boots or writes. */
		uint64_t lba = 0ULL;
		uint64_t size = 0ULL;
		char version[64];
		char line[FB_RESPONSE_MAX];
		uint32_t o = 0U;
		int probe;

		probe = mk_recovery_region(&lba, &size)
			? mk_boot_prp_probe(lba, size, version,
					    (uint32_t) sizeof(version))
			: 0;
		if (probe == 0) {
			fb_reply("FAIL", "no prp");
		} else {
			o = dbg_str(line, o, "prp-version=");
			o = dbg_str(line, o,
				    (probe == 1 && version[0] != '\0')
					    ? version : "invalid");
			line[o] = '\0';
			(void)fb_send_packet("INFO",
					     (const uint8_t *)line, o);
			fb_reply("OKAY", "");
		}
	} else if (len == 15U && cmd_is(buf, len, "oem installedos")) {
		/* Read-only bootability check of peacock_boot: GPT, filesystem,
		 * extlinux.conf, and the kernel/initrd it names. */
		uint64_t lba = 0ULL;

		if (!mk_find_boot_partition(&lba)) {
			fb_reply("FAIL", "peacock_boot not found");
		} else if (!mk_boot_linux_probe(lba)) {
			fb_reply("FAIL", "no bootable os");
		} else {
			(void)fb_send_packet(
				"INFO",
				(const uint8_t *)"os-installed=yes",
				(uint32_t) (sizeof("os-installed=yes") - 1U));
			fb_reply("OKAY", "");
		}
	} else if (cmd_is(buf, len, "oem ls")) {
		/* Inventory peacock_boot without booting: "oem ls" lists the
		 * root, "oem ls /mk-test" a subdirectory. Output goes to the
		 * log ring. */
		uint64_t lba = 0ULL;
		mk_ext2_t fs;
		char path[256];
		uint32_t off = 6U;
		uint32_t n = 0U;

		while (off < len && buf[off] == ' ') {
			off++;
		}
		if (off >= len) {
			path[n++] = '/';
		} else {
			while (off < len && n < 255U) {
				path[n++] = (char) buf[off++];
			}
		}
		path[n] = '\0';

		if (!mk_find_boot_partition(&lba)) {
			fb_reply("FAIL", "peacock_boot not found");
		} else if (!mk_ext2_open(lba, &fs)) {
			fb_reply("FAIL", "no ext2/ext4 filesystem");
		} else {
			mk_ext2_list_dir(&fs, path);
			fb_reply("OKAY", "see oem log");
		}
	} else if (cmd_is(buf, len, "oem bootinfo")) {
		/* Read-only: does peacock_boot exist, and what does the staged
		 * extlinux.conf point at? Output goes to the log ring; read it
		 * back with "oem log". Never attempts a boot, so a missing
		 * install cannot park the device with USB dead. */
		uint64_t lba = 0ULL;

		if (!mk_find_boot_partition(&lba)) {
			fb_reply("FAIL", "peacock_boot not found");
		} else {
			mk_bootinfo_dump(lba);
			fb_reply("OKAY", "see oem log");
		}
	} else if (cmd_is(buf, len, "oem wtest")) {
		/* One-sector write/readback at the start of the recovery
		 * region. The PRP image overwrites this area anyway, so a failed
		 * experiment cannot damage anything. Prints the card's R1 in the
		 * log ring on failure. */
		uint64_t lba = 0ULL;
		uint64_t size = 0ULL;
		uint8_t sec[512];
		static uint8_t multi[8U * 512U];
		static uint8_t rb[8U * 512U];
		uint32_t i;
		int ok;
		int multi_ok = 1;
		int match = 1;

		if (!mk_recovery_region(&lba, &size)) {
			fb_reply("FAIL", "recovery region unavailable");
		} else {
			for (i = 0U; i < 512U; i++) {
				sec[i] = (uint8_t)((i * 7U) + 0xA5U);
			}
			ok = mk_stage0_storage_write_sector(lba, sec);
			if (ok) {
				if (!mk_stage0_storage_read_sector(lba, rb)) {
					match = 0;
				} else {
					for (i = 0U; i < 512U; i++) {
						if (rb[i] != sec[i]) {
							match = 0;
							break;
						}
					}
				}
			}

			for (i = 0U; i < sizeof(multi); i++) {
				multi[i] = (uint8_t)((i * 13U) + 0x5AU);
			}
			multi_ok = mk_stage0_storage_write_sectors(lba + 8ULL,
			                                           multi, 8U);
			if (multi_ok) {
				for (i = 0U; i < 8U; i++) {
					if (!mk_stage0_storage_read_sector(
					            lba + 8ULL + i, rb)) {
						multi_ok = 0;
						break;
					}
					if (rb[0] != multi[i * 512U] ||
					    rb[511] != multi[(i * 512U) + 511U]) {
						multi_ok = 0;
						break;
					}
				}
			}

			if (!ok) {
				fb_reply("FAIL", "write failed; see oem log");
			} else if (!match) {
				fb_reply("FAIL", "readback mismatch; see oem log");
			} else if (!multi_ok) {
				fb_reply("FAIL", "multi write failed; see oem log");
			} else {
				fb_reply("OKAY", "write+readback ok");
			}
		}
	} else if (cmd_is(buf, len, "oem poke ")) {
		uint32_t off = 9U;
		uint32_t addr = 0U;
		uint32_t val = 0U;

		if (!parse_hex_token(buf, len, &off, &addr) ||
		    !parse_hex_token(buf, len, &off, &val)) {
			fb_reply("FAIL", "oem poke <hexaddr> <hexval>");
		} else {
			*(volatile uint32_t *)(uintptr_t)addr = val;
			fb_reply("OKAY", "written");
		}
	} else if (cmd_is(buf, len, "oem peek ")) {
		uint32_t off = 9U;
		uint32_t addr = 0U;
		uint32_t n = 64U;

		if (!parse_hex_token(buf, len, &off, &addr)) {
			fb_reply("FAIL", "oem peek <hexaddr> [len]");
		} else {
			(void)parse_hex_token(buf, len, &off, &n);
			if (n > 256U) {
				n = 256U;
			}
			hexdump_mem(addr, n);
			fb_reply("OKAY", "see oem log");
		}
	} else if (cmd_is(buf, len, "oem ramoops")) {
		/* Read the chainloaded kernel's last words out of the pstore
		 * region. Safe: this is a read-only scan of reserved DRAM. */
		scan_ramoops();
		fb_reply("OKAY", "see oem log");
	} else if (cmd_is(buf, len, "oem bootdry")) {
		/* Load everything and stop at the jump point. USB stays alive,
		 * so the whole loader log can be read back with "oem log".
		 * "oem bootdry /zImage.lz4" tests an alternate kernel file
		 * without touching the extlinux entry. */
		uint64_t lba = 0ULL;
		char path[256];
		uint32_t arg = 11U; /* strlen("oem bootdry") */
		int have_path = 0;
		int path_error = 0;
		int ready = 0;

		while (arg < len && (buf[arg] == ' ' || buf[arg] == '\t')) {
			arg++;
		}
		if (arg < len) {
			have_path = 1;
			if (cmd_copy_path(path, (uint32_t) sizeof(path),
					  buf, len, arg) == 0U) {
				path_error = 1;
			}
		}
		if (path_error) {
			fb_reply("FAIL", "bad kernel path");
		} else {
			fb_reply("OKAY", "loading; read oem log");
			if (!mk_find_boot_partition(&lba)) {
				uart_puts_all("[mk] bootdry: peacock_boot not found\r\n");
			} else {
				if (have_path) {
					uart_puts_all("[mk] bootdry: kernel override=");
					uart_puts_all(path);
					uart_puts_all("\r\n");
					ready = mk_boot_linux_file_dryrun(
						mk_stage0_fdt_ptr(), lba, path);
				} else {
					ready = mk_boot_linux_dryrun(
						mk_stage0_fdt_ptr(), lba);
				}
				if (ready) {
					uart_puts_all("[mk] bootdry: OK\r\n");
				} else {
					uart_puts_all("[mk] bootdry: FAILED\r\n");
				}
			}
		}
	} else if (len > 8U && cmd_is(buf, len, "oem boot") &&
		   (buf[8] == ' ' || buf[8] == '\t')) {
		/* Boot a specific kernel file from peacock_boot, keeping the
		 * extlinux initrd/cmdline/FDT. Used to prove a new kernel
		 * format before making it the installed /zImage. */
		if (cmd_copy_path(g_boot_kernel_path,
				  (uint32_t) sizeof(g_boot_kernel_path),
				  buf, len, 8U) == 0U) {
			fb_reply("FAIL", "bad kernel path");
		} else {
			uart_puts_all("[mk] usb: boot kernel override=");
			uart_puts_all(g_boot_kernel_path);
			uart_puts_all("\r\n");
			fb_reply("OKAY", "");
			g_boot_request = 1U;
		}
	} else if (len == 8U && cmd_is(buf, len, "oem boot")) {
		/* Test hook: leave fastboot and boot the staged extlinux entry
		 * immediately, without a key press at the menu. Clear any kernel
		 * override left by an earlier test. */
		g_boot_kernel_path[0] = '\0';
		fb_reply("OKAY", "");
		g_boot_request = 1U;
	} else if (cmd_is(buf, len, "oem recoverydry")) {
		/* Load the recovery image and stop at the jump point, keeping
		 * USB alive so "oem log" can show why it would or would not
		 * boot. */
		uint64_t rec_lba = 0ULL;
		uint64_t rec_size = 0ULL;

		fb_reply("OKAY", "loading; read oem log");
		if (mk_recovery_region(&rec_lba, &rec_size) &&
		    mk_boot_android_dryrun(mk_stage0_fdt_ptr(), rec_lba,
					   rec_size)) {
			uart_puts_all("[mk] recoverydry: OK\r\n");
		} else {
			uart_puts_all("[mk] recoverydry: FAILED\r\n");
		}
	} else if (cmd_is(buf, len, "oem recovery")) {
		/* Leave fastboot and boot the PRP recovery image directly. */
		fb_reply("OKAY", "");
		g_recovery_request = 1U;
	} else if (cmd_is(buf, len, "oem reboot-bootloader")) {
		/* Set the PMIC restart reason and reset. ABL comes back in its
		 * own fastboot, which is the only place a new boot image can be
		 * flashed; doing it from the device saves a button combination
		 * on every test cycle. Reply first so the host sees OKAY. */
		fb_reply("OKAY", "");
		mk_reboot_to_fastboot();
	} else if (cmd_is(buf, len, "reboot-bootloader")) {
		fb_reply("OKAY", "");
		mk_reboot_to_fastboot();
	} else if (cmd_is(buf, len, "reboot bootloader")) {
		fb_reply("OKAY", "");
		mk_reboot_to_fastboot();
	} else if (cmd_is(buf, len, "reboot-recovery") ||
		   cmd_is(buf, len, "reboot recovery")) {
		fb_reply("OKAY", "");
		g_recovery_request = 1U;
	} else if (len == 6U && cmd_is(buf, len, "reboot")) {
		fb_reply("OKAY", "");
		mk_reset_pshold();
	} else if (cmd_is(buf, len, "oem reboot-warm")) {
		/* Stock Android path when the PMIC cannot store a hard-reset
		 * reason: warm reset, PON spare untouched. */
		fb_reply("OKAY", "");
		mk_reset_pshold_cfg(QCOM_PON_PSHOLD_WARM_RESET);
	} else if (cmd_is(buf, len, "oem reboot-hard")) {
		/* Stock Android path when qcom,store-hard-reset-reason is set:
		 * program HARD reset, then drop PS_HOLD. */
		fb_reply("OKAY", "");
		mk_reset_pshold_cfg(QCOM_PON_PSHOLD_HARD_RESET);
	} else if (cmd_is(buf, len, "oem reboot-pshold")) {
		/* Raw PS_HOLD drop, whatever reset type the PMIC already has.
		 * This is the path that was proven to reset the SoC. */
		fb_reply("OKAY", "");
		mk_reset_pshold();
	} else if (cmd_is(buf, len, "oem reboot-psci")) {
		fb_reply("OKAY", "");
		mk_reset_psci();
	} else if (cmd_is(buf, len, "oem log")) {
		fb_log_dump();
	} else if (cmd_is(buf, len, "getvar:")) {
		/* Unknown variable: an empty OKAY is the protocol's "no value",
		 * which fastboot renders as a blank rather than an error. */
		fb_reply("OKAY", "");
	} else {
		fb_reply("FAIL", "not implemented in stage0");
	}
}

void qcom_usb_handle_event(uint32_t evt)
{
	if ((evt & 1U) != 0U) {
		uint32_t type = (evt >> 8) & 0xFU;

		g_ep0_quiet_polls = 0U;
		usb_step("devevt");
		if (type == 1U) {               /* USB RESET */
			uart_puts_all("[mk] usb: BUS RESET\r\n");
			/* The configuration is gone; the host must
			 * SET_CONFIGURATION again before the bulk pair is
			 * usable. Leaving g_bulk_ready set would skip the
			 * re-init and arm transfers on dead endpoints. */
			g_bulk_ready = 0U;
			g_fb_download_active = 0U;
			g_fb_download_zlp = 0U;
			g_fb_download_staged = 0U;
			g_xfer_active[2] = 0U;
			g_xfer_active[3] = 0U;
			/* Always rebuild SETUP after bus reset. Do NOT clear
			 * g_xfer_active before ep0_out_start — that skips
			 * ENDTRANSFER and the following STARTTRANSFER fails
			 * with CmdErr status 1 (usb8 log). */
			w32(DWC3_BASE + DWC3_DCFG,
			    r32(DWC3_BASE + DWC3_DCFG) & ~DWC3_DCFG_DEVADDR_MASK);
			g_pending_addr = 0U;
			usb_step("reset");
			ep0_end_transfer(1U);
			ep0_out_start();   /* ends ep0 if active, then arms SETUP */
			/* No UART inside the event path: GENI TX is the last thing
			 * running before every freeze, and it wedges the moment USB
			 * is active. Control experiment -- if removing these gets us
			 * past conndone, the instrumentation was the trigger. */
		} else if (type == 2U) {        /* CONNECT DONE */
			usb_step("conndone");
			/* Only re-arm if SETUP is not live (HWO still set). */
			dma_inval(&g_ep0_trb, sizeof(g_ep0_trb));
			if (g_xfer_active[0] == 0U ||
			    (g_ep0_trb.ctrl & TRB_CTRL_HWO) == 0U) {
				ep0_out_start();
			}
			/* see note above -- no UART in the event path */
		}
		return;
	}

	{
		uint32_t ep = (evt >> 1) & 0x1FU;
		uint32_t type = (evt >> 6) & 0xFU;
		uint32_t status = (evt >> 12) & 0xFU;

		if (ep < 2U)
			g_ep0_quiet_polls = 0U;

		/* BUSERR is only meaningful on XferComplete / XferInProgress.
		 * On XferNotReady the low status bits are the control phase
		 * (DATA=1, STATUS=2) — do not confuse them with BUSERR. */
		if (type == DEPEVT_XFERCOMPLETE &&
		    (status & DEPEVT_STATUS_BUSERR) != 0U) {
			uart_puts_all("[mk] usb: BUSERR on ep=0x");
			uart_put_hex64(ep);
			uart_puts_all("\r\n");
		}

		/* ---- XferNotReady: drive the status stage (ep0.c:1141) ---- */
		if (type == DEPEVT_XFERNOTREADY) {
			uint32_t phase = DEPEVT_STATUS_CONTROL_PHASE(status);

			if (phase == DEPEVT_STATUS_CONTROL_STATUS) {
				if (g_ep0_state == EP0_WAIT_NRDY_STATUS) {
					usb_step("xnr-st");
					ep0_do_control_status();
				}
				/* Spurious STATUS XNR while still in DATA is
				 * ignored — same as Linux ep0_next_event gate. */
			}
			/* XferNotReady(DATA): ignore; we start DATA ourselves. */
			return;
		}

		if (type != DEPEVT_XFERCOMPLETE) {
			return;
		}

		/* XferComplete retires the active transfer on this physical ep. */
		if (ep < 4U) {
			g_xfer_active[ep] = 0U;
			g_rsc_idx[ep] = 0U;
		}

		if (ep == 0U) {
			if (g_ep0_state == EP0_WAIT_SETUP) {
				usb_step("s1-pre-inval");
				dma_inval(g_setup_buf, 8U);
				usb_step("s2-inval-ok");
				/* Handle immediately — log only after DATA is armed. */
				ep0_handle_setup();
			} else if (g_ep0_state == EP0_STATUS_OUT) {
				usb_step("st-done");
				ep0_complete_status();
			}
		} else if (ep == 2U) {
			/* The controller replaces the queued length with the
			 * residual. Ignore stale completions after a bus reset. */
			uint32_t residual;
			uint32_t got;

			if (g_bulk_ready == 0U) {
				return;
			}
			dma_inval(&g_ep2_trb, sizeof(g_ep2_trb));
			residual = g_ep2_trb.size & 0xFFFFFFU;
			if (residual > g_bulk_out.size ||
			    (status & DEPEVT_STATUS_BUSERR) != 0U) {
				g_fb_download_active = 0U;
				g_fb_download_staged = 0U;
				g_fb_download_zlp = 0U;
				fb_reply("FAIL", "USB receive error");
				bulk_out_arm();
				return;
			}
			got = g_bulk_out.size - residual;
			dma_inval(g_bulk_out.buf, got);
			/* One log line per command is useful; one per 512-byte
			 * packet during a 21 MB download is tens of thousands of
			 * UART writes, slow enough to stall the transfer. */
			if (g_fb_download_active == 0U) {
				uart_puts_all("[mk] usb: bulk OUT len=0x");
				uart_put_hex64(got);
				uart_puts_all("\r\n");
			}
			qcom_usb_bulk_rx(g_bulk_out.buf, got);
			bulk_out_arm();
		} else if (ep == 3U) {
			uart_puts_all("[mk] usb: bulk IN done\r\n");
		} else if (ep == 1U) {
			if (g_ep0_state == EP0_DATA_IN) {
				/* Data complete → wait for XferNotReady(STATUS).
				 * Do NOT queue the status TRB here. */
				g_ep0_state = EP0_WAIT_NRDY_STATUS;
				usb_step("wstatus");
			} else if (g_ep0_state == EP0_STATUS_IN) {
				usb_step("st-done");
				ep0_complete_status();
			}
		}
	}
}

/* Drain controller events + SETUP TRB poll fallback. Defined here so it can
 * see EP0 state/TRBs (those live above). */
uint32_t qcom_usb_poll_events(void)
{
	uint32_t count;
	uint32_t seen = 0U;

	pet_wdt();
	mark_step(0x10U);
	count = r32(DWC3_BASE + DWC3_GEVNTCOUNT0) & DWC3_GEVNTCOUNT_MASK;
	mark_step(0x11U);
	if (g_bulk_ready && g_ep0_state == EP0_WAIT_SETUP &&
	    g_ep0_quiet_polls < EP0_SETTLE_POLLS)
		g_ep0_quiet_polls++;
	if (count != 0U) {
		usb_step("poll");
		dma_inval(g_evt_buf, EVT_BUF_BYTES);

		while (count >= 4U) {
			uint32_t evt = g_evt_buf[g_evt_pos / 4U];

			trace(0x01U, evt);
			/* Print BEFORE handling, capped. The loop survives tens of
			 * thousands of empty polls and dies only once something
			 * arrives, so the last event printed is the one that killed
			 * us. Printing after the call would lose exactly that. */
			if (g_evt_printed < 40U) {
				uart_puts_all("[mk] E");
				uart_puthex64_all(evt);
				uart_puts_all("\r\n");
				g_evt_printed++;
			}
			qcom_usb_handle_event(evt);
			if (g_evt_printed < 40U) {
				uart_puts_all("[mk] e-ok\r\n");
				g_evt_printed++;
			}

			g_evt_pos = (g_evt_pos + 4U) % EVT_BUF_BYTES;
			count -= 4U;
			seen++;
		}
		w32(DWC3_BASE + DWC3_GEVNTCOUNT0, seen * 4U);
	}

	/*
	 * Do NOT invent SETUP from a cleared HWO bit. That raced the real
	 * XferComplete (usb16: "SETUP via TRB poll" → wait ST, then evt 0xc040
	 * ignored because state was already wrong). Real SETUPs arrive as
	 * DEPEVT_XFERCOMPLETE on ep0.
	 */
	return seen;
}
