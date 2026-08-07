/* qcom_gcc.c — just enough of the SM6125 global clock controller to power the
 * USB island, so fastboot has something to talk to.
 *
 * WHY THIS EXISTS. The first USB attempt read dwc3's GSNPSID directly and hung
 * the phone. A read is not safe on this SoC: an access to a block whose power
 * domain is collapsed aborts on the bus exactly like a write does, and the CPU
 * never comes back. The USB registers cannot be *looked* at until the GDSC is
 * on and the branch clocks are ungated.
 *
 * Register map, from the ginkgo DTS and drivers/clk/qcom/gcc-sm6125.c:
 *
 *     clock-controller@1400000   reg = <0x1400000 0x1f0000>
 *     usb30_prim_gdsc            .gdscr = 0x1a004
 *
 *     GCC_USB30_PRIM_MASTER_CLK        0x1a010
 *     GCC_USB30_PRIM_SLEEP_CLK         0x1a014
 *     GCC_USB30_PRIM_MOCK_UTMI_CLK     0x1a018
 *     GCC_SYS_NOC_USB3_PRIM_AXI_CLK    0x1a080
 *     GCC_CFG_NOC_USB3_PRIM_AXI_CLK    0x1a084
 *     GCC_AHB2PHY_USB_CLK              0x1d008   (the PHY's AHB access)
 *
 * GCC itself is always clocked, so writing here is safe in a way that touching
 * USB directly is not.
 *
 * We deliberately do NOT reprogram the RCGs (the rate sources). ABL runs its own
 * fastboot, so the USB rates are already configured; re-deriving M/N/D dividers
 * from scratch is a large job to redo work that is very likely done. If the
 * controller misbehaves at the wrong speed later, that is where to look.
 */

#include "qcom_gcc.h"
#include "qcom_uart.h"

#define GCC_BASE                0x01400000UL

#define GCC_USB30_PRIM_BCR      0x1A000
#define GCC_USB30_PRIM_GDSCR    0x1A004
#define GCC_USB30_PRIM_MASTER   0x1A010
#define GCC_USB30_PRIM_SLEEP    0x1A014
#define GCC_USB30_PRIM_MOCK_UTMI 0x1A018
#define GCC_SYS_NOC_USB3_AXI    0x1A080
#define GCC_CFG_NOC_USB3_AXI    0x1A084
#define GCC_AHB2PHY_USB         0x1D008

/* gdsc.c: clearing SW_COLLAPSE powers the domain up, PWR_ON reports it did. */
#define GDSC_SW_COLLAPSE        (1U << 0)
#define GDSC_PWR_ON             (1U << 31)

/* clk-branch: set bit 0 to enable, CLK_OFF clears once the branch is running. */
#define CBCR_ENABLE             (1U << 0)
#define CBCR_CLK_OFF            (1U << 31)

#define POLL_LIMIT              200000U

static inline uint32_t r32(unsigned long a)
{
	return *(volatile uint32_t *)a;
}

static inline void w32(unsigned long a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
	__asm__ volatile("dsb sy" : : : "memory");
}

static int branch_enable(const char *name, uint32_t off)
{
	uint32_t i;

	w32(GCC_BASE + off, r32(GCC_BASE + off) | CBCR_ENABLE);

	for (i = 0U; i < POLL_LIMIT; i++) {
		if ((r32(GCC_BASE + off) & CBCR_CLK_OFF) == 0U) {
			return 1;
		}
	}
	uart_puts_all("[mk] gcc: branch stuck off: ");
	uart_puts_all(name);
	uart_puts_all("\r\n");
	return 0;
}

int qcom_gcc_usb_enable(void)
{
	uint32_t i;
	uint32_t val;

	uart_puts_all("[mk] gcc: powering USB island\r\n");

	/* GDSC first: with the domain collapsed, the branch registers below are
	 * still reachable (they live in GCC) but the USB block they feed is not. */
	val = r32(GCC_BASE + GCC_USB30_PRIM_GDSCR);
	uart_puts_all("[mk] gcc: usb30 gdscr=0x");
	uart_put_hex64(val);
	uart_puts_all("\r\n");

	if ((val & GDSC_PWR_ON) == 0U) {
		w32(GCC_BASE + GCC_USB30_PRIM_GDSCR, val & ~GDSC_SW_COLLAPSE);
		for (i = 0U; i < POLL_LIMIT; i++) {
			if ((r32(GCC_BASE + GCC_USB30_PRIM_GDSCR) &
			     GDSC_PWR_ON) != 0U) {
				break;
			}
		}
		if (i == POLL_LIMIT) {
			uart_puts_all("[mk] gcc: usb30 GDSC never powered on\r\n");
			return 0;
		}
		uart_puts_all("[mk] gcc: usb30 GDSC powered on\r\n");
	} else {
		uart_puts_all("[mk] gcc: usb30 GDSC already on\r\n");
	}

	/* Block reset (GCC_USB30_PRIM_BCR). dwc3-qcom asserts it, waits ~10 µs,
	 * deasserts, before touching the core — so we do not inherit whatever
	 * host/device state ABL left behind. */
	{
		volatile uint32_t spin;
		w32(GCC_BASE + GCC_USB30_PRIM_BCR, 1U);
		for (spin = 0U; spin < 20000U; spin++) {
		}
		w32(GCC_BASE + GCC_USB30_PRIM_BCR, 0U);
		for (spin = 0U; spin < 20000U; spin++) {
		}
		uart_puts_all("[mk] gcc: usb30 BCR pulsed\r\n");
	}

	/* Interconnect paths before the controller's own clocks: the core cannot
	 * complete a bus transaction whose NoC path is gated. */
	(void)branch_enable("sys_noc_usb3_axi", GCC_SYS_NOC_USB3_AXI);
	(void)branch_enable("cfg_noc_usb3_axi", GCC_CFG_NOC_USB3_AXI);
	(void)branch_enable("usb30_master", GCC_USB30_PRIM_MASTER);
	(void)branch_enable("usb30_sleep", GCC_USB30_PRIM_SLEEP);
	(void)branch_enable("usb30_mock_utmi", GCC_USB30_PRIM_MOCK_UTMI);
	/* The QUSB2 PHY is reached over AHB through ahb2phy; without this its
	 * registers read back as garbage even with the GDSC on. */
	(void)branch_enable("ahb2phy_usb", GCC_AHB2PHY_USB);

	uart_puts_all("[mk] gcc: USB clocks enabled\r\n");
	return 1;
}
