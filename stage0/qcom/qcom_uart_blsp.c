/* qcom_uart_blsp.c — MSM8953 BLSP UART1 debug console (daisy).
 *
 * Hardware (msm8953.dtsi + xiaomi-daisy):
 *
 *     serial@78af000   qcom,msm-uartdm-v1.4
 *     SE clock         GCC_BLSP1_UART1_APPS_CLK (branch 0x203c, RCG 0x2044)
 *     pins             gpio4/gpio5, function blsp_uart2 (mux 2)
 *     rate             115200 8n1
 *
 * Unlike SM6125's GENI SE, this is the older UARTDM block: the baud rate is a
 * CSR divider off the 7.3728 MHz apps clock, and TX is a byte written to the
 * 0x70 FIFO after NCF_TX is set. The register sequence follows
 * drivers/tty/serial/msm_serial.c.
 *
 * Bring-up order matches the GENI driver: pinmux first (TLMM is always
 * reachable), then GCC branch clocks and the RCG, and only then the UART
 * registers. Touching an unclocked serial block can hang the CPU silently.
 *
 * If the pins are not wired on a particular unit, the TX-ready poll simply
 * times out and this backend degrades to the framebuffer console.
 */

#include "qcom_uart.h"
#include "qcom_fb.h"
#include "qcom_soc.h"
#include "qcom_compat.h"

#include <stdint.h>

/* --- bases / offsets ------------------------------------------------------ */

#define UART_BASE               QCOM_UART_BASE
#define GCC_BASE                QCOM_UART_GCC_BASE
#define TLMM_BASE               QCOM_TLMM_BASE

/* GCC: BLSP1 AHB vote and UART1 apps branch + RCG. Offsets from
 * drivers/clk/qcom/gcc-msm8953.c. */
#define GCC_BLSP1_AHB_VOTE      0x45004
#define GCC_BLSP1_AHB_BIT       10U
#define GCC_BLSP1_UART1_BRANCH  0x203C
#define GCC_BLSP1_UART1_RCG     0x2044

#define CBCR_ENABLE             (1U << 0)
#define RCG_CMD_UPDATE          (1U << 0)
#define RCG_CFG_SRC_SEL_SHIFT   8
#define RCG_CFG_SRC_DIV_SHIFT   0
#define RCG_CFG_MODE_SHIFT      12
#define RCG_CFG_MODE_DUAL_EDGE  (2U << RCG_CFG_MODE_SHIFT)
#define RCG_SRC_GPLL0_DIV2      4U
#define RCG_PRE_DIV             1U
#define RCG_M                   288U
#define RCG_N                   15625U

/* TLMM: gpio4/5 -> blsp_uart2 (function 2), 2 mA, no pull. */
#define TLMM_GPIO_CTL(n)        (0x1000U * (uint32_t)(n))
#define TLMM_MUX_MASK           (0x7U << 2)
#define TLMM_MUX_BLSP_UART2     (2U << 2)
#define TLMM_PULL_MASK          (0x3U << 9)
#define TLMM_DRV_MASK           (0x7U << 6)
#define TLMM_DRV_2MA            (0U << 6)

/* UARTDM registers (drivers/tty/serial/msm_serial.c). */
#define MSM_UART_MR2            0x0004
#define MSM_UART_CSR            0x0008
#define MSM_UART_SR             0x0008
#define MSM_UART_CR             0x0010
#define MSM_UART_MR1            0x0000
#define UARTDM_DMEN             0x003C
#define UARTDM_NCF_TX           0x0040
#define UARTDM_TF               0x0070

#define UART_MR2_8N1            0x34U   /* 8 bits, no parity, 1 stop */
#define UART_CSR_DIV4           0xCCU   /* 7.3728 MHz / 16 / 4 = 115200 */
#define UART_CR_ENABLE          0x05U   /* TX_ENABLE | RX_ENABLE */
#define UART_CR_RESET_RX        (1U << 4)
#define UART_CR_RESET_TX        (2U << 4)
#define UART_CR_RESET_ERR       (3U << 4)
#define UART_CR_RESET_CTS       (7U << 4)
#define UART_CR_RESET_RFR       (14U << 4)
#define UART_SR_TX_READY        (1U << 2)

static int g_uart_ok;

static inline uint32_t r32(unsigned long a)
{
	return *(volatile uint32_t *)a;
}

static inline void w32(unsigned long a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
}

static void busy_loops(uint32_t n)
{
	volatile uint32_t i;
	for (i = 0U; i < n; i++) {
	}
}

/* --- clocks / pinmux ------------------------------------------------------ */

static void branch_enable(uint32_t off, uint32_t bit)
{
	uint32_t v = r32(GCC_BASE + off);
	w32(GCC_BASE + off, v | (1U << bit));
}

/* Program GCC_BLSP1_UART1_APPS_CLK_CFG to 7.3728 MHz.
 *
 * F(7372800, P_GPLL0_DIV2, 1, 288, 15625) from gcc-msm8953.c. GPLL0 and its
 * /2 postdivider are up after ABL; only this RCG is repointed. */
