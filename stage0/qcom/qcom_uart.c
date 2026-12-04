/* qcom_uart.c — GENI debug UART (uart4) on SM6125 / ginkgo.
 *
 * Hardware (mainline sm6125.dtsi + ginkgo board DT):
 *
 *     serial@4a90000   qcom,geni-debug-uart
 *     SE clock         GCC_QUPV3_WRAP0_S4_CLK   (RCG @ 0x1f608)
 *     pins             gpio16/gpio17, function qup04, west TLMM
 *     rate             115200 8n1
 *
 * The previous stub wrote TX_TRANS_LEN / M_CMD0 / FIFO without waiting for
 * M_CMD_DONE, so every byte stomped the previous transfer. This implements
 * the Linux poll_put_char path (qcom_geni_serial.c) and, because ABL on some
 * builds never opens the console (kernel cmdline has console=null), also
 * brings up clocks / pinmux / SE config ourselves rather than assuming ABL
 * left a live engine.
 *
 * Bring-up order is intentional:
 *   1. pinmux (TLMM always reachable)
 *   2. GCC branch clocks + RCG rate (GCC always reachable)
 *   3. only then touch GENI registers
 * Touching an unclocked GENI SE can hang the CPU with no exception.
 */

#include "qcom_uart.h"
#include "qcom_fb.h"
#include "qcom_compat.h"

#include <stdint.h>

/* --- bases ---------------------------------------------------------------- */

#define GENI_UART_BASE          0x04A90000UL
#define GCC_BASE                0x01400000UL
#define TLMM_WEST_BASE          0x00500000UL

/* GCC: QUPV3 wrap0 + SE4 (uart4). Offsets from gcc-sm6125.c. */
#define GCC_QUPV3_WRAP_0_M_AHB  0x1F004
#define GCC_QUPV3_WRAP_0_S_AHB  0x1F008
#define GCC_QUPV3_WRAP0_CORE    0x1F00C
#define GCC_QUPV3_WRAP0_CORE_2X 0x1F014
#define GCC_QUPV3_WRAP0_S4      0x1F604
#define GCC_QUPV3_WRAP0_S4_RCG  0x1F608   /* cmd_rcgr; +0x4 cfg, +0x8 M, +0xc N, +0x10 D */

#define CBCR_ENABLE             (1U << 0)
#define RCG_CMD_UPDATE           (1U << 0)
#define RCG_CFG_SRC_SEL_SHIFT   8
#define RCG_CFG_SRC_DIV_SHIFT   0
#define RCG_CFG_MODE_SHIFT      12
#define RCG_CFG_MODE_DUAL_EDGE  (2U << RCG_CFG_MODE_SHIFT)

/* TLMM west tile: gpio16/17, funcs[1]=qup04 (pinctrl-sm6125.c). */
#define TLMM_GPIO_CTL(n)        (0x1000U * (uint32_t)(n))
#define TLMM_MUX_MASK           (0x7U << 2)
#define TLMM_MUX_F1             (1U << 2)
#define TLMM_PULL_MASK          (0x3U << 0)
#define TLMM_DRV_MASK           (0x7U << 6)
#define TLMM_DRV_2MA            (0U << 6)

/* GENI common */
#define GENI_FORCE_DEFAULT_REG  0x20
#define GENI_OUTPUT_CTRL        0x24
#define SE_GENI_CGC_CTRL        0x28
#define SE_GENI_STATUS          0x40
#define GENI_SER_M_CLK_CFG      0x48
#define GENI_SER_S_CLK_CFG      0x4C
#define GENI_FW_REVISION_RO     0x68
#define SE_GENI_CLK_SEL         0x7C
#define SE_GENI_DMA_MODE_EN     0x258
#define SE_GENI_TX_PACKING_CFG0 0x260
#define SE_GENI_TX_PACKING_CFG1 0x264
#define SE_GENI_M_CMD0          0x600
#define SE_GENI_M_CMD_CTRL_REG  0x604
#define SE_GENI_M_IRQ_STATUS    0x610
#define SE_GENI_M_IRQ_EN        0x614
#define SE_GENI_M_IRQ_CLEAR     0x618
#define SE_GENI_TX_FIFOn        0x700
#define SE_GENI_TX_WATERMARK    0x80C
#define SE_IRQ_EN               0xE1C
#define SE_DMA_GENERAL_CFG      0xE30
#define SE_GSI_EVENT_EN         0xE18

