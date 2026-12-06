#ifndef QCOM_STORAGE_H
#define QCOM_STORAGE_H

#include <stdint.h>

/* The entire storage contract stage0 needs: read one 512-byte sector, or a
 * contiguous run of them. On Qualcomm the run path uses ADMA2 and is an order
 * of magnitude faster than issuing CMD17 per sector; callers that can express
 * a read as a range should use it. mk_ext2.c is written against this and
 * nothing else, which is why the ext2 / FDT / extlinux code ports between SoCs
 * untouched.
 *
 * Returns 1 on success, 0 on failure. */
int mk_stage0_storage_read_sector(uint64_t lba, uint8_t *out512);
int mk_stage0_storage_read_sectors(uint64_t lba, uint8_t *out,
                                   uint32_t sector_count);

/* Write one 512-byte sector, and a contiguous run of them. These use the same
 * polled PIO path as the reader (no DMA descriptors, no cache coherency
 * games) and the controller state ABL handed over. Returns 1 on success. */
int mk_stage0_storage_write_sector(uint64_t lba, const uint8_t *in512);
int mk_stage0_storage_write_sectors(uint64_t lba, const uint8_t *in,
                                    uint32_t sector_count);

/* Flush the eMMC write cache where the card has one. Returns 1 when there is
 * nothing to flush or the flush completed; a failed flush is logged and
 * treated as success because the data blocks themselves are already written. */
int mk_stage0_storage_flush(void);

/* Bring the eMMC host to a state where read_sector works. Safe to call more
 * than once. Returns 1 on success. */
int mk_stage0_storage_init(void);

/* Called by the ext2 reader between sectors on long reads. On MediaTek this
 * kicked the watchdog LK left armed. ABL normally disables the APSS watchdog
 * before handing off, so this is a no-op here — but it is kept as a real hook
 * rather than #define'd away, because if a board DOES arrive with the watchdog
 * armed the symptom is a spontaneous reset partway through loading the kernel,
 * and that is far easier to fix if there is already somewhere obvious to put
 * the pet. */
void mk_stage0_storage_pet_wdt(void);

/* Print clock/present-state/host-control/interrupt-status. */
void mk_stage0_storage_dump(const char *tag);

/* Ask the card its state via CMD13; see the .c for why. */
void mk_stage0_storage_probe_card(void);

/* Clear a stuck CMD/DAT inhibit after a command that never completed. */
void mk_stage0_storage_reset_lines(void);

/* Re-identify the eMMC card after the bootloader handoff. full_reset also
 * soft-resets the whole host controller, not just the CMD/DAT lines. Returns
 * 1 when the card is selected and in transfer state. On SoCs that do not need
 * it this is a no-op returning 0. */
int mk_stage0_storage_reinit(int full_reset);

#endif /* QCOM_STORAGE_H */
