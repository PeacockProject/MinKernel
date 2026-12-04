/* qcom_fb.c — see qcom_fb.h.
 *
 * Geometry comes from three places, in order of trust:
 *
 *   0. MSM8953: the live MDP5 scanout pipe. This is the important one and the
 *      reason the other two cannot be trusted on daisy. The bootloader hands
 *      over with its splash/fastboot UI still being scanned by one of the
 *      SSPP pipes, and that pipe's SRC0_ADDR is the only authoritative answer
 *      for where the panel is reading from. lk2nd's continuous-splash driver
 *      does exactly this read-back (lk2nd/display/cont-splash/pipe.c); MK
 *      inherited the checked-in lk2nd DTB's simplefb instead, which was a
 *      snapshot from a previous boot and can point at a buffer that is no
 *      longer on screen (fastboot mode uses its own).
 *
 *   1. ABL's own FDT, if it happens to describe a simple-framebuffer.
 *   2. The constants below, which are NOT guesses — they are what the ginkgo
 *      mainline DTS declares, and that DTS drives a working display on this
 *      exact phone:
 *
 *          framebuffer@5c000000 { reg = <0x0 0x5c000000 0x0 (2340*1080*4)>; }
 *          framebuffer { width = <1080>; height = <2340>;
 *                        stride = <(1080*4)>; format = "a8r8g8b8"; };
 *
 *      simple-framebuffer inherits the BOOTLOADER's buffer, so a working
 *      simplefb on mainline is direct evidence that 0x5C000000 is where ABL
 *      leaves its splash.
 *
 * The buffer's geometry comes from lk2nd's simple-framebuffer node, including
 * how many bytes a pixel is: ginkgo advertises "a8r8g8b8" (4), daisy
 * "r8g8b8" (3). Text/menu drawing must honour that or a 24bpp panel gets its
 * scanlines shifted by a quarter pixel per pixel written.
 *
 * No MMU is on at this point, so the framebuffer is written through a plain
 * physical pointer. Writes are volatile so nothing is optimised away. A 32bpp
 * pixel is little-endian xRGB; a 24bpp one is B,G,R in memory, which is what
 * the simplefb "r8g8b8" format means on a little-endian SoC.
 */

#include "qcom_fb.h"

#include "mk_common.h"
#include "mk_fdt.h"
#include "qcom_compat.h"
#include "qcom_font.h"
#include "qcom_soc.h"

/* First byte after the flat Image; append-dtb.py puts our DTB here. */
extern char _image_end[];

/* Fallback panel described by lk2nd/mainline, used only when the FDT has no
 * simple-framebuffer. daisy's is 24bpp; ginkgo's is 32bpp. */
#define FALLBACK_FB_BASE   QCOM_FB_FALLBACK_BASE
#define FALLBACK_FB_WIDTH  QCOM_FB_FALLBACK_WIDTH
#define FALLBACK_FB_HEIGHT QCOM_FB_FALLBACK_HEIGHT
#define FALLBACK_FB_STRIDE QCOM_FB_FALLBACK_STRIDE
#define FALLBACK_FB_BPP    QCOM_FB_FALLBACK_BPP

/* Tall enough to see at arm's length, small enough for a dozen stages. */
#define BAND_HEIGHT       90U

static volatile uint8_t *g_fb;
static uint32_t g_width;
static uint32_t g_height;
static uint32_t g_stride;      /* bytes per line */
static uint32_t g_bpp;         /* bytes per pixel: 2, 3 or 4 */
static uint32_t g_band;
static const char *g_origin = "none";

/* Text cursor, in character cells. */
static uint32_t g_col;
static uint32_t g_row;

/* Defined below, next to the rest of the cache maintenance. */
static void fb_flush_range(uint32_t y0, uint32_t y1);

/* One pixel into a row already resolved to a byte address. bpp is bytes per
 * pixel: 2 (RGB565), 3 (B,G,R bytes) or 4 (xRGB word). The live MDP pipe can
 * legitimately report RGB565; lk2nd's cont-splash handles that format and so
 * must the console that draws into the same buffer. */
