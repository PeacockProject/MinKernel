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

void pet_wdt(void) { }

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
	/* Nothing to quiesce: the GENI TX path here is stateless (one byte per
	 * transfer, no FIFO burst left in flight) and we never reconfigured the
	 * SE, so Linux's own driver finds it exactly as ABL left it. */
}