#define FORCE_DEFAULT           (1U << 0)
#define DEFAULT_IO_OUTPUT_CTRL  0x7FU
#define DEFAULT_CGC_EN          0x7FU
#define M_GENI_CMD_ACTIVE       (1U << 0)
#define M_GENI_CMD_ABORT        (1U << 1)
#define M_GENI_CMD_CANCEL       (1U << 2)
#define SER_CLK_EN              (1U << 0)
#define CLK_DIV_SHFT            4
#define GENI_DMA_MODE_EN        (1U << 0)

#define M_CMD_DONE_EN           (1U << 0)
#define M_CMD_CANCEL_EN         (1U << 4)
#define M_CMD_ABORT_EN          (1U << 5)
#define M_COMMON_GENI_M_IRQ_EN  0xBEE0003EU  /* bits used by geni_se_init */

#define FW_REV_PROTOCOL_SHFT    8
#define FW_REV_PROTOCOL_MSK     (0xFFU << FW_REV_PROTOCOL_SHFT)
#define GENI_SE_UART            2U

/* UART-specific */
#define SE_UART_TX_TRANS_CFG    0x25C
#define SE_UART_TX_WORD_LEN     0x268
#define SE_UART_TX_STOP_BIT_LEN 0x26C
#define SE_UART_TX_TRANS_LEN    0x270
#define SE_UART_RX_TRANS_CFG    0x280
#define SE_UART_RX_WORD_LEN     0x28C
#define SE_UART_TX_PARITY_CFG   0x2A4
#define SE_UART_RX_PARITY_CFG   0x2A8
#define UART_CTS_MASK           (1U << 1)
#define UART_START_TX           0x1U
#define M_OPCODE_SHFT           27

/* 115200 from a 7.3728 MHz SE clock. Oversampling is 32 on QUP < 2.5 and
 * 16 on QUP >= 2.5 (geni_serial_set_rate). div is chosen at init. */
#define UART_BAUD               115200U
#define SE_CLK_HZ               7372800U
#define QUPV3_WRAP_BASE         0x04AC0000UL
#define QUPV3_HW_VER_REG        0x4
#define QUP_SE_VERSION_2_5      0x20050000U

static int g_uart_ok;

/* --- mmio ----------------------------------------------------------------- */

static inline uint32_t r32(unsigned long a)
{
	return *(volatile uint32_t *)a;
}

static inline void w32(unsigned long a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
	__asm__ volatile("dsb sy" : : : "memory");
}

static void busy_loops(uint32_t n)
{
	volatile uint32_t i;
	for (i = 0U; i < n; i++) {
	}
}

/* --- clocks / pinmux ------------------------------------------------------ */

static void branch_enable(uint32_t off)
{
	w32(GCC_BASE + off, r32(GCC_BASE + off) | CBCR_ENABLE);
}

/* Program GCC_QUPV3_WRAP0_S4 RCG to 7.3728 MHz.
 *
 * F(7372800, P_GPLL0_OUT_AUX2, 1, 384, 15625) from gcc-sm6125.c:
 *   parent cfg = 2 (GPLL0_OUT_AUX2), pre_div field = 1, M/N dual-edge.
 * GPLL0 is up whenever ABL has run; we only re-point this RCG. */
static void uart_rcg_7372800(void)
{
	unsigned long cmd = GCC_BASE + GCC_QUPV3_WRAP0_S4_RCG;
	uint32_t cfg;
	uint32_t i;
	const uint32_t m = 384U;
	const uint32_t n = 15625U;
	const uint32_t mask = 0xFFFFU;
	uint32_t n_reg = (~(n - m)) & mask;
	uint32_t d_reg = (~n) & mask;   /* d_val = n, not2d = ~n */

	w32(cmd + 0x08UL, m);
	w32(cmd + 0x0CUL, n_reg);
	w32(cmd + 0x10UL, d_reg);

	cfg = (2U << RCG_CFG_SRC_SEL_SHIFT) |  /* GPLL0_OUT_AUX2 */
	      (1U << RCG_CFG_SRC_DIV_SHIFT) |  /* pre_div = 1 */
	      RCG_CFG_MODE_DUAL_EDGE;
	w32(cmd + 0x04UL, cfg);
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
	branch_enable(GCC_QUPV3_WRAP_0_M_AHB);
	branch_enable(GCC_QUPV3_WRAP_0_S_AHB);
	branch_enable(GCC_QUPV3_WRAP0_CORE);
	branch_enable(GCC_QUPV3_WRAP0_CORE_2X);
	branch_enable(GCC_QUPV3_WRAP0_S4);
	/* Let the branch settle before the first SE access. */
	busy_loops(10000U);
}