static inline void fb_row_px(volatile uint8_t *row, uint32_t x, uint32_t rgb)
{
	if (g_bpp == 3U) {
		volatile uint8_t *p = row + ((uint64_t)x * 3U);
		p[0] = (uint8_t)(rgb & 0xFFU);
		p[1] = (uint8_t)((rgb >> 8) & 0xFFU);
		p[2] = (uint8_t)((rgb >> 16) & 0xFFU);
	} else if (g_bpp == 2U) {
		uint32_t r = (rgb >> 16) & 0xFFU;
		uint32_t g = (rgb >> 8) & 0xFFU;
		uint32_t b = rgb & 0xFFU;
		((volatile uint16_t *)row)[x] =
			(uint16_t)(((r & 0xF8U) << 8) | ((g & 0xFCU) << 3) | (b >> 3));
	} else {
		((volatile uint32_t *)row)[x] = rgb;
	}
}
/* 3x scale: 8x16 glyphs are unreadable on a 1080x2340 panel at 1x. */
#define TEXT_SCALE   2U
#define CELL_W       (FONT_W * TEXT_SCALE)
#define CELL_H       (FONT_H * TEXT_SCALE)
#define TEXT_FG      0x00FFFFFFU
#define TEXT_BG      0x00000000U
/* Keep text clear of the waterdrop notch at the top and of the rounded
 * corners at the sides — glyphs drawn under either are simply unreadable. */
#define TEXT_TOP_PAD  170U
#define TEXT_SIDE_PAD 24U

#if defined(MK_SOC_MSM8953)
/* MDP5 SSPP register offsets, from lk2nd's mdp5.h. SRC_IMG_SIZE is the
 * source image; SRC_SIZE is the crop. lk2nd uses IMG_SIZE and so do we,
 * falling back to SRC_SIZE only if IMG_SIZE reads as zero. */
#define MDP_SSPP_SRC_SIZE        0x00U
#define MDP_SSPP_SRC_IMG_SIZE    0x04U
#define MDP_SSPP_SRC0_ADDR       0x14U
#define MDP_SSPP_SRC_YSTRIDE     0x24U
#define MDP_SSPP_SRC_FORMAT      0x30U

/* Source pipes that are safe to read back on MSM8953, exactly the set
 * lk2nd probes (msm8953 iomap.h). Deliberately NOT all six: on daisy the
 * VIG_1 block is clock-gated and reading its SRC0_ADDR hangs the bus
 * before returning (observed as the probe stopping at pipe index 1).
 * An unclocked pipe cannot be scanning the panel, so skipping it loses
 * nothing; the same applies to RGB_1/DMA_1. */
#if !defined(MK_FB_SKIP_LIVE_MDP)
static const uint32_t mdp_pipes[] = {
	0x05000U, /* VIG_0 */
	0x15000U, /* RGB_0 */
	0x25000U, /* DMA_0 */
};
#endif

#if defined(MK_PROGRESS_TEST)
/* Debug-only persistent progress meter, direct to the paint-tested window so
 * it works before any geometry is known. The visible 3 bpp panel is
 * 1080 * 2280 * 3 = 7,387,200 bytes, so 7 MiB of eight steps maps 1:1 onto
 * the screen. Each call rewrites 10 MiB (more than L2) which forces the
 * previous step's dirty lines out to DRAM even with ABL's D-cache on. */
void qcom_fb_progress(unsigned step)
{
	volatile uint64_t *p = (volatile uint64_t *)(uintptr_t)0x90000000ULL;
	const uint64_t total = 0x140000ULL;	/* 10 MiB in qwords */
	const uint64_t per_step = 0x1C000ULL;	/* 7 MiB / 8 in qwords */
	uint64_t white;
	uint64_t i;

	if (step > 8U) {
		step = 8U;
	}
	pet_wdt();
	white = (uint64_t)step * per_step;

	for (i = 0U; i < white; i++) {
		p[i] = 0xFFFFFFFFFFFFFFFFULL;
	}
	for (; i < total; i++) {
		p[i] = 0x8080808080808080ULL;
	}
	__asm__ volatile("dsb sy" : : : "memory");
	pet_wdt();
}
#endif

#if defined(MK_STEP_DIGIT_TEST)
/* Debug-only checkpoint display: one huge digit on the raw 3 bpp panel.
 * Geometry is the DTB's simplefb (1080x2280, stride 3240); the paint test
 * proved this window is live at handoff. Nothing to time or estimate. */
