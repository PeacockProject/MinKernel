#include <stdint.h>
#include "mk_common.h"
#include "mk_fdt.h"
#include "mtk_panel.h"
#include "mk_wdt.h"
#include "mk_pmic.h"
#include "mtk_usb.h"
#include "mtk_gpio.h"
#include "mk_menu.h"

static void mk_ui_surface(volatile uint8_t *fb, uint32_t stride, uint32_t fb_w,
                          uint32_t fb_h, mk_menu_surface_t *out);
#include "mk_ui.h"

/* Timer functions from kernel_payload_main.c */
extern uint64_t read_cntfrq_el0(void);
extern uint64_t read_cntpct_el0(void);

/* ------------------------------------------------------------------ */
/* Keypad hardware codes                                               */
/* ------------------------------------------------------------------ */

#define KEY_VOLUMEUP 115U
#define KEY_VOLUMEDOWN 114U

#define KP_BASE 0x10010000ULL
#define KP_MEM1 0x0004U
#define KP_MEM2 0x0008U
#define KP_MEM3 0x000cU
#define KP_MEM4 0x0010U
#define KP_MEM5 0x0014U
#define KP_DEBOUNCE 0x0018U
#define KP_EN 0x0024U

/*
 * MT6789 (Galaxy A15) keypad node uses mediatek,hw-* property names and maps
 * hardware code 0 to KEY_VOLUMEDOWN; MT6765/A16 uses the older kpd-* names.
 * Volume-up is not in the A15 keypad map and comes from the MT6366 home key.
 */
#ifdef MK_SOC_MT6789
#define MK_KEYPAD_HW_MAP_NUM_PROP "mediatek,hw-map-num"
#define MK_KEYPAD_HW_INIT_MAP_PROP "mediatek,hw-init-map"
#else
#define MK_KEYPAD_HW_MAP_NUM_PROP "mediatek,kpd-hw-map-num"
#define MK_KEYPAD_HW_INIT_MAP_PROP "mediatek,kpd-hw-init-map"
#endif

/* ------------------------------------------------------------------ */
/* MediaTek OVL0 overlay plane registers                               */
/* ------------------------------------------------------------------ */

#ifdef MK_SOC_MT6789
/*
 * MT6789 display block.  Only the L0 register offsets have been verified
 * against the vendor mtk_disp_ovl driver; the A16 L3/EL2 layout below is not
 * assumed to exist here and must not be written.
 */
#define MTK_DISP_OVL0_BASE 0x14005000ULL
#define MTK_DISP_OVL0_2L_BASE 0x14006000ULL
#else
#define MTK_DISP_OVL0_BASE 0x1400b000ULL
#define MTK_DISP_OVL0_2L_BASE 0x1400c000ULL
#endif
#define MTK_DISP_OVL_TRIG 0x010U
#define MTK_DISP_OVL_SRC_CON 0x02cU
#define MTK_DISP_OVL_L0_CON 0x030U
#define MTK_DISP_OVL_L0_SRC_SIZE 0x038U
#define MTK_DISP_OVL_L0_OFFSET 0x03cU
#define MTK_DISP_OVL_L0_PITCH 0x044U
#define MTK_DISP_OVL_L0_ADDR 0x0f40U
#define MTK_DISP_OVL_L0_CLEAR 0x25cU
#define MTK_DISP_OVL_L3_CON 0x090U
#define MTK_DISP_OVL_L3_SRC_SIZE 0x098U
#define MTK_DISP_OVL_L3_OFFSET 0x09cU
#define MTK_DISP_OVL_L3_ADDR 0x0fa0U
#define MTK_DISP_OVL_L3_PITCH 0x0a4U
#define MTK_DISP_OVL_RDMA3_CTRL 0x120U
#define MTK_DISP_OVL_L3_CLEAR 0x268U
#define MTK_DISP_OVL_DATAPATH_EXT_CON 0x324U
#define MTK_DISP_OVL_EL2_CON 0x370U
#define MTK_DISP_OVL_EL2_SRC_SIZE 0x378U
#define MTK_DISP_OVL_EL2_OFFSET 0x37cU
#define MTK_DISP_OVL_EL2_ADDR 0x0fb8U
#define MTK_DISP_OVL_EL2_PITCH 0x384U
#define MTK_DISP_OVL_EL2_CLEAR 0x398U

#define MTK_OPPO_A16_WARNBUF_ADDR 0x41438fc0ULL
#define MTK_OPPO_A16_WARNBUF_WIDTH 720U
#define MTK_OPPO_A16_WARNBUF_HEIGHT 101U
#define MTK_OPPO_A16_WARNBUF_PITCH 1440U

#ifdef MK_SOC_MT6789
/*
 * Resolve the framebuffer the bootloader's OVL is actually scanning.  The
 * A15 boot tag gives us the start and size of the display carveout, but the
 * OVL may be pointed at either of its two pages.  We only read L0 state and
 * never reprogram OVL: A15 panel/DSI setup is owned by the bootloader.
 */
static void a15_ovl_resolve_fb(volatile uint8_t **fb, uint32_t w, uint32_t h,
			       uint32_t *stride, uint64_t fb_size)
{
	uint64_t base;
	uint64_t limit;
	uint32_t src0;
	uint32_t src2l;
	uint32_t addr0;
	uint32_t addr2l;
	uint32_t pitch0;
	uint32_t pitch2l;
	uint32_t s0;
	uint32_t s2;
	uint8_t valid0;
	uint8_t valid2l;
	uint8_t use;

	if (fb == 0 || *fb == 0 || stride == 0 || w == 0U || h == 0U) {
		return;
	}

	base = (uint64_t) (uintptr_t) *fb;
	limit = base + ((fb_size != 0U) ? fb_size :
			((uint64_t) (*stride) * (uint64_t) h));
	src0 = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_SRC_CON);
	src2l = mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_SRC_CON);
	addr0 = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_ADDR);
	addr2l = mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_ADDR);
	pitch0 = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_PITCH);
	pitch2l = mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_PITCH);

	s0 = *stride;
	if ((pitch0 & 0xffffU) >= (w * 4U) && (pitch0 & 0xffffU) <= (w * 6U)) {
		s0 = pitch0 & 0xffffU;
	}
	s2 = *stride;
	if ((pitch2l & 0xffffU) >= (w * 4U) && (pitch2l & 0xffffU) <= (w * 6U)) {
		s2 = pitch2l & 0xffffU;
	}
	valid0 = (((uint64_t) addr0 >= base) &&
		  (((uint64_t) addr0 + ((uint64_t) s0 * (uint64_t) h)) <= limit)) ? 1U : 0U;
	valid2l = (((uint64_t) addr2l >= base) &&
		   (((uint64_t) addr2l + ((uint64_t) s2 * (uint64_t) h)) <= limit)) ? 1U : 0U;

	use = 0U;
	if ((src0 & 0x1U) != 0U && valid0 != 0U) {
		use = 1U;
	} else if ((src2l & 0x1U) != 0U && valid2l != 0U) {
		use = 2U;
	} else if (valid0 != 0U) {
		use = 1U;
	} else if (valid2l != 0U) {
		use = 2U;
	}

	if (use == 1U) {
		*fb = (volatile uint8_t *) (uintptr_t) addr0;
		*stride = s0;
	} else if (use == 2U) {
		*fb = (volatile uint8_t *) (uintptr_t) addr2l;
		*stride = s2;
	}

	uart_puts_all("[mk] a15 ovl: src0=0x");
	uart_puthex64_all(src0);
	uart_puts_all(" src2l=0x");
	uart_puthex64_all(src2l);
	uart_puts_all(" l0=0x");
	uart_puthex64_all(addr0);
	uart_puts_all(" l2l=0x");
	uart_puthex64_all(addr2l);
	uart_puts_all(" p0=0x");
	uart_puthex64_all(pitch0);
	uart_puts_all(" p2l=0x");
	uart_puthex64_all(pitch2l);
	uart_puts_all(" use=");
	uart_puts_all(use == 1U ? "ovl0" : (use == 2U ? "ovl0_2l" : "fdt"));
	uart_puts_all("\r\n");
}

/* The A16 renderer mirrors to page 1; on A15 the active OVL page may be page 1
 * instead, so choose the other page from the resource base.  Only attempt the
 * mirror when the resolved pointers are those two known pages. */
static uint8_t a15_fb_mirror_ok(const simplefb_info_t *info, uint64_t page_bytes,
				volatile uint8_t *fb)
{
	uint64_t base;

	if (info == 0 || page_bytes == 0U || info->size < (page_bytes * 2U)) {
		return 0U;
	}
	base = (uint64_t) (uintptr_t) info->addr;
	if ((uint64_t) (uintptr_t) fb == base ||
	    (uint64_t) (uintptr_t) fb == (base + page_bytes)) {
		return 1U;
	}
	return 0U;
}

