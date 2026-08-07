/* qcom_compat.c — see qcom_compat.h. */

#include "qcom_compat.h"
#include "qcom_fb.h"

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

/* APSS watchdog, trinket.dtsi:1239 — reg = <0xf017000 0x1000>, bark 11000 ms.
 *
 * This was an empty stub. It is implemented now for correctness, but note that
 * on THIS device it is not load-bearing: ABL hands over with the watchdog
 * DISABLED (WDT0_EN reads 0), which was verified on hardware. A watchdog bite
 * would reset the SoC rather than freeze it, so it does not explain the USB
 * hang — that remains a genuine CPU stall.
 *
 * Offsets from the downstream msm_watchdog_v2 driver:
 *   WDT0_RST 0x04 (write 1 to pet)   WDT0_EN 0x08
 *   WDT0_BARK_TIME 0x10              WDT0_BITE_TIME 0x14
 */
#define APSS_WDT_BASE   0x0F017000UL
#define WDT0_RST        0x04U
#define WDT0_EN         0x08U

void pet_wdt(void)
{
	*(volatile uint32_t *)(APSS_WDT_BASE + WDT0_RST) = 1U;
	__asm__ volatile("dsb sy" : : : "memory");
}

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
 * ABL leaves a framebuffer configured, so painting boot status is possible and
 * is the obvious next debugging channel on a phone with no exposed UART. Until
 * then this keeps the call sites intact rather than deleting them.
 */
void mk_ui_boot_status(const char *msg)
{
	if (msg == 0) {
		return;
	}
	uart_puts_all("[mk] ");
	uart_puts_all(msg);
	uart_puts_all("\r\n");
	/* mk_boot.c already calls this at every stage, so painting here gives
	 * progress reporting through the whole boot for free. */
	qcom_fb_band(FB_CYAN);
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