#define STEP_FB_BASE	0x90000000ULL
#define STEP_FB_STRIDE	3240U
#define STEP_FB_WIDTH	1080U
#define STEP_FB_HEIGHT	2280U
#define STEP_CELL	160U

static const uint8_t step_font[10][7] = {
	{0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},	/* 0 */
	{0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},	/* 1 */
	{0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},	/* 2 */
	{0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},	/* 3 */
	{0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},	/* 4 */
	{0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},	/* 5 */
	{0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},	/* 6 */
	{0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},	/* 7 */
	{0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},	/* 8 */
	{0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},	/* 9 */
};

static void step_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                      uint8_t r, uint8_t g, uint8_t b)
{
	uint32_t row;
	uint32_t col;

	for (row = 0U; row < h; row++) {
		volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)
			(STEP_FB_BASE + (uint64_t)(y + row) * STEP_FB_STRIDE +
			 (uint64_t)x * 3U);
		for (col = 0U; col < w; col++) {
			p[0] = r;
			p[1] = g;
			p[2] = b;
			p += 3;
		}
	}
}

void qcom_fb_step_digit(unsigned step)
{
	volatile uint64_t *p = (volatile uint64_t *)(uintptr_t)STEP_FB_BASE;
	const uint64_t qwords = 0x100000ULL;	/* 8 MiB, covers the panel */
	const uint32_t x0 = (STEP_FB_WIDTH - (5U * STEP_CELL)) / 2U;
	const uint32_t y0 = (STEP_FB_HEIGHT - (7U * STEP_CELL)) / 2U;
	uint32_t row;
	uint32_t bit;
	uint64_t i;

	if (step > 9U) {
		step = 9U;
	}

	pet_wdt();
	for (i = 0U; i < qwords; i++) {
		p[i] = 0x4040404040404040ULL;
	}
	__asm__ volatile("dsb sy" : : : "memory");

	for (row = 0U; row < 7U; row++) {
		uint8_t bits = step_font[step][row];

		for (bit = 0U; bit < 5U; bit++) {
			if ((bits & (0x10U >> bit)) == 0U) {
				continue;
			}
			step_rect(x0 + (bit * STEP_CELL),
			          y0 + (row * STEP_CELL),
			          STEP_CELL, STEP_CELL, 0xFFU, 0xFFU, 0xFFU);
		}
	}
	__asm__ volatile("dsb sy" : : : "memory");
	pet_wdt();
}
#endif

#if defined(MK_C_STAGE_PAINT_TEST)
/* Debug-only: short busy delay between checkpoint fills so a human can
 * count the luminance changes. No hardware, no stack use beyond the frame. */
void c_stage_hold(void)
{
	uint64_t i;
	uint64_t j;

	for (i = 0U; i < 0x05000000ULL; i++) {
		for (j = 0U; j < 16U; j++) {
			__asm__ volatile("nop");
		}
	}
}
#endif

#if defined(MK_C_STAGE_PAINT_TEST)
/* Debug-only checkpoint marker: a full 16 MiB fill at the paint-tested
 * window. White and gray alternate so the observer only has to count
 * luminance changes (works for color-vision deficiency too). 16 MiB
 * exceeds any on-SoC cache, so the last fill reaches the panel even when
 * the D-cache is left on. */
static void raw_screen_fill(uint32_t value)
{
	volatile uint64_t *p = (volatile uint64_t *)(uintptr_t)0x90000000ULL;
	uint64_t i;
	uint64_t word = ((uint64_t)value << 32) | (uint64_t)value;

	for (i = 0U; i < 0x200000ULL; i++) {
		p[i] = word;
	}
	__asm__ volatile("dsb sy" : : : "memory");
}
#endif

/* Read the live scanout geometry out of the pipe the bootloader left running.
 *
 * This is the fix for "the screen still shows the fastboot logo": MK used to
 * write to the address in the appended lk2nd DTB, which is only what ABL's
 * buffer was on the boot that produced that DTB. Fastboot can leave a
 * different buffer on screen. Ask the MDP instead of guessing.
 *
 * Returns 1 and fills the g_* state when a plausible, active pipe is found. */
