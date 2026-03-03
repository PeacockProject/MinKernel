#include <stdint.h>

#define FDT_MAGIC 0xd00dfeedU
#define FDT_BEGIN_NODE 1U
#define FDT_END_NODE 2U
#define FDT_PROP 3U
#define FDT_NOP 4U
#define FDT_END 9U
#define MAX_FDT_DEPTH 32

typedef struct {
	uint64_t addr;
	uint64_t size;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	const char *format;
} simplefb_info_t;

/* MediaTek TOPRGU watchdog (from upstream mtk_wdt driver). */
#define MTK_WDT_MODE 0x00U
#define MTK_WDT_MODE_EN (1U << 0)
#define MTK_WDT_MODE_EXRST_EN (1U << 2)
#define MTK_WDT_MODE_IRQ_EN (1U << 3)
#define MTK_WDT_MODE_AUTO_START (1U << 4)
#define MTK_WDT_MODE_DUAL_EN (1U << 6)
#define MTK_WDT_MODE_KEY 0x22000000U
#define MTK_WDT_LENGTH 0x04U
#define MTK_WDT_LENGTH_KEY 0x8U
#define MTK_WDT_RST 0x08U
#define MTK_WDT_RST_RELOAD 0x1971U
#define MTK_WDT_INTERVAL 0x10U
#define MTK_WDT_SWRST 0x14U
#define MTK_WDT_SWRST_KEY 0x1209U
#define MTK_WDT_NONRST2 0x24U
#define MTK_WDT_NONRST2_BOOTMODE_MASK 0x0fU
#define MTK_WDT_NONRST2_STAGE_MASK 0xe0000000U
#define MTK_WDT_NONRST2_STAGE_LK 0x40000000U
#define MTK_WDT_BYPASS_PWR_KEY (1U << 13)
#define MTK_WDT_REQ_MODE 0x30U
#define MTK_WDT_REQ_MODE_RECOVERY_SEQ 0x33040002U
#define MTK_WDT_REQ_IRQ_EN 0x34U
#define MTK_WDT_REQ_IRQ_EN_RECOVERY_MASK 0xfffbfffdU
#define MTK_WDT_REQ_IRQ_EN_RECOVERY_SEQ 0x44000000U
#define MTK_WDT_LENGTH_VALUE(n) ((uint32_t) (n) << 11)
#define MTK_BOOTMODE_RECOVERY 2U

/* MediaTek MSDC0 (eMMC) for writing a minimal BCB into para. */
#define MTK_MSDC0_BASE 0x11230000ULL
#define MSDC_CFG 0x00U
#define MSDC_INT 0x0cU
#define MSDC_FIFOCS 0x14U
#define MSDC_TXDATA 0x18U
#define SDC_CFG 0x30U
#define SDC_CMD 0x34U
#define SDC_ARG 0x38U
#define SDC_STS 0x3cU
#define SDC_BLK_NUM 0x50U

#define MSDC_CFG_PIO (1U << 3)
#define MSDC_FIFOCS_TXCNT_MASK (0xffU << 16)
#define MSDC_FIFOCS_CLR (1U << 31)
#define MSDC_INT_CMDRDY (1U << 8)
#define MSDC_INT_CMDTMO (1U << 9)
#define MSDC_INT_RSPCRCERR (1U << 10)
#define MSDC_INT_XFER_COMPL (1U << 12)
#define MSDC_INT_DATTMO (1U << 14)
#define MSDC_INT_DATCRCERR (1U << 15)
#define MSDC_INT_DATA_MASK (MSDC_INT_XFER_COMPL | MSDC_INT_DATTMO | MSDC_INT_DATCRCERR)
#define MSDC_INT_CMD_MASK (MSDC_INT_CMDRDY | MSDC_INT_CMDTMO | MSDC_INT_RSPCRCERR)
#define SDC_STS_SDCBUSY (1U << 0)
#define SDC_STS_CMDBUSY (1U << 1)
#define SDC_CFG_BUSWIDTH_MASK (0x3U << 16)
#define SDC_CFG_BUSWIDTH_8BIT (0x2U << 16)

#define MMC_CMD24_WRITE_BLOCK 24U
#define MMC_RSP_R1 1U
#define MMC_RAWCMD(opcode, resp, blklen) \
	(((opcode) & 0x3fU) | (((resp) & 0x7U) << 7) | (((blklen) & 0xfffU) << 16) | (1U << 13) | (1U << 11))

#ifndef MK_DEVICE_PHOENIX_BOOTSTAGE
#define MK_DEVICE_PHOENIX_BOOTSTAGE ((const char *) 0)
#endif

#ifndef MK_DEVICE_PHOENIX_PRIMARY_PARTITION
#define MK_DEVICE_PHOENIX_PRIMARY_PARTITION ((const char *) 0)
#endif

