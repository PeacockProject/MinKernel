#ifndef QCOM_KEYS_H
#define QCOM_KEYS_H

#include <stdint.h>

/* Key state, read from the PMIC.
 *
 * Power and volume-down are the cheap ones: both live in PM6125's PON block
 * (pon@800), so one register read gets both — pwrkey is KPDPWR_N and resin is
 * what ginkgo wires volume-down to.
 *
 * Volume-up is NOT in PON. ginkgo routes it to a PMIC GPIO:
 *     key-volume-up { gpios = <&pm6125_gpios 5 GPIO_ACTIVE_LOW>; }
 * so it needs a separate read of that GPIO's status register.
 *
 * Polarity differs between the two: the PON bits read HIGH when pressed, while
 * the PMIC GPIO is active-low (pressed pulls it down). Both return 1 for HELD.
 * A failed PMIC read reports NOT held, so an unreachable PMIC cannot look like
 * every button being pressed at once. */

int qcom_key_power_held(void);
int qcom_key_voldown_held(void);
int qcom_key_volup_held(void);

/* Raw PON_RT_STS + volume-up GPIO status, for calibrating the bit map. */
int qcom_keys_raw(uint8_t *pon_rt, uint8_t *volup_gpio);

#endif /* QCOM_KEYS_H */