static volatile uint8_t *a15_second_fb_page(volatile uint8_t *fb, uint64_t page_bytes,
					     const simplefb_info_t *info)
{
	if (info != 0 && (uint64_t) (uintptr_t) fb == (uint64_t) (uintptr_t) info->addr) {
		return fb + page_bytes;
	}
	if (info != 0) {
		return (volatile uint8_t *) (uintptr_t) info->addr;
	}
	return 0;
}

#define MK_FB_MIRROR_COND(info, page_bytes, fb) \
	a15_fb_mirror_ok((info), (page_bytes), (fb))
#define MK_FB_SECOND_PAGE(fb, page_bytes, info) \
	a15_second_fb_page((fb), (page_bytes), (info))
#else
#define MK_FB_MIRROR_COND(info, page_bytes, fb) \
	((info) != 0 && (info)->size >= ((page_bytes) * 2U))
#define MK_FB_SECOND_PAGE(fb, page_bytes, info) ((fb) + (page_bytes))
#endif

#ifndef MK_DEVICE_HAS_FASTBOOT_USB
#define MK_DEVICE_HAS_FASTBOOT_USB 0
#endif

/* ------------------------------------------------------------------ */
/* Button state                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
	uint32_t vol_up_gpio;
	uint32_t vol_down_gpio;
	uint32_t vol_up_hwcode;
	uint32_t vol_down_hwcode;
	uint8_t last_up_raw;
	uint8_t last_down_raw;
	uint8_t last_power_raw;
	uint8_t stable_up_pressed;
	uint8_t stable_down_pressed;
	uint8_t stable_power_pressed;
	uint8_t up_stable_count;
	uint8_t down_stable_count;
	uint8_t power_stable_count;
	uint8_t has_any;
} menu_button_state_t;

static menu_button_state_t g_menu_buttons = {
	.vol_up_gpio = MK_STAGE0_GPIO_NONE,
	.vol_down_gpio = MK_STAGE0_GPIO_NONE,
	.vol_up_hwcode = 0xffffffffU,
	.vol_down_hwcode = 0xffffffffU,
	.last_up_raw = 0U,
	.last_down_raw = 0U,
	.last_power_raw = 0U,
	.stable_up_pressed = 0U,
	.stable_down_pressed = 0U,
	.stable_power_pressed = 0U,
	.up_stable_count = 0U,
	.down_stable_count = 0U,
	.power_stable_count = 0U,
	.has_any = 0U,
};

/* ------------------------------------------------------------------ */
/* Display OVL state                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
	uint8_t valid;
	uint32_t ovl0_src_con;
	uint32_t ovl0_l0_con;
	uint32_t ovl0_l0_src_size;
	uint32_t ovl0_l0_offset;
	uint32_t ovl0_l0_pitch;
	uint32_t ovl0_l0_addr;
	uint32_t ovl0_l3_con;
	uint32_t ovl0_l3_src_size;
	uint32_t ovl0_l3_offset;
	uint32_t ovl0_l3_addr;
	uint32_t ovl0_l3_pitch;
	uint32_t ovl0_datapath_ext_con;
	uint32_t ovl0_el2_con;
	uint32_t ovl0_el2_src_size;
	uint32_t ovl0_el2_offset;
	uint32_t ovl0_el2_addr;
	uint32_t ovl0_el2_pitch;
	uint32_t ovl02_src_con;
	uint32_t ovl02_l0_con;
	uint32_t ovl02_l0_src_size;
	uint32_t ovl02_l0_offset;
	uint32_t ovl02_l0_pitch;
	uint32_t ovl02_l0_addr;
} mk_stage0_display_ovl_state_t;

#ifndef MK_SOC_MT6789
static mk_stage0_display_ovl_state_t g_display_ovl_state;
#endif

void snapshot_display_ovl_state_once(void)
{
#ifdef MK_SOC_MT6789
	/*
	 * Do not snapshot or restore MT6789 OVL state.  Stage0 never writes
	 * it, and the A16 L3/EL2 register layout is unverified on this SoC.
	 */
	uart_puts_all("[mk] display ovl: A15 read-only (no snapshot)\r\n");
	return;
#else
	mk_stage0_display_ovl_state_t *s = &g_display_ovl_state;

	if (s->valid != 0U) {
		return;
	}

	s->ovl0_src_con = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_SRC_CON);
	s->ovl0_l0_con = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_CON);
	s->ovl0_l0_src_size = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_SRC_SIZE);
	s->ovl0_l0_offset = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_OFFSET);
	s->ovl0_l0_pitch = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_PITCH);
	s->ovl0_l0_addr = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_ADDR);
	s->ovl0_l3_con = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_CON);
	s->ovl0_l3_src_size = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_SRC_SIZE);
	s->ovl0_l3_offset = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_OFFSET);
	s->ovl0_l3_addr = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_ADDR);
	s->ovl0_l3_pitch = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_PITCH);
	s->ovl0_datapath_ext_con = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_DATAPATH_EXT_CON);
	s->ovl0_el2_con = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_EL2_CON);
	s->ovl0_el2_src_size = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_EL2_SRC_SIZE);
	s->ovl0_el2_offset = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_EL2_OFFSET);
	s->ovl0_el2_addr = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_EL2_ADDR);
	s->ovl0_el2_pitch = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_EL2_PITCH);
	s->ovl02_src_con = mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_SRC_CON);
	s->ovl02_l0_con = mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_CON);
	s->ovl02_l0_src_size = mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_SRC_SIZE);
	s->ovl02_l0_offset = mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_OFFSET);
	s->ovl02_l0_pitch = mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_PITCH);
	s->ovl02_l0_addr = mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_ADDR);
	s->valid = 1U;
	uart_puts_all("[mk] display ovl: snapshot\r\n");
#endif
}

void mk_stage0_display_restore_for_linux(void)
{
#ifdef MK_SOC_MT6789
	/* A15 OVL is bootloader-owned and was never modified by stage0. */
	uart_puts_all("[mk] display ovl: A15 untouched\r\n");
	return;
#else
	mk_stage0_display_ovl_state_t *s = &g_display_ovl_state;

	if (s->valid == 0U) {
		uart_puts_all("[mk] display ovl: no snapshot\r\n");
		return;
	}

	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_SRC_CON, s->ovl0_src_con);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_CON, s->ovl0_l0_con);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_SRC_SIZE, s->ovl0_l0_src_size);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_OFFSET, s->ovl0_l0_offset);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_PITCH, s->ovl0_l0_pitch);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_ADDR, s->ovl0_l0_addr);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_CON, s->ovl0_l3_con);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_SRC_SIZE, s->ovl0_l3_src_size);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_OFFSET, s->ovl0_l3_offset);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_ADDR, s->ovl0_l3_addr);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_PITCH, s->ovl0_l3_pitch);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_DATAPATH_EXT_CON,
			 s->ovl0_datapath_ext_con);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_EL2_CON, s->ovl0_el2_con);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_EL2_SRC_SIZE, s->ovl0_el2_src_size);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_EL2_OFFSET, s->ovl0_el2_offset);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_EL2_ADDR, s->ovl0_el2_addr);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_EL2_PITCH, s->ovl0_el2_pitch);
	mmio_write32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_SRC_CON, s->ovl02_src_con);
	mmio_write32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_CON, s->ovl02_l0_con);
	mmio_write32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_SRC_SIZE, s->ovl02_l0_src_size);
	mmio_write32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_OFFSET, s->ovl02_l0_offset);
	mmio_write32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_PITCH, s->ovl02_l0_pitch);
	mmio_write32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_ADDR, s->ovl02_l0_addr);
	mmio_write32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_TRIG, 1U);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_TRIG, 1U);
	uart_puts_all("[mk] display ovl: restored\r\n");
#endif
}

/* ------------------------------------------------------------------ */
/* Keypad / button helpers                                             */
/* ------------------------------------------------------------------ */

static uint32_t parse_gpio_pin_from_prop(const uint8_t *value, uint32_t len, uint32_t fallback)
{
	if (value == 0 || len < 8U) {
		return fallback;
	}
	return be32_read(value + 4);
}

static void keypad_raw_read(uint16_t state[5])
{
	state[0] = (uint16_t) mmio_read32(KP_BASE + KP_MEM1);
	state[1] = (uint16_t) mmio_read32(KP_BASE + KP_MEM2);
	state[2] = (uint16_t) mmio_read32(KP_BASE + KP_MEM3);
	state[3] = (uint16_t) mmio_read32(KP_BASE + KP_MEM4);
	state[4] = (uint16_t) mmio_read32(KP_BASE + KP_MEM5);
}