#ifndef MK_DEVICE_PHOENIX_FALLBACK_PARTITION
#define MK_DEVICE_PHOENIX_FALLBACK_PARTITION ((const char *) 0)
#endif

#ifndef MK_DEVICE_PHOENIX_RECORD_MAGIC
#define MK_DEVICE_PHOENIX_RECORD_MAGIC ((const char *) 0)
#endif

#ifndef MK_DEVICE_PHOENIX_UFS_OFFSET
#define MK_DEVICE_PHOENIX_UFS_OFFSET 0ULL
#endif

#ifndef MK_DEVICE_PHOENIX_EMMC_OFFSET
#define MK_DEVICE_PHOENIX_EMMC_OFFSET 0ULL
#endif

#ifndef MK_DEVICE_BCB_PARA_LBA
#define MK_DEVICE_BCB_PARA_LBA 0ULL
#endif

static uint64_t g_wdt_base;
static int g_wdt_active;

static uint32_t be32_read(const uint8_t *p)
{
	return ((uint32_t) p[0] << 24) |
	       ((uint32_t) p[1] << 16) |
	       ((uint32_t) p[2] << 8) |
	       (uint32_t) p[3];
}

static uint64_t be64_read(const uint8_t *p)
{
	uint64_t hi = be32_read(p);
	uint64_t lo = be32_read(p + 4);
	return (hi << 32) | lo;
}

static uint32_t str_len(const char *s)
{
	uint32_t n = 0;
	while (s != 0 && s[n] != '\0') {
		n++;
	}
	return n;
}

static int str_eq(const char *a, const char *b)
{
	uint32_t i = 0;
	if (a == 0 || b == 0) {
		return 0;
	}
	while (a[i] != '\0' && b[i] != '\0') {
		if (a[i] != b[i]) {
			return 0;
		}
		i++;
	}
	return a[i] == b[i];
}

static int str_contains(const char *s, const char *needle)
{
	uint32_t i;
	uint32_t nlen;

	if (s == 0 || needle == 0) {
		return 0;
	}
	nlen = str_len(needle);
	if (nlen == 0) {
		return 1;
	}
	for (i = 0; s[i] != '\0'; i++) {
		uint32_t j = 0;
		while (needle[j] != '\0' && s[i + j] != '\0' && s[i + j] == needle[j]) {
			j++;
		}
		if (j == nlen) {
			return 1;
		}
	}
	return 0;
}

static int value_has_string(const uint8_t *buf, uint32_t len, const char *needle)
{
	uint32_t i = 0;
	while (i < len) {
		const char *s = (const char *) (buf + i);
		uint32_t l = 0;
		while (i + l < len && s[l] != '\0') {
			l++;
		}
		if (l > 0 && (str_eq(s, needle) || str_contains(s, needle))) {
			return 1;
		}
		i += l + 1;
	}
	return 0;
}

static int fdt_find_chosen_prop(const void *fdt, const char *prop_name,
				const uint8_t **out_value, uint32_t *out_len)
{
	const uint8_t *base = (const uint8_t *) fdt;
	uint32_t off_struct;
	uint32_t off_strings;
	uint32_t size_struct;
	uint32_t size_strings;
	const uint8_t *p;
	const uint8_t *struct_end;
	const uint8_t *strings;
	const uint8_t *strings_end;
	uint8_t chosen_stack[MAX_FDT_DEPTH] = {0};
	int depth = -1;

	if (base == 0 || prop_name == 0 || out_value == 0 || out_len == 0) {
		return 0;
	}
	if (be32_read(base) != FDT_MAGIC) {
		return 0;
	}

	off_struct = be32_read(base + 8);
	off_strings = be32_read(base + 12);
	size_strings = be32_read(base + 32);
	size_struct = be32_read(base + 36);

	p = base + off_struct;
	struct_end = p + size_struct;
	strings = base + off_strings;
	strings_end = strings + size_strings;

	while (p + 4 <= struct_end) {
		uint32_t token = be32_read(p);
		p += 4;

		if (token == FDT_BEGIN_NODE) {
			const char *node_name = (const char *) p;

			depth++;
			if (depth >= MAX_FDT_DEPTH) {
				return 0;
			}
			chosen_stack[depth] = 0;
			if (depth == 1 && str_eq(node_name, "chosen")) {
				chosen_stack[depth] = 1;
			} else if (depth > 1 && chosen_stack[depth - 1] != 0) {
				chosen_stack[depth] = 1;
			}

			while (p < struct_end && *p != '\0') {
				p++;
			}
			if (p < struct_end) {
				p++;
			}
			while (((uintptr_t) p & 3U) != 0U && p < struct_end) {
				p++;
			}
			continue;
		}

		if (token == FDT_END_NODE) {
			if (depth >= 0) {
				depth--;
			}
			continue;
		}

		if (token == FDT_NOP) {
			continue;
		}

		if (token == FDT_END) {
			break;
		}

		if (token == FDT_PROP) {
			const uint8_t *value;
			uint32_t len;
			uint32_t nameoff;
			const char *name;

			if (p + 8 > struct_end) {
				return 0;
			}
			len = be32_read(p);
			nameoff = be32_read(p + 4);
			p += 8;
			value = p;
			p += len;
			while (((uintptr_t) p & 3U) != 0U && p < struct_end) {
				p++;
			}
			if (nameoff >= size_strings || strings + nameoff >= strings_end) {
				continue;
			}
			if (depth < 1 || chosen_stack[depth] == 0) {
				continue;
			}

			name = (const char *) (strings + nameoff);
			if (str_eq(name, prop_name)) {
				*out_value = value;
				*out_len = len;
				return 1;
			}
		}
	}

	return 0;
}

