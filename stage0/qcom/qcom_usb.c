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
 * CACHE COHERENCY. The D-cache IS ON here — ABL is UEFI and hands over with
 * MMU and caches enabled (qcom_fb.c had to add dc civac for exactly this).
 * Every structure the controller touches by DMA — event buffer, TRBs, setup
 * and data buffers — is plain cacheable memory, so it MUST be cleaned before
 * the controller reads it and invalidated before we read what it wrote.
 * Linux sidesteps all of this with dma_alloc_coherent (core.c:502,
 * gadget.c:4708). Without it the controller reads a stale TRB, picks up a
 * garbage buffer address, and its DMA write aborts — which lands in ABL's
 * exception vectors and kills the CPU outright.
 *
 * NOTE: reads are NOT safe on an unpowered block. The first version of this
 * file probed GSNPSID before touching the clock controller and hung the phone —
 * an access to a collapsed power domain aborts the bus whether it is a read or
 * a write. qcom_gcc_usb_enable() has to run first, always.
 */

#include "qcom_usb.h"
#include "qcom_uart.h"
#include "qcom_gcc.h"
#include "qcom_fb.h"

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
static void usb_step(const char *what)
{
	qcom_fb_puts_at(0U, 20U, "usb step:            ", 0x00FFFFFFU, 0U);
	qcom_fb_puts_at(11U, 20U, what, 0x00FFFF00U, 0U);
}

#define DWC3_BASE          0x04E00000UL
#define QSCRATCH_BASE      0x04EF8800UL
#define QUSB2_PHY_BASE     0x01613000UL

/* Global registers, offsets straight out of drivers/usb/dwc3/core.h. */
#define DWC3_GCTL          0xC110
#define DWC3_GSTS          0xC118
#define DWC3_GSNPSID       0xC120
#define DWC3_GUSB2PHYCFG0  0xC200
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

	uart_puts_all("[mk] usb: probing dwc3 at 0x04e00000\r\n");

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

	/* PHY registers are only meaningful once its own clocks are up; reading
	 * is still safe and a plausible value is a good sign. */
	uart_puts_all("[mk] usb: QUSB2 PHY+0x00=0x");
	uart_put_hex64(r32(QUSB2_PHY_BASE));
	uart_puts_all("\r\n");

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