static uint8_t keypad_hwcode_pressed(uint32_t hwcode)
{
	uint16_t state[5];
	uint32_t idx;
	uint32_t bit;

	if (hwcode == 0xffffffffU || hwcode >= 72U) {
		return 0U;
	}

	keypad_raw_read(state);
	idx = hwcode / 16U;
	bit = hwcode % 16U;
	if (idx >= 5U) {
		return 0U;
	}
	return ((state[idx] & (uint16_t) (1U << bit)) == 0U) ? 1U : 0U;
}

void init_menu_buttons_from_fdt(const void *fdt)
{
	const uint8_t *value = 0;
	uint32_t len = 0;
	uint32_t map_num = 0U;
	uint32_t i;

	g_menu_buttons.vol_up_gpio = MK_STAGE0_GPIO_NONE;
	g_menu_buttons.vol_down_gpio = MK_STAGE0_GPIO_NONE;
	g_menu_buttons.vol_up_hwcode = 0xffffffffU;
	g_menu_buttons.vol_down_hwcode = 0xffffffffU;
	g_menu_buttons.last_up_raw = 0U;
	g_menu_buttons.last_down_raw = 0U;
	g_menu_buttons.last_power_raw = 0U;
	g_menu_buttons.stable_up_pressed = 0U;
	g_menu_buttons.stable_down_pressed = 0U;
	g_menu_buttons.stable_power_pressed = 0U;
	g_menu_buttons.up_stable_count = 0U;
	g_menu_buttons.down_stable_count = 0U;
	g_menu_buttons.power_stable_count = 0U;
	g_menu_buttons.has_any = 0U;

	if (mk_fdt_find_compatible_prop(fdt, "mediatek,kp", "keypad,volume-up", &value, &len)) {
		g_menu_buttons.vol_up_gpio = parse_gpio_pin_from_prop(value, len, MK_STAGE0_GPIO_NONE);
	}
	if (mk_fdt_find_compatible_prop(fdt, "mediatek,kp", "keypad,volume-down", &value, &len)) {
		g_menu_buttons.vol_down_gpio = parse_gpio_pin_from_prop(value, len, MK_STAGE0_GPIO_NONE);
	}

	if (mk_fdt_find_compatible_prop(fdt, "mediatek,kp", MK_KEYPAD_HW_MAP_NUM_PROP, &value, &len) &&
	    len >= 4U) {
		map_num = be32_read(value);
		if (map_num > 72U) {
			map_num = 72U;
		}
	}
	if (map_num != 0U &&
	    mk_fdt_find_compatible_prop(fdt, "mediatek,kp", MK_KEYPAD_HW_INIT_MAP_PROP, &value, &len) &&
	    len >= (map_num * 4U)) {
		for (i = 0; i < map_num; i++) {
			uint32_t keycode = be32_read(value + (i * 4U));
			if (keycode == KEY_VOLUMEUP && g_menu_buttons.vol_up_hwcode == 0xffffffffU) {
				g_menu_buttons.vol_up_hwcode = i;
			}
			if (keycode == KEY_VOLUMEDOWN && g_menu_buttons.vol_down_hwcode == 0xffffffffU) {
				g_menu_buttons.vol_down_hwcode = i;
			}
		}
	}

#ifdef MK_SOC_MT6789
	/*
	 * The Linux driver leaves the MT6789 keypad disabled until probe and
	 * programs the DT debounce (1024 ms on A15).  stage0 polls the raw key
	 * matrix, so enable the block here with a deliberately shorter 32 ms
	 * debounce instead: long enough to reject contact bounce, short enough
	 * that the menu reacts in the same key press.
	 */
	if (map_num != 0U) {
		*(volatile uint16_t *) (uintptr_t) (KP_BASE + KP_DEBOUNCE) = 32U;
		*(volatile uint16_t *) (uintptr_t) (KP_BASE + KP_EN) = 1U;
		uart_puts_all("[mk] keypad: A15 debounce=32ms en=1\r\n");
	}
#endif

	if (g_menu_buttons.vol_up_gpio != MK_STAGE0_GPIO_NONE ||
	    g_menu_buttons.vol_down_gpio != MK_STAGE0_GPIO_NONE ||
	    g_menu_buttons.vol_up_hwcode != 0xffffffffU ||
	    g_menu_buttons.vol_down_hwcode != 0xffffffffU) {
		g_menu_buttons.has_any = 1U;
	}
#ifdef MK_SOC_MT6789
	if (mk_pmic_pwrap_init_done() != 0U) {
		g_menu_buttons.has_any = 1U;
	}
#else
	if (mmio_read32(0x1000d000ULL + 0x0a0U) != 0U) {
		g_menu_buttons.has_any = 1U;
	}
#endif

	if (g_menu_buttons.has_any != 0U) {
		uart_puts_all("[mk] menu keys up.gpio=0x");
		uart_puthex64_all(g_menu_buttons.vol_up_gpio);
		uart_puts_all(" down.gpio=0x");
		uart_puthex64_all(g_menu_buttons.vol_down_gpio);
		uart_puts_all(" up.hw=0x");
		uart_puthex64_all(g_menu_buttons.vol_up_hwcode);
		uart_puts_all(" down.hw=0x");
		uart_puthex64_all(g_menu_buttons.vol_down_hwcode);
		uart_puts_all(" pwrap.init=0x");
#ifdef MK_SOC_MT6789
		uart_puthex64_all((uint64_t) mk_pmic_pwrap_init_done());
#else
		uart_puthex64_all(mmio_read32(0x1000d000ULL + 0x0a0U));
#endif
		uart_puts_all("\r\n");
	}
}

static uint8_t menu_button_is_pressed_gpio(uint32_t pin)
{
	if (pin == MK_STAGE0_GPIO_NONE) {
		return 0U;
	}
	return mk_stage0_mtk_gpio_read(pin) == 0U ? 1U : 0U;
}

uint8_t vol_down_held(void)
{
	if (g_menu_buttons.vol_down_hwcode != 0xffffffffU) {
		return keypad_hwcode_pressed(g_menu_buttons.vol_down_hwcode);
	}
	if (g_menu_buttons.vol_down_gpio != MK_STAGE0_GPIO_NONE) {
		return menu_button_is_pressed_gpio(g_menu_buttons.vol_down_gpio);
	}
	return 0U;
}

static uint8_t menu_update_stable_signal(uint8_t raw, uint8_t *last_raw,
					 uint8_t *stable, uint8_t *stable_count)
{
	uint8_t edge = 0U;

	if (raw == *last_raw) {
		if (*stable_count < 5U) {
			*stable_count = (uint8_t) (*stable_count + 1U);
		}
	} else {
		*last_raw = raw;
		*stable_count = 0U;
	}

	if (*stable_count >= 3U && *stable != raw) {
		*stable = raw;
		if (raw != 0U) {
			edge = 1U;
		}
	}

	return edge;
}

static void menu_buttons_poll_edges(uint8_t *up_pressed_edge, uint8_t *down_pressed_edge,
				    uint8_t *select_pressed_edge)
{
	uint8_t up_raw = 0U;
	uint8_t down_raw = 0U;
	uint8_t power_raw = 0U;
	uint8_t home_up_raw = 0U;

	if (up_pressed_edge == 0 || down_pressed_edge == 0 || select_pressed_edge == 0) {
		return;
	}
	*up_pressed_edge = 0U;
	*down_pressed_edge = 0U;
	*select_pressed_edge = 0U;

	if (g_menu_buttons.has_any == 0U) {
		return;
	}

	/* Prefer keypad HW map over GPIO to avoid floating GPIO-only reads. */
	if (g_menu_buttons.vol_up_hwcode != 0xffffffffU) {
		up_raw = keypad_hwcode_pressed(g_menu_buttons.vol_up_hwcode);
	} else if (g_menu_buttons.vol_up_gpio != MK_STAGE0_GPIO_NONE) {
		up_raw = menu_button_is_pressed_gpio(g_menu_buttons.vol_up_gpio);
	} else {
		home_up_raw = mk_pmic_homekey_pressed();
		up_raw = home_up_raw;
	}

	if (g_menu_buttons.vol_down_hwcode != 0xffffffffU) {
		down_raw = keypad_hwcode_pressed(g_menu_buttons.vol_down_hwcode);
	} else if (g_menu_buttons.vol_down_gpio != MK_STAGE0_GPIO_NONE) {
		down_raw = menu_button_is_pressed_gpio(g_menu_buttons.vol_down_gpio);
	}

	power_raw = mk_pmic_power_pressed();

	*up_pressed_edge = menu_update_stable_signal(up_raw, &g_menu_buttons.last_up_raw,
						     &g_menu_buttons.stable_up_pressed,
						     &g_menu_buttons.up_stable_count);
	*down_pressed_edge = menu_update_stable_signal(down_raw, &g_menu_buttons.last_down_raw,
						       &g_menu_buttons.stable_down_pressed,
						       &g_menu_buttons.down_stable_count);
	*select_pressed_edge = menu_update_stable_signal(power_raw, &g_menu_buttons.last_power_raw,
							 &g_menu_buttons.stable_power_pressed,
							 &g_menu_buttons.power_stable_count);

	(void) home_up_raw;
}