static const char *fdt_find_chosen_string(const void *fdt, const char *prop_name)
{
	const uint8_t *value = 0;
	uint32_t len = 0;

	if (!fdt_find_chosen_prop(fdt, prop_name, &value, &len) || len == 0) {
		return 0;
	}
	return (const char *) value;
}

static int fdt_find_chosen_u64(const void *fdt, const char *prop_name, uint64_t *out_value)
{
	const uint8_t *value = 0;
	uint32_t len = 0;

	if (out_value == 0) {
		return 0;
	}
	if (!fdt_find_chosen_prop(fdt, prop_name, &value, &len)) {
		return 0;
	}
	if (len >= 8) {
		*out_value = be64_read(value);
		return 1;
	}
	if (len >= 4) {
		*out_value = (uint64_t) be32_read(value);
		return 1;
	}
	return 0;
}

static uint32_t bpp_from_format(const char *fmt)
{
	if (fmt == 0) {
		return 4;
	}
	if (str_eq(fmt, "r5g6b5")) {
		return 2;
	}
	return 4;
}

static void parse_reg(const uint8_t *buf, uint32_t len, simplefb_info_t *info)
{
	if (len >= 16) {
		info->addr = be64_read(buf);
		info->size = be64_read(buf + 8);
	} else if (len >= 8) {
		info->addr = (uint64_t) be32_read(buf);
		info->size = (uint64_t) be32_read(buf + 4);
	} else if (len >= 4) {
		info->addr = (uint64_t) be32_read(buf);
	}
}

static __attribute__((unused)) int fdt_root_has_compatible(const void *fdt, const char *needle)
{
	const uint8_t *base = (const uint8_t *) fdt;
	uint32_t off_struct;
	uint32_t off_strings;
	uint32_t size_struct;
	uint32_t size_strings;
	const uint8_t *p;
	const uint8_t *struct_end;
	const uint8_t *strings;
	const uint8_t *strings_end;
	int depth = -1;

	if (base == 0 || needle == 0 || be32_read(base) != FDT_MAGIC) {
		return 0;
	}

	off_struct = be32_read(base + 8);
	off_strings = be32_read(base + 12);
	size_strings = be32_read(base + 32);
	size_struct = be32_read(base + 36);

	p = base + off_struct;
	struct_end = p + size_struct;
	strings = base + off_strings;
	strings_end = strings + size_strings;

	while (p + 4 <= struct_end) {
		uint32_t token = be32_read(p);
		p += 4;

		if (token == FDT_BEGIN_NODE) {
			depth++;
			while (p < struct_end && *p != '\0') {
				p++;
			}
			if (p < struct_end) {
				p++;
			}
			while (((uintptr_t) p & 3U) != 0U && p < struct_end) {
				p++;
			}
			continue;
		}
		if (token == FDT_END_NODE) {
			if (depth >= 0) {
				depth--;
			}
			continue;
		}
		if (token == FDT_NOP) {
			continue;
		}
		if (token == FDT_END) {
			break;
		}
		if (token != FDT_PROP) {
			continue;
		}

		if (p + 8 > struct_end) {
			return 0;
		}
		{
			uint32_t len = be32_read(p);
			uint32_t nameoff = be32_read(p + 4);
			const uint8_t *value;
			const char *name;

			p += 8;
			value = p;
			p += len;
			while (((uintptr_t) p & 3U) != 0U && p < struct_end) {
				p++;
			}

			if (nameoff >= size_strings || strings + nameoff >= strings_end) {
				continue;
			}
			name = (const char *) (strings + nameoff);
			if (depth == 0 && str_eq(name, "compatible") &&
			    value_has_string(value, len, needle)) {
				return 1;
			}
		}
	}

	return 0;
}

