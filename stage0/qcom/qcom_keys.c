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

/* The PON status bits are named *_N and are asserted LOW, so a held key reads
 * as a 0 bit. Inverting here keeps the "held" sense in one place. */
static int pon_bit_held(uint32_t mask)
{
	uint8_t sts = 0U;
	if (!qcom_spmi_read8(PM6125_SID, PON_RT_STS, &sts)) {
		return 0;
	}
	return ((uint32_t)sts & mask) == 0U;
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
	/* GPIO_ACTIVE_LOW in the DTS: pressed pulls the pin down. */
	return ((uint32_t)sts & PMIC_GPIO_LEVEL_BIT) == 0U;
}