/* ------------------------------------------------------------------ */
/* Menu rendering helpers                                              */
/* ------------------------------------------------------------------ */

static uint32_t menu_bpp_from_format(const char *fmt)
{
	if (fmt != 0 && str_eq(fmt, "r5g6b5")) {
		return 2U;
	}
	return 4U;
}

static uint32_t menu_resolve_fb(const simplefb_info_t *info, uint32_t fallback_width,
				uint32_t fallback_height, uint32_t fallback_align,
				volatile uint8_t **out_fb, uint32_t *out_w,
				uint32_t *out_h, uint32_t *out_stride)
{
	uint32_t w;
	uint32_t h;
	uint32_t stride;

	if (info == 0 || out_fb == 0 || out_w == 0 || out_h == 0 || out_stride == 0) {
		return 0U;
	}
	if (info->addr == 0U || menu_bpp_from_format(info->format) != 4U) {
		return 0U;
	}

	w = info->width;
	h = info->height;
	stride = info->stride;
	if ((w == 0U || h == 0U) && fallback_width != 0U && fallback_height != 0U) {
		w = fallback_width;
		h = fallback_height;
		if (stride == 0U) {
			stride = align_up_u32(w, fallback_align) * 4U;
		}
	}
	if (w == 0U || h == 0U || stride == 0U) {
		return 0U;
	}

	*out_fb = (volatile uint8_t *) (uintptr_t) info->addr;
	*out_w = w;
	*out_h = h;
	*out_stride = stride;
#ifdef MK_SOC_MT6789
	a15_ovl_resolve_fb(out_fb, w, h, out_stride, info->size);
#endif
	return 1U;
}

static void menu_fill_rect32(volatile uint8_t *fb, uint32_t stride,
			     uint32_t fb_w, uint32_t fb_h,
			     uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t argb)
{
	mk_menu_surface_t s;

	mk_ui_surface(fb, stride, fb_w, fb_h, &s);
	mk_menu_fill_rect(&s, x, y, w, h, argb);
}

/* The 5x7 font, the rectangle fill and the text blitter all live in
 * stage0/common/mk_menu.c now, shared with the Qualcomm port. These wrappers
 * keep this file's 25 existing call sites working while there is exactly ONE
 * implementation underneath.
 *
 * They were duplicated before, and the copies drifted the moment either side
 * was touched — different accent colour, different scaling, a countdown drawn
 * in one and not the other. Two implementations of the same screen is the bug;
 * a wrapper is cheap. */
static void mk_ui_surface(volatile uint8_t *fb, uint32_t stride, uint32_t fb_w,
                          uint32_t fb_h, mk_menu_surface_t *out)
{
	out->fb = fb;
	out->stride = stride;
	out->width = fb_w;
	out->height = fb_h;
	out->bpp = 4U;
}

static void menu_draw_text_5x7(volatile uint8_t *fb, uint32_t stride,
			       uint32_t fb_w, uint32_t fb_h, uint32_t x, uint32_t y,
			       uint32_t scale, uint32_t argb, const char *text)
{
	mk_menu_surface_t s;

	mk_ui_surface(fb, stride, fb_w, fb_h, &s);
	mk_menu_text(&s, x, y, scale, argb, text);
}

static void menu_draw_dbg_step(const char *tag)
{
	uart_puts_all("[mk] menu draw step=");
	uart_puts_all(tag);
	uart_puts_all("\r\n");
	delay_ms_calibrated(3U);
}

/* ------------------------------------------------------------------ */
/* Fastboot menu items                                                 */
/* ------------------------------------------------------------------ */

static uint32_t fastboot_menu_item_count(uint8_t continue_available)
{
	return (continue_available != 0U) ? 3U : 2U;
}

static const char *fastboot_menu_label(uint8_t continue_available, uint32_t menu_index)
{
	if (continue_available != 0U) {
		if (menu_index == 0U) {
			return "continue-boot";
		}
		if (menu_index == 1U) {
			return "reboot-recovery";
		}
		return "power-off";
	}

	if (menu_index == 0U) {
		return "reboot-recovery";
	}
	return "power-off";
}

static const char *fastboot_menu_row_text(uint8_t continue_available, uint32_t menu_index)
{
	if (continue_available != 0U) {
		if (menu_index == 0U) {
			return "CONTINUE BOOT";
		}
		if (menu_index == 1U) {
			return "REBOOT RECOVERY";
		}
		return "POWER OFF";
	}

	if (menu_index == 0U) {
		return "REBOOT RECOVERY";
	}
	return "POWER OFF";
}

static uint8_t fastboot_menu_select_action(uint8_t continue_available, uint32_t menu_index)
{
	if (continue_available != 0U) {
		if (menu_index == 0U) {
			return MK_FASTBOOT_ACTION_CONTINUE;
		}
		if (menu_index == 1U) {
			return MK_FASTBOOT_ACTION_REBOOT_RECOVERY;
		}
		return MK_FASTBOOT_ACTION_POWEROFF;
	}

	if (menu_index == 0U) {
		return MK_FASTBOOT_ACTION_REBOOT_RECOVERY;
	}
	return MK_FASTBOOT_ACTION_POWEROFF;
}

/* ------------------------------------------------------------------ */
/* render_fastboot_menu_overlay                                        */
/* ------------------------------------------------------------------ */

void render_fastboot_menu_overlay(const simplefb_info_t *info,
					 uint32_t fallback_width, uint32_t fallback_height,
					 uint32_t fallback_align, uint32_t menu_index, uint32_t secs_left,
					 uint8_t continue_available)
{
	volatile uint8_t *fb = 0;
	volatile uint8_t *fb_page1 = 0;
	uint32_t w = 0U;
	uint32_t h = 0U;
	uint32_t stride = 0U;
	/* Card geometry and colours are NOT here any more: they belong to the
	 * shared renderer in stage0/common/mk_menu.c, which both this port and
	 * the Qualcomm one draw with. Keeping a private copy is what let the two
	 * screens drift apart. Only the values this file genuinely owns — where
	 * the framebuffer is, and the second page — remain. */
	uint32_t x0 = 20U;
	uint32_t y0 = 0U;
	uint32_t box_w = 680U;
	uint32_t box_h = (continue_available != 0U) ? 304U : 250U;
	uint32_t item_count = fastboot_menu_item_count(continue_available);
	uint64_t ovl_addr = 0U;
	uint64_t ovl0_l0_addr = 0U;
	uint64_t ovl0_l3_addr = 0U;
	uint64_t ovl0_el2_addr = 0U;
	uint64_t ovl0_l0_pitch = 0U;
	uint64_t ovl02_l0_pitch = 0U;
	uint64_t ovl0_src = 0U;
	uint64_t ovl02_src = 0U;
	uint64_t fb_base = 0U;
	uint64_t fb_limit = 0U;
	uint64_t page_bytes = 0U;
	uint64_t flush_len;
	uintptr_t flush_start;
	const char *help_text = "DOWN NEXT  UP PREV  PWR SELECT";

	if (menu_resolve_fb(info, fallback_width, fallback_height, fallback_align, &fb, &w, &h, &stride) == 0U) {
		uart_puts_all("[mk] menu draw skip: fb unresolved\r\n");
		return;
	}

	uart_puts_all("[mk] menu draw px begin fb=0x");
	uart_puthex64_all((uint64_t) (uintptr_t) fb);
	uart_puts_all(" stride=0x");
	uart_puthex64_all(stride);
	uart_puts_all(" wh=0x");
	uart_puthex64_all(w);
	uart_puts_all("x");
	uart_puthex64_all(h);
	uart_puts_all("\r\n");

	if (w == 0U || h == 0U || stride < 4U || w <= x0 || h <= y0) {
		uart_puts_all("[mk] menu draw skip: bad geometry\r\n");
		return;
	}
	if (box_w > (w - x0)) {
		box_w = w - x0;
	}
	if (box_h > (h - y0)) {
		box_h = h - y0;
	}
	/* Keep the menu docked near the bottom edge. */
	if (h > box_h + 24U) {
		y0 = h - box_h - 24U;
	} else {
		y0 = 0U;
	}
	if (box_w < 80U || box_h < 120U) {
		uart_puts_all("[mk] menu draw skip: box too small\r\n");
		return;
	}
	page_bytes = (uint64_t) stride * h;
	fb_base = (uint64_t) (uintptr_t) fb;
	fb_limit = fb_base + ((info != 0 && info->size != 0U) ? info->size : page_bytes);
	snapshot_display_ovl_state_once();
	ovl0_src = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_SRC_CON);
	ovl02_src = mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_SRC_CON);
	ovl_addr = mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_ADDR);
	ovl0_l0_addr = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_ADDR);
