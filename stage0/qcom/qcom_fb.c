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
/* 3x scale: 8x16 glyphs are unreadable on a 1080x2340 panel at 1x. */
#define TEXT_SCALE   3U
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
			uint32_t colour = on ? TEXT_FG : TEXT_BG;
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

void qcom_fb_puts(const char *s)
{
	if (s == 0) {
		return;
	}
	while (*s != '\0') {
		qcom_fb_putc(*s);
		s++;
	}
}
