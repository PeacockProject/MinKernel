#include <stdint.h>
#include "mk_common.h"
#include "mk_pmic.h"
#include "mtk_gpio.h"
#include "mtk_sd.h"

/*
 * MT6789 MSDC1 (SD card) bring-up.
 *
 * Hardware values below are derived from the Samsung A15 kernel source:
 *   - mtk-mmc.c / mtk-mmc.h: MT6789 MSDC host init and clock divider fields
 *   - pinctrl-mt6789.c:       GPIO71-76 field locations and bias/drive fields
 *   - clk-mt6789.c / -bus.c:  MSDC30_1_SEL mux and IFRAO gate registers
 *   - mt6358-regulator.c:     MT6366 VMC/VMCH enable and selector registers
 *   - mtk-pmic-wrap.c:        MT6789 ARB PWRAP command protocol
 *
 * There is no physical A15 available for validation.  The driver deliberately
 * uses the known 26 MHz clock parent and default-speed SD timing instead of
 * UHS/tuning paths that could not be verified.
 */

#define MTK_MSDC1_BASE 0x11240000ULL
#define MTK_MSDC1_TOP_BASE 0x11ef0000ULL
#define MTK_GPIO_BASE 0x10005000ULL
#define MTK_IOCFG_RT_BASE 0x11ea0000ULL
#define MTK_TOPCKGEN_BASE 0x10000000ULL
#define MTK_INFRA_AO_BASE 0x10001000ULL

#define MSDC_CFG 0x00U
#define MSDC_IOCON 0x04U
#define MSDC_PS 0x08U
#define MSDC_INT 0x0cU
#define MSDC_INTEN 0x10U
#define MSDC_FIFOCS 0x14U
#define MSDC_TXDATA 0x18U
#define MSDC_RXDATA 0x1cU
#define SDC_CFG 0x30U
#define SDC_CMD 0x34U
#define SDC_ARG 0x38U
#define SDC_STS 0x3cU
#define SDC_RESP0 0x40U
#define SDC_RESP1 0x44U
#define SDC_RESP2 0x48U
#define SDC_RESP3 0x4cU
#define SDC_BLK_NUM 0x50U
#define SDC_ADV_CFG0 0x64U
#define MSDC_PATCH_BIT 0xb0U
#define MSDC_PATCH_BIT1 0xb4U
#define MSDC_PATCH_BIT2 0xb8U
#define EMMC50_CFG0 0x208U
#define SDC_FIFO_CFG 0x228U

#define EMMC_TOP_CONTROL 0x00U
#define EMMC_TOP_CMD 0x04U

#define MSDC_CFG_MODE (1U << 0)
#define MSDC_CFG_RST (1U << 2)
#define MSDC_CFG_PIO (1U << 3)
#define MSDC_CFG_CKSTB (1U << 7)
#define MSDC_CFG_CKDIV_EXTRA (0xfffU << 8)
#define MSDC_CFG_CKMOD_EXTRA (0x3U << 20)
#define MSDC_CFG_HS400_CK_MODE_EXTRA (1U << 22)

#define MSDC_PS_CDEN (1U << 0)
#define MSDC_INT_CMDRDY (1U << 8)
#define MSDC_INT_CMDTMO (1U << 9)
#define MSDC_INT_RSPCRCERR (1U << 10)
#define MSDC_INT_XFER_COMPL (1U << 12)
#define MSDC_INT_DATTMO (1U << 14)
#define MSDC_INT_DATCRCERR (1U << 15)
#define MSDC_INT_CMD_MASK (MSDC_INT_CMDRDY | MSDC_INT_CMDTMO | MSDC_INT_RSPCRCERR)
#define MSDC_INT_DATA_MASK (MSDC_INT_XFER_COMPL | MSDC_INT_DATTMO | MSDC_INT_DATCRCERR)

#define MSDC_FIFOCS_RXCNT_MASK 0xffU
#define MSDC_FIFOCS_TXCNT_MASK (0xffU << 16)
#define MSDC_FIFOCS_CLR (1U << 31)

#define SDC_STS_SDCBUSY (1U << 0)
#define SDC_STS_CMDBUSY (1U << 1)

#define SDC_CFG_INSWKUP (1U << 1)
#define SDC_CFG_BUSWIDTH_MASK (0x3U << 16)
#define SDC_CFG_BUSWIDTH_1BIT (0x0U << 16)
#define SDC_CFG_BUSWIDTH_4BIT (0x1U << 16)
#define SDC_CFG_SDIO (1U << 19)
#define SDC_CFG_SDIOIDE (1U << 20)
#define SDC_CFG_DTOC (0xffU << 24)

