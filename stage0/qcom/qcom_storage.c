/* qcom_storage.c — polled eMMC access on Qualcomm MSM SoCs, for stage0.
 *
 * The host controller address comes from qcom_soc.h:
 *
 *     SM6125: mmc@4744000, qcom,sdhci-msm-v5, "hc" at 0x04744000
 *     MSM8953: mmc@7824900, qcom,sdhci-msm-v4, "hc" at 0x07824900
 *
 * Both expose the same standard SDHCI register layout at the "hc" base, which
 * is all this file touches. The vendor-specific DLL and power sequencing that
 * differ between v4 and v5 are deliberately left as ABL programmed them.
 *
 * DESIGN: WE DO NOT RE-INITIALISE THE CONTROLLER OR THE CARD.
 *
 * ABL has already brought up clocks, regulators, the host and the eMMC card —
 * it had to, because it read the boot image we are running from off this very
 * device. Re-running the init sequence (CMD0/CMD1/CMD2/CMD3/CMD7, bus width,
 * HS timing, the MSM-specific power/DLL setup) from a chainloader means
 * reimplementing the clock and regulator drivers too, and any mistake leaves
 * the card in a state the kernel's own driver then has to recover from.
 *
 * So this issues CMD17/CMD18-style reads and CMD24/CMD25 writes against the
 * controller in the state ABL left it. Multi-block reads and writes use ADMA2
 * with auto CMD23; single sectors and the fallback path use PIO. CMD25 in PIO
 * mode never raises BUF_WRITE_READY here, while the DMA engine drives the data
 * phase correctly. Stage0 runs with the D-cache off (entry.S), so descriptor
 * tables and buffers are coherent without any cache maintenance.
 *
 * Everything here is polled — stage0 runs with interrupts off.
 */

#include "qcom_storage.h"
#include "qcom_uart.h"
#include "qcom_compat.h"
#include "qcom_soc.h"

#define SDHC1_BASE      QCOM_SDHC1_BASE

/* Standard SDHCI register offsets (SD Host Controller Spec 3.00). */
#define SDHCI_ARG2              0x00    /* Argument 2 / SDMA address */
#define SDHCI_ARGUMENT          0x08
#define SDHCI_TRANSFER_MODE     0x0C
#define SDHCI_COMMAND           0x0E
#define SDHCI_RESPONSE          0x10
#define SDHCI_BUFFER            0x20
#define SDHCI_PRESENT_STATE     0x24
#define SDHCI_BLOCK_SIZE        0x04
#define SDHCI_BLOCK_COUNT       0x06
#define SDHCI_INT_STATUS        0x30
#define SDHCI_INT_ENABLE        0x34
#define SDHCI_SIGNAL_ENABLE     0x38
#define SDHCI_CAPABILITIES      0x40
#define SDHCI_HOST_CONTROL      0x28
#define SDHCI_POWER_CONTROL     0x29
#define SDHCI_CLOCK_CONTROL     0x2C
#define SDHCI_TIMEOUT_CONTROL   0x2E
#define SDHCI_SW_RESET          0x2F
#define SDHCI_HOST_CONTROL2     0x3E
#define SDHCI_ADMA_ADDRESS      0x58

#if defined(MK_SOC_MSM8953)
/* Legacy MCI / vendor register window ("core" in the DT). */
#define SDHC1_CORE              QCOM_SDHC1_CORE_BASE
#define CORE_MCI_POWER          0x00
#define CORE_MCI_CLK            0x04
#define CORE_MCI_VERSION        0x50
#define CORE_MCI_HC_MODE        0x78
#define HC_MODE_EN              (1U << 0)
#define FF_CLK_SW_RST_DIS       (1U << 13)
/* Vendor-specific function register in the "hc" window. The POR value is
 * what the working 6.16 msm8953 kernel programs before enabling HC mode; it
 * clears the HS400 MCLK/SELECT_IN overrides back to default speed. */
#define VENDOR_SPEC_FUNC        0x10C
#define CORE_VENDOR_SPEC_POR    0xA9CU
#endif

/* SDHCI_CLOCK_CONTROL bits */
#define CLK_INTERNAL_EN         (1U << 0)
#define CLK_INTERNAL_STABLE     (1U << 1)
#define CLK_SD_EN               (1U << 2)

/* PRESENT_STATE bits */
#define STATE_CMD_INHIBIT       (1U << 0)
#define STATE_DAT_INHIBIT       (1U << 1)
#define STATE_BUF_WRITE_ENABLE  (1U << 10)
#define STATE_BUF_READ_ENABLE   (1U << 11)

/* INT_STATUS bits */
#define INT_CMD_COMPLETE        (1U << 0)
#define INT_XFER_COMPLETE       (1U << 1)
#define INT_BUF_WRITE_READY     (1U << 4)
#define INT_BUF_READ_READY      (1U << 5)
#define INT_ERROR               (1U << 15)

/* COMMAND register encoding */
#define CMD_RESP_NONE           0U
#define CMD_RESP_LEN_136        (1U << 0)
#define CMD_RESP_LEN_48         (2U << 0)
#define CMD_RESP_LEN_48_BUSY    (3U << 0)
#define CMD_CRC_CHECK           (1U << 3)
#define CMD_INDEX_CHECK         (1U << 4)
#define CMD_DATA_PRESENT        (1U << 5)
#define MMC_READ_SINGLE_BLOCK   17U
#define MMC_READ_MULTIPLE_BLOCK 18U
#define MMC_WRITE_BLOCK         24U
#define MMC_WRITE_MULTIPLE_BLOCK 25U
#define MMC_STOP_TRANSMISSION   12U
#define MMC_GO_IDLE_STATE       0U
#define MMC_SEND_OP_COND        1U
#define MMC_ALL_SEND_CID        2U
#define MMC_SEND_RELATIVE_ADDR  3U
#define MMC_SELECT_CARD         7U
#define MMC_SEND_STATUS         13U
#define MMC_SET_BLOCKLEN        16U

/* eMMC OCR: 2.7-3.6 V, high capacity, sector addressing. */
#define MMC_OCR_VALUE           0x60FF8080U
#define MMC_OCR_BUSY            (1U << 31)

/* TRANSFER_MODE bits */
#define XFER_DMA_EN             (1U << 0)
#define XFER_READ               (1U << 4)
#define XFER_WRITE              0U
#define XFER_BLOCK_COUNT_EN     (1U << 1)
#define XFER_AUTO_CMD23         (1U << 3)
#define XFER_MULTI              (1U << 5)

/* HOST_CONTROL (0x28) DMA select: bits 4:3, 10b = ADMA2 32-bit. */
#define HOST_CTRL_DMA_ADMA2_32  0x10U
#define HOST_CTRL_4BIT          0x02U
#define HOST_CTRL_HIGH_SPEED    0x04U
#define HOST_CTRL_8BIT          0x20U
/* CAPABILITIES bit 19: ADMA2 support. */
#define CAPS_ADMA2              (1U << 19)

/* ADMA2 32-bit descriptor: 16-bit attribute, 16-bit length, 32-bit address.
 * A length of zero means 65536 bytes, per the SD Host Controller spec. */
struct adma2_desc {
	uint16_t attr;
	uint16_t len;
	uint32_t addr;
};

#define ADMA_ATTR_VALID         (1U << 0)
#define ADMA_ATTR_END           (1U << 1)
#define ADMA_ATTR_DATA          (1U << 5)

/* 2 MiB per CMD25: 32 descriptors of 64 KiB. Small enough to pet the
 * watchdog between transfers, large enough that command overhead vanishes. */
