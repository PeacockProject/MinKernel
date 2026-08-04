/* qcom_menu.c — see qcom_menu.h.
 *
 * This is the payoff of the framebuffer and PMIC work: output and input both
 * exist, so the bootloader can finally ask a question instead of guessing.
 *
 * Three details that matter more than they look:
 *
 * EDGE DETECTION. Keys are sampled by polling, and a human press lasts far
 * longer than a loop iteration — so a level-triggered menu scrolls the whole
 * list from one press. Only transitions (not-held -> held) move the cursor.
 *
 * SAMPLE RATE vs FRAME RATE. These must be decoupled. stage0 runs with the
 * MMU and caches OFF, so every instruction fetch and every pixel store is an
 * individual uncached bus transaction: repainting the screen is slow. An
 * earlier version polled the keys once per repaint, so a key was sampled every
 * few seconds and an ordinary press — held for maybe 200ms — fell entirely
 * between two samples. The menu was not ignoring input; it was blinking.
 *
 * NO ARCHITECTED TIMER. Using CNTPCT_EL0 for a real countdown was tried and
 * reverted. Every build carrying it died early and identically, in code that
 * had run fine moments before, and the cause was never pinned down — so it is
 * out until there is time to understand it rather than work around it. The
 * countdown is therefore in polls, not seconds: coarse, but it works, and a
 * bootloader menu does not need a calibrated clock.
 */

#include "qcom_menu.h"
#include "qcom_fb.h"
#include "qcom_keys.h"
#include "qcom_uart.h"

/* The row-2 letter trail that found the wrong-dtb failure. Cheap, and it has
 * earned its keep more than once tonight — set to 0 for a clean menu. */
#define MENU_TRACE 1
#if MENU_TRACE
#define MARK(slot, ch) mark((slot), (ch))
#else
#define MARK(slot, ch) do { } while (0)
#endif

/* Diagnostics at the top, where they paint first and stay visible. */
#define ROW_DIAG0     0U
#define ROW_DIAG1     1U
#define ROW_TITLE     3U
#define ROW_SUB       4U
#define ROW_FIRST     6U
#define ROW_HINT      (ROW_FIRST + MENU_COUNT + 1U)

#define COL_FG        0x00E8E8E8U
#define COL_DIM       0x00808080U
#define COL_SEL_FG    0x00101010U
#define COL_SEL_BG    0x0023B7AEU   /* peacock teal */
#define COL_BG        0x00000000U

static const char HEXD[16] = {
	'0', '1', '2', '3', '4', '5', '6', '7',
	'8', '9', 'a', 'b', 'c', 'd', 'e', 'f'
};

static const char *const MENU_TEXT[MENU_COUNT] = {
	" Boot PeacockOS      ",
	" Recovery (PRP)      ",
	" Reboot              ",
	" Power off           ",
};

static __attribute__((noinline)) void put_hex8(char *dst, uint8_t v)
{
	dst[0] = HEXD[(v >> 4) & 0xFU];
	dst[1] = HEXD[v & 0xFU];
}

static __attribute__((noinline)) void put_hex16(char *dst, uint16_t v)
{
	dst[0] = HEXD[(v >> 12) & 0xFU];
	dst[1] = HEXD[(v >> 8) & 0xFU];
	dst[2] = HEXD[(v >> 4) & 0xFU];
	dst[3] = HEXD[v & 0xFU];
}

static __attribute__((noinline)) void copy_lbl(char *dst, const char *src,
                                               uint32_t cap)
{
	uint32_t n = 0U;
	while (src[n] != '\0' && n < (cap - 1U)) {
		dst[n] = src[n];
		n++;
	}
	dst[n] = '\0';
}

static __attribute__((noinline)) void mark(uint32_t slot, char c);

/* Row 0/1: is the loop running, and what are the keys reading. An incrementing
 * counter, not a spinner: "it=" moving by a known amount tells you the poll
 * rate, where a rotating character only tells you it moved. */
static __attribute__((noinline)) void draw_diag(uint32_t iter, uint8_t rt,
                                                uint8_t gp, uint32_t sel,
                                                int trace)
{
	char l0[32];
	char l1[32];

	copy_lbl(l0, "  menu alive  it=____   ", sizeof(l0));
	if (trace) { mark(1U, 'B'); }
	put_hex16(&l0[17], (uint16_t)iter);
	if (trace) { mark(2U, 'C'); }
	qcom_fb_puts_at(0U, ROW_DIAG0, l0, COL_DIM, COL_BG);
	if (trace) { mark(3U, 'D'); }

	copy_lbl(l1, "  rt=__ gp=__ sel=_     ", sizeof(l1));
	put_hex8(&l1[5], rt);
	put_hex8(&l1[11], gp);
	l1[18] = (char)('0' + (char)(sel & 0xFU));
	if (trace) { mark(4U, 'E'); }
	qcom_fb_puts_at(0U, ROW_DIAG1, l1, COL_DIM, COL_BG);
	if (trace) { mark(5U, 'F'); }
}