#define MSDC_PATCH_BIT_CKGEN_MSDC_DLY_SEL (0x1fU << 10)
#define MSDC_PATCH_BIT1_STOP_DLY (0xfU << 8)
#define MSDC_PATCH_BIT2_CFGRESP (1U << 15)
#define MSDC_PATCH_BIT2_CFGCRCSTS (1U << 28)
#define MSDC_PB2_SUPPORT_64G (1U << 1)
#define MSDC_PB2_RESPWAIT (0x3U << 2)
#define MSDC_PB2_RESPSTSENSEL (0x7U << 16)
#define MSDC_PB2_CRCSTSENSEL (0x7U << 29)

#define EMMC50_CFG_CFCSTS_SEL (1U << 4)
#define SDC_FIFO_CFG_WRVALIDSEL (1U << 24)
#define SDC_FIFO_CFG_RDVALIDSEL (1U << 25)

#define SDC_DAT1_IRQ_TRIGGER (1U << 19)

#define PAD_DAT_RD_RXDLY_SEL (1U << 13)
#define DATA_K_VALUE_SEL (1U << 14)
#define SDC_RX_ENH_EN (1U << 15)
#define PAD_CMD_RD_RXDLY_SEL (1U << 11)

#define TOP_CLK_CFG_7 0x0080U
#define TOP_CLK_CFG_7_SET 0x0084U
#define TOP_CLK_CFG_7_CLR 0x0088U
#define TOP_CLK_CFG_UPDATE 0x0004U
#define TOP_MSDC30_1_SHIFT 29U
#define TOP_MSDC30_1_PARENT_26M 0U
#define TOP_MSDC30_1_PDN_BIT 15U

#define IFRAO_MSDC1_BIT 4U
#define IFRAO_MSDC1_SRC_BIT 16U
#define IFRAO1_SET 0x0088U
#define IFRAO1_CLR 0x008cU
#define IFRAO1_STA 0x0094U

#define MMC_RSP_NONE 0U
#define MMC_RSP_R1 1U
#define MMC_RSP_R2 2U
#define MMC_RSP_R3 3U
#define MMC_RSP_R1B 7U

#define MMC_RAWCMD_NODATA(opcode, resp) (((opcode) & 0x3fU) | (((resp) & 0x7U) << 7))
#define MMC_RAWCMD_READ(opcode, resp, blklen) \
	(((opcode) & 0x3fU) | (((resp) & 0x7U) << 7) | (((blklen) & 0xfffU) << 16) | (1U << 11))

#define SD_CMD0_GO_IDLE 0U
#define SD_CMD2_ALL_SEND_CID 2U
#define SD_CMD3_SEND_RELATIVE_ADDR 3U
#define SD_CMD6_SWITCH_FUNC 6U
#define SD_CMD7_SELECT_CARD 7U
#define SD_CMD8_IF_COND 8U
#define SD_CMD9_SEND_CSD 9U
#define SD_CMD16_SET_BLOCKLEN 16U
#define SD_CMD17_READ_SINGLE_BLOCK 17U
#define SD_CMD55_APP_CMD 55U
#define SD_ACMD6_SET_BUS_WIDTH 6U
#define SD_ACMD41_SD_SEND_OP_COND 41U

#define SD_OCR_CCS (1U << 30)
#define SD_OCR_BUSY (1U << 31)
#define SD_OCR_ARG_3V3 0x00ff8000U
#define SD_OCR_ARG_3V3_HCS (0x40000000U | SD_OCR_ARG_3V3)
#define SD_IF_COND_VHS_3V3 0x100U
#define SD_IF_COND_CHECK 0x1aaU

/* MT6366 / MT6358 register layout. */
#define MT6366_LDO_VMC_CON0 0x1cc4U
#define MT6366_VMC_ANA_CON0 0x1e4cU
#define MT6366_LDO_VMCH_CON0 0x1cd8U
#define MT6366_VMCH_ANA_CON0 0x1e48U
#define MT6366_LDO_VMCH_EINT 0x1d70U

#define MT6366_VMC_VSEL_MASK 0x0fffU
#define MT6366_VMC_3V0 0x0b00U
#define MT6366_VMCH_VSEL_MASK 0x0700U
#define MT6366_VMCH_3V0 (3U << 8)
#define MT6366_VMCH_EINT_EN (1U << 0)
#define MT6366_VMCH_EINT_POL (1U << 2)

static int g_sd_initialized;
static int g_sd_high_capacity;
static uint64_t g_sd_capacity_bytes;

static void pin_field_set(uint64_t addr, uint32_t shift, uint32_t width, uint32_t value)
{
	uint32_t field_mask = (((1U << width) - 1U) << shift);
	uint32_t reg = mmio_read32(addr);

	reg &= ~field_mask;
	reg |= (value << shift) & field_mask;
	mmio_write32(addr, reg);
}

