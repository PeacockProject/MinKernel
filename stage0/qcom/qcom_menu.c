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
#include "qcom_usb.h"
#include "qcom_fb.h"
#include "qcom_keys.h"
#include "qcom_compat.h"
#include "qcom_uart.h"
#include "mk_menu.h"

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

/* 2D array, not an array of pointers — see the note on MK_MENU_LABEL_MAX in
 * mk_menu.h. A pointer table here needs relocations this image never gets, and
 * the symptom is silent: the rows simply draw nothing. */
static const char MENU_TEXT[MENU_COUNT][MK_MENU_LABEL_MAX] = {
	"BOOT PEACOCKOS",
	"RECOVERY (PRP)",
	"REBOOT",
	"POWER OFF",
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

/* Row 0/1: is the loop running, and what are the keys reading. An incrementing
 * counter, not a spinner: "it=" moving by a known amount tells you the poll
 * rate, where a rotating character only tells you it moved. */
static __attribute__((noinline)) void draw_diag(uint32_t iter, uint8_t rt,
                                                uint8_t gp, uint32_t sel)
{
	char l0[32];
	char l1[32];

	copy_lbl(l0, "  menu alive  it=____   ", sizeof(l0));
	put_hex16(&l0[17], (uint16_t)iter);
	qcom_fb_puts_at(0U, ROW_DIAG0, l0, COL_DIM, COL_BG);

	copy_lbl(l1, "  rt=__ gp=__ sel=_     ", sizeof(l1));
	put_hex8(&l1[5], rt);
	put_hex8(&l1[11], gp);
	l1[18] = (char)('0' + (char)(sel & 0xFU));
	qcom_fb_puts_at(0U, ROW_DIAG1, l1, COL_DIM, COL_BG);
}

/* Draw via the SHARED renderer in stage0/common/mk_menu.c — the same code the
 * MediaTek port uses. An earlier version of this file reimplemented the card in
 * terms of local fill/text helpers, which looked right but meant two renderers
 * to keep in step; the first change to either would have diverged them. The SoC
 * layer's only job is to say where the framebuffer is. */
/* The footer is a fixed control hint, so ticking the countdown does not change
 * anything on screen: there is nothing to repaint until the selection moves or
 * a key is pressed. A full repaint here also re-blits the card, which at
 * 24bpp and no caches is tens of thousands of uncached pixel writes. */
static void draw_menu(uint32_t sel)
{
	mk_menu_surface_t surf;
	mk_menu_model_t model;

	qcom_fb_surface(&surf.fb, &surf.stride, &surf.width, &surf.height,
	                &surf.bpp);

	model.title = "PeacockOS bootloader";
	model.items = MENU_TEXT;
	model.item_count = (uint32_t)MENU_COUNT;
	model.selected = sel;
	model.help = "DOWN NEXT  UP PREV  PWR SELECT";
	model.secs_left = 0U;
	model.counting = 0U;

	mk_menu_render(&surf, &model);
}

/* Selection moved: repaint just the old and new rows. */
static void draw_menu_selection(uint32_t sel, uint32_t prev_sel)
{
	mk_menu_surface_t surf;
	mk_menu_model_t model;

	qcom_fb_surface(&surf.fb, &surf.stride, &surf.width, &surf.height,
	                &surf.bpp);

	model.title = "PeacockOS bootloader";
	model.items = MENU_TEXT;
	model.item_count = (uint32_t)MENU_COUNT;
	model.selected = sel;
	model.help = "DOWN NEXT  UP PREV  PWR SELECT";
	model.secs_left = 0U;
	model.counting = 0U;

	mk_menu_render_selection(&surf, &model, prev_sel);
}

/* One polling interval. Deliberately short: with caches off this is already
 * far slower than the iteration count suggests, and the point is to sample the
 * keys often enough to catch a real press. */
/* The inter-key delay is also where fastboot gets serviced.
 *
 * Leaving the menu used to mean leaving USB unattended: the controller stays
 * running, so the host still SEES the device and `fastboot devices` lists it,
 * but nothing drains the event buffer and every command times out. Draining
 * here costs the same wall-clock as the bare spin this replaces -- each pass
 * is a register read.
 *
 * This works because enumeration has already finished by the time the menu
 * opens. Control transfers have deadlines the menu's redraws cannot meet (an
 * earlier attempt that enumerated while the menu was drawing wedged ep0 with
 * CmdErr on the status stage). Bulk commands have no such deadline -- a slow
 * frame delays a reply the host is willing to wait for. */
static void delay_poll(void)
{
	uint32_t i;

	for (i = 0U; i < 2000U; i++) {
		(void)qcom_usb_poll_events();
	}
}

#define POLLS_PER_FRAME  24U

menu_action_t qcom_menu_run(uint32_t timeout_ticks)
{
	uint32_t sel = 0U;
	uint32_t ticks = 0U;
	uint32_t iter = 0U;
	int counting = (timeout_ticks > 0U) &&
	               (timeout_ticks != QCOM_MENU_NO_AUTOBOOT);
	int prev_up = 0;
	int prev_dn = 0;
	int prev_pw = 0;
	uint32_t prev_sel = 0U;
	uint32_t last_diag = 0U;
	uint8_t rt = 0U;
	uint8_t gp = 0U;

	if (timeout_ticks == 0U) {
		return MENU_BOOT_PEACOCK;
	}

	/* qcom_fb_clear(0) has a wide zero-store fast path, so the shared
	 * renderer is told the screen is already black instead of filling it a
	 * second time through the generic per-pixel rectangle code. */
	qcom_fb_clear(COL_BG);
	{
		mk_menu_surface_t bg;
		qcom_fb_surface(&bg.fb, &bg.stride, &bg.width, &bg.height,
		                &bg.bpp);
		mk_menu_draw_background_precleared(&bg);
		qcom_fb_flush();
	}
	draw_diag(iter, rt, gp, sel);
	draw_menu(sel);

	uint32_t last_cmds = qcom_usb_cmd_count();

	for (;;) {
		uint32_t p;
		int redraw = 0;

		/* The menu can sit here for a long time (30k ticks on a
		 * device without a USB backend), and repainting the card is a
		 * lot of uncached stores. Pet the APSS watchdog once per tick
		 * so a menu left on screen is not cut short by a bite. */
		pet_wdt();

		/* Poll far more often than we repaint — see the note at the top. */
		for (p = 0U; p < POLLS_PER_FRAME; p++) {
			int up;
			int dn;
			int pw;

#if defined(MK_DEVICE_HAS_FASTBOOT_USB)
			/* The menu owns USB after enumeration, so "oem boot"
			 * arrives here, not in the fastboot window. "oem
			 * recovery" has the same handoff: stage0's pre-menu
			 * check cannot see it because enumeration exits the
			 * fastboot window before the command is parsed. */
			if (qcom_usb_boot_requested()) {
				uart_puts_all("[mk] menu: boot requested via USB\r\n");
				return MENU_BOOT_PEACOCK;
			}
			if (qcom_usb_recovery_requested()) {
				uart_puts_all("[mk] menu: recovery requested via USB\r\n");
				return MENU_RECOVERY;
			}
#endif

			up = qcom_key_volup_held();
			dn = qcom_key_voldown_held();
			pw = qcom_key_power_held();

			iter++;
			(void)qcom_keys_raw(&rt, &gp);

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

		/* A live fastboot session cancels the auto-boot countdown.
		 *
		 * Otherwise the menu wanders off and boots while the user is in
		 * the middle of talking to the device -- the timeout is there
		 * for an unattended phone, and a phone answering commands is by
		 * definition not unattended. */
		{
			uint32_t cmds = qcom_usb_cmd_count();

			if (cmds != last_cmds) {
				last_cmds = cmds;
				counting = 0;
				ticks = 0U;
			}
		}

		if (counting) {
			ticks++;
			if (ticks >= timeout_ticks) {
				uart_puts_all("[mk] menu: timeout, default\r\n");
				return MENU_BOOT_PEACOCK;
			}
		}

		/* The diagnostic rows are a development aid, not something the user
		 * needs redrawn every frame: refresh them roughly every eighth
		 * outer pass, and immediately when the selection moves so the
		 * sel= digit stays honest. */
		if (redraw || (iter - last_diag) >= (POLLS_PER_FRAME * 8U)) {
			draw_diag(iter, rt, gp, sel);
			last_diag = iter;
		}
		if (redraw) {
			draw_menu_selection(sel, prev_sel);
			prev_sel = sel;
		}
	}
}