static void uart_pinmux(void)
{
	uint32_t i;
	for (i = 16U; i <= 17U; i++) {
		unsigned long ctl = TLMM_WEST_BASE + TLMM_GPIO_CTL(i);
		uint32_t v = r32(ctl);
		v &= ~(TLMM_MUX_MASK | TLMM_PULL_MASK | TLMM_DRV_MASK);
		v |= TLMM_MUX_F1 | TLMM_DRV_2MA;   /* pull = 0 = no pull */
		w32(ctl, v);
	}
}

/* --- GENI ------------------------------------------------------------------ */

static int poll_bit(unsigned long offset, uint32_t field, int set)
{
	uint32_t i;
	uint32_t want = set ? field : 0U;

	for (i = 0U; i < 500000U; i++) {
		if ((r32(GENI_UART_BASE + offset) & field) == want) {
			return 1;
		}
	}
	return 0;
}

static void poll_tx_done(void)
{
	if (!poll_bit(SE_GENI_M_IRQ_STATUS, M_CMD_DONE_EN, 1)) {
		w32(GENI_UART_BASE + SE_GENI_M_CMD_CTRL_REG, M_GENI_CMD_ABORT);
		(void)poll_bit(SE_GENI_M_IRQ_STATUS, M_CMD_ABORT_EN, 1);
		w32(GENI_UART_BASE + SE_GENI_M_IRQ_CLEAR, M_CMD_ABORT_EN);
	}
	w32(GENI_UART_BASE + SE_GENI_M_IRQ_CLEAR, M_CMD_DONE_EN);
}

static void cancel_tx_if_active(void)
{
	if ((r32(GENI_UART_BASE + SE_GENI_STATUS) & M_GENI_CMD_ACTIVE) == 0U) {
		return;
	}
	w32(GENI_UART_BASE + SE_GENI_M_CMD_CTRL_REG, M_GENI_CMD_CANCEL);
	if (!poll_bit(SE_GENI_M_IRQ_STATUS, M_CMD_CANCEL_EN, 1)) {
		w32(GENI_UART_BASE + SE_GENI_M_CMD_CTRL_REG, M_GENI_CMD_ABORT);
		(void)poll_bit(SE_GENI_M_IRQ_STATUS, M_CMD_ABORT_EN, 1);
		w32(GENI_UART_BASE + SE_GENI_M_IRQ_CLEAR, M_CMD_ABORT_EN);
	}
	w32(GENI_UART_BASE + SE_GENI_M_IRQ_CLEAR, M_CMD_CANCEL_EN);
}

/* 8-bit bytes, 1 byte per FIFO word — matches single-byte poll_put_char. */
static void uart_packing_1x8(void)
{
	/* vec0: start=0, dir=LSB-first, len=7, stop=1 → 0x0F */
	w32(GENI_UART_BASE + SE_GENI_TX_PACKING_CFG0, 0x0000000FU);
	w32(GENI_UART_BASE + SE_GENI_TX_PACKING_CFG1, 0x00000000U);
}