static __attribute__((unused)) int fdt_find_compatible_reg(const void *fdt, const char *needle,
				   uint64_t *out_base)
{
	const uint8_t *base = (const uint8_t *) fdt;
	uint32_t off_struct;
	uint32_t off_strings;
	uint32_t size_struct;
	uint32_t size_strings;
	const uint8_t *p;
	const uint8_t *struct_end;
	const uint8_t *strings;
	const uint8_t *strings_end;
	uint8_t match_stack[MAX_FDT_DEPTH] = {0};
	int depth = -1;

	if (base == 0 || needle == 0 || out_base == 0 || be32_read(base) != FDT_MAGIC) {
		return 0;
	}

	off_struct = be32_read(base + 8);
	off_strings = be32_read(base + 12);
	size_strings = be32_read(base + 32);
	size_struct = be32_read(base + 36);

	p = base + off_struct;
	struct_end = p + size_struct;
	strings = base + off_strings;
	strings_end = strings + size_strings;

	while (p + 4 <= struct_end) {
		uint32_t token = be32_read(p);
		p += 4;

		if (token == FDT_BEGIN_NODE) {
			depth++;
			if (depth >= MAX_FDT_DEPTH) {
				return 0;
			}
			match_stack[depth] = 0;
			while (p < struct_end && *p != '\0') {
				p++;
			}
			if (p < struct_end) {
				p++;
			}
			while (((uintptr_t) p & 3U) != 0U && p < struct_end) {
				p++;
			}
			continue;
		}
		if (token == FDT_END_NODE) {
			if (depth >= 0) {
				depth--;
			}
			continue;
		}
		if (token == FDT_NOP) {
			continue;
		}
		if (token == FDT_END) {
			break;
		}
		if (token != FDT_PROP) {
			continue;
		}

		if (p + 8 > struct_end) {
			return 0;
		}
		{
			uint32_t len = be32_read(p);
			uint32_t nameoff = be32_read(p + 4);
			const uint8_t *value;
			const char *name;
			simplefb_info_t reg;

			p += 8;
			value = p;
			p += len;
			while (((uintptr_t) p & 3U) != 0U && p < struct_end) {
				p++;
			}

			if (nameoff >= size_strings || strings + nameoff >= strings_end) {
				continue;
			}
			name = (const char *) (strings + nameoff);
			if (depth >= 0 && str_eq(name, "compatible") &&
			    value_has_string(value, len, needle)) {
				match_stack[depth] = 1;
				continue;
			}
			if (depth < 0 || match_stack[depth] == 0) {
				continue;
			}
			if (!str_eq(name, "reg")) {
				continue;
			}

			reg.addr = 0;
			reg.size = 0;
			reg.width = 0;
			reg.height = 0;
			reg.stride = 0;
			reg.format = 0;
			parse_reg(value, len, &reg);
			if (reg.addr != 0) {
				*out_base = reg.addr;
				return 1;
			}
		}
	}

	return 0;
}

static uint32_t mmio_read32(uint64_t addr)
{
	volatile uint32_t *p = (volatile uint32_t *) (uintptr_t) addr;
	return *p;
}

static void mmio_write32(uint64_t addr, uint32_t value)
{
	volatile uint32_t *p = (volatile uint32_t *) (uintptr_t) addr;
	*p = value;
	__asm__ volatile("dsb sy");
}

/* MTK uart (mt6577-compatible): 16550 register layout with reg-shift=2. */
#define MK_UART_THR_OFF 0x00U
#define MK_UART_LSR_OFF 0x14U
#define MK_UART_LSR_THRE 0x20U
#define MK_UART0_BASE 0x11002000ULL
#define MK_UART1_BASE 0x11003000ULL
#define MK_ENABLE_UART_LOG 1

static void uart_putc_one(uint64_t base, char c)
{
#if MK_ENABLE_UART_LOG
	uint32_t i;
	uint32_t lsr;

	for (i = 0; i < 100000U; i++) {
		lsr = mmio_read32(base + MK_UART_LSR_OFF);
		if ((lsr & MK_UART_LSR_THRE) != 0U) {
			break;
		}
	}

	/* Use 32-bit MMIO for MTK APB uart regs. */
	mmio_write32(base + MK_UART_THR_OFF, (uint32_t) (uint8_t) c);
#else
	(void) base;
	(void) c;
#endif
}

static void uart_putc_all(char c)
{
	uart_putc_one(MK_UART0_BASE, c);
}

static void uart_puts_all(const char *s)
{
	uint32_t i = 0;

	if (s == 0) {
		return;
	}
	while (s[i] != '\0') {
		uart_putc_all(s[i]);
		i++;
	}
}

static void uart_puthex64_all(uint64_t v)
{
	static const char hex[] = "0123456789abcdef";
	int i;

	for (i = 15; i >= 0; i--) {
		uint8_t n = (uint8_t) ((v >> ((uint32_t) i * 4U)) & 0x0fU);
		uart_putc_all(hex[n]);
	}
}

