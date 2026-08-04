/* qcom_uart.c — GENI debug UART on SM6125, for stage0.
 *
 *     serial@4a90000 { compatible = "qcom,geni-debug-uart"; };
 *
 * BE REALISTIC ABOUT THIS CHANNEL. On a retail Redmi Note 8 the UART pads are
 * not brought out, so nothing here is observable unless you have a board with
 * the test points wired. It exists because it costs almost nothing, it is the
 * difference between blind and sighted on hardware that does expose it, and the
 * ported ext2/FDT/boot code already calls uart_puts_all().
 *
 * As with the eMMC controller, ABL has already configured this SE (it is the
 * one Qualcomm's own bootloader logs on), so we do not touch clocks, pinctrl or
 * the SE firmware — we only push bytes into the TX FIFO. That also means this
 * is safe: if the SE is NOT configured, the writes go nowhere rather than
 * hanging the config bus, which is the failure mode that makes an unprogrammed
 * GENI serial engine so unpleasant (reading its registers wedges the bus hard
 * enough to stop the machine with no output at all).
 *
 * Deliberately write-only: no register reads, so an unconfigured SE cannot
 * wedge us.
 */

#include "qcom_uart.h"
#include "qcom_fb.h"

#include <stdint.h>

#define GENI_UART_BASE      0x04A90000UL

/* GENI SE (QUP v3) transmit path. */
#define SE_GENI_M_CMD0          0x0600
#define SE_GENI_TX_FIFOn        0x0700
#define SE_UART_TX_TRANS_LEN    0x0270

#define M_OPCODE_TX             (0x1U << 27)

static inline void w32(unsigned long a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
}

void mk_stage0_uart_init(void)
{
	/* Nothing to do: ABL configured this SE. Present so the boot flow can
	 * call it unconditionally and a future board that needs real setup has
	 * an obvious home for it. */
}

static void uart_putc(char c)
{
	/* One byte per transfer. Slow, but this is a debug path and keeping it
	 * stateless means a partially-configured SE cannot leave us mid-burst. */
	w32(GENI_UART_BASE + SE_UART_TX_TRANS_LEN, 1U);
	w32(GENI_UART_BASE + SE_GENI_M_CMD0, M_OPCODE_TX);
	w32(GENI_UART_BASE + SE_GENI_TX_FIFOn, (uint32_t)(unsigned char)c);
}

void uart_puts_all(const char *s)
{
	if (s == 0) {
		return;
	}
	/* Mirror to the screen. On this phone the UART pads are not exposed, so
	 * the framebuffer is the only channel anyone can actually read — and
	 * every existing message in mk_boot/mk_ext2/stage0 arrives here for
	 * free, without touching a single call site. */
	qcom_fb_puts(s);
	while (*s != '\0') {
		uart_putc(*s);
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
