/* qcom_keys.c — see qcom_keys.h.
 *
 * Power and volume-down come from the PMIC's PON block on both boards. The
 * volume-up pin is board-specific: ginkgo wires it to a PMIC GPIO, daisy wires
 * it straight to TLMM GPIO85 (active low), so the sources differ per SoC.
 */

#include "qcom_keys.h"
#include "qcom_soc.h"
#include "qcom_spmi.h"

/* PMIC SID 0 on both boards (pm6125.dtsi / pm8953.dtsi: reg = <0 SPMI_USID>). */
#define PMIC_SID            QCOM_PON_SID

/* pon@800. RT_STS reports the live state of the PON inputs. The register
 * layout and bit assignment are the same on PM6125 (GEN2) and PM8953 (GEN1,
 * "qcom,pm8916-pon"); only the restart-reason encoding differs. */
#define PON_BASE            QCOM_PON_BASE
#define PON_RT_STS          (PON_BASE + 0x10U)
#define PON_KPDPWR_N_BIT    (1U << 0)   /* power   */
#define PON_RESIN_N_BIT     (1U << 1)   /* volume down */

#if QCOM_VOLUP_IS_TLMM

/* MSM8953 TLMM: ctl register per pin, +0x4 is the pin state. GPIO85 is wired
 * to volume-up with GPIO_ACTIVE_LOW, so pressed reads as a CLEAR bit. No
 * configuration is written here — the pin is an input and ABL already left it
 * with the pull-up the board needs. */
#define TLMM_GPIO_CTL(n)    (QCOM_TLMM_BASE + (0x1000UL * (uint32_t)(n)))
#define TLMM_GPIO_IO(n)     (TLMM_GPIO_CTL(n) + 0x4UL)
#define TLMM_IO_IN_BIT      0U
#define VOLUP_TLMM_GPIO     QCOM_VOLUP_TLMM_GPIO

static inline uint32_t mmio_r32(unsigned long a)
{
	return *(volatile uint32_t *)a;
}

#else

/* PMIC GPIO block: gpio N sits at 0xC000 + (N-1)*0x100, and bit 0 of its
 * STATUS1 register is the pin level. ginkgo puts volume-up on gpio 5. */
#define PMIC_GPIO_BASE(n)   (0xC000U + (((uint32_t)(n) - 1U) * 0x100U))
#define PMIC_GPIO_STATUS1   0x08U
#define PMIC_GPIO_LEVEL_BIT (1U << 0)
#define VOLUP_PMIC_GPIO     5U

#endif

/* VERIFIED ON HARDWARE by a paired test — idle vs volume-down held:
 *     PON_SUBTYPE  0x04   0x04     (0x04 = PON_GEN2_PRIMARY, in range 0x01-0x05)
 *     RT_STS       0x00   0x02     (bit 1 = RESIN = volume down)
 *     held         none   VOL_DOWN
 *
 * CALIBRATION NOTE. The first on-device read gave RT_STS=0x02 with nothing
 * pressed, while this code reported POWER held — so the "*_N, asserted low"
 * reading was wrong: these bits are ACTIVE HIGH (1 = pressed), matching the
 * vendor driver (qpnp-power-on.c: key_status = pon_rt_sts & pon_rt_bit). The
 * earlier steady 0x02 at idle was not polarity at all — it was a shifted
 * channel map pointing at an unrelated peripheral.
 *
 * Treating a bit as held only when it is SET also fails safe: an unreachable
 * PMIC reads 0x00 and reports nothing held, instead of the previous behaviour
 * where a failed read looked like every button pressed at once. */
static int pon_bit_held(uint32_t mask)
{
	uint8_t sts = 0U;
	if (!qcom_spmi_read8(PMIC_SID, PON_RT_STS, &sts)) {
		return 0;
	}
	return ((uint32_t)sts & mask) != 0U;
}

/* Raw register values, for calibrating the key map against real presses. */
int qcom_keys_raw(uint8_t *pon_rt, uint8_t *volup_gpio)
{
	uint8_t a = 0U;
	uint8_t b = 0U;
	int ok = qcom_spmi_read8(PMIC_SID, PON_RT_STS, &a);

#if QCOM_VOLUP_IS_TLMM
	b = (uint8_t)(mmio_r32(TLMM_GPIO_IO(VOLUP_TLMM_GPIO)) & 0xFFU);
#else
	(void)qcom_spmi_read8(PMIC_SID,
		(uint16_t)(PMIC_GPIO_BASE(VOLUP_PMIC_GPIO) + PMIC_GPIO_STATUS1), &b);
#endif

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
#if QCOM_VOLUP_IS_TLMM
	return ((mmio_r32(TLMM_GPIO_IO(VOLUP_TLMM_GPIO)) & (1U << TLMM_IO_IN_BIT)) == 0U);
#else
	uint8_t sts = 0U;
	uint16_t reg = (uint16_t)(PMIC_GPIO_BASE(VOLUP_PMIC_GPIO) + PMIC_GPIO_STATUS1);

	if (!qcom_spmi_read8(PMIC_SID, reg, &sts)) {
		return 0;
	}
	/* GPIO_ACTIVE_LOW in the DTS: pressed pulls the pin down, so held is a
	 * CLEAR bit here — unlike the PON bits above. */
	return ((uint32_t)sts & PMIC_GPIO_LEVEL_BIT) == 0U;
#endif
}