static void setup_wdt(const void *fdt)
{
	uint64_t base = 0x10007000ULL;
	uint32_t reg;
	(void) fdt;

	/*
	 * For this MT6765 path, use the known TOPRGU base directly. The earlier
	 * FDT walk here is the only code that runs between "payload entry" and the
	 * next UART line, and it has been the source of intermittent stalls.
	 */
	if (base == 0) {
		return;
	}

	reg = mmio_read32(base + MTK_WDT_MODE);
	reg &= ~MTK_WDT_MODE_EN;
	reg |= MTK_WDT_MODE_KEY;
	mmio_write32(base + MTK_WDT_MODE, reg);
	mmio_write32(base + MTK_WDT_RST, MTK_WDT_RST_RELOAD);

	g_wdt_base = base;
	g_wdt_active = 1;
}

static void pet_wdt(void)
{
	if (g_wdt_active != 0 && g_wdt_base != 0) {
		mmio_write32(g_wdt_base + MTK_WDT_RST, MTK_WDT_RST_RELOAD);
	}
}

static int wait_for_mask_clear(uint64_t addr, uint32_t mask, uint32_t max_iters)
{
	uint32_t i;

	for (i = 0; i < max_iters; i++) {
		if ((mmio_read32(addr) & mask) == 0U) {
			return 1;
		}
	}
	return 0;
}

static int wait_for_mask_set(uint64_t addr, uint32_t mask, uint32_t max_iters)
{
	uint32_t i;

	for (i = 0; i < max_iters; i++) {
		if ((mmio_read32(addr) & mask) != 0U) {
			return 1;
		}
	}
	return 0;
}

static int write_para_bcb_recovery(void)
{
	uint32_t data[128];
	uint32_t i;
	uint32_t rawcmd;
	uint32_t txcnt;
	uint64_t base = MTK_MSDC0_BASE;

	if (MK_DEVICE_BCB_PARA_LBA == 0ULL) {
		uart_puts_all("[mk] no BCB para LBA configured\r\n");
		return 0;
	}

	for (i = 0; i < 128U; i++) {
		data[i] = 0U;
	}
	data[0] = 0x746f6f62U; /* "boot" */
	data[1] = 0x6365722dU; /* "-rec" */
	data[2] = 0x7265766fU; /* "over" */
	data[3] = 0x00000079U; /* "y" */

	if (!wait_for_mask_clear(base + SDC_STS, SDC_STS_SDCBUSY | SDC_STS_CMDBUSY, 200000U)) {
		uart_puts_all("[mk] BCB write: controller busy\r\n");
		return 0;
	}

	mmio_write32(base + MSDC_INT, 0xffffffffU);
	mmio_write32(base + MSDC_FIFOCS, MSDC_FIFOCS_CLR);
	if (!wait_for_mask_clear(base + MSDC_FIFOCS, MSDC_FIFOCS_CLR, 200000U)) {
		uart_puts_all("[mk] BCB write: fifo clear timeout\r\n");
		return 0;
	}

	mmio_write32(base + MSDC_CFG, mmio_read32(base + MSDC_CFG) | MSDC_CFG_PIO);
	mmio_write32(base + SDC_CFG,
		   (mmio_read32(base + SDC_CFG) & ~SDC_CFG_BUSWIDTH_MASK) | SDC_CFG_BUSWIDTH_8BIT);
	mmio_write32(base + SDC_BLK_NUM, 1U);
	mmio_write32(base + SDC_ARG, (uint32_t) MK_DEVICE_BCB_PARA_LBA);

	rawcmd = MMC_RAWCMD(MMC_CMD24_WRITE_BLOCK, MMC_RSP_R1, 512U);
	mmio_write32(base + SDC_CMD, rawcmd);

	if (!wait_for_mask_set(base + MSDC_INT, MSDC_INT_CMD_MASK, 400000U)) {
		uart_puts_all("[mk] BCB write: cmd timeout\r\n");
		return 0;
	}
	if ((mmio_read32(base + MSDC_INT) & (MSDC_INT_CMDTMO | MSDC_INT_RSPCRCERR)) != 0U) {
		uart_puts_all("[mk] BCB write: cmd error\r\n");
		mmio_write32(base + MSDC_INT, MSDC_INT_CMD_MASK);
		return 0;
	}
	mmio_write32(base + MSDC_INT, MSDC_INT_CMD_MASK);

	for (i = 0; i < 128U; i++) {
		do {
			txcnt = (mmio_read32(base + MSDC_FIFOCS) & MSDC_FIFOCS_TXCNT_MASK) >> 16;
		} while (txcnt >= 128U);
		mmio_write32(base + MSDC_TXDATA, data[i]);
	}

	if (!wait_for_mask_set(base + MSDC_INT, MSDC_INT_DATA_MASK, 800000U)) {
		uart_puts_all("[mk] BCB write: data timeout\r\n");
		return 0;
	}
	if ((mmio_read32(base + MSDC_INT) & (MSDC_INT_DATTMO | MSDC_INT_DATCRCERR)) != 0U) {
		uart_puts_all("[mk] BCB write: data error\r\n");
		mmio_write32(base + MSDC_INT, MSDC_INT_DATA_MASK);
		return 0;
	}
	mmio_write32(base + MSDC_INT, MSDC_INT_DATA_MASK);
	uart_puts_all("[mk] BCB write: boot-recovery queued\r\n");
	return 1;
}

