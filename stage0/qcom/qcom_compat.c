/* qcom_compat.c — see qcom_compat.h. */

#include "qcom_compat.h"
#include "qcom_fb.h"
#include "qcom_font.h"
#include "qcom_soc.h"
#include "mk_common.h"

/* --- restore hooks -------------------------------------------------------
 * All no-ops, and that is the point: this port reprograms no hardware. It
 * reads eMMC through the controller ABL already configured and never touches
 * I2C, USB, the watchdog or the display. There is therefore nothing to hand
 * back to Linux in a particular state — unlike the MediaTek port, which had to
 * undo its own reprogramming of the msdc host and friends.
 */
void mk_stage0_mtk_i2c_restore_for_linux(void) { }
void mk_stage0_mtk_usb_platform_restore_for_linux(void) { }
void mk_stage0_msdc_restore_for_linux(void) { }
void mk_stage0_msdc_snapshot_lk_state(void) { }
void mk_stage0_wdt_restore_for_linux(void) { }
void mk_stage0_display_restore_for_linux(void) { }
void mk_stage0_log_reset_watchdog_state(const char *tag) { (void)tag; }

/* APSS watchdog. SM6125 uses trinket.dtsi's 0xf017000; MSM8953 uses
 * msm8953-downstream.dtsi's qcom,wdt@b017000. Base from qcom_soc.h.
 *
 * On both devices this is not load-bearing: ABL hands over with the watchdog
 * DISABLED (WDT0_EN reads 0), which was verified on ginkgo hardware. A
 * watchdog bite would reset the SoC rather than freeze it, so it does not
 * explain a USB hang — that is a genuine CPU stall.
 *
 * Offsets from the downstream msm_watchdog_v2 driver:
 *   WDT0_RST 0x04 (write 1 to pet)   WDT0_EN 0x08
 *   WDT0_BARK_TIME 0x10              WDT0_BITE_TIME 0x14
 */
#define APSS_WDT_BASE   QCOM_WDT_BASE
#define WDT0_RST        0x04U
#define WDT0_EN         0x08U

void pet_wdt(void)
{
	*(volatile uint32_t *)(APSS_WDT_BASE + WDT0_RST) = 1U;
	__asm__ volatile("dsb sy" : : : "memory");
}

#if defined(MK_SOC_MSM8953)
/* Unused IMEM word kept clear of the restart reason and ABL's own handoff
 * data. Proved to survive a warm reset and a full ABL boot on daisy. */
#define MK_BOOT_MARK_BASE   0x08600F00UL
#define MK_BOOT_MARK_MAGIC  0x4D4B424FU  /* "MKBO" */

void mk_boot_mark(uint32_t stage)
{
	*(volatile uint32_t *)(uintptr_t)MK_BOOT_MARK_BASE =
		MK_BOOT_MARK_MAGIC;
	*(volatile uint32_t *)(uintptr_t)(MK_BOOT_MARK_BASE + 4U) = stage;
}

void mk_boot_mark_detail(uint32_t value)
{
	*(volatile uint32_t *)(uintptr_t)(MK_BOOT_MARK_BASE + 8U) = value;
}
#else
void mk_boot_mark(uint32_t stage)
{
	(void)stage;
}

void mk_boot_mark_detail(uint32_t value)
{
	(void)value;
}
#endif

uint32_t mk_wdt_enabled(void);

uint32_t mk_wdt_enabled(void)
{
	return *(volatile uint32_t *)(APSS_WDT_BASE + WDT0_EN);
}

/* --- previous-stage cmdline ---------------------------------------------- */
static const char *g_abl_bootargs;

void mk_stage0_qcom_set_abl_bootargs(const char *bootargs)
{
	g_abl_bootargs = bootargs;
}

const char *mk_stage0_mtk_usb_get_lk_bootargs(void)
{
	return g_abl_bootargs;
}

/* --- on-screen status ----------------------------------------------------
 * ABL leaves a framebuffer configured, so boot progress gets a sentence on the
 * panel instead of a coloured band that has to be memorised. This mirrors the
 * MediaTek port: blank the screen, then one white line centered at a scale
 * derived from the panel width (360 logical pixels wide, so 1080-wide panels
 * get 3x text and 720-wide ones 2x).
 */
void mk_ui_boot_status(const char *msg)
{
	uint32_t w;
	uint32_t h;
	uint32_t scale;
	uint32_t len;
	uint32_t text_w;
	uint32_t x;
	uint32_t y;

	if (msg == 0) {
		return;
	}
	uart_puts_all("[mk] ");
	uart_puts_all(msg);
	uart_puts_all("\r\n");

	w = qcom_fb_width();
	h = qcom_fb_height();
	if (w == 0U || h == 0U) {
		return;
	}

	scale = w / 360U;
	if (scale == 0U) {
		scale = 1U;
	}
	len = mk_strlen(msg);
	text_w = len * FONT_W * scale;
	if (text_w > w) {
		/* Far too long for the panel at this scale: fall back to 1x,
		 * and if it still does not fit there is nothing sensible to
		 * draw. */
		scale = 1U;
		text_w = len * FONT_W;
	}
	if (text_w > w) {
		return;
	}

	x = (w - text_w) / 2U;
	y = (h - (FONT_H * scale)) / 2U;

	qcom_fb_clear(0U);
	qcom_fb_text_px(x, y, scale, FB_WHITE, msg);
}

/* --- console ring --------------------------------------------------------- */
static char g_log_ring[MK_LOG_RING_SIZE];
static uint32_t g_log_total;

void mk_log_put(const char *s)
{
	while (s != 0 && *s != '\0') {
		g_log_ring[g_log_total & (MK_LOG_RING_SIZE - 1U)] = *s;
		g_log_total++;
		s++;
	}
}

uint32_t mk_log_total(void)
{
	return g_log_total;
}

uint32_t mk_log_read(uint32_t off, char *dst, uint32_t max)
{
	uint32_t total = g_log_total;
	uint32_t start;
	uint32_t len;
	uint32_t i;

	if (off >= total || dst == 0 || max == 0U) {
		return 0U;
	}
	start = (total > MK_LOG_RING_SIZE) ? (total - MK_LOG_RING_SIZE) : 0U;
	if (off < start) {
		off = start;
	}
	len = total - off;
	if (len > max) {
		len = max;
	}
	for (i = 0U; i < len; i++) {
		dst[i] = g_log_ring[(off + i) & (MK_LOG_RING_SIZE - 1U)];
	}
	return len;
}

/* --- console -------------------------------------------------------------- */
void uart_puthex64_all(uint64_t v)
{
	uart_put_hex64((unsigned long long)v);
}

void uart_quiesce_for_linux(void)
{
	/* One-byte M_CMDs; poll_tx_done waits for each. Nothing left in flight
	 * for Linux's geni serial driver to trip over. */
}