#define ADMA_DESC_MAX           32U
#define ADMA_CHUNK_SECTORS      4096U

static struct adma2_desc g_adma_desc[ADMA_DESC_MAX]
	__attribute__((aligned(64)));
static uint8_t g_adma_ok;
/* A controller or card that rejects CMD18+ADMA once is not going to start
 * accepting it later in the same boot; remember the failure and use PIO for
 * the rest of the load instead of retrying and logging per chunk. */
static uint8_t g_adma_read_ok = 1U;

/* Long enough for a slow card, short enough that a wedged controller does not
 * hang the boot forever. Pure spin — no timer is set up this early. */
#define POLL_LIMIT              2000000U

static uint8_t g_storage_ready;
/* Byte- vs block-addressed: cards >2GB are block addressed. eMMC on this phone
 * is far larger, so LBA is passed directly. Kept explicit rather than assumed. */
static uint8_t g_block_addressed = 1U;

/* Defined with the read path, but needed by the re-init that runs before it. */
static int sdhci_read_pio(uint64_t lba, uint8_t *out512);
static void adma2_fill(const uint8_t *in, uint32_t bytes);
#if defined(MK_SOC_MSM8953)
static int sdhci_upgrade_bus(void);
#endif

static inline uint32_t mmio_r32(unsigned long addr)
{
	return *(volatile uint32_t *)addr;
}
static inline void mmio_w32(unsigned long addr, uint32_t v)
{
	*(volatile uint32_t *)addr = v;
}
static inline void mmio_w16(unsigned long addr, uint16_t v)
{
	*(volatile uint16_t *)addr = v;
}
static inline uint8_t mmio_r8(unsigned long addr)
{
	return *(volatile uint8_t *)addr;
}
#if defined(MK_SOC_MSM8953)
static inline uint16_t mmio_r16(unsigned long addr)
{
	return *(volatile uint16_t *)addr;
}
#endif
static inline void mmio_w8(unsigned long addr, uint8_t v)
{
	*(volatile uint8_t *)addr = v;
}

static int wait_clear(unsigned long reg, uint32_t mask)
{
	uint32_t i;
	for (i = 0U; i < POLL_LIMIT; i++) {
		if ((mmio_r32(reg) & mask) == 0U) {
			return 1;
		}
	}
	return 0;
}

static int wait_int(uint32_t mask)
{
	uint32_t i;
	uint32_t st;
	for (i = 0U; i < POLL_LIMIT; i++) {
		st = mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS);
		if ((st & INT_ERROR) != 0U) {
			return 0;
		}
		if ((st & mask) != 0U) {
			return 1;
		}
	}
	return 0;
}

#if defined(MK_SOC_MSM8953)
/*
 * MSM8953 eMMC bring-up.
 *
 * On daisy, unlike ginkgo, ABL hands off a controller whose card does not
 * answer any command: CMD17 and even broadcast CMD13 time out with no error
 * interrupt at all. The plausible causes are (a) ABL left the controller in
 * the legacy MCI register mode, where the SDHCI command doorbell at the "hc"
 * window is not wired to the state machine, and/or (b) ABL left HS400 timing
 * selected while the card itself was parked. Both are cheap to undo:
 *
 *   1. put the vendor function register back to its POR value (clears HS400
 *      MCLK / SELECT_IN overrides),
 *   2. set HC_MODE_EN and FF_CLK_SW_RST_DIS in the core window,
 *   3. optionally soft-reset the whole host (clears clock/power control),
 *   4. drive the SDHCI clock divider down to ~400 kHz for identification,
 *   5. run the eMMC identification sequence (CMD0/1/2/3/7/16).
 *
 * The card ends up selected in transfer state in 1-bit default-speed mode,
 * which is all a PIO single-sector reader needs. The kernel re-initialises
 * the controller from scratch at handoff, so this state is not inherited.
 */
static uint32_t g_rca = 2U;
static uint8_t  g_power_ctl = 0x0BU;

static void emmc_spin_us(uint32_t us)
{
	volatile uint32_t i;

	/* Rough busy-wait; only used for power-up and retry spacing. */
	for (i = 0U; i < us * 200U; i++) {
		__asm__ volatile("nop");
	}
}

/* Program the card clock to at most khz using the SDHCI divider. Works from
 * whatever base clock ABL left in GCC, which is the point: reconfiguring GCC
 * would need the full clock driver. Returns 1 if the internal clock reports
 * stable (proving the base clock really is running). */
static int sdhci_set_clock_khz(uint32_t khz)
{
	uint32_t caps = mmio_r32(SDHC1_BASE + SDHCI_CAPABILITIES);
	uint32_t base_mhz = (caps >> 8) & 0xFFU;
	uint32_t n = 0U;
	uint32_t clk;
	uint32_t i;

	if (base_mhz >= 1U && base_mhz <= 800U && khz != 0U) {
		/* card = base / (2*N); round N up so the card never exceeds khz */
		n = (base_mhz * 1000U + (2U * khz) - 1U) / (2U * khz);
		if (n > 0x3FFU) {
			n = 0x3FFU;
		}
	}

	clk = ((n & 0xFFU) << 8) | (((n >> 8) & 0x3U) << 6);

	/* Stop first so STABLE falling and rising is a real observation, not a
	 * sticky bit left over from ABL. */
	mmio_w32(SDHC1_BASE + SDHCI_CLOCK_CONTROL, 0U);
	emmc_spin_us(1000U);
	mmio_w32(SDHC1_BASE + SDHCI_CLOCK_CONTROL, clk | CLK_INTERNAL_EN);

	for (i = 0U; i < POLL_LIMIT; i++) {
		if ((mmio_r32(SDHC1_BASE + SDHCI_CLOCK_CONTROL) &
		     CLK_INTERNAL_STABLE) != 0U) {
			break;
		}
	}
	if (i == POLL_LIMIT) {
		uart_puts_all("[mk] emmc: internal clock never stable (base=");
		uart_put_hex64(base_mhz);
		uart_puts_all(" MHz)\r\n");
		return 0;
	}

	mmio_w32(SDHC1_BASE + SDHCI_CLOCK_CONTROL,
	         clk | CLK_INTERNAL_EN | CLK_SD_EN);
	emmc_spin_us(1000U);

	uart_puts_all("[mk] emmc: clock caps=");
	uart_put_hex64(caps);
	uart_puts_all(" div=");
	uart_put_hex64(n);
	uart_puts_all("\r\n");
	return 1;
}

/* One command, no data stage. Returns 1 on completion without an error and
 * copies the 48-bit response (if requested) into *resp. */