static void reboot_recovery_wdt(void)
{
	uint32_t reg_mode;
	uint32_t reg_interval;
	uint32_t reg_norst2;
	uint32_t reg_req_mode;
	uint32_t reg_req_irq;

	if (g_wdt_base == 0) {
		uart_puts_all("[mk] recovery reboot unavailable (no WDT)\r\n");
		for (;;) {
			__asm__ volatile("wfe");
		}
	}

	uart_puts_all("[mk] reboot -> recovery via TOPRGU\r\n");
	(void) write_para_bcb_recovery();

	/*
	 * Generic MTK reboot-mode uses the low nibble in NONRST2. Keep that set
	 * as a fallback, then follow the vendor LK reset sequence.
	 */
	reg_norst2 = mmio_read32(g_wdt_base + MTK_WDT_NONRST2);
	reg_norst2 &= ~MTK_WDT_NONRST2_BOOTMODE_MASK;
	reg_norst2 |= MTK_BOOTMODE_RECOVERY;
	mmio_write32(g_wdt_base + MTK_WDT_NONRST2, reg_norst2);

	/*
	 * Match vendor MTK LK (`FUN_000574bc`) rather than the generic Linux
	 * reboot-mode driver. That sequence touches TOPRGU + 0x10/0x24/0x30/0x34
	 * before asserting SWRST.
	 */
	reg_norst2 = mmio_read32(g_wdt_base + MTK_WDT_NONRST2);
	reg_norst2 &= ~MTK_WDT_NONRST2_STAGE_MASK;
	reg_norst2 |= MTK_WDT_NONRST2_STAGE_LK;
	mmio_write32(g_wdt_base + MTK_WDT_NONRST2, reg_norst2);

	reg_mode = mmio_read32(g_wdt_base + MTK_WDT_MODE);
	reg_mode = (reg_mode & 0xffffffb0U) | MTK_WDT_MODE_KEY | MTK_WDT_MODE_AUTO_START;
	mmio_write32(g_wdt_base + MTK_WDT_MODE, reg_mode);

	reg_norst2 = mmio_read32(g_wdt_base + MTK_WDT_NONRST2);
	reg_norst2 |= MTK_WDT_BYPASS_PWR_KEY;
	mmio_write32(g_wdt_base + MTK_WDT_NONRST2, reg_norst2);

	reg_interval = mmio_read32(g_wdt_base + MTK_WDT_INTERVAL);
	reg_interval = (reg_interval & 0xfffffff8U) | 5U;
	mmio_write32(g_wdt_base + MTK_WDT_INTERVAL, reg_interval);

	mmio_write32(g_wdt_base + MTK_WDT_LENGTH, MTK_WDT_LENGTH_VALUE(10U) | MTK_WDT_LENGTH_KEY);

	reg_req_mode = mmio_read32(g_wdt_base + MTK_WDT_REQ_MODE);
	reg_req_mode |= MTK_WDT_REQ_MODE_RECOVERY_SEQ;
	mmio_write32(g_wdt_base + MTK_WDT_REQ_MODE, reg_req_mode);

	reg_req_irq = mmio_read32(g_wdt_base + MTK_WDT_REQ_IRQ_EN);
	reg_req_irq = (reg_req_irq & MTK_WDT_REQ_IRQ_EN_RECOVERY_MASK) | MTK_WDT_REQ_IRQ_EN_RECOVERY_SEQ;
	mmio_write32(g_wdt_base + MTK_WDT_REQ_IRQ_EN, reg_req_irq);

	reg_mode = mmio_read32(g_wdt_base + MTK_WDT_MODE);
	reg_mode = (reg_mode & 0xfffffffdU) | (MTK_WDT_MODE_KEY | 0x5dU);
	mmio_write32(g_wdt_base + MTK_WDT_MODE, reg_mode);

	reg_norst2 = mmio_read32(g_wdt_base + MTK_WDT_NONRST2);
	reg_norst2 |= MTK_WDT_BYPASS_PWR_KEY;
	mmio_write32(g_wdt_base + MTK_WDT_NONRST2, reg_norst2);

	uart_puts_all("[mk] toprgu mode=0x");
	uart_puthex64_all(mmio_read32(g_wdt_base + MTK_WDT_MODE));
	uart_puts_all(" nonrst2=0x");
	uart_puthex64_all(mmio_read32(g_wdt_base + MTK_WDT_NONRST2));
	uart_puts_all(" interval=0x");
	uart_puthex64_all(mmio_read32(g_wdt_base + MTK_WDT_INTERVAL));
	uart_puts_all(" req_mode=0x");
	uart_puthex64_all(mmio_read32(g_wdt_base + MTK_WDT_REQ_MODE));
	uart_puts_all(" req_irq=0x");
	uart_puthex64_all(mmio_read32(g_wdt_base + MTK_WDT_REQ_IRQ_EN));
	uart_puts_all("\r\n");

	mmio_write32(g_wdt_base + MTK_WDT_RST, MTK_WDT_RST_RELOAD);
	mmio_write32(g_wdt_base + MTK_WDT_SWRST, MTK_WDT_SWRST_KEY);

	for (;;) {
		__asm__ volatile("");
	}
}