/* Sequence marker: one letter at a fixed cell on row 2, so the screen
 * accumulates "ABCDE..." as the menu passes each checkpoint. A hang then shows
 * which call swallowed the CPU instead of leaving a blank screen that could
 * mean any of six things. */
static __attribute__((noinline)) void mark(uint32_t slot, char c)
{
	char m[2];

	m[0] = c;
	m[1] = '\0';
	qcom_fb_puts_at(slot + 2U, 2U, m, COL_FG, COL_BG);
}

static void draw_menu(uint32_t sel, uint32_t left, int counting)
{
	uint32_t i;

	qcom_fb_puts_at(0U, ROW_TITLE, "  PeacockOS bootloader  ", COL_SEL_BG, COL_BG);
	qcom_fb_puts_at(0U, ROW_SUB, "  ginkgo / SM6125       ", COL_DIM, COL_BG);

	for (i = 0U; i < (uint32_t)MENU_COUNT; i++) {
		if (i == sel) {
			qcom_fb_puts_at(0U, ROW_FIRST + i, MENU_TEXT[i],
			                COL_SEL_FG, COL_SEL_BG);
		} else {
			qcom_fb_puts_at(0U, ROW_FIRST + i, MENU_TEXT[i],
			                COL_FG, COL_BG);
		}
	}

	if (counting) {
		char buf[32];
		copy_lbl(buf, "  booting in _          ", sizeof(buf));
		buf[13] = (char)('0' + (char)(left % 10U));
		qcom_fb_puts_at(0U, ROW_HINT, buf, COL_DIM, COL_BG);
	} else {
		qcom_fb_puts_at(0U, ROW_HINT, "  vol=move power=select ",
		                COL_DIM, COL_BG);
	}
}

/* One polling interval. Deliberately short: with caches off this is already
 * far slower than the iteration count suggests, and the point is to sample the
 * keys often enough to catch a real press. */
static void delay_poll(void)
{
	volatile uint32_t i;
	for (i = 0U; i < 60000U; i++) {
		/* spin */
	}
}

#define POLLS_PER_FRAME  24U

menu_action_t qcom_menu_run(uint32_t timeout_ticks)
{
	uint32_t sel = 0U;
	uint32_t ticks = 0U;
	uint32_t iter = 0U;
	int counting = (timeout_ticks > 0U);
	int prev_up = 0;
	int prev_dn = 0;
	int prev_pw = 0;
	uint8_t rt = 0U;
	uint8_t gp = 0U;

	if (timeout_ticks == 0U) {
		return MENU_BOOT_PEACOCK;
	}

	qcom_fb_clear(COL_BG);
	MARK(0U, 'A');
	draw_diag(iter, rt, gp, sel, MENU_TRACE);
	draw_menu(sel, 9U, counting);
	MARK(6U, 'G');

	for (;;) {
		uint32_t p;
		int redraw = 0;

		/* Poll far more often than we repaint — see the note at the top. */
		for (p = 0U; p < POLLS_PER_FRAME; p++) {
			int up;
			int dn;
			int pw;

			if (iter == 0U) { MARK(7U, 'H'); }
			up = qcom_key_volup_held();
			if (iter == 0U) { MARK(8U, 'I'); }
			dn = qcom_key_voldown_held();
			pw = qcom_key_power_held();
			if (iter == 0U) { MARK(9U, 'J'); }

			iter++;
			(void)qcom_keys_raw(&rt, &gp);
			if (iter == 1U) { MARK(10U, 'K'); }

			if (up && !prev_up) {
				sel = (sel == 0U) ? ((uint32_t)MENU_COUNT - 1U)
				                  : (sel - 1U);
				counting = 0;
				redraw = 1;
			}
			if (dn && !prev_dn) {
				sel = (sel + 1U) % (uint32_t)MENU_COUNT;
				counting = 0;
				redraw = 1;
			}
			if (pw && !prev_pw) {
				uart_puts_all("[mk] menu: selected\r\n");
				return (menu_action_t)sel;
			}
			prev_up = up;
			prev_dn = dn;
			prev_pw = pw;

			if (redraw) {
				break;
			}
			delay_poll();
		}

		if (counting) {
			ticks++;
			if (ticks >= timeout_ticks) {
				uart_puts_all("[mk] menu: timeout, default\r\n");
				return MENU_BOOT_PEACOCK;
			}
			redraw = 1;
		}

		draw_diag(iter, rt, gp, sel, 0);
		if (redraw) {
			/* Scale whatever the tick count is onto a single 9..0 digit,
			 * so the countdown reads the same however the poll rate is
			 * tuned. The tick itself is not a second and never was. */
			draw_menu(sel, ((timeout_ticks - ticks) * 9U) / timeout_ticks,
			          counting);
		}
	}
}