static int sdhci_issue(uint32_t idx, uint32_t arg, uint32_t resp_type,
		       uint32_t *resp)
{
	uint32_t i;
	uint32_t st = 0U;

	if (wait_clear(SDHC1_BASE + SDHCI_PRESENT_STATE,
	               STATE_CMD_INHIBIT | STATE_DAT_INHIBIT) == 0) {
		uart_puts_all("[mk] emmc: cmd ");
		uart_put_hex64(idx);
		uart_puts_all(" inhibited\r\n");
		return 0;
	}

	mmio_w32(SDHC1_BASE + SDHCI_INT_STATUS, 0xFFFFFFFFU);
	mmio_w8(SDHC1_BASE + SDHCI_TIMEOUT_CONTROL, 0x0FU);
	mmio_w32(SDHC1_BASE + SDHCI_ARGUMENT, arg);
	mmio_w16(SDHC1_BASE + SDHCI_TRANSFER_MODE, 0U);
	mmio_w16(SDHC1_BASE + SDHCI_COMMAND,
	         (uint16_t)((idx << 8) | resp_type));

	for (i = 0U; i < POLL_LIMIT; i++) {
		st = mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS);
		if ((st & (INT_CMD_COMPLETE | INT_ERROR)) != 0U) {
			break;
		}
	}

	if ((st & INT_CMD_COMPLETE) == 0U || (st & INT_ERROR) != 0U) {
		uart_puts_all("[mk] emmc: cmd ");
		uart_put_hex64(idx);
		uart_puts_all(" failed int=");
		uart_put_hex64(st);
		uart_puts_all(" int16=");
		uart_put_hex64(mmio_r16(SDHC1_BASE + SDHCI_INT_STATUS));
		uart_puts_all(" pstate=");
		uart_put_hex64(mmio_r32(SDHC1_BASE + SDHCI_PRESENT_STATE));
		uart_puts_all("\r\n");
		/* A timed-out command leaves CMD_INHIBIT set forever. Reset the
		 * lines so the next attempt starts clean and the log keeps one
		 * failure per real failure instead of a cascade. */
		mmio_w8(SDHC1_BASE + SDHCI_SW_RESET, 0x06U);
		for (i = 0U; i < POLL_LIMIT; i++) {
			if ((mmio_r8(SDHC1_BASE + SDHCI_SW_RESET) & 0x06U) ==
			    0U) {
				break;
			}
		}
		mmio_w32(SDHC1_BASE + SDHCI_INT_STATUS, 0xFFFFFFFFU);
		return 0;
	}

	if (resp != 0) {
		*resp = mmio_r32(SDHC1_BASE + SDHCI_RESPONSE);
	}
	return 1;
}

/* eMMC CMD6 (SWITCH): write one EXT_CSD byte. The switch completes
 * asynchronously, so wait for READY_FOR_DATA via CMD13 instead of relying on
 * DAT0 busy signalling (CMD7's R1B busy wait times out on this controller). */
static int sdhci_switch(uint32_t index, uint32_t value)
{
	uint32_t arg = (3U << 24) | (index << 16) | (value << 8);
	uint32_t r1 = 0U;
	uint32_t i;

	if (!sdhci_issue(6U, arg,
	                 CMD_RESP_LEN_48 | CMD_CRC_CHECK | CMD_INDEX_CHECK,
	                 &r1)) {
		return 0;
	}
	if ((r1 & (1U << 7)) != 0U) {       /* SWITCH_FUNC_ERR */
		return 0;
	}

	for (i = 0U; i < 1000U; i++) {
		if (!sdhci_issue(MMC_SEND_STATUS, g_rca << 16,
		                 CMD_RESP_LEN_48 | CMD_CRC_CHECK |
		                 CMD_INDEX_CHECK, &r1)) {
			return 0;
		}
		/* READY_FOR_DATA && TRAN state */
		if ((r1 & (1U << 8)) != 0U && ((r1 >> 9) & 0xFU) == 4U) {
			return 1;
		}
		emmc_spin_us(1000U);
	}
	return 0;
}

/* CMD0/1/2/3/7/16, finish with CMD13 to prove the card reached transfer
 * state. The card is left selected, 1-bit, default speed. */
static int sdhci_card_init(void)
{
	uint32_t i;
	uint32_t r3 = 0U;
	uint32_t r6 = 0U;
	uint32_t rca;

	if (!sdhci_issue(MMC_GO_IDLE_STATE, 0U, CMD_RESP_NONE, 0)) {
		return 0;
	}
	uart_puts_all("[mk] emmc: CMD0 ok\r\n");

	/* CMD1 may report busy for a while after power-up; poll for the
	 * power-up bit instead of failing on the first response. */
	for (i = 0U; i < 100U; i++) {
		if (!sdhci_issue(MMC_SEND_OP_COND, MMC_OCR_VALUE,
		                 CMD_RESP_LEN_48, &r3)) {
			return 0;
		}
		if ((r3 & MMC_OCR_BUSY) != 0U) {
			break;
		}
		emmc_spin_us(1000U);
	}
	if ((r3 & MMC_OCR_BUSY) == 0U) {
		uart_puts_all("[mk] emmc: card never became ready\r\n");
		return 0;
	}
	uart_puts_all("[mk] emmc: CMD1 ok ocr=");
	uart_put_hex64(r3);
	uart_puts_all("\r\n");

	if (!sdhci_issue(MMC_ALL_SEND_CID, 0U,
	                 CMD_RESP_LEN_136 | CMD_CRC_CHECK, 0)) {
		return 0;
	}
	uart_puts_all("[mk] emmc: CMD2 ok\r\n");

	/* eMMC assigns the RCA the host puts in the argument (LK uses 2), and
	 * the response echoes it. Sending 0 leaves the card without a usable
	 * address even though the response looks plausible. */
	if (!sdhci_issue(MMC_SEND_RELATIVE_ADDR, 2U << 16,
	                 CMD_RESP_LEN_48 | CMD_CRC_CHECK | CMD_INDEX_CHECK,
	                 &r6)) {
		return 0;
	}
	rca = (r6 >> 16) & 0xFFFFU;
	if (rca == 0U) {
		rca = 2U;
	}
	g_rca = rca;
	uart_puts_all("[mk] emmc: CMD3 ok rca=");
	uart_put_hex64(rca);
	uart_puts_all("\r\n");
	emmc_spin_us(1000U);

	/* CMD9 before selection, as LK does. */
	if (!sdhci_issue(9U, rca << 16, CMD_RESP_LEN_136 | CMD_CRC_CHECK, 0)) {
		return 0;
	}
	uart_puts_all("[mk] emmc: CMD9 ok\r\n");


	if (!sdhci_issue(MMC_SELECT_CARD, rca << 16,
	                 CMD_RESP_LEN_48 | CMD_CRC_CHECK |
	                 CMD_INDEX_CHECK, 0)) {
		return 0;
	}
	uart_puts_all("[mk] emmc: CMD7 ok\r\n");

	/* ABL left the card in whatever bus width / timing it used. CMD0 does
	 * not rewrite EXT_CSD, so put both back to the defaults the host is
	 * now configured for: 1-bit bus, default speed. R1 (not R1B) plus a
	 * CMD13 poll avoids depending on DAT0 busy signalling, which timed out
	 * on this controller. */
	if (!sdhci_switch(183U, 0U)) {      /* BUS_WIDTH = 1 bit */
		uart_puts_all("[mk] emmc: BUS_WIDTH switch failed\r\n");
		return 0;
	}
	uart_puts_all("[mk] emmc: bus width 1-bit\r\n");
	if (!sdhci_switch(185U, 0U)) {      /* HS_TIMING = default speed */
		uart_puts_all("[mk] emmc: HS_TIMING switch failed\r\n");
		return 0;
	}
	uart_puts_all("[mk] emmc: default timing\r\n");

	if (!sdhci_issue(MMC_SET_BLOCKLEN, 512U,
	                 CMD_RESP_LEN_48 | CMD_CRC_CHECK | CMD_INDEX_CHECK,
	                 0)) {
		return 0;
	}
	uart_puts_all("[mk] emmc: CMD16 ok\r\n");

	if (!sdhci_issue(MMC_SEND_STATUS, rca << 16,
	                 CMD_RESP_LEN_48 | CMD_CRC_CHECK | CMD_INDEX_CHECK,
	                 &r6)) {
		return 0;
	}
	uart_puts_all("[mk] emmc: CMD13 ok status=");
	uart_put_hex64(r6);
	uart_puts_all("\r\n");
	if (((r6 >> 9) & 0xFU) != 4U) {
		uart_puts_all("[mk] emmc: card not in transfer state\r\n");
		return 0;
	}
	return 1;
}