static void parse_simplefb_from_fdt(const void *fdt, simplefb_info_t *info)
{
	const uint8_t *base = (const uint8_t *) fdt;
	uint32_t off_struct;
	uint32_t off_strings;
	uint32_t size_struct;
	uint32_t size_strings;
	const uint8_t *p;
	const uint8_t *struct_end;
	const uint8_t *strings;
	const uint8_t *strings_end;
	uint8_t simple_stack[MAX_FDT_DEPTH] = {0};
	int depth = -1;

	if (base == 0 || info == 0) {
		return;
	}
	if (be32_read(base) != FDT_MAGIC) {
		return;
	}

	off_struct = be32_read(base + 8);
	off_strings = be32_read(base + 12);
	size_strings = be32_read(base + 32);
	size_struct = be32_read(base + 36);

	p = base + off_struct;
	struct_end = p + size_struct;
	strings = base + off_strings;
	strings_end = strings + size_strings;

	while (p + 4 <= struct_end) {
		uint32_t token = be32_read(p);
		p += 4;

		if (token == FDT_BEGIN_NODE) {
			depth++;
			if (depth >= MAX_FDT_DEPTH) {
				return;
			}
			simple_stack[depth] = 0;
			while (p < struct_end && *p != '\0') {
				p++;
			}
			if (p < struct_end) {
				p++;
			}
			while (((uintptr_t) p & 3U) != 0U && p < struct_end) {
				p++;
			}
			continue;
		}

		if (token == FDT_END_NODE) {
			if (depth >= 0) {
				depth--;
			}
			continue;
		}

		if (token == FDT_NOP) {
			continue;
		}

		if (token == FDT_END) {
			break;
		}

		if (token == FDT_PROP) {
			const uint8_t *value;
			uint32_t len;
			uint32_t nameoff;
			const char *name;
			if (p + 8 > struct_end) {
				return;
			}
			len = be32_read(p);
			nameoff = be32_read(p + 4);
			p += 8;
			value = p;
			p += len;
			while (((uintptr_t) p & 3U) != 0U && p < struct_end) {
				p++;
			}
			if (nameoff >= size_strings || strings + nameoff >= strings_end) {
				continue;
			}
			name = (const char *) (strings + nameoff);

			if (depth >= 0 && str_eq(name, "compatible") &&
			    value_has_string(value, len, "simple-framebuffer")) {
				simple_stack[depth] = 1;
				continue;
			}

			if (depth < 0 || simple_stack[depth] == 0) {
				continue;
			}

			if (str_eq(name, "reg")) {
				parse_reg(value, len, info);
			} else if (str_eq(name, "width") && len >= 4) {
				info->width = be32_read(value);
			} else if (str_eq(name, "height") && len >= 4) {
				info->height = be32_read(value);
			} else if (str_eq(name, "stride") && len >= 4) {
				info->stride = be32_read(value);
			} else if (str_eq(name, "format")) {
				info->format = (const char *) value;
			}
		}
	}
}

static void draw_pattern(const simplefb_info_t *info)
{
	volatile uint8_t *fb;
	uint32_t bpp;
	uint32_t x;
	uint32_t y;
	uint32_t w;
	uint32_t h;
	uint32_t stride;

	if (info == 0 || info->addr == 0) {
		return;
	}

	bpp = bpp_from_format(info->format);
	w = info->width;
	h = info->height;
	stride = info->stride;
	if (w == 0 || h == 0) {
		return;
	}
	if (stride == 0) {
		stride = w * bpp;
	}

	fb = (volatile uint8_t *) (uintptr_t) info->addr;

	for (y = 0; y < h; y++) {
		volatile uint8_t *line = fb + (uint64_t) y * (uint64_t) stride;
		for (x = 0; x < w; x++) {
			if (bpp == 2) {
				uint16_t c = (x < 8 || y < 8 || x > w - 9 || y > h - 9) ? 0xffffU : 0x07e0U;
				volatile uint16_t *p16 = (volatile uint16_t *) (line + x * 2U);
				*p16 = c;
			} else {
				volatile uint8_t *p32 = line + x * 4U;
				uint8_t r = (x < 8 || y < 8 || x > w - 9 || y > h - 9) ? 0xffU : (uint8_t) (x & 0xffU);
				uint8_t g = (uint8_t) (y & 0xffU);
				uint8_t b = 0x40U;
				/* B,G,R,A write works for common x8r8g8b8/a8r8g8b8 paths. */
				p32[0] = b;
				p32[1] = g;
				p32[2] = r;
				p32[3] = 0xffU;
			}
		}
	}

	__asm__ volatile("dsb sy");
	__asm__ volatile("isb");
}

