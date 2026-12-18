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

/* On-screen boot status: blank the panel and show one centered white line.
 * Same behaviour and the same call sites as the MediaTek port, so progress is
 * readable on a phone with no exposed UART. */
void mk_ui_boot_status(const char *msg);

/* Watchdog pet, called from the decompressor and FDT walker on long loops. The
 * MediaTek port had to feed a watchdog LK left armed; ABL disables the APSS
 * watchdog before handoff, so this is a no-op — kept as a real symbol so a
 * board that does arrive with one armed has an obvious place to fix it (the
 * symptom is a spontaneous reset partway through decompressing the kernel). */
void pet_wdt(void);

/* Boot-progress breadcrumbs in IMEM. They survive a reset, so after a failed
 * chainload the next MK boot can report the last stage reached even though the
 * RAM log ring is gone. No-op on SoCs where IMEM is not mapped at this
 * address. */
void mk_boot_mark(uint32_t stage);
void mk_boot_mark_detail(uint32_t value);

/* The DTB pointer ABL handed to stage0, stored for USB console commands that
 * need to dry-run the boot path. */
uint64_t mk_stage0_fdt_ptr(void);

/* Console helpers mk_boot.c uses by these names. */
void uart_puthex64_all(uint64_t v);
void uart_quiesce_for_linux(void);

uint32_t mk_wdt_enabled(void);

/* Set the PMIC restart reason and reset into ABL's fastboot. Shared with the
 * menu's recovery path and exposed over USB ("oem reboot-bootloader") so a
 * test cycle does not need a physical key combination. */
void mk_reboot_to_fastboot(void);

/* Split pieces of the above, exposed for bring-up:
 *  - mk_set_fastboot_reason() writes the reason and returns 1 only if the PMIC
 *    readback matches, without resetting.
 *  - mk_set_fastboot_reason_shift() is the same with an explicit PON encoding,
 *    so GEN1 (shift 2) and GEN2 (shift 1) can both be tried on one device.
 *  - mk_pon_read()/mk_imem_reason() read the state ABL left behind.
 *  - mk_reset_pshold()/mk_reset_psci() are the two reset paths, so they can be
 *    tried independently from fastboot.
 *  - mk_reset_pshold_cfg() programs the PMIC reset type first (MSM8953). */
int mk_set_fastboot_reason(void);
int mk_set_fastboot_reason_shift(unsigned shift, unsigned mask);
int mk_pon_read(uint16_t addr, uint8_t *out);
uint32_t mk_imem_reason(void);
void mk_reset_pshold(void);
void mk_reset_pshold_cfg(uint8_t type);
void mk_reset_psci(void);

/* Boot-partition diagnostics shared between stage0.c and the USB command set. */
int mk_find_boot_partition(uint64_t *out_lba);
void mk_bootinfo_dump(uint64_t boot_lba);

/* Top-level GPT lookup. The recovery region lives outside the nested Peacock
 * table: daisy carves its pseudo region out of boot_a, while ginkgo uses the
 * real recovery partition. */
int mk_find_top_partition(const char *label, uint64_t *out_lba,
                          uint64_t *out_count);

/* Map the recovery region to an absolute LBA and byte size: the profile's
 * pseudo region inside boot_a when configured, otherwise the top-level
 * recovery partition. Returns 0 when neither exists. */
int mk_recovery_region(uint64_t *out_lba, uint64_t *out_size);

/* --- console ring ---------------------------------------------------------
 * Every byte written to the console is also kept here, so a boot with no
 * working UART can still be read back over USB fastboot ("fastboot oem log").
 * The buffer is a ring: once it fills, the oldest bytes are overwritten. */
#define MK_LOG_RING_SIZE 16384U
void mk_log_put(const char *s);
uint32_t mk_log_total(void);
uint32_t mk_log_read(uint32_t off, char *dst, uint32_t max);

#endif /* QCOM_COMPAT_H */