#ifdef MK_SOC_MT6789
	/* Only the A15 L0 layout is verified; do not probe L3/EL2. */
	ovl0_l3_addr = 0U;
	ovl0_el2_addr = 0U;
#else
	ovl0_l3_addr = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_ADDR);
	ovl0_el2_addr = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_EL2_ADDR);
#endif
	ovl0_l0_pitch = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L0_PITCH);
	ovl02_l0_pitch = mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_PITCH);
	uart_puts_all("[mk] menu draw ovl.l0=0x");
	uart_puthex64_all(ovl_addr);
	uart_puts_all(" fb_base=0x");
	uart_puthex64_all(fb_base);
	uart_puts_all(" fb_limit=0x");
	uart_puthex64_all(fb_limit);
	uart_puts_all(" page_bytes=0x");
	uart_puthex64_all(page_bytes);
	uart_puts_all("\r\n");
	uart_puts_all("[mk] menu draw ovl src0=0x");
	uart_puthex64_all(ovl0_src);
	uart_puts_all(" src2l=0x");
	uart_puthex64_all(ovl02_src);
	uart_puts_all(" l0=0x");
	uart_puthex64_all(ovl0_l0_addr);
	uart_puts_all(" l3=0x");
	uart_puthex64_all(ovl0_l3_addr);
	uart_puts_all(" el2=0x");
	uart_puthex64_all(ovl0_el2_addr);
	uart_puts_all(" p0=0x");
	uart_puthex64_all(ovl0_l0_pitch);
	uart_puts_all(" p2l=0x");
	uart_puthex64_all(ovl02_l0_pitch);
	uart_puts_all("\r\n");
	delay_ms_calibrated(3U);
#ifndef MK_SOC_MT6789
	if ((ovl0_src & 0x0eU) != 0U) {
		mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_SRC_CON, 0x1U);
		mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_CON, 0U);
		mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_SRC_SIZE, 0U);
		mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_OFFSET, 0U);
		mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_ADDR, 0U);
		mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_PITCH, 0U);
		mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_CLEAR, 1U);
		mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_TRIG, 1U);
		uart_puts_all("[mk] menu draw: forced ovl0 src=l0-only\r\n");
		uart_puts_all("[mk] menu draw: ovl0 src now=0x");
		uart_puthex64_all(mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_SRC_CON));
		uart_puts_all("\r\n");
		delay_ms_calibrated(3U);
	}
	if ((ovl0_l0_pitch & 0xffffU) >= (uint64_t) (w * 4U) &&
	    (ovl0_l0_pitch & 0xffffU) <= (uint64_t) (w * 6U)) {
		stride = (uint32_t) (ovl0_l0_pitch & 0xffffU);
		uart_puts_all("[mk] menu draw: using ovl0 pitch stride=0x");
		uart_puthex64_all(stride);
		uart_puts_all("\r\n");
		delay_ms_calibrated(3U);
	} else if ((ovl02_l0_pitch & 0xffffU) >= (uint64_t) (w * 4U) &&
		   (ovl02_l0_pitch & 0xffffU) <= (uint64_t) (w * 6U)) {
		stride = (uint32_t) (ovl02_l0_pitch & 0xffffU);
		uart_puts_all("[mk] menu draw: using ovl0_2l pitch stride=0x");
		uart_puthex64_all(stride);
		uart_puts_all("\r\n");
		delay_ms_calibrated(3U);
	}
	if (ovl_addr >= fb_base && (ovl_addr + (uint64_t) stride) <= fb_limit) {
		fb = (volatile uint8_t *) (uintptr_t) ovl_addr;
		uart_puts_all("[mk] menu draw using active l0 fb=0x");
		uart_puthex64_all((uint64_t) (uintptr_t) fb);
		uart_puts_all("\r\n");
		delay_ms_calibrated(3U);
	}
#else
	uart_puts_all("[mk] menu draw: A15 OVL read-only\r\n");
#endif
	page_bytes = (uint64_t) stride * h;
	flush_start = (uintptr_t) (fb + (uint64_t) y0 * stride);
	flush_len = (uint64_t) box_h * stride;

	/* Card drawn by the SHARED renderer (stage0/common/mk_menu.c), the same
	 * code the Qualcomm port calls. This file keeps what is genuinely
	 * MediaTek — resolving the framebuffer out of the OVL registers, and the
	 * double-buffered second page below — and owns none of the layout. */
	{
		mk_menu_surface_t surf;
		mk_menu_model_t model;
		char labels[3][MK_MENU_LABEL_MAX];
		uint32_t li;

		for (li = 0U; li < item_count && li < 3U; li++) {
			const char *t = fastboot_menu_row_text(continue_available, li);
			uint32_t ci = 0U;
			while (t[ci] != '\0' && ci < (MK_MENU_LABEL_MAX - 1U)) {
				labels[li][ci] = t[ci];
				ci++;
			}
			labels[li][ci] = '\0';
		}

		model.title = "FASTBOOT MENU";
		model.items = labels;
		model.item_count = item_count;
		model.selected = menu_index;
		model.help = help_text;
		model.secs_left = secs_left;
		model.counting = 0U;

		mk_ui_surface(fb, stride, w, h, &surf);
		mk_menu_render(&surf, &model);
		clean_dcache_range(flush_start, flush_len);
	}

	/* The countdown was never drawn — the original zeroed a buffer and threw
	 * it away behind a "skip while isolating menu render crash" note. The
	 * shared renderer keeps secs_left in its model for a caller that wants
	 * it, and draws the control hints instead. */
	(void) secs_left;

	menu_draw_dbg_step("p0-flush");
	clean_dcache_range(flush_start, flush_len);

	uart_puts_all("[mk] menu draw mirror-check size=0x");
	uart_puthex64_all((info != 0) ? info->size : 0U);
	uart_puts_all(" need=0x");
	uart_puthex64_all(page_bytes * 2U);
	uart_puts_all("\r\n");
	delay_ms_calibrated(3U);
	if (MK_FB_MIRROR_COND(info, page_bytes, fb)) {
		fb_page1 = MK_FB_SECOND_PAGE(fb, page_bytes, info);
		menu_draw_dbg_step("p1-fill-bg");
		{
			mk_menu_surface_t surf1;
			mk_menu_model_t model1;
			char labels1[3][MK_MENU_LABEL_MAX];
			uint32_t li1;

			for (li1 = 0U; li1 < item_count && li1 < 3U; li1++) {
				const char *t = fastboot_menu_row_text(continue_available, li1);
				uint32_t ci = 0U;
				while (t[ci] != '\0' && ci < (MK_MENU_LABEL_MAX - 1U)) {
					labels1[li1][ci] = t[ci];
					ci++;
				}
				labels1[li1][ci] = '\0';
			}

			model1.title = "FASTBOOT MENU";
			model1.items = labels1;
			model1.item_count = item_count;
			model1.selected = menu_index;
			model1.help = help_text;
			model1.secs_left = secs_left;
			model1.counting = 0U;

			mk_ui_surface(fb_page1, stride, w, h, &surf1);
			mk_menu_render(&surf1, &model1);
		}
		menu_draw_dbg_step("p1-countdown-skip");
		flush_start = (uintptr_t) (fb_page1 + (uint64_t) y0 * stride);
		menu_draw_dbg_step("p1-flush");
		clean_dcache_range(flush_start, flush_len);
		uart_puts_all("[mk] menu draw mirrored page1\r\n");
		delay_ms_calibrated(3U);
	}
	uart_puts_all("[mk] menu draw px end\r\n");
	delay_ms_calibrated(3U);
}

/* ------------------------------------------------------------------ */
/* Logo / splash rendering                                             */
/* ------------------------------------------------------------------ */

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





static void render_logo_page_rgba(volatile uint8_t *fb, uint32_t stride, uint32_t w, uint32_t h)
{
	mk_menu_surface_t surf;

	/* Black field, "MinKernel" wordmark, centred logo — all of it in the
	 * shared renderer, so this port and the Qualcomm one cannot disagree
	 * about what the splash looks like. */
	mk_ui_surface(fb, stride, w, h, &surf);
	mk_menu_draw_background(&surf);
}