void mk_payload_main(uint64_t fdt_ptr)
{
	volatile uint64_t delay;
	simplefb_info_t info;
	const char *phx_stage;
	const char *phx_partition;
	const char *phx_partition_fallback;
	const char *phx_magic;
	uint64_t phx_ufs_offset;
	uint64_t phx_emmc_offset;

	info.addr = 0;
	info.size = 0;
	info.width = 0;
	info.height = 0;
	info.stride = 0;
	info.format = 0;
	phx_stage = 0;
	phx_partition = 0;
	phx_partition_fallback = 0;
	phx_magic = 0;
	phx_ufs_offset = 0;
	phx_emmc_offset = 0;

	uart_puts_all("\r\n[mk] payload entry fdt=0x");
	uart_puthex64_all(fdt_ptr);
	uart_puts_all("\r\n");

	g_wdt_base = 0;
	g_wdt_active = 0;
	setup_wdt((const void *) (uintptr_t) fdt_ptr);
	uart_puts_all("[mk] wdt_base=0x");
	uart_puthex64_all(g_wdt_base);
	uart_puts_all("\r\n");
	parse_simplefb_from_fdt((const void *) (uintptr_t) fdt_ptr, &info);
	uart_puts_all("[mk] fb_addr=0x");
	uart_puthex64_all(info.addr);
	uart_puts_all(" fb_size=0x");
	uart_puthex64_all(info.size);
	uart_puts_all("\r\n");

	phx_stage = fdt_find_chosen_string((const void *) (uintptr_t) fdt_ptr,
					 "mk,phoenix-bootstage");
	phx_partition = fdt_find_chosen_string((const void *) (uintptr_t) fdt_ptr,
					    "mk,phoenix-reserve-partition");
	phx_partition_fallback =
		fdt_find_chosen_string((const void *) (uintptr_t) fdt_ptr,
				      "mk,phoenix-reserve-fallback-partition");
	phx_magic = fdt_find_chosen_string((const void *) (uintptr_t) fdt_ptr,
					"mk,phoenix-record-magic");
	(void) fdt_find_chosen_u64((const void *) (uintptr_t) fdt_ptr,
				 "mk,phoenix-reserve-offset-ufs", &phx_ufs_offset);
	(void) fdt_find_chosen_u64((const void *) (uintptr_t) fdt_ptr,
				 "mk,phoenix-reserve-offset-emmc", &phx_emmc_offset);
	if (phx_stage == 0) {
		phx_stage = MK_DEVICE_PHOENIX_BOOTSTAGE;
	}
	if (phx_partition == 0) {
		phx_partition = MK_DEVICE_PHOENIX_PRIMARY_PARTITION;
	}
	if (phx_partition_fallback == 0) {
		phx_partition_fallback = MK_DEVICE_PHOENIX_FALLBACK_PARTITION;
	}
	if (phx_magic == 0) {
		phx_magic = MK_DEVICE_PHOENIX_RECORD_MAGIC;
	}
	if (phx_ufs_offset == 0) {
		phx_ufs_offset = MK_DEVICE_PHOENIX_UFS_OFFSET;
	}
	if (phx_emmc_offset == 0) {
		phx_emmc_offset = MK_DEVICE_PHOENIX_EMMC_OFFSET;
	}

	uart_puts_all("[mk] phx_stage=");
	uart_puts_all(phx_stage != 0 ? phx_stage : "(none)");
	uart_puts_all(" part=");
	uart_puts_all(phx_partition != 0 ? phx_partition : "(none)");
	uart_puts_all(" fallback=");
	uart_puts_all(phx_partition_fallback != 0 ? phx_partition_fallback : "(none)");
	uart_puts_all("\r\n");
	uart_puts_all("[mk] phx_magic=");
	uart_puts_all(phx_magic != 0 ? phx_magic : "(none)");
	uart_puts_all(" ufs_off=0x");
	uart_puthex64_all(phx_ufs_offset);
	uart_puts_all(" emmc_off=0x");
	uart_puthex64_all(phx_emmc_offset);
	uart_puts_all("\r\n");
	draw_pattern(&info);

	/* Keep the visual flare path short; recovery handoff should be immediate. */
	for (delay = 0; delay < 2000000ULL; delay++) {
		if ((delay & 0x3fffULL) == 0) {
			pet_wdt();
		}
		__asm__ volatile("");
	}

	uart_puts_all("[mk] payload loop end\r\n");
	reboot_recovery_wdt();
}