static int sd_pmic_update16(uint32_t adr, uint16_t mask, uint16_t value)
{
	uint16_t reg = 0U;

	if (mk_pmic_pwrap_read16(adr, &reg) != 0) {
		return -1;
	}
	reg &= (uint16_t) ~mask;
	reg |= (uint16_t) (value & mask);
	return mk_pmic_pwrap_write16(adr, reg);
}

static int sd_power_on(void)
{
	int rc = 0;
	uint16_t vmc_con0 = 0U;
	uint16_t vmch_eint = 0U;

	uart_puts_all("[mk] sd: mt6366 power vmc/vmch 3.0V\r\n");

	/*
	 * Power VMMC (VMCH, the card core rail) before VQMMC (VMC).  The A15
	 * uses vmch_eint_low, so the EINT polarity bit is cleared.  The vendor
	 * driver enables VMCH_CON0 before the EINT enable; do the same.
	 */
	rc |= sd_pmic_update16(MT6366_VMCH_ANA_CON0, MT6366_VMCH_VSEL_MASK,
			       MT6366_VMCH_3V0);
	rc |= sd_pmic_update16(MT6366_LDO_VMCH_EINT, MT6366_VMCH_EINT_POL, 0U);
	rc |= sd_pmic_update16(MT6366_LDO_VMCH_CON0, 0x0001U, 0x0001U);
	rc |= sd_pmic_update16(MT6366_LDO_VMCH_EINT, MT6366_VMCH_EINT_EN,
			       MT6366_VMCH_EINT_EN);
	mk_stage0_mtk_delay_us(200U);

	rc |= sd_pmic_update16(MT6366_VMC_ANA_CON0, MT6366_VMC_VSEL_MASK,
			       MT6366_VMC_3V0);
	rc |= sd_pmic_update16(MT6366_LDO_VMC_CON0, 0x0001U, 0x0001U);
	mk_stage0_mtk_delay_us(200U);

	if (rc != 0) {
		uart_puts_all("[mk] sd: power PMIC write failed\r\n");
		return 0;
	}
	(void) mk_pmic_pwrap_read16(MT6366_LDO_VMC_CON0, &vmc_con0);
	(void) mk_pmic_pwrap_read16(MT6366_LDO_VMCH_EINT, &vmch_eint);
	mk_stage0_mtk_delay_ms(2U);
	uart_puts_all("[mk] sd: power sequence complete vmc_con0=0x");
	uart_puthex64_all((uint64_t) vmc_con0);
	uart_puts_all(" vmch_eint=0x");
	uart_puthex64_all((uint64_t) vmch_eint);
	uart_puts_all("\r\n");
	return 1;
}

static void sd_pinctrl_config(void)
{
	uint32_t i;

	/* Pin 71 (clock) is the top nibble of the 64..71 mode word. */
	pin_field_set(MTK_GPIO_BASE + 0x0380U, 28U, 4U, 1U);
	/* Pins 72..76 (CMD and DAT0..3) are in the 72..79 mode word. */
	for (i = 0U; i < 5U; i++) {
		pin_field_set(MTK_GPIO_BASE + 0x0390U, i * 4U, 4U, 1U);
	}

	/* CMD/DAT input enable (IER bits 2..6 of IOCFG_RT IES). */
	pin_field_set(MTK_IOCFG_RT_BASE + 0x0080U, 2U, 5U, 0x1fU);

	/*
	 * Bias: CMD/DAT pull-up (bias-pull-up = 0x65 = R1R0_01), clock
	 * pull-down (bias-pull-down = 0x66 = R1R0_10).  The MTK PUPD bit is
	 * 1 for pull-down and 0 for pull-up.
	 */
	pin_field_set(MTK_IOCFG_RT_BASE + 0x00b0U, 0U, 6U, 0x01U);
	pin_field_set(MTK_IOCFG_RT_BASE + 0x00e0U, 0U, 6U, 0x3eU);
	pin_field_set(MTK_IOCFG_RT_BASE + 0x00f0U, 0U, 6U, 0x01U);

	/* Drive strength 3 (FLAG_DRIVE_SET_RAW) for pins 71..76. */
	for (i = 0U; i < 6U; i++) {
		pin_field_set(MTK_IOCFG_RT_BASE + 0x0030U, 9U + (i * 3U), 3U, 3U);
	}

	/* GPIO7 is the active-low card detect (DT cd-gpios, no pinctrl node). */
	pin_field_set(MTK_GPIO_BASE + 0x0300U, 28U, 4U, 0U); /* GPIO function */
	pin_field_set(MTK_GPIO_BASE + 0x0000U, 7U, 1U, 0U);  /* input */
	pin_field_set(MTK_IOCFG_RT_BASE + 0x0070U, 30U, 1U, 1U); /* IES */
	pin_field_set(MTK_IOCFG_RT_BASE + 0x0140U, 25U, 1U, 1U); /* SMT */
	pin_field_set(MTK_IOCFG_RT_BASE + 0x00c0U, 30U, 1U, 1U); /* PU */
	pin_field_set(MTK_IOCFG_RT_BASE + 0x0090U, 30U, 1U, 0U); /* PD */
}

