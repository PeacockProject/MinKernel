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
#define SDHCI_HOST_CONTROL      0x28
#define SDHCI_POWER_CONTROL     0x29
#define SDHCI_CLOCK_CONTROL     0x2C
#define SDHCI_SW_RESET          0x2F

/* SDHCI_CLOCK_CONTROL bits */
#define CLK_INTERNAL_EN         (1U << 0)
#define CLK_INTERNAL_STABLE     (1U << 1)
#define CLK_SD_EN               (1U << 2)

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
static inline uint8_t mmio_r8(unsigned long addr)
{
	return *(volatile uint8_t *)addr;
}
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

	g_storage_ready = 1U;
	uart_puts_all("[mk] emmc: using the controller as ABL left it\r\n");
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
	uart_puts_all(" pstate=");
	uart_put_hex64(mmio_r32(SDHC1_BASE + SDHCI_PRESENT_STATE));
	uart_puts_all(" hc=");
	uart_put_hex64(mmio_r32(SDHC1_BASE + SDHCI_HOST_CONTROL) & 0xFFFFU);
	uart_puts_all(" int=");
	uart_put_hex64(mmio_r32(SDHC1_BASE + SDHCI_INT_STATUS));
	uart_puts_all("\r\n");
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
		mk_stage0_storage_reset_lines();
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
	/* No-op: ABL disables the APSS watchdog before jumping to the boot
	 * image. See the note in qcom_storage.h before making this do work. */
}
