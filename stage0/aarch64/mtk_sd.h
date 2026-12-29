#ifndef MK_STAGE0_MTK_SD_H
#define MK_STAGE0_MTK_SD_H

#include <stdint.h>

/*
 * MT6789 MSDC1 SD-card support, used by the Galaxy A15 (4G) profile.
 * The card is read-only from the stage0 perspective; all writes and BCB
 * updates stay on the eMMC/legacy storage path.
 */
int mk_stage0_mtk_sd_init(void);
int mk_stage0_mtk_sd_is_initialized(void);
int mk_stage0_mtk_sd_read_sector(uint64_t lba, uint8_t *out512);
uint64_t mk_stage0_mtk_sd_capacity_bytes(void);

#endif /* MK_STAGE0_MTK_SD_H */