static void sd_clock_enable(void)
{
	/* Ungate both the MSDC1 bus clock and its source clock. */
	mmio_write32(MTK_INFRA_AO_BASE + IFRAO1_SET,
		     (1U << IFRAO_MSDC1_BIT) | (1U << IFRAO_MSDC1_SRC_BIT));

	/*
	 * Select parent 0 (tck_26m_mx9_ck, 26 MHz), then ungate the mux.
	 * The MT6789 top mux is a MUX_GATE_CLR_SET_UPD block; its pdN bit is
	 * bit 15 and the update trigger is bit 29 of CLK_CFG_UPDATE.
	 */
	mmio_write32(MTK_TOPCKGEN_BASE + TOP_CLK_CFG_7_CLR,
		     (1U << TOP_MSDC30_1_PDN_BIT) | (0x7U << 8));
	mmio_write32(MTK_TOPCKGEN_BASE + TOP_CLK_CFG_7_SET,
		     (TOP_MSDC30_1_PARENT_26M << 8));
	mmio_write32(MTK_TOPCKGEN_BASE + TOP_CLK_CFG_UPDATE,
		     (1U << TOP_MSDC30_1_SHIFT));
	(void) mmio_read32(MTK_INFRA_AO_BASE + IFRAO1_STA);
}

static int sd_wait_clear(uint64_t addr, uint32_t mask, uint32_t max_polls)
{
	uint32_t i;

	for (i = 0U; i < max_polls; i++) {
		if ((mmio_read32(addr) & mask) == 0U) {
			return 1;
		}
		if ((i & 0x3fffU) == 0U) {
			pet_wdt();
		}
	}
	return 0;
}

static int sd_wait_set(uint64_t addr, uint32_t mask, uint32_t max_polls)
{
	uint32_t i;

	for (i = 0U; i < max_polls; i++) {
		if ((mmio_read32(addr) & mask) != 0U) {
			return 1;
		}
		if ((i & 0x3fffU) == 0U) {
			pet_wdt();
		}
	}
	return 0;
}

static int sd_host_reset(void)
{
	uint64_t base = MTK_MSDC1_BASE;
	uint32_t cfg = mmio_read32(base + MSDC_CFG);

	mmio_write32(base + MSDC_CFG, cfg | MSDC_CFG_RST);
	if (!sd_wait_clear(base + MSDC_CFG, MSDC_CFG_RST, 200000U)) {
		return 0;
	}
	mmio_write32(base + MSDC_INT, 0xffffffffU);
	mmio_write32(base + MSDC_FIFOCS, MSDC_FIFOCS_CLR);
	return sd_wait_clear(base + MSDC_FIFOCS, MSDC_FIFOCS_CLR, 200000U);
}

