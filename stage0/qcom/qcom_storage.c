/* qcom_storage.c — read-only eMMC access on SM6125 (trinket), for stage0.
 *
 * SM6125 sdhc_1 is an SDHCI-MSM v5 controller:
 *
 *     mmc@4744000 {
 *         compatible = "qcom,sm6125-sdhci", "qcom,sdhci-msm-v5";
 *         reg = <0x04744000 0x1000>,   // "hc"    standard SDHCI registers
 *               <0x04745000 0x1000>;   // "cqhci" command queue (unused here)
 *     };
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
 * So this issues CMD17 (READ_SINGLE_BLOCK) against the controller in the state
 * ABL left it, using PIO rather than ADMA so there are no descriptor tables or
 * cache-coherency concerns. It is slower than DMA and that is fine: stage0
 * reads a few megabytes (a kernel + an initramfs), once, at boot.
 *
 * Everything here is polled — stage0 runs with interrupts off.
 */

#include "qcom_storage.h"
#include "qcom_uart.h"

#define SDHC1_BASE      0x04744000UL

/* Standard SDHCI register offsets (SD Host Controller Spec 3.00). */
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

/* PRESENT_STATE bits */
#define STATE_CMD_INHIBIT       (1U << 0)
#define STATE_DAT_INHIBIT       (1U << 1)
#define STATE_BUF_READ_ENABLE   (1U << 11)

/* INT_STATUS bits */
#define INT_CMD_COMPLETE        (1U << 0)
#define INT_XFER_COMPLETE       (1U << 1)
#define INT_BUF_READ_READY      (1U << 5)
#define INT_ERROR               (1U << 15)

/* COMMAND register encoding */
#define CMD_RESP_LEN_48         (2U << 0)
#define CMD_CRC_CHECK           (1U << 3)
#define CMD_INDEX_CHECK         (1U << 4)
#define CMD_DATA_PRESENT        (1U << 5)
#define MMC_READ_SINGLE_BLOCK   17U

/* TRANSFER_MODE bits */
#define XFER_READ               (1U << 4)

/* Long enough for a slow card, short enough that a wedged controller does not
 * hang the boot forever. Pure spin — no timer is set up this early. */
#define POLL_LIMIT              2000000U

static uint8_t g_storage_ready;
/* Byte- vs block-addressed: cards >2GB are block addressed. eMMC on this phone
 * is far larger, so LBA is passed directly. Kept explicit rather than assumed. */
static uint8_t g_block_addressed = 1U;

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

int mk_stage0_storage_init(void)
{
	uint32_t caps;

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

	g_storage_ready = 1U;
	uart_puts_all("[mk] emmc: using the controller as ABL left it\r\n");
	return 1;
}

int mk_stage0_storage_read_sector(uint64_t lba, uint8_t *out512)
{
	uint32_t i;
	uint32_t w;
	uint32_t arg;

	if (out512 == 0) {
		return 0;
	}
	if (mk_stage0_storage_init() == 0) {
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

	mmio_w16(SDHC1_BASE + SDHCI_BLOCK_SIZE, 512U);
	mmio_w16(SDHC1_BASE + SDHCI_BLOCK_COUNT, 1U);
	mmio_w32(SDHC1_BASE + SDHCI_ARGUMENT, arg);
	mmio_w16(SDHC1_BASE + SDHCI_TRANSFER_MODE, XFER_READ);
	mmio_w16(SDHC1_BASE + SDHCI_COMMAND,
	         (uint16_t)((MMC_READ_SINGLE_BLOCK << 8) |
	                    CMD_RESP_LEN_48 | CMD_CRC_CHECK |
	                    CMD_INDEX_CHECK | CMD_DATA_PRESENT));

	if (wait_int(INT_CMD_COMPLETE) == 0) {
		uart_puts_all("[mk] emmc: CMD17 no completion\r\n");
		return 0;
	}
	if (wait_int(INT_BUF_READ_READY) == 0) {
		uart_puts_all("[mk] emmc: no read-ready\r\n");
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

void mk_stage0_storage_pet_wdt(void)
{
	/* No-op: ABL disables the APSS watchdog before jumping to the boot
	 * image. See the note in qcom_storage.h before making this do work. */
}