void try_direct_link_flip_and_disable_strip(const simplefb_info_t *info,
					    uint32_t fallback_width,
					    uint32_t fallback_height,
					    uint32_t fallback_align)
{
	uint32_t bpp;
	uint32_t w;
	uint32_t h;
	uint32_t stride;
	uint64_t page0_addr;
	uint32_t src_con;
	uint32_t src_con_2l;

	if (info == 0 || info->addr == 0U) {
		return;
	}

#ifdef MK_SOC_MT6789
	/*
	 * The A15 panel/OVL state belongs to the bootloader.  Relatching page 0
	 * through the A16 L3/2L path would write unverified registers.
	 */
	uart_puts_all("[mk] ovl: A15 read-only, skip relatch\r\n");
	return;
#endif

	bpp = bpp_from_format(info->format);
	w = info->width;
	h = info->height;
	stride = info->stride;
	if ((w == 0U || h == 0U) && fallback_width != 0U && fallback_height != 0U) {
		w = fallback_width;
		h = fallback_height;
		if (stride == 0U) {
			stride = align_up_u32(w, fallback_align) * 4U;
		}
	}
	if (bpp != 4U || w == 0U || h == 0U || stride == 0U) {
		return;
	}

	page0_addr = info->addr;
	snapshot_display_ovl_state_once();

	src_con = mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_SRC_CON);
	src_con &= ~0x8U;
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_SRC_CON, src_con);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_CON, 0U);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_SRC_SIZE, 0U);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_OFFSET, 0U);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_ADDR, 0U);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_PITCH, 0U);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_L3_CLEAR, 1U);

	src_con_2l = mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_SRC_CON);
	src_con_2l |= 0x1U;
	mmio_write32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_SRC_CON, src_con_2l);
	mmio_write32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_ADDR, (uint32_t) page0_addr);
	mmio_write32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_OFFSET, 0U);
	mmio_write32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_SRC_SIZE,
			 (h << 16) | (w & 0xfffU));
	mmio_write32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_L0_CLEAR, 1U);
	mmio_write32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_TRIG, 1U);
	mmio_write32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_TRIG, 1U);

	uart_puts_all("[mk] relatch page0=0x");
	uart_puthex64_all(page0_addr);
	uart_puts_all(" ovl0.src=0x");
	uart_puthex64_all(mmio_read32(MTK_DISP_OVL0_BASE + MTK_DISP_OVL_SRC_CON));
	uart_puts_all(" ovl0_2l.src=0x");
	uart_puthex64_all(mmio_read32(MTK_DISP_OVL0_2L_BASE + MTK_DISP_OVL_SRC_CON));
	uart_puts_all("\r\n");
}

/* ------------------------------------------------------------------ */
/* Fastboot menu input handling                                        */
/* ------------------------------------------------------------------ */

static uint8_t handle_fastboot_menu_input(uint32_t *menu_index, uint64_t *last_event_ticks,
					  uint64_t now_ticks, uint64_t freq,
					  uint8_t *menu_dirty, uint8_t continue_available)
{
	uint8_t up_edge = 0U;
	uint8_t down_edge = 0U;
	uint8_t select_edge = 0U;
	static uint8_t up_latched = 0U;
	static uint8_t down_latched = 0U;
	static uint8_t select_latched = 0U;
	uint8_t up_pressed;
	uint8_t down_pressed;
	uint8_t select_pressed;
	uint8_t action;
	uint64_t debounce_ticks = (freq != 0U) ? (freq / 20ULL) : 0ULL;
	uint32_t item_count = fastboot_menu_item_count(continue_available);

	if (menu_dirty != 0) {
		*menu_dirty = 0U;
	}
	if (menu_index == 0 || last_event_ticks == 0 || g_menu_buttons.has_any == 0U || item_count == 0U) {
		return 0U;
	}

	menu_buttons_poll_edges(&up_edge, &down_edge, &select_edge);
	(void) up_edge;
	(void) down_edge;
	(void) select_edge;

	up_pressed = g_menu_buttons.stable_up_pressed;
	down_pressed = g_menu_buttons.stable_down_pressed;
	select_pressed = g_menu_buttons.stable_power_pressed;

	if (up_pressed == 0U) {
		up_latched = 0U;
	}
	if (down_pressed == 0U) {
		down_latched = 0U;
	}
	if (select_pressed == 0U) {
		select_latched = 0U;
	}

	if ((up_pressed == 0U || up_latched != 0U) &&
	    (down_pressed == 0U || down_latched != 0U) &&
	    (select_pressed == 0U || select_latched != 0U)) {
		return 0U;
	}

	if (debounce_ticks != 0U && (now_ticks - *last_event_ticks) < debounce_ticks) {
		return 0U;
	}
	*last_event_ticks = now_ticks;

	if (up_pressed != 0U && up_latched == 0U) {
		up_latched = 1U;
		*menu_index = (*menu_index == 0U) ? (item_count - 1U) : (*menu_index - 1U);
		if (menu_dirty != 0) {
			*menu_dirty = 1U;
		}
		if (g_menu_buttons.vol_up_gpio == MK_STAGE0_GPIO_NONE &&
		    g_menu_buttons.vol_up_hwcode == 0xffffffffU) {
			uart_puts_all("[mk] menu input: homekey-as-up\r\n");
		} else {
			uart_puts_all("[mk] menu input: volume-up\r\n");
		}
		uart_puts_all("[mk] menu select=");
		uart_puts_all(fastboot_menu_label(continue_available, *menu_index));
		uart_puts_all("\r\n");
	}

	if (down_pressed != 0U && down_latched == 0U) {
		down_latched = 1U;
		*menu_index = (*menu_index + 1U) % item_count;
		if (menu_dirty != 0) {
			*menu_dirty = 1U;
		}
		uart_puts_all("[mk] menu select=");
		uart_puts_all(fastboot_menu_label(continue_available, *menu_index));
		uart_puts_all("\r\n");
	}

	if (select_pressed != 0U && select_latched == 0U) {
		select_latched = 1U;
		if (menu_dirty != 0) {
			*menu_dirty = 1U;
		}
		uart_puts_all("[mk] menu input: power\r\n");
		action = fastboot_menu_select_action(continue_available, *menu_index);
		if (action == MK_FASTBOOT_ACTION_CONTINUE) {
			uart_puts_all("[mk] menu action: continue boot\r\n");
		} else if (action == MK_FASTBOOT_ACTION_POWEROFF) {
			uart_puts_all("[mk] menu action: power off\r\n");
		} else {
			uart_puts_all("[mk] menu action: reboot recovery\r\n");
		}
		return action;
	}

	return 0U;
}

static uint32_t fastboot_timeout_secs_left(uint64_t start_ticks, uint64_t now_ticks,
					   uint64_t timeout_ticks, uint64_t freq)
{
	uint64_t elapsed;
	uint64_t remaining;

	if (timeout_ticks == 0U || freq == 0U) {
		return 0U;
	}
	if (now_ticks <= start_ticks) {
		return (uint32_t) ((timeout_ticks + freq - 1ULL) / freq);
	}
	elapsed = now_ticks - start_ticks;
	if (elapsed >= timeout_ticks) {
		return 0U;
	}
	remaining = timeout_ticks - elapsed;
	return (uint32_t) ((remaining + freq - 1ULL) / freq);
}

/* ------------------------------------------------------------------ */
/* enter_fastboot_fallback                                             */
/* ------------------------------------------------------------------ */