static void sd_host_init(void)
{
	uint64_t base = MTK_MSDC1_BASE;
	uint64_t top = MTK_MSDC1_TOP_BASE;
	uint32_t cfg;

	cfg = mmio_read32(base + MSDC_CFG);
	mmio_write32(base + MSDC_CFG, cfg | MSDC_CFG_MODE);
	(void) sd_host_reset();

	mmio_write32(base + MSDC_INTEN, 0U);
	mmio_write32(base + MSDC_INT, 0xffffffffU);

	/* No internal card detect: the A15 DTS uses GPIO7. */
	mmio_write32(base + MSDC_PS, mmio_read32(base + MSDC_PS) & ~MSDC_PS_CDEN);

	/* MT6789 host tuning/patch defaults from mtk-mmc.c msdc_init_hw(). */
	mmio_write32(top + EMMC_TOP_CONTROL, 0U);
	mmio_write32(top + EMMC_TOP_CMD, 0U);
	mmio_write32(base + MSDC_IOCON, 0U);
	mmio_write32(base + MSDC_PATCH_BIT, 0x403c0046U);
	pin_field_set(base + MSDC_PATCH_BIT, 10U, 5U, 1U);

	mmio_write32(base + MSDC_PATCH_BIT1, 0xffff4089U);
	pin_field_set(base + MSDC_PATCH_BIT1, 8U, 4U, 3U);
	mmio_write32(base + MSDC_PATCH_BIT1,
		     mmio_read32(base + MSDC_PATCH_BIT1) & ~(1U << 7));

	mmio_write32(base + EMMC50_CFG0,
		     mmio_read32(base + EMMC50_CFG0) | EMMC50_CFG_CFCSTS_SEL);
	mmio_write32(base + SDC_FIFO_CFG,
		     mmio_read32(base + SDC_FIFO_CFG) &
		     ~(SDC_FIFO_CFG_WRVALIDSEL | SDC_FIFO_CFG_RDVALIDSEL));

	mmio_write32(base + MSDC_PATCH_BIT2,
		     MSDC_PATCH_BIT2_CFGCRCSTS | (2U << 29) |
		     (2U << 16) | (3U << 2) | MSDC_PB2_SUPPORT_64G);
	mmio_write32(base + MSDC_PATCH_BIT2,
		     mmio_read32(base + MSDC_PATCH_BIT2) & ~MSDC_PATCH_BIT2_CFGRESP);

	/* Enhance RX and use data tuning, as selected by mt6789_compat. */
	mmio_write32(top + EMMC_TOP_CONTROL,
		     (mmio_read32(top + EMMC_TOP_CONTROL) | SDC_RX_ENH_EN |
		      PAD_DAT_RD_RXDLY_SEL) & ~DATA_K_VALUE_SEL);
	mmio_write32(top + EMMC_TOP_CMD,
		     mmio_read32(top + EMMC_TOP_CMD) | PAD_CMD_RD_RXDLY_SEL);

	/* Enable SDIO mode in the host, but leave SDIO interrupts disabled. */
	mmio_write32(base + SDC_CFG,
		     (mmio_read32(base + SDC_CFG) & ~SDC_CFG_BUSWIDTH_MASK) |
		     SDC_CFG_BUSWIDTH_1BIT | SDC_CFG_SDIO);
	mmio_write32(base + SDC_CFG,
		     mmio_read32(base + SDC_CFG) & ~(SDC_CFG_SDIOIDE |
						      SDC_CFG_INSWKUP));
	mmio_write32(base + SDC_CFG,
		     (mmio_read32(base + SDC_CFG) & ~SDC_CFG_DTOC) |
		     (3U << 24));
	mmio_write32(base + SDC_ADV_CFG0,
		     mmio_read32(base + SDC_ADV_CFG0) | SDC_DAT1_IRQ_TRIGGER);
}

static int sd_set_clock(uint32_t mode, uint32_t div)
{
	uint64_t base = MTK_MSDC1_BASE;
	uint32_t cfg;
	uint32_t i;

	cfg = mmio_read32(base + MSDC_CFG);
	cfg &= ~(MSDC_CFG_CKDIV_EXTRA | MSDC_CFG_CKMOD_EXTRA |
		 MSDC_CFG_HS400_CK_MODE_EXTRA);
	cfg |= (div << 8) | (mode << 20);
	mmio_write32(base + MSDC_CFG, cfg);

	for (i = 0U; i < 200000U; i++) {
		if ((mmio_read32(base + MSDC_CFG) & MSDC_CFG_CKSTB) != 0U) {
			return 1;
		}
		if ((i & 0x3fffU) == 0U) {
			pet_wdt();
		}
	}
	uart_puts_all("[mk] sd: clock did not stabilize\r\n");
	return 0;
}

static void sd_set_bus_width(uint32_t width_field)
{
	uint64_t base = MTK_MSDC1_BASE;
	uint32_t cfg = mmio_read32(base + SDC_CFG);

	cfg &= ~SDC_CFG_BUSWIDTH_MASK;
	cfg |= width_field;
	mmio_write32(base + SDC_CFG, cfg);
}