static int sdhci_host_prepare(int full_reset)
{
	uint32_t hc;
	uint32_t i;

	mmio_w32(SDHC1_BASE + VENDOR_SPEC_FUNC, CORE_VENDOR_SPEC_POR);

	hc = mmio_r32(SDHC1_CORE + CORE_MCI_HC_MODE);
	uart_puts_all("[mk] emmc: core ver=");
	uart_put_hex64(mmio_r32(SDHC1_CORE + CORE_MCI_VERSION));
	uart_puts_all(" hc_mode=");
	uart_put_hex64(hc);
	uart_puts_all(" mci_clk=");
	uart_put_hex64(mmio_r32(SDHC1_CORE + CORE_MCI_CLK));
	uart_puts_all("\r\n");
	mmio_w32(SDHC1_CORE + CORE_MCI_HC_MODE,
	         hc | HC_MODE_EN | FF_CLK_SW_RST_DIS);

	if (full_reset) {
		mmio_w8(SDHC1_BASE + SDHCI_SW_RESET, 0x01U);
		for (i = 0U; i < POLL_LIMIT; i++) {
			if ((mmio_r8(SDHC1_BASE + SDHCI_SW_RESET) & 0x01U) ==
			    0U) {
				break;
			}
		}
		if (i == POLL_LIMIT) {
			uart_puts_all("[mk] emmc: reset-all never completed\r\n");
			return 0;
		}
		/* Reset All clears power and clock control. */
		mmio_w8(SDHC1_BASE + SDHCI_POWER_CONTROL, g_power_ctl);
		emmc_spin_us(1000U);
	} else {
		mk_stage0_storage_reset_lines();
	}

	/* 1-bit default-speed bus, plus ADMA2 for multi-block writes when the
	 * controller advertises it (MSM8953 does). The DMA select lives in
	 * HOST_CONTROL bits 4:3 and is otherwise preserved by the reset. */
	if ((mmio_r32(SDHC1_BASE + SDHCI_CAPABILITIES) & CAPS_ADMA2) != 0U) {
		mmio_w8(SDHC1_BASE + SDHCI_HOST_CONTROL,
		        HOST_CTRL_DMA_ADMA2_32);
		g_adma_ok = 1U;
	} else {
		mmio_w8(SDHC1_BASE + SDHCI_HOST_CONTROL, 0x00U);
		g_adma_ok = 0U;
	}
	mmio_w16(SDHC1_BASE + SDHCI_HOST_CONTROL2, 0x0000U);
	mmio_w32(SDHC1_BASE + SDHCI_INT_ENABLE, 0xFFFFFFFFU);
	mmio_w32(SDHC1_BASE + SDHCI_SIGNAL_ENABLE, 0U);

	if (!sdhci_set_clock_khz(400U)) {
		return 0;
	}
	return 1;
}

/* Re-run identification against the card ABL handed over. Returns 1 when the
 * card is selected and in transfer state. */
int mk_stage0_storage_reinit(int full_reset)
{
	uart_puts_all(full_reset ? "[mk] emmc: full re-init\r\n"
	                          : "[mk] emmc: soft re-init\r\n");

	if (!sdhci_host_prepare(full_reset)) {
		return 0;
	}
	if (!sdhci_card_init()) {
		return 0;
	}

	/* Identification is done at 400 kHz. Move to 25 MHz default speed
	 * first, then try the card's wider/high-speed modes: the upgrade
	 * verifies each step against a known-good sector and restores this
	 * setting if anything fails. */
	if (!sdhci_set_clock_khz(25000U)) {
		return 0;
	}
	(void)sdhci_upgrade_bus();

	g_storage_ready = 1U;
	uart_puts_all("[mk] emmc: card ready\r\n");
	return 1;
}
#else
int mk_stage0_storage_reinit(int full_reset)
{
	(void)full_reset;
	return 0;
}
#endif /* MK_SOC_MSM8953 */

int mk_stage0_storage_init(void)
{
	uint32_t caps;
	uint32_t i;

	if (g_storage_ready != 0U) {
		return 1;
	}

	/* A live controller answers with a non-zero capabilities register. All
	 * ones means the bus is not clocked (or the address is wrong), which is
	 * the failure worth reporting loudly — everything after it would be
	 * silent garbage. */
	caps = mmio_r32(SDHC1_BASE + SDHCI_CAPABILITIES);
	if (caps == 0U || caps == 0xFFFFFFFFU) {
		uart_puts_all("[mk] emmc: controller not responding (ABL left it off?)\r\n");
		return 0;
	}

	/* Unmask the status bits we poll. We deliberately do NOT enable signal
	 * (IRQ) delivery — stage0 polls. */
	mmio_w32(SDHC1_BASE + SDHCI_INT_ENABLE, 0xFFFFFFFFU);
	mmio_w32(SDHC1_BASE + SDHCI_SIGNAL_ENABLE, 0U);

	/* ABL leaves the internal clock enabled and stable but the CARD clock
	 * GATED (observed: clk=0x3 — bits 0,1 set, bit 2 clear). Commands then
	 * clock out to nothing and CMD17 never completes, which is exactly the
	 * failure this hit. Ungate it; everything else ABL configured (bus
	 * width, timing, the card's own state) is left alone. */
	{
		uint32_t clk = mmio_r32(SDHC1_BASE + SDHCI_CLOCK_CONTROL);
		if ((clk & CLK_INTERNAL_EN) == 0U) {
			clk |= CLK_INTERNAL_EN;
			mmio_w32(SDHC1_BASE + SDHCI_CLOCK_CONTROL, clk);
		}
		/* Wait for the internal clock to report stable before gating the
		 * card clock on — enabling it early is undefined per the spec. */
		for (i = 0U; i < POLL_LIMIT; i++) {
			if ((mmio_r32(SDHC1_BASE + SDHCI_CLOCK_CONTROL) &
			     CLK_INTERNAL_STABLE) != 0U) {
				break;
			}
		}
		clk = mmio_r32(SDHC1_BASE + SDHCI_CLOCK_CONTROL);
		if ((clk & CLK_SD_EN) == 0U) {
			uart_puts_all("[mk] emmc: card clock was gated - enabling\r\n");
			mmio_w32(SDHC1_BASE + SDHCI_CLOCK_CONTROL, clk | CLK_SD_EN);
		}
	}

#if defined(MK_SOC_MSM8953)
	/* Daisy's ABL hands off the SDHCI controller in legacy MCI mode
	 * (HC_MODE_EN == 0) with the card parked in ABL's bus/timing
	 * configuration. A command doorbell in that state is ignored: CMD13 and
	 * CMD17 both time out with no error bit. Only a full host reset after
	 * switching HC mode makes commands execute again, so go straight to
	 * that on this SoC. */
	g_power_ctl = mmio_r8(SDHC1_BASE + SDHCI_POWER_CONTROL);
	if ((g_power_ctl & 0x01U) == 0U) {
		g_power_ctl = 0x0BU;
	}
	(void)mk_stage0_storage_reinit(1);
#else
	uart_puts_all("[mk] emmc: using the controller as ABL left it\r\n");
#endif

	g_storage_ready = 1U;
	return 1;
}

/* Print the controller state. CMD17 stalling tells us nothing on its own — the
 * useful question is whether the clock is running and what the card is doing,
 * and those are three register reads away. */