uint8_t enter_fastboot_fallback(const simplefb_info_t *info,
				uint32_t fallback_width,
				uint32_t fallback_height,
				uint32_t fallback_align,
				uint8_t continue_available)
{
	uint32_t heartbeat = 0U;
	uint32_t menu_index = 0U;
	uint32_t secs_left = 0U;
	uint32_t spin;
	uint64_t now_ticks;
	uint64_t menu_last_event_ticks = 0U;
	uint64_t next_ui_ticks = 0U;
	uint64_t ui_interval_ticks;
	uint64_t start_ticks;
	uint64_t freq;
	uint64_t timeout_ticks;
	uint8_t menu_dirty = 0U;
	uint8_t draw_pending = 0U;
	uint8_t fb_action = MK_FASTBOOT_ACTION_NONE;

	uart_puts_all("[mk] fastboot fallback: holding\r\n");
	if (g_menu_buttons.has_any != 0U) {
		uart_puts_all("[mk] menu controls: vol-down=next vol-up=prev power=select\r\n");
		uart_puts_all("[mk] menu select=");
		uart_puts_all(fastboot_menu_label(continue_available, menu_index));
		uart_puts_all("\r\n");
		menu_dirty = 1U;
		draw_pending = 1U;
	}
	freq = read_cntfrq_el0();
	start_ticks = read_cntpct_el0();
	timeout_ticks = 0ULL;
	uart_puts_all("[mk] fastboot fallback: auto-reboot disabled\r\n");
	ui_interval_ticks = (freq != 0U) ? (freq / 100ULL) : 1ULL;
	if (ui_interval_ticks == 0U) {
		ui_interval_ticks = 1ULL;
	}
	next_ui_ticks = start_ticks;
	if (MK_DEVICE_HAS_FASTBOOT_USB != 0) {
		if (mk_stage0_mtk_usb_fastboot_init() == 0) {
			uart_puts_all("[mk] fastboot fallback: usb ep0 online\r\n");
				for (;;) {
					now_ticks = read_cntpct_el0();
					mk_stage0_mtk_usb_fastboot_poll();
					fb_action = mk_stage0_mtk_usb_fastboot_take_action();
					if (fb_action != MK_FASTBOOT_ACTION_NONE) {
						uart_puts_all("[mk] fastboot action: ");
						if (fb_action == MK_FASTBOOT_ACTION_REBOOT_RECOVERY) {
							uart_puts_all("reboot-recovery\r\n");
						} else if (fb_action == MK_FASTBOOT_ACTION_REBOOT_BOOTLOADER) {
							uart_puts_all("reboot-bootloader\r\n");
						} else if (fb_action == MK_FASTBOOT_ACTION_BOOT_STAGED_KERNEL) {
							uart_puts_all("boot-staged-kernel\r\n");
							if (continue_available != 0U) {
								return MK_FASTBOOT_ACTION_BOOT_STAGED_KERNEL;
							}
							uart_puts_all("[mk] boot-staged-kernel ignored: peacock boot unavailable\r\n");
							continue;
						} else if (fb_action == MK_FASTBOOT_ACTION_CONTINUE) {
							uart_puts_all("continue\r\n");
							if (continue_available != 0U) {
								return MK_FASTBOOT_ACTION_CONTINUE;
							}
							uart_puts_all("[mk] continue ignored: peacock boot unavailable\r\n");
							continue;
						} else {
							uart_puts_all("reboot\r\n");
						}
						delay_ms_calibrated(30U);
						if (fb_action == MK_FASTBOOT_ACTION_REBOOT_RECOVERY) {
							arm_recovery_wdt();
						}
						arm_normal_wdt();
					}
					if (timeout_ticks != 0U && (now_ticks - start_ticks) >= timeout_ticks) {
						uart_puts_all("[mk] fastboot fallback: timeout, rebooting recovery\r\n");
						arm_recovery_wdt();
					delay_ms_calibrated(50U);
					trigger_recovery_wdt_reset();
				}
				if (mk_stage0_mtk_usb_fastboot_downloading() != 0U) {
					for (spin = 0; spin < 64U; spin++) {
						__asm__ volatile("");
					}
					pet_wdt();
					continue;
				}
				if (now_ticks >= next_ui_ticks) {
					fb_action = handle_fastboot_menu_input(&menu_index, &menu_last_event_ticks,
									      now_ticks, freq, &menu_dirty,
									      continue_available);
					if (fb_action == MK_FASTBOOT_ACTION_REBOOT_RECOVERY) {
						arm_recovery_wdt();
						delay_ms_calibrated(50U);
						trigger_recovery_wdt_reset();
					}
					if (fb_action == MK_FASTBOOT_ACTION_CONTINUE) {
						return MK_FASTBOOT_ACTION_CONTINUE;
					}
					if (fb_action == MK_FASTBOOT_ACTION_POWEROFF) {
						return MK_FASTBOOT_ACTION_POWEROFF;
					}
					if (menu_dirty != 0U && g_menu_buttons.has_any != 0U) {
						draw_pending = 1U;
					}
					if (draw_pending != 0U) {
						secs_left = fastboot_timeout_secs_left(start_ticks, now_ticks,
									      timeout_ticks, freq);
						uart_puts_all("[mk] menu draw call\r\n");
						render_fastboot_menu_overlay(info, fallback_width, fallback_height,
									 fallback_align, menu_index, secs_left,
									 continue_available);
						uart_puts_all("[mk] menu draw done\r\n");
						draw_pending = 0U;
						menu_dirty = 0U;
					}
					next_ui_ticks = now_ticks + ui_interval_ticks;
				}
				for (spin = 0; spin < 2048U; spin++) {
					__asm__ volatile("");
				}
				pet_wdt();
			}
		}
		uart_puts_all("[mk] fastboot fallback: usb init failed\r\n");
	}

	for (;;) {
		now_ticks = read_cntpct_el0();
		fb_action = mk_stage0_mtk_usb_fastboot_take_action();
		if (fb_action != MK_FASTBOOT_ACTION_NONE) {
			uart_puts_all("[mk] fastboot action: ");
			if (fb_action == MK_FASTBOOT_ACTION_REBOOT_RECOVERY) {
				uart_puts_all("reboot-recovery\r\n");
			} else if (fb_action == MK_FASTBOOT_ACTION_BOOT_STAGED_KERNEL) {
				uart_puts_all("boot-staged-kernel\r\n");
				if (continue_available != 0U) {
					return MK_FASTBOOT_ACTION_BOOT_STAGED_KERNEL;
				}
				uart_puts_all("[mk] boot-staged-kernel ignored: peacock boot unavailable\r\n");
				continue;
			} else if (fb_action == MK_FASTBOOT_ACTION_CONTINUE) {
				uart_puts_all("continue\r\n");
				if (continue_available != 0U) {
					return MK_FASTBOOT_ACTION_CONTINUE;
				}
				uart_puts_all("[mk] continue ignored: peacock boot unavailable\r\n");
				continue;
			} else {
				uart_puts_all("reboot\r\n");
			}
			delay_ms_calibrated(30U);
			if (fb_action == MK_FASTBOOT_ACTION_REBOOT_RECOVERY) {
				arm_recovery_wdt();
			}
			arm_normal_wdt();
		}
		if (timeout_ticks != 0U && (now_ticks - start_ticks) >= timeout_ticks) {
			uart_puts_all("[mk] fastboot fallback: timeout, rebooting recovery\r\n");
			arm_recovery_wdt();
			delay_ms_calibrated(50U);
			trigger_recovery_wdt_reset();
		}
		if (now_ticks >= next_ui_ticks) {
			fb_action = handle_fastboot_menu_input(&menu_index, &menu_last_event_ticks,
						       now_ticks, freq, &menu_dirty,
						       continue_available);
			if (fb_action == MK_FASTBOOT_ACTION_REBOOT_RECOVERY) {
				arm_recovery_wdt();
				delay_ms_calibrated(50U);
				trigger_recovery_wdt_reset();
			}
			if (fb_action == MK_FASTBOOT_ACTION_CONTINUE) {
				return MK_FASTBOOT_ACTION_CONTINUE;
			}
			if (fb_action == MK_FASTBOOT_ACTION_POWEROFF) {
				return MK_FASTBOOT_ACTION_POWEROFF;
			}
			if (menu_dirty != 0U && g_menu_buttons.has_any != 0U) {
				draw_pending = 1U;
			}
			if (draw_pending != 0U) {
				secs_left = fastboot_timeout_secs_left(start_ticks, now_ticks, timeout_ticks, freq);
				uart_puts_all("[mk] menu draw call\r\n");
				render_fastboot_menu_overlay(info, fallback_width, fallback_height,
							 fallback_align, menu_index, secs_left,
							 continue_available);
				uart_puts_all("[mk] menu draw done\r\n");
				draw_pending = 0U;
				menu_dirty = 0U;
			}
			next_ui_ticks = now_ticks + ui_interval_ticks;
		}
		for (spin = 0; spin < 400000U; spin++) {
			if ((spin & 0x3fffU) == 0U) {
				pet_wdt();
			}
			__asm__ volatile("");
		}
		if ((heartbeat++ & 0x0fU) == 0U) {
			uart_puts_all("[mk] fastboot fallback: alive\r\n");
		}
	}
}

/* ------------------------------------------------------------------ */
/* Offline charging mode                                               */
/* ------------------------------------------------------------------ */

#define MK_CHARGING_EXIT_BOOT  1U
#define MK_CHARGING_EXIT_MENU  2U
#define MK_CHARGING_EXIT_OFF   3U

static void render_charging_screen(volatile uint8_t *fb, uint32_t stride,
				   uint32_t w, uint32_t h)
{
	uint32_t cx = w / 2U;
	uint32_t cy = h / 2U;

	/* Battery outline: 80x140 centered */
	uint32_t bx = cx - 40U;
	uint32_t by = cy - 70U;
	uint32_t bw = 80U;
	uint32_t bh = 140U;
	uint32_t cap_w = 30U;
	uint32_t cap_h = 10U;

	uint32_t bg = 0xff000000U;
	uint32_t outline = 0xff808080U;
	uint32_t fill_color = 0xff2e8b57U;
	uint32_t text_color = 0xffccccccU;
	uint32_t bar_h;

	/* Clear screen black */
	menu_fill_rect32(fb, stride, w, h, 0U, 0U, w, h, bg);

	/* Battery cap (top nub) */
	menu_fill_rect32(fb, stride, w, h,
			 cx - cap_w / 2U, by - cap_h, cap_w, cap_h, outline);

	/* Battery outline */
	menu_fill_rect32(fb, stride, w, h, bx, by, bw, 4U, outline);         /* top */
	menu_fill_rect32(fb, stride, w, h, bx, by + bh - 4U, bw, 4U, outline); /* bottom */
	menu_fill_rect32(fb, stride, w, h, bx, by, 4U, bh, outline);         /* left */
	menu_fill_rect32(fb, stride, w, h, bx + bw - 4U, by, 4U, bh, outline); /* right */

	/* Fill bar — animate 40% as a static indication */
	bar_h = (bh - 12U) * 40U / 100U;
	menu_fill_rect32(fb, stride, w, h,
			 bx + 6U, by + bh - 6U - bar_h,
			 bw - 12U, bar_h, fill_color);

	/* "CHARGING" text below battery */
	menu_draw_text_5x7(fb, stride, w, h, cx - 48U, by + bh + 20U, 2U,
			   text_color, "CHARGING");

	/* "PWR BOOT  DOWN MENU" hint */
	menu_draw_text_5x7(fb, stride, w, h, cx - 108U, by + bh + 52U, 2U,
			   text_color, "PWR BOOT  DOWN MENU");

	clean_dcache_range((uintptr_t) fb, (uint64_t) stride * (uint64_t) h);
}