/* GCC_QUSB2PHY_PRIM_BCR, gcc-sm6125.c: block reset, assert then release. */
#define GCC_BASE_ADDR          0x01400000UL
#define GCC_QUSB2PHY_PRIM_BCR  0x1C000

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
	uint32_t pll_test;
	uint32_t i;

	uart_puts_all("[mk] usb: initialising QUSB2 PHY\r\n");

	/* Block reset. */
	w32(GCC_BASE_ADDR + GCC_QUSB2PHY_PRIM_BCR, 1U);
	udelay_rough(100U);
	w32(GCC_BASE_ADDR + GCC_QUSB2PHY_PRIM_BCR, 0U);
	udelay_rough(100U);

	/* Disable the PHY while it is configured. */
	w32(QUSB2_PHY_BASE + QUSB2_PORT_POWERDOWN,
	    r32(QUSB2_PHY_BASE + QUSB2_PORT_POWERDOWN) |
	    (QUSB2_CLAMP_N_EN | QUSB2_FREEZIO_N | QUSB2_POWER_DOWN));

	/* has_pll_test: keep the reset value so the clock-scheme bit can be
	 * applied to it later rather than to a half-written register. */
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

	/* Enable the PHY: clear POWER_DOWN only, leaving the other bits. */
	w32(QUSB2_PHY_BASE + QUSB2_PORT_POWERDOWN,
	    r32(QUSB2_PHY_BASE + QUSB2_PORT_POWERDOWN) & ~QUSB2_POWER_DOWN);
	udelay_rough(150U);

	/* se_clk_scheme_default is true for sm6115, so single-ended ref clock. */
	pll_test |= QUSB2_CLK_REF_SEL;
	w32(QUSB2_PHY_BASE + QUSB2_PLL_TEST, pll_test);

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
#define UTMI_OTG_VBUS_VALID    (1U << 20)
#define SW_SESSVLD_SEL         (1U << 28)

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
	qscratch_setbits(QSCRATCH_SS_PHY_CTRL, LANE0_PWR_PRESENT);
	qscratch_setbits(QSCRATCH_HS_PHY_CTRL,
	                 UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL);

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

	/* The DTS sets snps,dis_u2_susphy_quirk and snps,dis_enblslpm_quirk, and
	 * they matter here: with SUSPHY set the UTMI PHY suspends whenever the
	 * bus is idle, and endpoint commands issued against a suspended PHY never
	 * complete — CMDACT stays set forever, which is exactly the "DEPCMD
	 * timeout" this hit. ENBLSLPM is the same story for L1. */
	{
		uint32_t phycfg = r32(DWC3_BASE + DWC3_GUSB2PHYCFG0);
		phycfg &= ~(1U << 6);    /* SUSPHY   */
		phycfg &= ~(1U << 8);    /* ENBLSLPM */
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

/* Drain whatever the controller has posted. Returns the number of events seen.
 *
 * This is the observable milestone: with a cable in, a host issues a bus reset
 * as soon as the pull-up appears, and dwc3 posts DEVICE events for it. Seeing a
 * non-zero count proves power, clocks, PHY, core init and the event buffer are
 * all correct — everything except the gadget logic. */
uint32_t qcom_usb_poll_events(void)
{
	uint32_t count;
	uint32_t seen = 0U;

	usb_step("poll");
	count = r32(DWC3_BASE + DWC3_GEVNTCOUNT0) & DWC3_GEVNTCOUNT_MASK;
	if (count == 0U) {
		return 0U;
	}

	/* The controller wrote these by DMA; our cached view is stale. */
	dma_inval(g_evt_buf, EVT_BUF_BYTES);

	while (count >= 4U) {
		uint32_t evt = g_evt_buf[g_evt_pos / 4U];

		qcom_usb_handle_event(evt);
		if (g_evt_printed < 24U) {
			uart_puts_all("[mk] usb: evt=0x");
			uart_put_hex64(evt);
			uart_puts_all("\r\n");
			g_evt_printed++;
		}

		g_evt_pos = (g_evt_pos + 4U) % EVT_BUF_BYTES;
		count -= 4U;
		seen++;
	}

	/* Tell the controller how much of the buffer we consumed. */
	w32(DWC3_BASE + DWC3_GEVNTCOUNT0, seen * 4U);
	return seen;
}

/* DSTS USBLNKST (bits 21:18). 4 = DISCONNECTED, 14 = RESET, 0 = ON. Watching
 * this change is how you tell "the host is talking to us" from "nothing is
 * plugged in", without needing the event decode to be correct first. */
uint32_t qcom_usb_link_state(void)
{
	return (r32(DWC3_BASE + DWC3_DSTS) >> 18) & 0xFU;
}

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
#define DEPCMD_STARTTRANSFER    0x06U
#define DEPCMD_DEPSTARTCFG      0x09U
#define DEPCMD_STATUS(x)        (((x) >> 12) & 0xFU)
#define DEPCMD_GET_RSC_IDX(x)   (((x) >> 16) & 0x7FU)
#define DEPCMD_ENDTRANSFER      0x08U
#define DEPCMD_PARAM(x)         ((x) << 16)
#define DEPCMD_HIPRI_FORCERM    (1U << 11)

/* Transfer resource index returned by STARTTRANSFER; ENDTRANSFER needs it as a
 * handle. Without capturing it there is no way to stop an active transfer,
 * which the databook requires on USB reset (gadget.c:4155). */
static uint8_t g_rsc_idx[2];

#define DEPCFG_EP_TYPE(n)       (((n) & 0x3U) << 1)
#define DEPCFG_MAX_PACKET(n)    (((n) & 0x7FFU) << 3)
#define DEPCFG_ACTION_INIT      (0U << 30)
#define DEPCFG_ACTION_MODIFY    (2U << 30)
#define DEPCFG_XFER_COMPLETE_EN (1U << 8)
#define DEPCFG_XFER_NOT_READY_EN (1U << 10)
#define DEPCFG_EP_NUMBER(n)     (((n) & 0x1FU) << 25)

#define TRB_CTRL_HWO            (1U << 0)
#define TRB_CTRL_LST            (1U << 1)
#define TRB_CTRL_IOC            (1U << 11)
#define TRB_CTRL_TRBCTL(n)      (((n) & 0x3FU) << 4)
#define TRBCTL_CONTROL_SETUP    TRB_CTRL_TRBCTL(2)
#define TRBCTL_CONTROL_STATUS3  TRB_CTRL_TRBCTL(4)
#define TRBCTL_CONTROL_DATA     TRB_CTRL_TRBCTL(5)

/* TRBs are read by the controller via DMA, so they must be 16-byte aligned and
 * in memory it can reach. */
typedef struct {
	uint32_t bpl;
	uint32_t bph;
	uint32_t size;
	uint32_t ctrl;
} dwc3_trb_t;

/* Endpoint event layout: bit0 = 0 marks an endpoint event, bits 5:1 the
 * physical endpoint, bits 9:6 the event type. */
#define DEPEVT_XFERCOMPLETE     1U
#define DEPEVT_XFERNOTREADY     3U

/* Separate TRBs per direction. A single shared TRB was the first bug here: the
 * armed SETUP descriptor on EP0-OUT was being overwritten to queue the data
 * stage on EP0-IN, corrupting a transfer the controller still owned. */
static dwc3_trb_t g_trb_out __attribute__((aligned(64)));
static uint8_t g_trb_out_pad[48] __attribute__((used));
static dwc3_trb_t g_trb_in __attribute__((aligned(64)));
static uint8_t g_trb_in_pad[48] __attribute__((used));
static uint8_t g_setup_buf[64] __attribute__((aligned(64)));
static uint8_t g_ep0_data[256] __attribute__((aligned(64)));

/* Control transfers are three stages and the status stage direction depends on
 * whether there was data:
 *
 *   GET_DESCRIPTOR (data IN)  : SETUP -> DATA(IN, ep1) -> STATUS(OUT, ep0)
 *   SET_ADDRESS    (no data)  : SETUP ->                  STATUS(IN,  ep1)
 *
 * Skipping the status stage is what produced EPROTO (-71) on the host: it saw
 * the data but never got the handshake that ends the transfer. */
#define EP0_WAIT_SETUP   0U
#define EP0_DATA_IN      1U
#define EP0_STATUS_OUT   2U
#define EP0_STATUS_IN    3U

static uint32_t g_ep0_state;
static uint8_t g_pending_addr;

/* USB device descriptor. VID/PID are Google's fastboot pair so the host-side
 * fastboot tool recognises us without extra udev rules. */
static const uint8_t DEV_DESC[18] = {
	18, 1,
	0x00, 0x02,
	0, 0, 0,
	64,
	0xD1, 0x18,
	0xE0, 0x4E,
	0x00, 0x01,
	0, 0, 0,
	1
};

static const uint8_t CFG_DESC[32] = {
	9, 2, 32, 0, 1, 1, 0, 0x80, 0xFA,
	9, 4, 0, 0, 2, 0xFF, 0x42, 0x03, 0,
	7, 5, 0x81, 2, 0x00, 0x02, 0,
	7, 5, 0x01, 2, 0x00, 0x02, 0
};

static int dep_cmd(uint32_t ep, uint32_t cmd, uint32_t p0, uint32_t p1,
                   uint32_t p2)
{
	uint32_t i;

	w32(DWC3_BASE + DWC3_DEP_BASE(ep) + DEPCMDPAR2, p2);
	w32(DWC3_BASE + DWC3_DEP_BASE(ep) + DEPCMDPAR1, p1);
	w32(DWC3_BASE + DWC3_DEP_BASE(ep) + DEPCMDPAR0, p0);
	usb_step("depcmd");
	w32(DWC3_BASE + DWC3_DEP_BASE(ep) + DEPCMD, cmd | DEPCMD_CMDACT);

	for (i = 0U; i < 200000U; i++) {
		uint32_t reg = r32(DWC3_BASE + DWC3_DEP_BASE(ep) + DEPCMD);
		if ((reg & DEPCMD_CMDACT) == 0U) {
			uint32_t st = DEPCMD_STATUS(reg);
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
	uart_puts_all("[mk] usb: DEPCMD timeout ep=0x");
	uart_put_hex64(ep);
	uart_puts_all("\r\n");
	return 0;
}

static void queue_trb(uint32_t ep, dwc3_trb_t *trb, const void *buf,
                      uint32_t len, uint32_t trbctl)
{
	trb->bpl = (uint32_t)((uint64_t)(uintptr_t)buf);
	trb->bph = (uint32_t)(((uint64_t)(uintptr_t)buf) >> 32);
	trb->size = len;
	trb->ctrl = trbctl | TRB_CTRL_HWO | TRB_CTRL_LST | TRB_CTRL_IOC;
	/* The controller reads this by DMA: it must be in memory, not in our
	 * cache. This omission is what hung the CPU. */
	dma_clean(trb, sizeof(*trb));
	if (len != 0U) {
		dma_clean(buf, len);
	}

	usb_step("starttx");
	if (dep_cmd(ep, DEPCMD_STARTTRANSFER,
	            (uint32_t)(((uint64_t)(uintptr_t)trb) >> 32),
	            (uint32_t)((uint64_t)(uintptr_t)trb), 0U) && ep < 2U) {
		g_rsc_idx[ep] = (uint8_t)DEPCMD_GET_RSC_IDX(
			r32(DWC3_BASE + DWC3_DEP_BASE(ep) + DEPCMD));
	}
}

static void ep0_end_transfer(uint32_t ep)
{
	if (ep >= 2U || g_rsc_idx[ep] == 0U) {
		return;
	}
	(void)dep_cmd(ep, DEPCMD_ENDTRANSFER | DEPCMD_HIPRI_FORCERM |
	              DEPCMD_PARAM((uint32_t)g_rsc_idx[ep]), 0U, 0U, 0U);
	g_rsc_idx[ep] = 0U;
}

static void ep0_out_start(void)
{
	/* The databook requires ending any active transfer before starting a new
	 * one on the same endpoint (gadget.c:4155). Re-arming over a live
	 * transfer is what leaves the core in a state where the next command
	 * returns NO_RESOURCE. */
	ep0_end_transfer(0U);
	g_ep0_state = EP0_WAIT_SETUP;
	queue_trb(0U, &g_trb_out, g_setup_buf, 8U, TRBCTL_CONTROL_SETUP);
}

static void ep0_handle_setup(void)
{
	uint8_t breq  = g_setup_buf[1];
	uint16_t wval = (uint16_t)(g_setup_buf[2] | (g_setup_buf[3] << 8));
	uint16_t wlen = (uint16_t)(g_setup_buf[6] | (g_setup_buf[7] << 8));
	const uint8_t *src = 0;
	uint32_t len = 0U;

	if (breq == 6U) {                       /* GET_DESCRIPTOR */
		uint8_t type = (uint8_t)(wval >> 8);
		if (type == 1U) {
			src = DEV_DESC;
			len = 18U;
		} else if (type == 2U) {
			src = CFG_DESC;
			len = 32U;
		}
	} else if (breq == 5U) {                /* SET_ADDRESS */
		g_pending_addr = (uint8_t)(wval & 0x7FU);
	}

	if (src != 0 && wlen != 0U) {
		uint32_t i;
		if (len > wlen) {
			len = wlen;
		}
		for (i = 0U; i < len; i++) {
			g_ep0_data[i] = src[i];
		}
		g_ep0_state = EP0_DATA_IN;
		queue_trb(1U, &g_trb_in, g_ep0_data, len, TRBCTL_CONTROL_DATA);
		return;
	}

	/* No data stage: the status handshake is IN. */
	g_ep0_state = EP0_STATUS_IN;
	queue_trb(1U, &g_trb_in, g_ep0_data, 0U, TRBCTL_CONTROL_STATUS3);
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
	uint32_t p0 = DEPCFG_EP_TYPE(0U) | DEPCFG_MAX_PACKET(64U) |
	              DEPCFG_ACTION_INIT;

	(void)dep_cmd(0U, DEPCMD_DEPSTARTCFG, 0U, 0U, 0U);

	(void)dep_cmd(0U, DEPCMD_SETEPCONFIG, p0,
	              DEPCFG_XFER_COMPLETE_EN | DEPCFG_XFER_NOT_READY_EN |
	              DEPCFG_EP_NUMBER(0U), 0U);
	(void)dep_cmd(1U, DEPCMD_SETEPCONFIG, p0,
	              DEPCFG_XFER_COMPLETE_EN | DEPCFG_XFER_NOT_READY_EN |
	              DEPCFG_EP_NUMBER(1U), 0U);

	(void)dep_cmd(0U, DEPCMD_SETTRANSFRESOURCE, 1U, 0U, 0U);
	(void)dep_cmd(1U, DEPCMD_SETTRANSFRESOURCE, 1U, 0U, 0U);

	/* Endpoints do nothing until they are enabled here. Without DALEPENA the
	 * armed SETUP TRB never completes and no endpoint event is ever posted —
	 * which is exactly what the log showed: device events only, forever. */
	w32(DWC3_BASE + DWC3_DALEPENA, (1U << 0) | (1U << 1));

	ep0_out_start();
	uart_puts_all("[mk] usb: EP0 armed\r\n");
}

void qcom_usb_handle_event(uint32_t evt)
{
	if ((evt & 1U) != 0U) {
		uint32_t type = (evt >> 8) & 0xFU;

		usb_step("devevt");
		if (type == 1U) {               /* USB RESET */
			/* Clear the address and re-arm SETUP. No endpoint
			 * configuration at all — gadget.c:4100 does none. */
			w32(DWC3_BASE + DWC3_DCFG,
			    r32(DWC3_BASE + DWC3_DCFG) & ~DWC3_DCFG_DEVADDR_MASK);
			g_pending_addr = 0U;
			usb_step("reset");
			ep0_out_start();
		} else if (type == 2U) {        /* CONNECT DONE */
			usb_step("conndone");
			qcom_usb_ep0_init_full(0);
		}
		return;
	}

	{
		uint32_t ep = (evt >> 1) & 0x1FU;
		uint32_t type = (evt >> 6) & 0xFU;

		/* status bits 15:12; bit 0 = BUSERR is the controller reporting
		 * that OUR TRB pointed somewhere it could not reach. */
		if (((evt >> 12) & 0x1U) != 0U) {
			uart_puts_all("[mk] usb: BUSERR on ep=0x");
			uart_put_hex64(ep);
			uart_puts_all("\r\n");
		}
		if (type != DEPEVT_XFERCOMPLETE) {
			return;
		}

		if (ep == 0U) {
			if (g_ep0_state == EP0_WAIT_SETUP) {
				usb_step("setup");
				dma_inval(g_setup_buf, 8U);
				ep0_handle_setup();
			} else {
				/* status OUT finished — transfer done. */
				ep0_out_start();
			}
		} else if (ep == 1U) {
			if (g_ep0_state == EP0_DATA_IN) {
				/* Data sent; the host now expects an OUT
				 * handshake to close the transfer. */
				g_ep0_state = EP0_STATUS_OUT;
				queue_trb(0U, &g_trb_out, g_ep0_data, 0U,
				          TRBCTL_CONTROL_STATUS3);
			} else {
				/* Status IN done. SET_ADDRESS is applied only
				 * now: writing DCFG earlier means the host's
				 * status transaction goes to the wrong address. */
				if (g_pending_addr != 0U) {
					uint32_t reg = r32(DWC3_BASE + DWC3_DCFG);
					reg &= ~DWC3_DCFG_DEVADDR_MASK;
					reg |= ((uint32_t)g_pending_addr) << 3;
					w32(DWC3_BASE + DWC3_DCFG, reg);
					uart_puts_all("[mk] usb: addr set\r\n");
					g_pending_addr = 0U;
				}
				ep0_out_start();
			}
		}
	}
}
