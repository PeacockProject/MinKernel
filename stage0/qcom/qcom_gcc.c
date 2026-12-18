/* qcom_gcc.c — just enough of the Qualcomm global clock controller to power
 * the USB island, so fastboot has something to talk to.
 *
 * WHY THIS EXISTS. The first USB attempt on SM6125 read dwc3's GSNPSID
 * directly and hung the phone. A read is not safe there: an access to a block
 * whose power domain is collapsed aborts on the bus exactly like a write does,
 * and the CPU never comes back. The USB registers cannot be *looked* at until
 * the GDSC is on and the branch clocks are ungated.
 *
 * The register layout is per-SoC and lives in qcom_soc.h:
 *
 *   SM6125 (gcc-sm6125.c)          MSM8953 (gcc-msm8953.c)
 *   GDSC            0x1a004        GDSC            0x3f078
 *   MASTER          0x1a010        MASTER          0x3f000
 *   SLEEP           0x1a014        SLEEP           0x3f004
 *   MOCK_UTMI       0x1a018        MOCK_UTMI       0x3f008
 *   SYS_NOC_AXI     0x1a080        PCNOC_AXI       0x3f038
 *   CFG_NOC_AXI     0x1a084        PHY_CFG_AHB     0x3f080
 *   AHB2PHY_USB     0x1d008        QUSB_REF        0x41030
 *
 * We deliberately do NOT reprogram the RCGs (the rate sources). ABL runs its
 * own fastboot, so the USB rates are already configured; re-deriving M/N/D
 * dividers from scratch is a large job to redo work that is very likely done.
 * If a branch refuses to come up, its parent RCG is the first thing to check.
 */

#include "qcom_gcc.h"
#include "qcom_soc.h"
#include "qcom_uart.h"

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

struct gcc_branch {
	const char *name;
	uint32_t    off;
	/* BRANCH_VOTED clocks (PHY_CFG_AHB, QUSB_REF) never clear CLK_OFF in
	 * the usual way; setting the enable bit is all we can observe. */
	uint8_t     wait_for_halt;
};

static const struct gcc_branch usb_branches[] = {
#if defined(MK_SOC_MSM8953)
	{ "pcnoc_usb3_axi", QCOM_GCC_PCNOC_USB3_AXI_CBCR, 1U },
	{ "usb30_master",   QCOM_GCC_USB30_MASTER_CBCR,   1U },
	{ "usb30_sleep",    QCOM_GCC_USB30_SLEEP_CBCR,    1U },
	{ "usb30_mock_utmi", QCOM_GCC_USB30_MOCK_UTMI_CBCR, 1U },
	{ "usb_phy_cfg_ahb", QCOM_GCC_USB_PHY_CFG_AHB_CBCR, 0U },
	{ "qusb_ref",       QCOM_GCC_QUSB_REF_CBCR,       0U },
#else
	{ "sys_noc_usb3_axi", QCOM_GCC_SYS_NOC_USB3_AXI_CBCR, 1U },
	{ "cfg_noc_usb3_axi", QCOM_GCC_CFG_NOC_USB3_AXI_CBCR, 1U },
	{ "usb30_master",   QCOM_GCC_USB30_MASTER_CBCR,   1U },
	{ "usb30_sleep",    QCOM_GCC_USB30_SLEEP_CBCR,    1U },
	{ "usb30_mock_utmi", QCOM_GCC_USB30_MOCK_UTMI_CBCR, 1U },
	{ "ahb2phy_usb",    QCOM_GCC_AHB2PHY_USB_CBCR,    1U },
#endif
};

static int branch_enable(const struct gcc_branch *b)
{
	uint32_t i;

	w32(QCOM_GCC_BASE + b->off,
	    r32(QCOM_GCC_BASE + b->off) | CBCR_ENABLE);

	if (b->wait_for_halt == 0U) {
		return 1;
	}

	for (i = 0U; i < POLL_LIMIT; i++) {
		if ((r32(QCOM_GCC_BASE + b->off) & CBCR_CLK_OFF) == 0U) {
			return 1;
		}
	}
	uart_puts_all("[mk] gcc: branch stuck off: ");
	uart_puts_all(b->name);
	uart_puts_all("\r\n");
	return 0;
}

int qcom_gcc_usb_enable(void)
{
	uint32_t i;
	uint32_t val;
#if defined(MK_SOC_MSM8953)
	int failed = 0;
#endif

	uart_puts_all("[mk] gcc: powering USB island\r\n");

	/* GDSC first: with the domain collapsed, the branch registers below are
	 * still reachable (they live in GCC) but the USB block they feed is not. */
	val = r32(QCOM_GCC_BASE + QCOM_GCC_USB30_GDSCR);
	uart_puts_all("[mk] gcc: usb30 gdscr=0x");
	uart_put_hex64(val);
	uart_puts_all("\r\n");

	if ((val & GDSC_PWR_ON) == 0U) {
		w32(QCOM_GCC_BASE + QCOM_GCC_USB30_GDSCR,
		    val & ~GDSC_SW_COLLAPSE);
		for (i = 0U; i < POLL_LIMIT; i++) {
			if ((r32(QCOM_GCC_BASE + QCOM_GCC_USB30_GDSCR) &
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

	/* Block reset (GCC_USB30_BCR). dwc3-qcom asserts it, waits ~10 µs,
	 * deasserts, before touching the core — so we do not inherit whatever
	 * host/device state ABL left behind. */
	{
		volatile uint32_t spin;
		w32(QCOM_GCC_BASE + QCOM_GCC_USB30_BCR, 1U);
		for (spin = 0U; spin < 20000U; spin++) {
		}
		w32(QCOM_GCC_BASE + QCOM_GCC_USB30_BCR, 0U);
		for (spin = 0U; spin < 20000U; spin++) {
		}
		uart_puts_all("[mk] gcc: usb30 BCR pulsed\r\n");
	}

	for (i = 0U; i < (sizeof(usb_branches) / sizeof(usb_branches[0])); i++) {
#if defined(MK_SOC_MSM8953)
		if (!branch_enable(&usb_branches[i])) {
			failed = 1;
		}
#else
		(void)branch_enable(&usb_branches[i]);
#endif
	}

#if defined(MK_SOC_MSM8953)
	/* New bring-up on this SoC: do not read dwc3 through an unclocked
	 * gate. A stalled branch is reported above and stage0 falls through
	 * to the menu instead of taking a bus abort. */
	if (failed) {
		return 0;
	}
#endif

	uart_puts_all("[mk] gcc: USB clocks enabled\r\n");
	return 1;
}