static int sd_send_cmd(uint32_t opcode, uint32_t arg, uint32_t resp_type,
		       uint32_t *resp)
{
	uint64_t base = MTK_MSDC1_BASE;
	uint32_t rawcmd;

	if (!sd_wait_clear(base + SDC_STS, SDC_STS_SDCBUSY | SDC_STS_CMDBUSY,
			   200000U)) {
		return 0;
	}

	mmio_write32(base + MSDC_INT, 0xffffffffU);
	mmio_write32(base + MSDC_FIFOCS, MSDC_FIFOCS_CLR);
	if (!sd_wait_clear(base + MSDC_FIFOCS, MSDC_FIFOCS_CLR, 200000U)) {
		return 0;
	}
	mmio_write32(base + MSDC_CFG, mmio_read32(base + MSDC_CFG) | MSDC_CFG_PIO);
	mmio_write32(base + SDC_BLK_NUM, 0U);
	mmio_write32(base + SDC_ARG, arg);

	rawcmd = MMC_RAWCMD_NODATA(opcode, resp_type);
	mmio_write32(base + SDC_CMD, rawcmd);

	if (!sd_wait_set(base + MSDC_INT, MSDC_INT_CMD_MASK, 400000U)) {
		uart_puts_all("[mk] sd: cmd timeout op=0x");
		uart_puthex64_all((uint64_t) opcode);
		uart_puts_all("\r\n");
		mmio_write32(base + MSDC_INT, MSDC_INT_CMD_MASK);
		return 0;
	}
	if (resp_type != MMC_RSP_NONE) {
		uint32_t status = mmio_read32(base + MSDC_INT);
		if ((status & (MSDC_INT_CMDTMO | MSDC_INT_RSPCRCERR)) != 0U) {
			uart_puts_all("[mk] sd: cmd error op=0x");
			uart_puthex64_all((uint64_t) opcode);
			uart_puts_all(" int=0x");
			uart_puthex64_all((uint64_t) status);
			uart_puts_all("\r\n");
			mmio_write32(base + MSDC_INT, MSDC_INT_CMD_MASK);
			return 0;
		}
	}

	if (resp != 0) {
		if (resp_type == MMC_RSP_R2) {
			resp[0] = mmio_read32(base + SDC_RESP3);
			resp[1] = mmio_read32(base + SDC_RESP2);
			resp[2] = mmio_read32(base + SDC_RESP1);
			resp[3] = mmio_read32(base + SDC_RESP0);
		} else {
			resp[0] = mmio_read32(base + SDC_RESP0);
		}
	}
	mmio_write32(base + MSDC_INT, MSDC_INT_CMD_MASK);

	if (resp_type == MMC_RSP_R1B &&
	    !sd_wait_clear(base + SDC_STS, SDC_STS_SDCBUSY | SDC_STS_CMDBUSY,
			   400000U)) {
		return 0;
	}
	return 1;
}

static int sd_parse_csd(const uint32_t csd[4])
{
	uint32_t csd_structure = (csd[0] >> 30) & 0x3U;
	uint32_t c_size;
	uint32_t c_size_mult;
	uint32_t read_bl_len;
	uint64_t blocks;

	if (csd_structure == 0U) {
		/* CSD version 1.0 (standard capacity). */
		c_size = ((csd[1] & 0x3ffU) << 2) | (csd[2] >> 30);
		c_size_mult = (csd[2] >> 15) & 0x7U;
		read_bl_len = (csd[1] >> 16) & 0xfU;
		if (read_bl_len > 11U) {
			return 0;
		}
		g_sd_capacity_bytes =
			(uint64_t) (c_size + 1U) *
			(1ULL << (c_size_mult + 2U)) *
			(1ULL << read_bl_len);
		return g_sd_capacity_bytes != 0U;
	}
	if (csd_structure == 1U) {
		/* CSD version 2.0 (SDHC/SDXC). */
		c_size = ((csd[1] & 0x3fU) << 16) | (csd[2] >> 16);
		blocks = (uint64_t) (c_size + 1U) * 1024ULL;
		g_sd_capacity_bytes = blocks * 512ULL;
		return g_sd_capacity_bytes != 0U;
	}
	uart_puts_all("[mk] sd: unsupported CSD structure\r\n");
	return 0;
}