#if !defined(MK_FB_SKIP_LIVE_MDP)
static int fb_detect_live_mdp(void)
{
	uint32_t i;
	uint32_t gdscr;

	/* Register reads through a powered-down MDSS can abort the bus. The
	 * GDSC status bit is in the always-on GCC, so check it first; lk2nd
	 * does the same in mdp_setup_cont_splash(). */
#if defined(MK_STEP_DIGIT_TEST)
	qcom_fb_step_digit(0U);	/* hang here = GDSCR read itself */
#endif
	gdscr = mmio_read32(QCOM_MDP_GDSCR);
	if ((gdscr & QCOM_MDP_GDSC_POWER_ON) == 0U) {
		return 0;
	}

	for (i = 0U; i < (sizeof(mdp_pipes) / sizeof(mdp_pipes[0])); i++) {
		uint32_t pipe = QCOM_MDP_BASE + mdp_pipes[i];
		uint32_t base;

#if defined(MK_STEP_DIGIT_TEST)
		/* 1..6 = pipe whose SRC0_ADDR read is about to happen. */
		qcom_fb_step_digit(1U + i);
#endif
		base = mmio_read32(pipe + MDP_SSPP_SRC0_ADDR);
		uint32_t img;
		uint32_t src;
		uint32_t stride;
		uint32_t format;
		uint32_t w;
		uint32_t h;
		uint32_t bpp;

		if (base == 0U) {
			continue;
		}

#if defined(MK_STEP_DIGIT_TEST)
		/* 8 = a pipe is active; hang here = its geometry reads. */
		qcom_fb_step_digit(8U);
#endif
		img = mmio_read32(pipe + MDP_SSPP_SRC_IMG_SIZE);
		src = mmio_read32(pipe + MDP_SSPP_SRC_SIZE);
		stride = mmio_read32(pipe + MDP_SSPP_SRC_YSTRIDE);
		format = mmio_read32(pipe + MDP_SSPP_SRC_FORMAT);

		w = img & 0xFFFFU;
		h = img >> 16;
		if (w == 0U || h == 0U) {
			w = src & 0xFFFFU;
			h = src >> 16;
		}

		/* SRC_BPP is bits [10:9] encoded as bytes-1, exactly like
		 * lk2nd's pipe.c. Values 1..3 are RGB565/RGB888/XRGB8888. */
		bpp = ((format >> 9) & 3U) + 1U;

		if (w < 32U || h < 32U || w > 4096U || h > 8192U) {
			continue;
		}
		if (bpp < 2U || bpp > 4U) {
			continue;
		}
		if (stride < (w * bpp) || stride > 16384U) {
			continue;
		}

		g_fb = (volatile uint8_t *)(uintptr_t)base;
		g_width = w;
		g_height = h;
		g_stride = stride;
		g_bpp = bpp;
		g_origin = "mdp-live";
		return 1;
	}
	return 0;
}
#endif /* !MK_FB_SKIP_LIVE_MDP */
#endif /* MK_SOC_MSM8953 */

