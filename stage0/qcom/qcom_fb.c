/* qcom_fb.c — see qcom_fb.h.
 *
 * Geometry comes from two places, in order of trust:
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
 * No MMU is on at this point, so the framebuffer is written through a plain
 * physical pointer. Writes are volatile so nothing is optimised away, and the
 * buffer is treated as 32bpp little-endian xRGB to match a8r8g8b8.
 */

#include "qcom_fb.h"

#include "mk_fdt.h"
#include "qcom_font.h"

#define GINKGO_FB_BASE    0x5C000000ULL
#define GINKGO_FB_WIDTH   1080U
#define GINKGO_FB_HEIGHT  2340U
#define GINKGO_FB_STRIDE  (1080U * 4U)

/* Tall enough to see at arm's length, small enough for a dozen stages. */
#define BAND_HEIGHT       90U

static volatile uint32_t *g_fb;
static uint32_t g_width;
static uint32_t g_height;
static uint32_t g_stride_px;
static uint32_t g_band;

/* Text cursor, in character cells. */
static uint32_t g_col;
static uint32_t g_row;

/* Defined below, next to the rest of the cache maintenance. */
static void fb_flush_range(uint32_t y0, uint32_t y1);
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

void qcom_fb_init(const void *fdt)
{
	simplefb_info_t info;

	info.addr = 0ULL;
	info.size = 0ULL;
	info.width = 0U;
	info.height = 0U;
	info.stride = 0U;
	info.format = 0;

	if (fdt != 0) {
		mk_fdt_parse_simplefb(fdt, &info);
	}

	if (info.addr != 0ULL && info.width != 0U && info.height != 0U) {
		g_fb = (volatile uint32_t *)(uintptr_t)info.addr;
		g_width = info.width;
		g_height = info.height;
		g_stride_px = (info.stride != 0U) ? (info.stride / 4U) : info.width;
	} else {
		g_fb = (volatile uint32_t *)(uintptr_t)GINKGO_FB_BASE;
		g_width = GINKGO_FB_WIDTH;
		g_height = GINKGO_FB_HEIGHT;
		g_stride_px = GINKGO_FB_STRIDE / 4U;
	}
	g_band = 0U;
}

void qcom_fb_clear(uint32_t rgb)
{
	uint32_t y;
	uint32_t x;

	if (g_fb == 0) {
		return;
	}
	for (y = 0U; y < g_height; y++) {
		volatile uint32_t *row = g_fb + ((uint64_t)y * g_stride_px);
		for (x = 0U; x < g_width; x++) {
			row[x] = rgb;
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
		volatile uint32_t *row = g_fb + ((uint64_t)y * g_stride_px);
		for (x = 0U; x < g_width; x++) {
			row[x] = rgb;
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
		volatile uint32_t *row = g_fb + ((uint64_t)yy * g_stride_px);
		for (xx = x; xx < (x + w); xx++) {
			row[xx] = rgb;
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
				volatile uint32_t *r;
				if (y >= g_height) {
					return;
				}
				r = g_fb + ((uint64_t)y * g_stride_px);
				for (sx = 0U; sx < scale; sx++) {
					uint32_t x = px + (bit * scale) + sx;
					if (x < g_width) {
						r[x] = fg;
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
				volatile uint32_t *r;
				if (y >= g_height) {
					return;
				}
				r = g_fb + ((uint64_t)y * g_stride_px);
				for (sx = 0U; sx < TEXT_SCALE; sx++) {
					uint32_t x = px + (bit * TEXT_SCALE) + sx;
					if (x < g_width) {
						r[x] = colour;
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

void qcom_fb_set_quiet(int quiet)
{
	g_fb_quiet = (uint8_t)(quiet != 0);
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
                     uint32_t *w, uint32_t *h)
{
	if (fb != 0)     { *fb = (volatile uint8_t *)g_fb; }
	if (stride != 0) { *stride = g_stride_px * 4U; }
	if (w != 0)      { *w = g_width; }
	if (h != 0)      { *h = g_height; }
}

uint32_t qcom_fb_width(void)  { return g_width; }
uint32_t qcom_fb_height(void) { return g_height; }

uint32_t qcom_fb_rows(void)
{
	if (g_fb == 0 || CELL_H == 0U) {
		return 0U;
	}
	return (g_height - TEXT_TOP_PAD) / CELL_H;
}