/* Reset just the CMD and DAT lines. A command that never completes leaves
 * CMD_INHIBIT set forever, so every later command reports "busy" and the real
 * first failure is buried under noise. */
void mk_stage0_storage_reset_lines(void)
{
	uint32_t i;
	mmio_w8(SDHC1_BASE + SDHCI_SW_RESET, 0x06U); /* reset CMD | DAT */
	for (i = 0U; i < POLL_LIMIT; i++) {
		if ((mmio_r8(SDHC1_BASE + SDHCI_SW_RESET) & 0x06U) == 0U) {
			break;
		}
	}
	mmio_w32(SDHC1_BASE + SDHCI_INT_STATUS, 0xFFFFFFFFU);
}

void mk_stage0_storage_dump(const char *tag)
{
	uart_puts_all("[mk] emmc/");
	uart_puts_all(tag ? tag : "?");
	uart_puts_all(" clk=");
	uart_put_hex64(mmio_r32(SDHC1_BASE + SDHCI_CLOCK_CONTROL) & 0xFFFFU);
	uart_puts_all(" pw=");
	uart_put_hex64(mmio_r8(SDHC1_BASE + SDHCI_POWER_CONTROL));
	uart_puts_all(" pstate=");
	uart_put_hex64(mmio_r32(SDHC1_BASE + SDHCI_PRESENT_STATE));
	uart_puts_all(" hc=");
	uart_put_hex64(mmio_r32(SDHC1_BASE + SDHCI_HOST_CONTROL) & 0xFFFFU);
	uart_puts_all(" int=");
	uart_put_hex64(mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS));
	uart_puts_all("\r\n");
#if defined(MK_SOC_MSM8953)
	uart_puts_all("[mk] emmc/core ver=");
	uart_put_hex64(mmio_r32(SDHC1_CORE + CORE_MCI_VERSION));
	uart_puts_all(" hc_mode=");
	uart_put_hex64(mmio_r32(SDHC1_CORE + CORE_MCI_HC_MODE));
	uart_puts_all(" mci_clk=");
	uart_put_hex64(mmio_r32(SDHC1_CORE + CORE_MCI_CLK));
	uart_puts_all(" mci_pwr=");
	uart_put_hex64(mmio_r32(SDHC1_CORE + CORE_MCI_POWER));
	uart_puts_all(" vnd=");
	uart_put_hex64(mmio_r32(SDHC1_BASE + VENDOR_SPEC_FUNC));
	uart_puts_all(" hc2=");
	uart_put_hex64(mmio_r16(SDHC1_BASE + SDHCI_HOST_CONTROL2));
	uart_puts_all(" caps=");
	uart_put_hex64(mmio_r32(SDHC1_BASE + SDHCI_CAPABILITIES));
	uart_puts_all("\r\n");
#endif
}

/* One 512-byte sector through the PIO buffer. The controller must already be
 * initialised: this is the primitive used both by the public single-sector
 * wrapper and by the bus-width upgrade, which runs before g_storage_ready is
 * set and therefore must not call mk_stage0_storage_init(). */