void qcom_fb_init(const void *fdt)
{
	simplefb_info_t info;
	const void *fb_fdt = fdt;

#if defined(MK_PROGRESS_TEST)
	qcom_fb_progress(2U);
#endif
#if defined(MK_STEP_DIGIT_TEST)
	qcom_fb_step_digit(2U);
#endif

	/* Establish the fallback console FIRST, before touching any FDT or
	 * MDP register. The paint test proved this exact window is already
	 * the live scanout at ABL handoff, so nothing else is needed to print;
	 * a fault in the optional probes below still has a usable screen.
	 *
	 * The FDT overlay and the live-MDP readback are refinements: they can
	 * only replace the fallback once they have returned success. */
	g_fb = (volatile uint8_t *)(uintptr_t)FALLBACK_FB_BASE;
	g_width = FALLBACK_FB_WIDTH;
	g_height = FALLBACK_FB_HEIGHT;
	g_stride = FALLBACK_FB_STRIDE;
	g_bpp = FALLBACK_FB_BPP;
	g_origin = "fallback";
	g_band = 0U;

	info.addr = 0ULL;
	info.size = 0ULL;
	info.width = 0U;
	info.height = 0U;
	info.stride = 0U;
	info.format = 0;

#if defined(MK_FDT_FROM_IMAGE)
	/* Stock ABL's x0 DTB can point into a region it unmapped before the
	 * jump; walking it hangs the CPU with no output (confirmed on daisy:
	 * the next checkpoint never printed). The DTB appended to our own
	 * Image is loaded contiguously with the code, so prefer it. */
	fb_fdt = (const void *)(uintptr_t)_image_end;
#endif

	if (fb_fdt != 0) {
		mk_fdt_parse_simplefb(fb_fdt, &info);
	}

#if defined(MK_PROGRESS_TEST)
	qcom_fb_progress(3U);
#endif
#if defined(MK_STEP_DIGIT_TEST)
	qcom_fb_step_digit(3U);
#endif

#if defined(MK_C_STAGE_PAINT_TEST)
	/* Change 4: FDT simplefb parse returned. Gray. */
	raw_screen_fill(0x80808080U);
	c_stage_hold();
#endif

	if (info.addr != 0ULL && info.width != 0U && info.height != 0U) {
		uint32_t bytes = 4U;

		if (info.stride != 0U && info.width != 0U &&
		    (info.stride % info.width) == 0U) {
			bytes = info.stride / info.width;
		} else if (info.format != 0 && info.format[0] == 'r' &&
		           info.format[1] == '8') {
			bytes = 3U;
		}
		if (bytes != 3U) {
			bytes = 4U;
		}

		g_fb = (volatile uint8_t *)(uintptr_t)info.addr;
		g_width = info.width;
		g_height = info.height;
		g_stride = (info.stride != 0U) ? info.stride : (info.width * bytes);
		g_bpp = bytes;
		g_origin = "fdt-simplefb";
	}
	g_band = 0U;

#if defined(MK_PROGRESS_TEST)
	qcom_fb_progress(4U);
#endif
#if defined(MK_STEP_DIGIT_TEST)
	qcom_fb_step_digit(4U);
#endif

#if defined(MK_SOC_MSM8953)
	/* Improve on the snapshot with the pipe the display controller is
	 * actually scanning right now. Failure leaves the console above in
	 * place. MK_FB_SKIP_LIVE_MDP is a bring-up probe: stock ABL can leave
	 * a powered MDP whose pipe registers still hold a stale base, and
	 * trusting it sends every draw to unmapped memory. */
#if !defined(MK_FB_SKIP_LIVE_MDP)
	(void)fb_detect_live_mdp();
#endif
#endif

#if defined(MK_PROGRESS_TEST)
	qcom_fb_progress(5U);
#endif
#if defined(MK_STEP_DIGIT_TEST)
	qcom_fb_step_digit(5U);
#endif

#if defined(MK_C_STAGE_PAINT_TEST)
	/* Change 5: live-MDP probe returned (or was skipped). White. */
	raw_screen_fill(0xFFFFFFFFU);
	c_stage_hold();
#endif
}

void qcom_fb_clear(uint32_t rgb)
{
	uint32_t y;
	uint32_t x;
	uint64_t total;

	if (g_fb == 0) {
		return;
	}

	total = (uint64_t)g_stride * (uint64_t)g_height;

	/* Black is by far the common case (boot splash -> menu), and it has a
	 * much faster path: with 24bpp, three byte-stores per pixel means 22
	 * million volatile stores for a 1080x2280 panel. Zeroing the same bytes
	 * with 64-bit stores is one twelfth of that and is exactly black in
	 * both 24bpp and 32bpp. Pet the watchdog every 128 KiB in case ABL
	 * left it armed. */
	if (rgb == 0U && (((uintptr_t)g_fb & 7U) == 0U)) {
		volatile uint64_t *p = (volatile uint64_t *)(uintptr_t)g_fb;
		uint64_t words = total / 8U;
		uint64_t i;

		for (i = 0U; i < words; i++) {
			p[i] = 0U;
			if ((i & 0x3FFFU) == 0U) {
				pet_wdt();
			}
		}
		if ((total & 7U) != 0U) {
			volatile uint8_t *tail =
				(volatile uint8_t *)(uintptr_t)g_fb + (words * 8U);
			uint32_t rem = (uint32_t)(total & 7U);
			for (x = 0U; x < rem; x++) {
				tail[x] = 0U;
			}
		}
		fb_flush_range(0U, g_height);
		return;
	}

	for (y = 0U; y < g_height; y++) {
		volatile uint8_t *row = g_fb + ((uint64_t)y * g_stride);
		if ((y & 63U) == 0U) {
			pet_wdt();
		}
		for (x = 0U; x < g_width; x++) {
			fb_row_px(row, x, rgb);
		}
	}
	fb_flush_range(0U, g_height);
}

