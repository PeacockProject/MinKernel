/* qcom_keys.c — see qcom_keys.h. */

#include "qcom_keys.h"
#include "qcom_spmi.h"

/* PM6125 is at SPMI USID 0 on this board (pm6125.dtsi: reg = <0x0 SPMI_USID>). */
#define PM6125_SID          0x0U

/* pon@800. RT_STS reports the live state of the PON inputs. */
#define PON_BASE            0x0800U
#define PON_RT_STS          (PON_BASE + 0x10U)
#define PON_KPDPWR_N_BIT    (1U << 0)   /* power   */
#define PON_RESIN_N_BIT     (1U << 1)   /* ginkgo: volume down */

/* PMIC GPIO block: gpio N sits at 0xC000 + (N-1)*0x100, and bit 0 of its
 * STATUS1 register is the pin level. ginkgo puts volume-up on gpio 5. */
#define PMIC_GPIO_BASE(n)   (0xC000U + (((uint32_t)(n) - 1U) * 0x100U))
#define PMIC_GPIO_STATUS1   0x08U
#define PMIC_GPIO_LEVEL_BIT (1U << 0)
#define VOLUP_PMIC_GPIO     5U

/* DO NOT TRUST THIS YET — qcom_spmi.c is reading the wrong peripheral (its
 * header explains how we know). The bit map below matches the vendor driver and
 * is believed correct; it simply cannot be verified until the reads land on the
 * PON. Confirm PERPH_SUBTYPE reads 0x01..0x05 first.
 *
 * CALIBRATION NOTE. The first on-device read gave RT_STS=0x02 with nothing
 * pressed, while this code reported POWER held — so the "*_N, asserted low"
 * reading was wrong for this PMIC: these bits are ACTIVE HIGH (1 = pressed),
 * and 0x02 is simply the idle level of another bit in the register.
 *
 * Treating a bit as held only when it is SET also fails safe: an unreachable
 * PMIC reads 0x00 and reports nothing held, instead of the previous behaviour
 * where a failed read looked like every button pressed at once. */
static int pon_bit_held(uint32_t mask)
{
	uint8_t sts = 0U;
	if (!qcom_spmi_read8(PM6125_SID, PON_RT_STS, &sts)) {
		return 0;
	}
	return ((uint32_t)sts & mask) != 0U;
}

/* Raw register values, for calibrating the bit map against real presses. */
int qcom_keys_raw(uint8_t *pon_rt, uint8_t *volup_gpio)
{
	uint8_t a = 0U;
	uint8_t b = 0U;
	int ok = qcom_spmi_read8(PM6125_SID, PON_RT_STS, &a);
	(void)qcom_spmi_read8(PM6125_SID,
		(uint16_t)(PMIC_GPIO_BASE(VOLUP_PMIC_GPIO) + PMIC_GPIO_STATUS1), &b);
	if (pon_rt != 0) { *pon_rt = a; }
	if (volup_gpio != 0) { *volup_gpio = b; }
	return ok;
}

int qcom_key_power_held(void)
{
	return pon_bit_held(PON_KPDPWR_N_BIT);
}

int qcom_key_voldown_held(void)
{
	return pon_bit_held(PON_RESIN_N_BIT);
}

int qcom_key_volup_held(void)
{
	uint8_t sts = 0U;
	uint16_t reg = (uint16_t)(PMIC_GPIO_BASE(VOLUP_PMIC_GPIO) + PMIC_GPIO_STATUS1);

	if (!qcom_spmi_read8(PM6125_SID, reg, &sts)) {
		return 0;
	}
	/* GPIO_ACTIVE_LOW in the DTS: pressed pulls the pin down, so held is a
	 * CLEAR bit here — unlike the PON bits above. Verify against a real
	 * press before trusting it. */
	return ((uint32_t)sts & PMIC_GPIO_LEVEL_BIT) == 0U;
}