static void uart_se_init(void)
{
	uint32_t val;
	uint32_t ser;

	/* geni_se_io_init + select FIFO mode (earlycon path, simplified). */
	val = r32(GENI_UART_BASE + SE_GENI_CGC_CTRL) | DEFAULT_CGC_EN;
	w32(GENI_UART_BASE + SE_GENI_CGC_CTRL, val);

	val = r32(GENI_UART_BASE + SE_DMA_GENERAL_CFG);
	val |= (1U << 0) | (1U << 1) | (1U << 2) | (1U << 3);
	w32(GENI_UART_BASE + SE_DMA_GENERAL_CFG, val);

	w32(GENI_UART_BASE + GENI_OUTPUT_CTRL, DEFAULT_IO_OUTPUT_CTRL);
	w32(GENI_UART_BASE + GENI_FORCE_DEFAULT_REG, FORCE_DEFAULT);

	w32(GENI_UART_BASE + SE_GSI_EVENT_EN, 0U);
	w32(GENI_UART_BASE + SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFFU);
	w32(GENI_UART_BASE + SE_IRQ_EN,
	    r32(GENI_UART_BASE + SE_IRQ_EN) | (1U << 2) | (1U << 3));

	/* FIFO mode, not DMA. */
	w32(GENI_UART_BASE + SE_GENI_DMA_MODE_EN,
	    r32(GENI_UART_BASE + SE_GENI_DMA_MODE_EN) & ~GENI_DMA_MODE_EN);

	/* Enable the common master IRQ bits geni_se_init sets. */
	w32(GENI_UART_BASE + SE_GENI_M_IRQ_EN,
	    r32(GENI_UART_BASE + SE_GENI_M_IRQ_EN) | M_COMMON_GENI_M_IRQ_EN);

	uart_packing_1x8();

	/* 8n1, ignore CTS. */
	w32(GENI_UART_BASE + SE_UART_TX_TRANS_CFG, UART_CTS_MASK);
	w32(GENI_UART_BASE + SE_UART_TX_PARITY_CFG, 0U);
	w32(GENI_UART_BASE + SE_UART_RX_TRANS_CFG, 0U);
	w32(GENI_UART_BASE + SE_UART_RX_PARITY_CFG, 0U);
	w32(GENI_UART_BASE + SE_UART_TX_WORD_LEN, 8U);
	w32(GENI_UART_BASE + SE_UART_RX_WORD_LEN, 8U);
	w32(GENI_UART_BASE + SE_UART_TX_STOP_BIT_LEN, 0U);

	/* SE serial clock: baud = se_clk / (div * oversample). */
	{
		uint32_t ver = r32(QUPV3_WRAP_BASE + QUPV3_HW_VER_REG);
		uint32_t oversample = (ver >= QUP_SE_VERSION_2_5) ? 16U : 32U;
		uint32_t div = SE_CLK_HZ / (UART_BAUD * oversample);
		if (div == 0U) {
			div = 1U;
		}
		ser = SER_CLK_EN | (div << CLK_DIV_SHFT);
	}
	w32(GENI_UART_BASE + GENI_SER_M_CLK_CFG, ser);
	w32(GENI_UART_BASE + GENI_SER_S_CLK_CFG, ser);
	w32(GENI_UART_BASE + SE_GENI_CLK_SEL, 0U);
}

static void setup_tx(uint32_t n)
{
	w32(GENI_UART_BASE + SE_UART_TX_TRANS_LEN, n);
	w32(GENI_UART_BASE + SE_GENI_M_CMD0, UART_START_TX << M_OPCODE_SHFT);
}

static void uart_putc_raw(char c)
{
	if ((r32(GENI_UART_BASE + SE_GENI_STATUS) & M_GENI_CMD_ACTIVE) != 0U) {
		poll_tx_done();
		cancel_tx_if_active();
	}
	w32(GENI_UART_BASE + SE_GENI_M_IRQ_CLEAR, M_CMD_DONE_EN);
	setup_tx(1U);
	w32(GENI_UART_BASE + SE_GENI_TX_FIFOn, (uint32_t)(unsigned char)c);
	poll_tx_done();
}

static void uart_puts_raw(const char *s)
{
	while (*s != '\0') {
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
	uint32_t fw;
	uint32_t proto;

	g_uart_ok = 0;

	uart_pinmux();
	uart_clocks();

	/* Clocks are on. A firmware-revision read identifies a UART SE; if the
	 * block is still dead this can hang — same class of failure as any
	 * later TX register access. ABL's own use of this pad on ginkgo means
	 * the SE firmware is loaded; if it is not, we are blind either way. */
	fw = r32(GENI_UART_BASE + GENI_FW_REVISION_RO);
	proto = (fw & FW_REV_PROTOCOL_MSK) >> FW_REV_PROTOCOL_SHFT;
	if (proto != GENI_SE_UART && proto != 0U) {
		/* Non-UART protocol (e.g. I2C firmware still loaded on this
		 * SE). Do not thrash it. proto==0 often means "reset / not
		 * yet classified" and is worth trying. */
		return;
	}

	cancel_tx_if_active();
	uart_se_init();
	g_uart_ok = 1;

	uart_puts_raw("\r\n\r\n");
	uart_puts_raw("[mk] uart4 OK  geni@4a90000  115200 8n1  gpio16/17\r\n");
	uart_puts_raw("[mk] fw_rev=0x");
	{
		/* tiny hex so we do not recurse through uart_puts_all yet */
		static const char H[] = "0123456789abcdef";
		char b[9];
		int i;
		for (i = 0; i < 8; i++) {
			b[i] = H[(fw >> ((7 - i) * 4)) & 0xFU];
		}
		b[8] = '\0';
		uart_puts_raw(b);
	}
	uart_puts_raw(" proto=");
	uart_putc_raw((char)('0' + (proto % 10U)));
	uart_puts_raw("\r\n");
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