void qcom_fb_band(uint32_t rgb)
{
	uint32_t y0;
	uint32_t y;
	uint32_t x;

	if (g_fb == 0) {
		return;
	}
	y0 = g_band * BAND_HEIGHT;
	if ((y0 + BAND_HEIGHT) > g_height) {
		/* Out of screen — wrap rather than scribble past the buffer. */
		g_band = 0U;
		y0 = 0U;
	}
	for (y = y0; y < (y0 + BAND_HEIGHT); y++) {
		volatile uint8_t *row = g_fb + ((uint64_t)y * g_stride);
		for (x = 0U; x < g_width; x++) {
			fb_row_px(row, x, rgb);
		}
	}
	g_band++;
}


static uint32_t g_fg = TEXT_FG;
static uint32_t g_bg = TEXT_BG;

/* Cache maintenance over the framebuffer.
 *
 * entry.S DOCUMENTS "MMU off, caches off" on entry but never enforces it, and
 * that assumption is wrong here: ABL is UEFI, and UEFI runs with the MMU and
 * D-cache enabled, mapping its splash buffer as Normal write-back so drawing a
 * logo is not a stream of uncached stores.
 *
 * The failure that pointed here: the menu drew its title and all four entries,
 * and NOTHING below them — the hint row and the liveness row were simply
 * absent, on every boot. That is the signature of a dirty write-back cache
 * rather than a hang. Earlier rows reach the panel because later stores evict
 * them; the final stores of a frame are still sitting in the cache when the
 * user photographs the screen. The menu looked frozen because the last thing
 * drawn each frame is exactly the thing that never became visible.
 *
 * Cleaning by VA after each frame makes what we wrote what is displayed. This
 * is a no-op cost if the caches really are off, so it is unconditionally
 * correct rather than conditional on probing SCTLR. */
#define CACHE_LINE 64ULL

static void fb_flush_range(uint32_t y0, uint32_t y1)
{
	/* entry.S clears SCTLR_EL2.C: D-cache is off for all of stage0, so the
	 * framebuffer is already coherent with the display controller. Running
	 * dc civac here is both unnecessary and dangerous — under ABL page
	 * tables the FB is often Device-mapped, and cache maintenance on
	 * Device memory can hang the CPU (handoff §5.12–13). That showed up
	 * as a silent freeze right after SETUP when usb_step() flushed a row.
	 */
	/* No barrier either.
	 *
	 * The D-cache is off, so framebuffer stores are already visible to the
	 * display controller without one. And a bare `dsb sy` is the ONLY
	 * stall-capable instruction on this path: it waits for every outstanding
	 * memory access to retire, which with the USB controller mid-DMA is a
	 * place the CPU can sit forever.
	 *
	 * That matches the evidence exactly -- the trace glyphs for a step appear
	 * on screen (the stores landed) and execution never reaches the next
	 * statement, which is six instructions of arithmetic later. */
	(void)y0;
	(void)y1;
}

void qcom_fb_flush(void)
{
	fb_flush_range(0U, g_height);
}

void qcom_fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                       uint32_t rgb)
{
	uint32_t yy;
	uint32_t xx;

	if (g_fb == 0) {
		return;
	}
	if (x >= g_width || y >= g_height) {
		return;
	}
	if ((x + w) > g_width) {
		w = g_width - x;
	}
	if ((y + h) > g_height) {
		h = g_height - y;
	}

	for (yy = y; yy < (y + h); yy++) {
		volatile uint8_t *row = g_fb + ((uint64_t)yy * g_stride);
		for (xx = x; xx < (x + w); xx++) {
			fb_row_px(row, xx, rgb);
		}
	}
	fb_flush_range(y, y + h);
}

/* Glyph drawn at pixel coordinates with a TRANSPARENT background: only lit
 * pixels are written. The cell-based qcom_fb_puts_at() paints its background
 * for every pixel, which would erase the row highlight it is supposed to sit
 * on top of. */