static int sdhci_read_pio(uint64_t lba, uint8_t *out512)
{
	uint32_t i;
	uint32_t w;
	uint32_t arg;

	if (out512 == 0) {
		return 0;
	}

	/* The controller must be idle before a new command is written. */
	if (wait_clear(SDHC1_BASE + SDHCI_PRESENT_STATE,
	               STATE_CMD_INHIBIT | STATE_DAT_INHIBIT) == 0) {
		uart_puts_all("[mk] emmc: busy\r\n");
		return 0;
	}

	/* Clear stale status before issuing, or the first poll returns the
	 * previous command's completion. */
	mmio_w32(SDHC1_BASE + SDHCI_INT_STATUS, 0xFFFFFFFFU);

	arg = g_block_addressed ? (uint32_t)lba : (uint32_t)(lba * 512ULL);

	/* The data timeout counter is set by sdhci_issue() for command-only
	 * transfers; this path writes the command register directly, so it
	 * must program it too. A leftover 0 means the shortest timeout and a
	 * 512-byte PIO read at 25 MHz is right at the edge. */
	mmio_w8(SDHC1_BASE + SDHCI_TIMEOUT_CONTROL, 0x0FU);
	mmio_w16(SDHC1_BASE + SDHCI_BLOCK_SIZE, 512U);
	mmio_w16(SDHC1_BASE + SDHCI_BLOCK_COUNT, 1U);
	mmio_w32(SDHC1_BASE + SDHCI_ARGUMENT, arg);
	mmio_w16(SDHC1_BASE + SDHCI_TRANSFER_MODE, XFER_READ);
	mmio_w16(SDHC1_BASE + SDHCI_COMMAND,
	         (uint16_t)((MMC_READ_SINGLE_BLOCK << 8) |
	                    CMD_RESP_LEN_48 | CMD_CRC_CHECK |
	                    CMD_INDEX_CHECK | CMD_DATA_PRESENT));

	if (wait_int(INT_CMD_COMPLETE) == 0) {
		uart_puts_all("[mk] emmc: CMD17 no completion int=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS));
		uart_puts_all(" pstate=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_PRESENT_STATE));
		uart_puts_all("\r\n");
		mk_stage0_storage_reset_lines();
		return 0;
	}
	if (wait_int(INT_BUF_READ_READY) == 0) {
		uart_puts_all("[mk] emmc: no read-ready int=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS));
		uart_puts_all(" pstate=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_PRESENT_STATE));
		uart_puts_all("\r\n");
		mk_stage0_storage_reset_lines();
		return 0;
	}

	/* PIO drain: 128 words of 4 bytes. The buffer port is not incrementing
	 * memory — read it repeatedly at the same address. Bytes are assembled
	 * explicitly so this does not depend on out512 being 4-byte aligned. */
	for (i = 0U; i < 128U; i++) {
		w = mmio_r32(SDHC1_BASE + SDHCI_BUFFER);
		out512[i * 4U + 0U] = (uint8_t)(w & 0xFFU);
		out512[i * 4U + 1U] = (uint8_t)((w >> 8) & 0xFFU);
		out512[i * 4U + 2U] = (uint8_t)((w >> 16) & 0xFFU);
		out512[i * 4U + 3U] = (uint8_t)((w >> 24) & 0xFFU);
	}

	(void)wait_int(INT_XFER_COMPLETE);
	mmio_w32(SDHC1_BASE + SDHCI_INT_STATUS, 0xFFFFFFFFU);
	return 1;
}

int mk_stage0_storage_read_sector(uint64_t lba, uint8_t *out512)
{
	if (out512 == 0) {
		return 0;
	}
	if (mk_stage0_storage_init() == 0) {
		return 0;
	}
	return sdhci_read_pio(lba, out512);
}

/* Multi-block read through ADMA2 with auto CMD23, the read counterpart of
 * sdhci_write_adma(). The MSM8953 data engine drives both directions this way;
 * CMD17 PIO remains the fallback for the last odd sector and for controllers
 * that do not advertise ADMA2. */
static int sdhci_read_adma(uint64_t lba, uint8_t *out, uint32_t count)
{
	uint32_t i;
	uint32_t st;
	uint32_t arg;

	if (count == 0U || count > ADMA_CHUNK_SECTORS || out == 0 ||
	    g_adma_ok == 0U) {
		return 0;
	}

	if (!wait_clear(SDHC1_BASE + SDHCI_PRESENT_STATE,
	                STATE_CMD_INHIBIT | STATE_DAT_INHIBIT)) {
		uart_puts_all("[mk] emmc: adma read busy\r\n");
		return 0;
	}
	mmio_w32(SDHC1_BASE + SDHCI_INT_STATUS, 0xFFFFFFFFU);

	adma2_fill(out, count * 512U);

	arg = g_block_addressed ? (uint32_t)lba : (uint32_t)(lba * 512ULL);

	mmio_w8(SDHC1_BASE + SDHCI_TIMEOUT_CONTROL, 0x0FU);
	mmio_w16(SDHC1_BASE + SDHCI_BLOCK_SIZE, 512U);
	mmio_w16(SDHC1_BASE + SDHCI_BLOCK_COUNT, (uint16_t)count);
	mmio_w32(SDHC1_BASE + SDHCI_ARGUMENT, arg);
	/* Auto CMD23 takes its argument from Argument 2. */
	mmio_w32(SDHC1_BASE + SDHCI_ARG2, count);
	mmio_w32(SDHC1_BASE + SDHCI_ADMA_ADDRESS,
	         (uint32_t)(unsigned long)&g_adma_desc[0]);
	mmio_w16(SDHC1_BASE + SDHCI_TRANSFER_MODE,
	         (uint16_t)(XFER_DMA_EN | XFER_READ | XFER_BLOCK_COUNT_EN |
	                    XFER_MULTI | XFER_AUTO_CMD23));
	mmio_w16(SDHC1_BASE + SDHCI_COMMAND,
	         (uint16_t)((MMC_READ_MULTIPLE_BLOCK << 8) |
	                    CMD_RESP_LEN_48 | CMD_CRC_CHECK |
	                    CMD_INDEX_CHECK | CMD_DATA_PRESENT));

	if (!wait_int(INT_CMD_COMPLETE)) {
		uart_puts_all("[mk] emmc: adma read cmd failed int=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS));
		uart_puts_all(" pstate=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_PRESENT_STATE));
		uart_puts_all("\r\n");
		mk_stage0_storage_reset_lines();
		return 0;
	}

	/* Transfer Complete outranks a simultaneous Data Timeout in the
	 * SDHCI error rules, so test it first. */
	st = 0U;
	for (i = 0U; i < POLL_LIMIT; i++) {
		st = mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS);
		if ((st & INT_XFER_COMPLETE) != 0U) {
			break;
		}
		if ((st & INT_ERROR) != 0U) {
			break;
		}
	}
	if ((st & INT_XFER_COMPLETE) == 0U) {
		uart_puts_all("[mk] emmc: adma read xfer failed int=");
		uart_puthex64_all(st);
		uart_puts_all(" pstate=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_PRESENT_STATE));
		uart_puts_all(" r1=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_RESPONSE));
		uart_puts_all("\r\n");
		mk_stage0_storage_reset_lines();
		return 0;
	}

	mmio_w32(SDHC1_BASE + SDHCI_INT_STATUS, 0xFFFFFFFFU);
	return 1;
}

int mk_stage0_storage_read_sectors(uint64_t lba, uint8_t *out,
                                   uint32_t sector_count)
{
	if (out == 0 || sector_count == 0U) {
		return 0;
	}
	if (mk_stage0_storage_init() == 0) {
		return 0;
	}

	while (sector_count != 0U) {
		uint32_t todo = (sector_count > ADMA_CHUNK_SECTORS)
		                    ? ADMA_CHUNK_SECTORS : sector_count;
		uint32_t n;

		/* ADMA2 descriptors address words. Every caller in stage0
		 * passes an aligned load buffer, but do not assume it. */
		if (todo > 1U && g_adma_ok != 0U && g_adma_read_ok != 0U &&
		    (((uintptr_t)out) & 0x3U) == 0U) {
			if (sdhci_read_adma(lba, out, todo)) {
				lba += (uint64_t)todo;
				out += (uint64_t)todo * 512U;
				sector_count -= todo;
				pet_wdt();
				continue;
			}
			g_adma_read_ok = 0U;
			uart_puts_all("[mk] emmc: ADMA read unavailable, using PIO\r\n");
		}

		for (n = 0U; n < todo; n++) {
			if (!sdhci_read_pio(lba + n, out + (uint64_t)n * 512U)) {
				return 0;
			}
		}
		lba += (uint64_t)todo;
		out += (uint64_t)todo * 512U;
		sector_count -= todo;
		pet_wdt();
	}
	return 1;
}

/* ------------------------------------------------------------------ */
/* Bus width / timing upgrade                                          */
/* ------------------------------------------------------------------ */

#if defined(MK_SOC_MSM8953)
/* The GPT header plus its partition entries are stable for the whole boot.
 * Reading 16 sectors at the known-good setting and again after each switch is
 * cheap (~8 KiB) and catches marginal timing that a single sector would miss. */
#define BUS_PROBE_SECTORS 16U
static uint8_t g_bus_before[BUS_PROBE_SECTORS * 512U]
	__attribute__((aligned(4)));
static uint8_t g_bus_after[BUS_PROBE_SECTORS * 512U]
	__attribute__((aligned(4)));

static int sdhci_read_probe(uint8_t *dst)
{
	uint32_t s;

	for (s = 0U; s < BUS_PROBE_SECTORS; s++) {
		if (!sdhci_read_pio(1U + s, dst + s * 512U)) {
			return 0;
		}
	}
	return 1;
}

/* HOST_CONTROL carries the data width and the legacy high-speed bit;
 * HOST_CONTROL2 UHS bits select SDR25 on this controller. The SD clock is
 * stopped across the change, as lk2nd's eMMC high-speed path does: the card
 * and host must not sample a half-switched bus. */
static void sdhci_set_host_bus(uint32_t width_bits, int high_speed)
{
	uint32_t clk = mmio_r32(SDHC1_BASE + SDHCI_CLOCK_CONTROL);
	uint8_t hc = 0U;
	uint16_t hc2;

	mmio_w32(SDHC1_BASE + SDHCI_CLOCK_CONTROL, clk & ~CLK_SD_EN);

	if (g_adma_ok != 0U) {
		hc = HOST_CTRL_DMA_ADMA2_32;
	}
	hc = (uint8_t)(hc | (uint8_t)width_bits);
	if (high_speed) {
		hc = (uint8_t)(hc | HOST_CTRL_HIGH_SPEED);
	}
	mmio_w8(SDHC1_BASE + SDHCI_HOST_CONTROL, hc);

	/* Only the UHS mode field changes; preserve signalling-voltage and
	 * other bits the controller may have been programmed with. */
	hc2 = (uint16_t)(mmio_r16(SDHC1_BASE + SDHCI_HOST_CONTROL2) &
	                 (uint16_t)~0x0007U);
	if (high_speed) {
		hc2 = (uint16_t)(hc2 | 0x0001U);
	}
	mmio_w16(SDHC1_BASE + SDHCI_HOST_CONTROL2, hc2);

	mmio_w32(SDHC1_BASE + SDHCI_CLOCK_CONTROL, clk);
}

static int sdhci_verify_bus(void)
{
	uint32_t i;

	if (!sdhci_read_probe(g_bus_after)) {
		return 0;
	}
	for (i = 0U; i < sizeof(g_bus_after); i++) {
		if (g_bus_after[i] != g_bus_before[i]) {
			return 0;
		}
	}
	return 1;
}

static int sdhci_revert_bus(void)
{
	(void)sdhci_set_clock_khz(25000U);
	(void)sdhci_switch(183U, 0U);
	sdhci_set_host_bus(0U, 0);
	(void)sdhci_switch(185U, 0U);
	if (!sdhci_verify_bus()) {
		uart_puts_all("[mk] emmc: default bus verify failed\r\n");
		return 0;
	}
	uart_puts_all("[mk] emmc: default 1-bit 25 MHz restored\r\n");
	return 1;
}

/* Daisy's card is capable of far more than the 1-bit default-speed mode the
 * identification sequence leaves it in, and the kernel reads it at ~90 MB/s.
 * Moving to 8-bit at 25 MHz alone cuts the kernel/initramfs transfer by ~8x;
 * 52 MHz high speed doubles that again. Every step is verified by re-reading
 * the partition table, and each failure falls back to the last known-good
 * configuration rather than leaving a half-switched bus behind. */
static int sdhci_upgrade_bus(void)
{
	uint32_t width_bits;

	if (!sdhci_read_probe(g_bus_before)) {
		uart_puts_all("[mk] emmc: upgrade skipped (probe read failed)\r\n");
		return 0;
	}

	if (sdhci_switch(183U, 2U)) {           /* BUS_WIDTH = 8 bit */
		width_bits = HOST_CTRL_8BIT;
	} else if (sdhci_switch(183U, 1U)) {    /* BUS_WIDTH = 4 bit */
		width_bits = HOST_CTRL_4BIT;
	} else {
		uart_puts_all("[mk] emmc: wide bus rejected\r\n");
		return 0;
	}

	sdhci_set_host_bus(width_bits, 0);
	if (!sdhci_verify_bus()) {
		uart_puts_all("[mk] emmc: wide bus verify failed\r\n");
		(void)sdhci_revert_bus();
		return 0;
	}
	uart_puts_all(width_bits == HOST_CTRL_8BIT
	              ? "[mk] emmc: 8-bit bus\r\n"
	              : "[mk] emmc: 4-bit bus\r\n");

	if (!sdhci_switch(185U, 1U)) {          /* HS_TIMING = high speed */
		uart_puts_all("[mk] emmc: HS_TIMING rejected\r\n");
		return 1;
	}

	sdhci_set_host_bus(width_bits, 1);
	if (!sdhci_set_clock_khz(52000U) || !sdhci_verify_bus()) {
		uart_puts_all("[mk] emmc: high speed failed, back to 25 MHz\r\n");
		(void)sdhci_set_clock_khz(25000U);
		sdhci_set_host_bus(width_bits, 0);
		(void)sdhci_switch(185U, 0U);
		if (!sdhci_verify_bus()) {
			(void)sdhci_revert_bus();
			return 0;
		}
		return 1;
	}

	uart_puts_all("[mk] emmc: high speed ready\r\n");
	return 1;
}
#endif /* MK_SOC_MSM8953 */

/* ------------------------------------------------------------------ */
/* Write path                                                          */
/* ------------------------------------------------------------------ */

/* Build an ADMA2 descriptor chain for one transfer. Every descriptor covers
 * at most 64 KiB; a length of zero encodes 65536 bytes. The table is static
 * and sized so ADMA_CHUNK_SECTORS always fits. */
static void adma2_fill(const uint8_t *in, uint32_t bytes)
{
	uint32_t n = 0U;

	while (bytes != 0U) {
		uint32_t chunk = (bytes > 65536U) ? 65536U : bytes;

		g_adma_desc[n].addr = (uint32_t)(unsigned long)in;
		g_adma_desc[n].len = (chunk == 65536U) ? 0U : (uint16_t)chunk;
		g_adma_desc[n].attr = ADMA_ATTR_VALID | ADMA_ATTR_DATA;
		in += chunk;
		bytes -= chunk;
		n++;
	}
	g_adma_desc[n - 1U].attr |= ADMA_ATTR_END;
}

/* Multi-block write through ADMA2 with auto CMD23, following lk2nd's
 * msm_shared/sdhci.c. PIO CMD25 is not usable here: BUF_WRITE_READY never
 * asserts and the data phase stalls. CMD23 tells the card the block count up
 * front, which is what the MSM8953 data engine expects for writes. */
static int sdhci_write_adma(uint64_t lba, const uint8_t *in, uint32_t count)
{
	uint32_t i;
	uint32_t st;
	uint32_t arg;

	if (count == 0U || count > ADMA_CHUNK_SECTORS || count > 0xFFFFU ||
	    in == 0 || g_adma_ok == 0U) {
		return 0;
	}
	if (mk_stage0_storage_init() == 0) {
		return 0;
	}

	if (!wait_clear(SDHC1_BASE + SDHCI_PRESENT_STATE,
	                STATE_CMD_INHIBIT | STATE_DAT_INHIBIT)) {
		uart_puts_all("[mk] emmc: adma write busy\r\n");
		return 0;
	}
	mmio_w32(SDHC1_BASE + SDHCI_INT_STATUS, 0xFFFFFFFFU);

	adma2_fill(in, count * 512U);

	arg = g_block_addressed ? (uint32_t)lba : (uint32_t)(lba * 512ULL);

	mmio_w8(SDHC1_BASE + SDHCI_TIMEOUT_CONTROL, 0x0FU);
	mmio_w16(SDHC1_BASE + SDHCI_BLOCK_SIZE, 512U);
	mmio_w16(SDHC1_BASE + SDHCI_BLOCK_COUNT, (uint16_t)count);
	mmio_w32(SDHC1_BASE + SDHCI_ARGUMENT, arg);
	/* Auto CMD23 takes its argument from Argument 2. */
	mmio_w32(SDHC1_BASE + SDHCI_ARG2, count);
	mmio_w32(SDHC1_BASE + SDHCI_ADMA_ADDRESS,
	         (uint32_t)(unsigned long)&g_adma_desc[0]);
	mmio_w16(SDHC1_BASE + SDHCI_TRANSFER_MODE,
	         (uint16_t)(XFER_DMA_EN | XFER_WRITE | XFER_BLOCK_COUNT_EN |
	                    XFER_MULTI | XFER_AUTO_CMD23));
	mmio_w16(SDHC1_BASE + SDHCI_COMMAND,
	         (uint16_t)((MMC_WRITE_MULTIPLE_BLOCK << 8) |
	                    CMD_RESP_LEN_48 | CMD_CRC_CHECK |
	                    CMD_INDEX_CHECK | CMD_DATA_PRESENT));

	/* The completion bit belongs to CMD25; CMD23 is issued by the
	 * controller beforehand. */
	if (!wait_int(INT_CMD_COMPLETE)) {
		uart_puts_all("[mk] emmc: adma cmd failed int=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS));
		uart_puts_all(" pstate=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_PRESENT_STATE));
		uart_puts_all("\r\n");
		mk_stage0_storage_reset_lines();
		return 0;
	}

	/* Transfer Complete outranks a simultaneous Data Timeout in the
	 * SDHCI error rules, so test it first. */
	st = 0U;
	for (i = 0U; i < POLL_LIMIT; i++) {
		st = mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS);
		if ((st & INT_XFER_COMPLETE) != 0U) {
			break;
		}
		if ((st & INT_ERROR) != 0U) {
			break;
		}
	}
	if ((st & INT_XFER_COMPLETE) == 0U) {
		uart_puts_all("[mk] emmc: adma xfer failed int=");
		uart_puthex64_all(st);
		uart_puts_all(" pstate=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_PRESENT_STATE));
		uart_puts_all(" r1=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_RESPONSE));
		uart_puts_all("\r\n");
		mk_stage0_storage_reset_lines();
		return 0;
	}

	mmio_w32(SDHC1_BASE + SDHCI_INT_STATUS, 0xFFFFFFFFU);
	return 1;
}

/* Single-sector write through the PIO buffer. CMD24 is the one write path
 * that behaves on this controller without ADMA; it is used for the tail of an
 * image whose length is not a whole number of ADMA chunks. */
static int sdhci_write_single(uint64_t lba, const uint8_t *in)
{
	uint32_t w;
	uint32_t arg;

	if (in == 0) {
		return 0;
	}
	if (mk_stage0_storage_init() == 0) {
		return 0;
	}

	if (!wait_clear(SDHC1_BASE + SDHCI_PRESENT_STATE,
	                STATE_CMD_INHIBIT | STATE_DAT_INHIBIT)) {
		uart_puts_all("[mk] emmc: write busy\r\n");
		return 0;
	}
	mmio_w32(SDHC1_BASE + SDHCI_INT_STATUS, 0xFFFFFFFFU);

	arg = g_block_addressed ? (uint32_t)lba : (uint32_t)(lba * 512ULL);

	mmio_w8(SDHC1_BASE + SDHCI_TIMEOUT_CONTROL, 0x0FU);
	mmio_w16(SDHC1_BASE + SDHCI_BLOCK_SIZE, 512U);
	mmio_w16(SDHC1_BASE + SDHCI_BLOCK_COUNT, 1U);
	mmio_w32(SDHC1_BASE + SDHCI_ARGUMENT, arg);
	mmio_w16(SDHC1_BASE + SDHCI_TRANSFER_MODE, XFER_WRITE);
	mmio_w16(SDHC1_BASE + SDHCI_COMMAND,
	         (uint16_t)((MMC_WRITE_BLOCK << 8) |
	                    CMD_RESP_LEN_48 | CMD_CRC_CHECK |
	                    CMD_INDEX_CHECK | CMD_DATA_PRESENT));

	if (!wait_int(INT_CMD_COMPLETE)) {
		uart_puts_all("[mk] emmc: write cmd failed int=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS));
		uart_puts_all(" pstate=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_PRESENT_STATE));
		uart_puts_all("\r\n");
		mk_stage0_storage_reset_lines();
		return 0;
	}
	if (!wait_int(INT_BUF_WRITE_READY)) {
		uart_puts_all("[mk] emmc: write buf timeout int=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS));
		uart_puts_all(" pstate=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_PRESENT_STATE));
		uart_puts_all("\r\n");
		mk_stage0_storage_reset_lines();
		return 0;
	}
	for (w = 0U; w < 128U; w++) {
		uint32_t v = (uint32_t)in[0] |
		             ((uint32_t)in[1] << 8) |
		             ((uint32_t)in[2] << 16) |
		             ((uint32_t)in[3] << 24);
		mmio_w32(SDHC1_BASE + SDHCI_BUFFER, v);
		in += 4;
	}

	if (!wait_int(INT_XFER_COMPLETE)) {
		uart_puts_all("[mk] emmc: write xfer failed int=");
		uart_puthex64_all(mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS));
		uart_puts_all("\r\n");
		mk_stage0_storage_reset_lines();
		return 0;
	}

	mmio_w32(SDHC1_BASE + SDHCI_INT_STATUS, 0xFFFFFFFFU);
	return 1;
}

int mk_stage0_storage_write_sector(uint64_t lba, const uint8_t *in512)
{
	if (in512 == 0) {
		return 0;
	}
	return sdhci_write_single(lba, in512);
}

int mk_stage0_storage_write_sectors(uint64_t lba, const uint8_t *in,
                                    uint32_t sector_count)
{
	if (in == 0 || sector_count == 0U) {
		return 0;
	}

	/* Chunk so the block count fits 16 bits and the watchdog gets petted
	 * between transfers. ADMA2 carries everything above one sector; if the
	 * controller does not advertise ADMA2, fall back to CMD24 per sector
	 * (slow, but it is the only path that works without DMA). */
	while (sector_count != 0U) {
		uint32_t todo = (sector_count > ADMA_CHUNK_SECTORS)
		                    ? ADMA_CHUNK_SECTORS : sector_count;

		if (todo > 1U && g_adma_ok != 0U) {
			if (!sdhci_write_adma(lba, in, todo)) {
				return 0;
			}
		} else {
			uint32_t n;

			for (n = 0U; n < todo; n++) {
				if (!sdhci_write_single(lba + n,
				                        in + (uint64_t)n * 512U)) {
					return 0;
				}
			}
		}
		lba += (uint64_t)todo;
		in += (uint64_t)todo * 512U;
		sector_count -= todo;
		pet_wdt();
	}
	return 1;
}

int mk_stage0_storage_flush(void)
{
#if defined(MK_SOC_MSM8953)
	/* EXT_CSD FLUSH_CACHE (index 32). The switch helper already waits for
	 * READY_FOR_DATA, which is the only completion signal the card gives. */
	if (mk_stage0_storage_init() == 0) {
		return 0;
	}
	if (!sdhci_switch(32U, 1U)) {
		uart_puts_all("[mk] emmc: cache flush failed (continuing)\r\n");
	}
	return 1;
#else
	/* The SM6125 path leaves the card exactly as ABL configured it, so
	 * there is no known-good RCA for the switch's CMD13 poll. The write
	 * itself has already completed; skip the optional cache flush. */
	return 1;
#endif
}

/* Send CMD13 (SEND_STATUS) for a candidate RCA and print the card's reply.
 * CMD17 stalling with a clocked, present card means the card is not in the
 * transfer state — almost certainly deselected by ABL. R1 bits 12:9 carry the
 * state (3 = standby, 4 = transfer), so this says both whether the RCA is
 * right and what the card thinks it is doing. */
void mk_stage0_storage_probe_card(void)
{
	uint32_t rca;

	for (rca = 1U; rca <= 2U; rca++) {
		uint32_t i;
		uint32_t st;

		if (wait_clear(SDHC1_BASE + SDHCI_PRESENT_STATE,
		               STATE_CMD_INHIBIT) == 0) {
			uart_puts_all("[mk] emmc: probe: cmd inhibited\r\n");
			return;
		}
		mmio_w32(SDHC1_BASE + SDHCI_INT_STATUS, 0xFFFFFFFFU);
		mmio_w32(SDHC1_BASE + SDHCI_ARGUMENT, rca << 16);
		mmio_w16(SDHC1_BASE + SDHCI_TRANSFER_MODE, 0U);
		mmio_w16(SDHC1_BASE + SDHCI_COMMAND,
		         (uint16_t)((13U << 8) | CMD_RESP_LEN_48 |
		                    CMD_CRC_CHECK | CMD_INDEX_CHECK));

		for (i = 0U; i < POLL_LIMIT; i++) {
			st = mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS);
			if ((st & (INT_CMD_COMPLETE | INT_ERROR)) != 0U) {
				break;
			}
		}
		uart_puts_all("[mk] emmc: CMD13 rca=");
		uart_put_hex64(rca);
		uart_puts_all(" int=");
		uart_put_hex64(st);
		uart_puts_all(" r1=");
		uart_put_hex64(mmio_r32(SDHC1_BASE + SDHCI_RESPONSE));
		uart_puts_all(" (state=bits12:9)\r\n");
		mk_stage0_storage_reset_lines();
	}
}

void mk_stage0_storage_pet_wdt(void)
{
	/* ABL disables the APSS watchdog before jumping on ginkgo, but that
	 * has not been confirmed on daisy, and petting a disabled watchdog is
	 * harmless. A multi-megabyte ext2 read is exactly the kind of long
	 * path that must not be interrupted by a bite. */
	pet_wdt();
}
