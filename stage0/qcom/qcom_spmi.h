#ifndef QCOM_SPMI_H
#define QCOM_SPMI_H

#include <stdint.h>

/* Minimal SPMI read path to the PMIC, via Qualcomm's PMIC arbiter.
 *
 * Read-only on purpose. Everything stage0 needs from the PMIC is state —
 * which keys are held, later whether a charger is attached — and a bootloader
 * that never writes to the PMIC cannot brown-out the board or leave a rail in
 * a state Linux does not expect.
 *
 * Returns 1 on success. */
int qcom_spmi_init(void);
int qcom_spmi_read8(uint8_t sid, uint16_t addr, uint8_t *out);

/* Report status/data for each candidate observer stride; see the .c. */
void qcom_spmi_probe_stride(uint8_t sid, uint16_t addr);

#endif /* QCOM_SPMI_H */
