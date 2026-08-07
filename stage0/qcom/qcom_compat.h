#ifndef QCOM_COMPAT_H
#define QCOM_COMPAT_H

/* qcom_compat.h — the handful of platform symbols mk_boot.c expects.
 *
 * mk_boot.c is carried over from the MediaTek port essentially verbatim: it
 * holds the extlinux parsing, the kernel/initramfs load and the Linux handoff,
 * which are the parts worth NOT rewriting. Keeping it byte-similar also keeps
 * it diffable against stage0/aarch64 when a bug is found in one of them.
 *
 * The price is a few MediaTek-shaped externs. Rather than edit them out of
 * mk_boot.c (and lose that diffability), they are satisfied here.
 *
 * Most are genuinely no-ops on Qualcomm: MK-on-MediaTek had to hand hardware
 * back to Linux in the state LK left it, because it had reprogrammed the msdc
 * host, the I2C buses and the USB block. This port reprograms none of that — it
 * reuses the controller ABL set up and never touches I2C or USB — so there is
 * nothing to restore.
 */

#include <stdint.h>
#include "qcom_uart.h"

/* --- restore-for-Linux hooks: nothing was reprogrammed, nothing to undo --- */
void mk_stage0_mtk_i2c_restore_for_linux(void);
void mk_stage0_mtk_usb_platform_restore_for_linux(void);
void mk_stage0_msdc_restore_for_linux(void);
void mk_stage0_msdc_snapshot_lk_state(void);
void mk_stage0_wdt_restore_for_linux(void);
void mk_stage0_display_restore_for_linux(void);
void mk_stage0_log_reset_watchdog_state(const char *tag);

/* Previous-stage cmdline. On MediaTek this came from LK over the USB block; on
 * Qualcomm it is ABL's, which arrives in the FDT we are handed — so this is
 * populated from /chosen/bootargs rather than read off hardware.
 * Returns 0 when unavailable. */
const char *mk_stage0_mtk_usb_get_lk_bootargs(void);
void mk_stage0_qcom_set_abl_bootargs(const char *bootargs);

/* On-screen boot status. No display driver here (ABL leaves a framebuffer up,
 * but painting it is future work), so this is a no-op that keeps the call sites
 * intact. */
void mk_ui_boot_status(const char *msg);

/* Watchdog pet, called from the decompressor and FDT walker on long loops. The
 * MediaTek port had to feed a watchdog LK left armed; ABL disables the APSS
 * watchdog before handoff, so this is a no-op — kept as a real symbol so a
 * board that does arrive with one armed has an obvious place to fix it (the
 * symptom is a spontaneous reset partway through decompressing the kernel). */
void pet_wdt(void);

/* Console helpers mk_boot.c uses by these names. */
void uart_puthex64_all(uint64_t v);
void uart_quiesce_for_linux(void);

#endif /* QCOM_COMPAT_H */
uint32_t mk_wdt_enabled(void);