static int sd_init_card(void)
{
	uint32_t resp[4];
	uint32_t ocr = 0U;
	uint32_t arg;
	uint32_t rca = 0U;
	uint32_t i;
	uint32_t consecutive_failures = 0U;
	int cmd8_ok = 0;

	uart_puts_all("[mk] sd: card init begin\r\n");

	/* CMD0: no response.  Some controllers report CMDTMO; that is normal. */
	if (!sd_send_cmd(SD_CMD0_GO_IDLE, 0U, MMC_RSP_NONE, 0)) {
		uart_puts_all("[mk] sd: CMD0 failed\r\n");
		return 0;
	}
	mk_stage0_mtk_delay_ms(2U);

	/* CMD8: verify 2.7-3.6V and the check pattern. */
	if (sd_send_cmd(SD_CMD8_IF_COND, SD_IF_COND_VHS_3V3 | SD_IF_COND_CHECK,
			MMC_RSP_R1, resp)) {
		if ((resp[0] & 0xfffU) != SD_IF_COND_CHECK) {
			uart_puts_all("[mk] sd: CMD8 check mismatch\r\n");
			return 0;
		}
		cmd8_ok = 1;
	} else {
		uart_puts_all("[mk] sd: CMD8 no response, trying v1 init\r\n");
	}

	arg = cmd8_ok ? SD_OCR_ARG_3V3_HCS : SD_OCR_ARG_3V3;
	for (i = 0U; i < 1000U; i++) {
		if (!sd_send_cmd(SD_CMD55_APP_CMD, 0U, MMC_RSP_R1, 0) ||
		    !sd_send_cmd(SD_ACMD41_SD_SEND_OP_COND, arg, MMC_RSP_R3, resp)) {
			consecutive_failures++;
			if (consecutive_failures >= 5U) {
				uart_puts_all("[mk] sd: ACMD41 no card response\r\n");
				return 0;
			}
			mk_stage0_mtk_delay_ms(2U);
			continue;
		}
		consecutive_failures = 0U;
		ocr = resp[0];
		if ((ocr & SD_OCR_BUSY) != 0U) {
			break;
		}
		mk_stage0_mtk_delay_ms(1U);
	}
	if ((ocr & SD_OCR_BUSY) == 0U) {
		uart_puts_all("[mk] sd: ACMD41 busy timeout\r\n");
		return 0;
	}
	g_sd_high_capacity = (cmd8_ok && (ocr & SD_OCR_CCS) != 0U) ? 1 : 0;

	/* CMD2: read CID. */
	if (!sd_send_cmd(SD_CMD2_ALL_SEND_CID, 0U, MMC_RSP_R2, resp)) {
		uart_puts_all("[mk] sd: CMD2 failed\r\n");
		return 0;
	}

	/* CMD3: get the card's RCA. */
	if (!sd_send_cmd(SD_CMD3_SEND_RELATIVE_ADDR, 0U, MMC_RSP_R1, resp)) {
		uart_puts_all("[mk] sd: CMD3 failed\r\n");
		return 0;
	}
	rca = (resp[0] >> 16) & 0xffffU;
	if (rca == 0U) {
		uart_puts_all("[mk] sd: CMD3 returned RCA 0\r\n");
		return 0;
	}
	/* CMD9: read CSD while the card is in Standby state. */
	if (sd_send_cmd(SD_CMD9_SEND_CSD, rca << 16, MMC_RSP_R2, resp)) {
		if (!sd_parse_csd(resp)) {
			uart_puts_all("[mk] sd: CSD capacity parse failed\r\n");
		}
	} else {
		uart_puts_all("[mk] sd: CMD9 failed (capacity unknown)\r\n");
	}

	/* CMD7: select the card. */
	if (!sd_send_cmd(SD_CMD7_SELECT_CARD, rca << 16, MMC_RSP_R1B, 0)) {
		uart_puts_all("[mk] sd: CMD7 failed\r\n");
		return 0;
	}

	/* Standard-capacity cards need an explicit 512-byte block length. */
	if (!g_sd_high_capacity) {
		if (!sd_send_cmd(SD_CMD16_SET_BLOCKLEN, 512U, MMC_RSP_R1, 0)) {
			uart_puts_all("[mk] sd: CMD16 failed\r\n");
			return 0;
		}
	}

	/* ACMD6: switch the card to 4-bit data bus. */
	if (!sd_send_cmd(SD_CMD55_APP_CMD, rca << 16, MMC_RSP_R1, 0) ||
	    !sd_send_cmd(SD_ACMD6_SET_BUS_WIDTH, 2U, MMC_RSP_R1, 0)) {
		uart_puts_all("[mk] sd: ACMD6 failed\r\n");
		return 0;
	}
	sd_set_bus_width(SDC_CFG_BUSWIDTH_4BIT);

	/* Raise the host clock to 13 MHz (source/2 at the 26 MHz parent). */
	if (!sd_set_clock(0U, 0U)) {
		return 0;
	}

	uart_puts_all("[mk] sd: capacity=0x");
	uart_puthex64_all(g_sd_capacity_bytes);
	uart_puts_all(" high_capacity=0x");
	uart_puthex64_all((uint64_t) g_sd_high_capacity);
	uart_puts_all(" rca=0x");
	uart_puthex64_all((uint64_t) rca);
	uart_puts_all(" fixed_clock=13MHz\r\n");
	return 1;
}

int mk_stage0_mtk_sd_init(void)
{
	uint32_t card_detect;

	if (g_sd_initialized != 0) {
		return 1;
	}
	if (mk_pmic_pwrap_init_done() == 0U) {
		uart_puts_all("[mk] sd: PWRAP not initialized by bootloader; "
			      "MT6789 power fallback is not implemented\r\n");
		return 0;
	}

	sd_pinctrl_config();
	sd_clock_enable();
	if (!sd_power_on()) {
		return 0;
	}
	sd_host_init();

	/* 26 MHz / 4 / 17 = ~382 kHz, below the 400 kHz identification limit. */
	if (!sd_set_clock(0U, 17U)) {
		return 0;
	}

	card_detect = mk_stage0_mtk_gpio_read(7U);
	uart_puts_all("[mk] sd: cd-gpio7=0x");
	uart_puthex64_all((uint64_t) card_detect);
	uart_puts_all(" (active low)\r\n");

	if (!sd_init_card()) {
		uart_puts_all("[mk] sd: init failed\r\n");
		return 0;
	}

	g_sd_initialized = 1;
	uart_puts_all("[mk] sd: init complete\r\n");
	return 1;
}