static void uart_rcg_7372800(void)
{
	unsigned long cmd = GCC_BASE + GCC_BLSP1_UART1_RCG;
	const uint32_t mask = 0xFFFFU;
	uint32_t i;

	w32(cmd + 0x08UL, RCG_M);
	w32(cmd + 0x0CUL, (~(RCG_N - RCG_M)) & mask);
	w32(cmd + 0x10UL, (~RCG_N) & mask);

	w32(cmd + 0x04UL,
	    (RCG_SRC_GPLL0_DIV2 << RCG_CFG_SRC_SEL_SHIFT) |
	    (RCG_PRE_DIV << RCG_CFG_SRC_DIV_SHIFT) |
	    RCG_CFG_MODE_DUAL_EDGE);
	w32(cmd, RCG_CMD_UPDATE);

	for (i = 0U; i < 10000U; i++) {
		if ((r32(cmd) & RCG_CMD_UPDATE) == 0U) {
			break;
		}
	}
}

static void uart_clocks(void)
{
	uart_rcg_7372800();
	branch_enable(GCC_BLSP1_AHB_VOTE, GCC_BLSP1_AHB_BIT);
	branch_enable(GCC_BLSP1_UART1_BRANCH, 0U);
	/* Let the branch settle before the first UART access. */
	busy_loops(10000U);
}

static void uart_pinmux(void)
{
	uint32_t i;
	for (i = 4U; i <= 5U; i++) {
		unsigned long ctl = TLMM_BASE + TLMM_GPIO_CTL(i);
		uint32_t v = r32(ctl);
		v &= ~(TLMM_MUX_MASK | TLMM_PULL_MASK | TLMM_DRV_MASK);
		v |= TLMM_MUX_BLSP_UART2 | TLMM_DRV_2MA;
		w32(ctl, v);
	}
}

/* --- UARTDM --------------------------------------------------------------- */

static int tx_ready(void)
{
	uint32_t i;
	for (i = 0U; i < 200000U; i++) {
		if ((r32(UART_BASE + MSM_UART_SR) & UART_SR_TX_READY) != 0U) {
			return 1;
		}
	}
	return 0;
}

static void uart_putc_raw(char c)
{
	if (!tx_ready()) {
		g_uart_ok = 0;
		return;
	}
	w32(UART_BASE + UARTDM_NCF_TX, 1U);
	w32(UART_BASE + UARTDM_TF, (uint32_t)(unsigned char)c);
	(void)tx_ready();
}

static void uart_puts_raw(const char *s)
{
	while (*s != '\0') {
		if (!g_uart_ok) {
			return;
		}
		if (*s == '\n') {
			uart_putc_raw('\r');
		}
		uart_putc_raw(*s);
		s++;
	}
}

/* --- public API ----------------------------------------------------------- */

void mk_stage0_uart_init(void)
{
	g_uart_ok = 0;

	uart_pinmux();
	uart_clocks();

	/* Reset the block into a known 8n1 state and disable DMA. These writes
	 * are safe once the branch clocks are running. */
	w32(UART_BASE + UARTDM_DMEN, 0U);
	w32(UART_BASE + MSM_UART_MR2, UART_MR2_8N1);
	w32(UART_BASE + MSM_UART_CSR, UART_CSR_DIV4);

	w32(UART_BASE + MSM_UART_CR, UART_CR_RESET_RX);
	w32(UART_BASE + MSM_UART_CR, UART_CR_RESET_TX);
	w32(UART_BASE + MSM_UART_CR, UART_CR_RESET_ERR);
	w32(UART_BASE + MSM_UART_CR, UART_CR_RESET_CTS);
	w32(UART_BASE + MSM_UART_CR, UART_CR_RESET_RFR);
	w32(UART_BASE + MSM_UART_CR, UART_CR_ENABLE);

	/* Clear RX-ready flow control so a missing CTS/RFR input cannot stop
	 * TX. MR1 bit 7 is RX_RDY_CTL. */
	w32(UART_BASE + MSM_UART_MR1, r32(UART_BASE + MSM_UART_MR1) & ~(1U << 7));

	if (!tx_ready()) {
		return;
	}
	g_uart_ok = 1;

	uart_puts_raw("\r\n\r\n");
	uart_puts_raw("[mk] uart1 OK  uartdm@78af000  115200 8n1  gpio4/5\r\n");
}

void uart_puts_all(const char *s)
{
	if (s == 0) {
		return;
	}
	mk_log_put(s);
	if (qcom_fb_console_mirror_enabled()) {
		qcom_fb_puts(s);
	}
	if (!g_uart_ok) {
		return;
	}
	while (*s != '\0') {
		if (*s == '\n') {
			uart_putc_raw('\r');
		}
		uart_putc_raw(*s);
		s++;
	}
}

void uart_put_hex64(unsigned long long v)
{
	static const char hexd[] = "0123456789abcdef";
	char buf[19];
	int i;

	buf[0] = '0';
	buf[1] = 'x';
	for (i = 0; i < 16; i++) {
		buf[2 + i] = hexd[(v >> ((15 - i) * 4)) & 0xFULL];
	}
	buf[18] = '\0';
	uart_puts_all(buf);
}