uint8_t enter_offline_charging(const simplefb_info_t *info,
			       uint32_t fallback_width,
			       uint32_t fallback_height,
			       uint32_t fallback_align)
{
	volatile uint8_t *fb;
	uint32_t w;
	uint32_t h;
	uint32_t stride;
	uint64_t freq;
	uint64_t now;
	uint64_t next_poll;
	uint64_t poll_interval;
	uint32_t spin;
	uint32_t heartbeat = 0U;
	uint8_t drawn = 0U;
	uint8_t pwr_latched = 1U;
	uint8_t vol_latched = 1U;

	uart_puts_all("[mk] offline charging: enter\r\n");

	freq = read_cntfrq_el0();
	poll_interval = (freq != 0U) ? (freq / 20ULL) : 1ULL;
	if (poll_interval == 0U) {
		poll_interval = 1ULL;
	}
	next_poll = read_cntpct_el0();

	if (menu_resolve_fb(info, fallback_width, fallback_height,
			    fallback_align, &fb, &w, &h, &stride) != 0U) {
		render_charging_screen(fb, stride, w, h);
		drawn = 1U;
		uart_puts_all("[mk] offline charging: screen drawn\r\n");
	}

	for (;;) {
		now = read_cntpct_el0();

		if (now >= next_poll) {
			uint8_t pwr_now = mk_pmic_power_pressed();
			uint8_t vol_now = vol_down_held();
			uint8_t chr_now = mk_pmic_charger_connected();

			/* Power key: boot on release */
			if (pwr_now != 0U) {
				pwr_latched = 1U;
			} else if (pwr_latched != 0U) {
				pwr_latched = 0U;
				uart_puts_all("[mk] offline charging: power key -> boot\r\n");
				return MK_CHARGING_EXIT_BOOT;
			}

			/* Volume down: menu on release */
			if (vol_now != 0U) {
				vol_latched = 1U;
			} else if (vol_latched != 0U) {
				vol_latched = 0U;
				uart_puts_all("[mk] offline charging: vol-down -> menu\r\n");
				return MK_CHARGING_EXIT_MENU;
			}

			/* Charger removed: power off */
			if (chr_now == 0U) {
				uart_puts_all("[mk] offline charging: charger removed -> power off\r\n");
				return MK_CHARGING_EXIT_OFF;
			}

			next_poll = now + poll_interval;
		}

		for (spin = 0; spin < 4096U; spin++) {
			__asm__ volatile("");
		}
		pet_wdt();

		if ((heartbeat++ & 0xffU) == 0U && drawn != 0U) {
			uart_puts_all("[mk] offline charging: alive\r\n");
		}
	}
}

/* ------------------------------------------------------------------ */
/* Boot status display                                                 */
/* ------------------------------------------------------------------ */

static struct {
	volatile uint8_t *fb;
	uint32_t w;
	uint32_t h;
	uint32_t stride;
	uint8_t  valid;
} g_boot_fb;

void mk_ui_set_boot_fb(const simplefb_info_t *info,
			uint32_t fallback_width, uint32_t fallback_height,
			uint32_t fallback_align)
{
	volatile uint8_t *fb;
	uint32_t w;
	uint32_t h;
	uint32_t stride;

	if (menu_resolve_fb(info, fallback_width, fallback_height,
			    fallback_align, &fb, &w, &h, &stride) == 0U) {
		g_boot_fb.valid = 0U;
		return;
	}
	g_boot_fb.fb = fb;
	g_boot_fb.w = w;
	g_boot_fb.h = h;
	g_boot_fb.stride = stride;
	g_boot_fb.valid = 1U;
}

void mk_ui_boot_status(const char *msg)
{
	uint32_t len;
	uint32_t text_w;
	uint32_t x;
	uint32_t y;

	if (g_boot_fb.valid == 0U) {
		return;
	}

	/* Clear screen black */
	menu_fill_rect32(g_boot_fb.fb, g_boot_fb.stride,
			 g_boot_fb.w, g_boot_fb.h,
			 0U, 0U, g_boot_fb.w, g_boot_fb.h, 0xff000000U);

	/* Center text at scale 2 (each char is 5*2=10px wide + 2px gap = 12px) */
	len = mk_strlen(msg);
	text_w = len * 12U;
	x = (g_boot_fb.w > text_w) ? (g_boot_fb.w - text_w) / 2U : 0U;
	y = g_boot_fb.h / 2U - 7U;

	menu_draw_text_5x7(g_boot_fb.fb, g_boot_fb.stride,
			   g_boot_fb.w, g_boot_fb.h,
			   x, y, 2U, 0xffffffffU, msg);

	clean_dcache_range((uintptr_t) g_boot_fb.fb,
			   (uint64_t) g_boot_fb.stride * (uint64_t) g_boot_fb.h);
}

/* ------------------------------------------------------------------ */
/* draw_pattern                                                        */
/* ------------------------------------------------------------------ */

void draw_pattern(const simplefb_info_t *info,
		  uint32_t fallback_width,
		  uint32_t fallback_height,
		  uint32_t fallback_align)
{
	volatile uint8_t *fb;
	volatile uint32_t *fb32;
	uint64_t frame_bytes;
	uint64_t pages_to_paint;
	uint64_t page;
	uint32_t bpp;
	uint32_t x;
	uint32_t y;
	uint32_t w;
	uint32_t h;
	uint32_t stride;

	if (info == 0 || info->addr == 0) {
		return;
	}

	fb = (volatile uint8_t *) (uintptr_t) info->addr;
	fb32 = (volatile uint32_t *) (uintptr_t) info->addr;
	bpp = bpp_from_format(info->format);
	w = info->width;
	h = info->height;
	stride = info->stride;
	if ((w == 0U || h == 0U) && fallback_width != 0U && fallback_height != 0U) {
		w = fallback_width;
		h = fallback_height;
		if (stride == 0U) {
			stride = align_up_u32(w, fallback_align) * 4U;
		}
	}
	if (w == 0 || h == 0) {
		uint64_t i;
		uint64_t words = info->size / 4U;
		if (words == 0U) {
			return;
		}
		for (i = 0; i < words; i++) {
			fb32[i] = 0xffffffffU;
		}
		clean_dcache_range((uintptr_t) fb32, words * 4U);
		return;
	}
	if (stride == 0) {
		stride = w * bpp;
	}
#ifdef MK_SOC_MT6789
	if (bpp == 4U) {
		a15_ovl_resolve_fb(&fb, w, h, &stride, info->size);
	}
#endif
	frame_bytes = (uint64_t) stride * (uint64_t) h;
	pages_to_paint = 1U;
	if (frame_bytes != 0U && info->size >= frame_bytes) {
		pages_to_paint = info->size / frame_bytes;
		if (pages_to_paint == 0U) {
			pages_to_paint = 1U;
		}
		if (pages_to_paint > 6U) {
			pages_to_paint = 6U;
		}
	}
#ifdef MK_SOC_MT6789
	/* The resolved pointer may already be the second page; do not paint past
	 * the two-page resource from there.  The menu renderer will update both
	 * pages once it starts. */
	if (fb != (volatile uint8_t *) (uintptr_t) info->addr) {
		pages_to_paint = 1U;
	}
#endif
	if (bpp == 4U && fallback_width != 0U && fallback_height != 0U &&
	    w == fallback_width && h == fallback_height) {
		render_logo_page_rgba(fb, stride, w, h);
		clean_dcache_range((uintptr_t) fb, frame_bytes);
		return;
	}

	for (page = 0; page < pages_to_paint; page++) {
		volatile uint8_t *page_fb = fb + (page * frame_bytes);
		for (y = 0; y < h; y++) {
			volatile uint8_t *line = page_fb + (uint64_t) y * (uint64_t) stride;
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
	}

	clean_dcache_range((uintptr_t) fb, frame_bytes * pages_to_paint);
}