static void fb_glyph_px(uint32_t px, uint32_t py, uint32_t scale, uint32_t fg,
                        char c)
{
	const uint8_t *g;
	uint32_t row;
	uint32_t bit;
	uint32_t sy;
	uint32_t sx;

	if (g_fb == 0) {
		return;
	}
	if ((unsigned char)c < FONT_FIRST || (unsigned char)c > FONT_LAST) {
		c = '?';
	}
	g = g_font8x16[(unsigned char)c - FONT_FIRST];

	for (row = 0U; row < FONT_H; row++) {
		uint8_t bits = g[row];
		for (bit = 0U; bit < FONT_W; bit++) {
			if (((bits >> (7U - bit)) & 1U) == 0U) {
				continue;
			}
			for (sy = 0U; sy < scale; sy++) {
				uint32_t y = py + (row * scale) + sy;
				volatile uint8_t *r;
				if (y >= g_height) {
					return;
				}
				r = g_fb + ((uint64_t)y * g_stride);
				for (sx = 0U; sx < scale; sx++) {
					uint32_t x = px + (bit * scale) + sx;
					if (x < g_width) {
						fb_row_px(r, x, fg);
					}
				}
			}
		}
	}
}

void qcom_fb_text_px(uint32_t px, uint32_t py, uint32_t scale, uint32_t fg,
                     const char *s)
{
	uint32_t x = px;

	if (g_fb == 0 || s == 0 || scale == 0U) {
		return;
	}
	while (*s != '\0') {
		if ((x + (FONT_W * scale)) > g_width) {
			break;
		}
		fb_glyph_px(x, py, scale, fg, *s);
		x += FONT_W * scale;
		s++;
	}
	fb_flush_range(py, py + (FONT_H * scale));
}

/* SCTLR of the current EL, so the cache question is answered by the hardware
 * instead of by assumption. Bit 0 = M (MMU), bit 2 = C (D-cache), bit 12 = I. */
uint32_t qcom_sctlr(void)
{
	uint64_t el;
	uint64_t v = 0ULL;

	__asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
	el = (el >> 2) & 3ULL;
	if (el >= 2ULL) {
		__asm__ volatile("mrs %0, sctlr_el2" : "=r"(v));
	} else {
		__asm__ volatile("mrs %0, sctlr_el1" : "=r"(v));
	}
	return (uint32_t)((v & 0xFFFFU) | (el << 24));
}

static void fb_draw_glyph(uint32_t px, uint32_t py, char c)
{
	const uint8_t *g;
	uint32_t row;
	uint32_t bit;
	uint32_t sy;
	uint32_t sx;

	if (g_fb == 0) {
		return;
	}
	if ((unsigned char)c < FONT_FIRST || (unsigned char)c > FONT_LAST) {
		c = '?';
	}
	g = g_font8x16[(unsigned char)c - FONT_FIRST];

	for (row = 0U; row < FONT_H; row++) {
		uint8_t bits = g[row];
		for (bit = 0U; bit < FONT_W; bit++) {
			/* MSB is leftmost. */
			uint32_t on = (bits >> (7U - bit)) & 1U;
			uint32_t colour = on ? g_fg : g_bg;
			for (sy = 0U; sy < TEXT_SCALE; sy++) {
				uint32_t y = py + (row * TEXT_SCALE) + sy;
				volatile uint8_t *r;
				if (y >= g_height) {
					return;
				}
				r = g_fb + ((uint64_t)y * g_stride);
				for (sx = 0U; sx < TEXT_SCALE; sx++) {
					uint32_t x = px + (bit * TEXT_SCALE) + sx;
					if (x < g_width) {
						fb_row_px(r, x, colour);
					}
				}
			}
		}
	}
}

