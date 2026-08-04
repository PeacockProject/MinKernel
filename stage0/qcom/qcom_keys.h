#ifndef QCOM_KEYS_H
#define QCOM_KEYS_H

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
 * All are active-low in hardware; these return 1 when the key is HELD. */

int qcom_key_power_held(void);
int qcom_key_voldown_held(void);
int qcom_key_volup_held(void);

#endif /* QCOM_KEYS_H */