int mk_stage0_mtk_sd_is_initialized(void)
{
	return g_sd_initialized;
}

int mk_stage0_mtk_sd_read_sector(uint64_t lba, uint8_t *out512)
{
	uint64_t base = MTK_MSDC1_BASE;
	uint32_t rawcmd;
	uint32_t arg;
	uint32_t i;

	if (g_sd_initialized == 0 || out512 == 0) {
		return 0;
	}
	if (g_sd_high_capacity != 0) {
		if ((lba >> 32) != 0U) {
			return 0;
		}
		arg = (uint32_t) lba;
	} else {
		uint64_t byte_addr = lba * 512ULL;
		if ((byte_addr >> 32) != 0U) {
			return 0;
		}
		arg = (uint32_t) byte_addr;
	}

	if (!sd_wait_clear(base + SDC_STS, SDC_STS_SDCBUSY | SDC_STS_CMDBUSY,
			   200000U)) {
		return 0;
	}

	mmio_write32(base + MSDC_INT, 0xffffffffU);
	mmio_write32(base + MSDC_FIFOCS, MSDC_FIFOCS_CLR);
	if (!sd_wait_clear(base + MSDC_FIFOCS, MSDC_FIFOCS_CLR, 200000U)) {
		return 0;
	}
	mmio_write32(base + MSDC_CFG, mmio_read32(base + MSDC_CFG) | MSDC_CFG_PIO);
	mmio_write32(base + SDC_BLK_NUM, 1U);
	mmio_write32(base + SDC_ARG, arg);
	rawcmd = MMC_RAWCMD_READ(SD_CMD17_READ_SINGLE_BLOCK, MMC_RSP_R1, 512U);
	mmio_write32(base + SDC_CMD, rawcmd);

	if (!sd_wait_set(base + MSDC_INT, MSDC_INT_CMD_MASK, 400000U)) {
		mmio_write32(base + MSDC_INT, MSDC_INT_CMD_MASK);
		return 0;
	}
	if ((mmio_read32(base + MSDC_INT) &
	     (MSDC_INT_CMDTMO | MSDC_INT_RSPCRCERR)) != 0U) {
		mmio_write32(base + MSDC_INT, MSDC_INT_CMD_MASK);
		return 0;
	}
	mmio_write32(base + MSDC_INT, MSDC_INT_CMD_MASK);

	for (i = 0U; i < 128U; i++) {
		uint32_t words;
		uint32_t v;
		uint32_t spin = 0U;

		do {
			words = mmio_read32(base + MSDC_FIFOCS) & MSDC_FIFOCS_RXCNT_MASK;
			if (words != 0U) {
				break;
			}
			if ((mmio_read32(base + MSDC_INT) &
			     (MSDC_INT_DATTMO | MSDC_INT_DATCRCERR)) != 0U) {
				mmio_write32(base + MSDC_INT, MSDC_INT_DATA_MASK);
				return 0;
			}
			if ((spin++ & 0x3fffU) == 0U) {
				pet_wdt();
			}
		} while (spin < 400000U);
		if (words == 0U) {
			return 0;
		}

		v = mmio_read32(base + MSDC_RXDATA);
		out512[i * 4U + 0U] = (uint8_t) (v & 0xffU);
		out512[i * 4U + 1U] = (uint8_t) ((v >> 8) & 0xffU);
		out512[i * 4U + 2U] = (uint8_t) ((v >> 16) & 0xffU);
		out512[i * 4U + 3U] = (uint8_t) ((v >> 24) & 0xffU);
	}

	if (!sd_wait_set(base + MSDC_INT, MSDC_INT_DATA_MASK, 800000U)) {
		return 0;
	}
	if ((mmio_read32(base + MSDC_INT) &
	     (MSDC_INT_DATTMO | MSDC_INT_DATCRCERR)) != 0U) {
		mmio_write32(base + MSDC_INT, MSDC_INT_DATA_MASK);
		return 0;
	}
	mmio_write32(base + MSDC_INT, MSDC_INT_DATA_MASK);
	return 1;
}

uint64_t mk_stage0_mtk_sd_capacity_bytes(void)
{
	return g_sd_capacity_bytes;
}