void qcom_fb_putc(char c)
{
	if (g_fb == 0) {
		return;
	}
	if (c == '\r') {
		g_col = 0U;
		return;
	}
	if (c == '\n') {
		g_col = 0U;
		g_row++;
		/* No scrolling: wrap to the top instead. Scrolling a 1080x2340
		 * buffer by memmove takes long enough to matter when the thing
		 * you are debugging is a boot hang. */
		if ((TEXT_TOP_PAD + ((g_row + 1U) * CELL_H)) > g_height) {
			g_row = 0U;
		}
		return;
	}
	if ((TEXT_SIDE_PAD + ((g_col + 1U) * CELL_W)) > (g_width - TEXT_SIDE_PAD)) {
		g_col = 0U;
		g_row++;
		if ((TEXT_TOP_PAD + ((g_row + 1U) * CELL_H)) > g_height) {
			g_row = 0U;
		}
	}
	fb_draw_glyph(TEXT_SIDE_PAD + (g_col * CELL_W),
	              TEXT_TOP_PAD + (g_row * CELL_H), c);
	g_col++;
}

/* When set, framebuffer mirroring is suppressed. Printing costs a dc civac
 * over the whole 10 MB buffer — ~158k cache ops, tens of milliseconds — and USB
 * control transfers have millisecond deadlines (SET_ADDRESS status must land
 * within 50 ms). Logging inside the event path blows every one of them, which
 * makes the host give up and reset, which looks like a driver bug. */
static uint8_t g_fb_quiet;
static uint8_t g_fb_console_mirror;

void qcom_fb_set_quiet(int quiet)
{
	g_fb_quiet = (uint8_t)(quiet != 0);
}

void qcom_fb_set_console_mirror(int on)
{
	g_fb_console_mirror = (uint8_t)(on != 0);
}

int qcom_fb_console_mirror_enabled(void)
{
	return (g_fb_console_mirror != 0U) ? 1 : 0;
}

void qcom_fb_puts(const char *s)
{
	if (g_fb_quiet != 0U) {
		return;
	}
	if (s == 0) {
		return;
	}
	while (*s != '\0') {
		qcom_fb_putc(*s);
		s++;
	}
	/* The scrolling console can wrap mid-string, so the touched rows are not
	 * a simple range — flush everything. Not a hot path: this is the boot log,
	 * a few hundred lines over a whole boot. */
	fb_flush_range(0U, g_height);
}


void qcom_fb_puts_at(uint32_t col, uint32_t row, const char *s,
                     uint32_t fg, uint32_t bg)
{
	uint32_t c = col;

	if (g_fb == 0 || s == 0) {
		return;
	}
	g_fg = fg;
	g_bg = bg;
	while (*s != '\0') {
		if ((TEXT_SIDE_PAD + ((c + 1U) * CELL_W)) > (g_width - TEXT_SIDE_PAD)) {
			break;
		}
		fb_draw_glyph(TEXT_SIDE_PAD + (c * CELL_W),
		              TEXT_TOP_PAD + (row * CELL_H), *s);
		c++;
		s++;
	}
	g_fg = TEXT_FG;
	g_bg = TEXT_BG;
	/* Only the one text row was touched — flushing the whole 10 MB buffer per
	 * string would dominate the frame time for no benefit. */
	fb_flush_range(TEXT_TOP_PAD + (row * CELL_H),
	               TEXT_TOP_PAD + ((row + 1U) * CELL_H));
}

void qcom_fb_surface(volatile uint8_t **fb, uint32_t *stride,
                     uint32_t *w, uint32_t *h, uint32_t *bpp)
{
	if (fb != 0)     { *fb = g_fb; }
	if (stride != 0) { *stride = g_stride; }
	if (w != 0)      { *w = g_width; }
	if (h != 0)      { *h = g_height; }
	if (bpp != 0)    { *bpp = g_bpp; }
}

uint32_t qcom_fb_width(void)  { return g_width; }
uint32_t qcom_fb_height(void) { return g_height; }
uint32_t qcom_fb_bpp(void)    { return g_bpp; }
uint32_t qcom_fb_stride(void) { return g_stride; }

uint64_t qcom_fb_base(void)
{
	return (uint64_t)(uintptr_t)g_fb;
}

/* "mdp-live", "fdt-simplefb", "fallback" or "none". Printed at boot so a
 * photo of the screen says which geometry source was used. */
const char *qcom_fb_origin(void)
{
	return g_origin;
}

uint32_t qcom_fb_rows(void)
{
	if (g_fb == 0 || CELL_H == 0U) {
		return 0U;
	}
	return (g_height - TEXT_TOP_PAD) / CELL_H;
}
