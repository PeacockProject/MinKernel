/* mk_menu.c — see mk_menu.h.
 *
 * Lifted verbatim from render_fastboot_menu_overlay() in mk_ui.c, minus the
 * MediaTek OVL plumbing that surrounded it. The layout constants, colours and
 * the 5x7 font are the originals: the point of moving this here was to stop
 * having two implementations, not to redesign the thing while moving it.
 */

#include "mk_menu.h"
#include "peacock_logo_asset.h"

/* Card geometry. Proportions come from the MediaTek original (a 720-wide
 * panel); they are derived from the surface width here so a 1080-wide phone
 * gets the same design rather than a small card in the corner. */
#define CARD_MARGIN_X    20U
#define CARD_MARGIN_Y    24U
#define HDR_INSET        4U
#define HDR_H            26U
#define ROW_INSET        12U
#define ROW_H            48U
#define ROW_PITCH        54U
#define ROWS_TOP         44U
#define TITLE_Y          10U
#define ROW_TEXT_DY      14U
#define HELP_GAP         14U

#define COL_CARD_BG      0xf0181818U
/* Peacock teal. This is a SHARED constant, so it applies to both ports —
 * it is the project's colour, not a per-device one. If the MediaTek screen
 * should stay sea green (0xff2e8b57), this needs to move into
 * mk_menu_model_t as a theme field rather than be forked again. */
#define COL_ACCENT       0xff23b7aeU   /* peacock teal */
#define COL_ROW_SEL      0xff23b7aeU
#define COL_ROW_UNSEL    0xff303030U
#define COL_FG           0xffffffffU
#define COL_FG_SEL       0xff081808U

#define DESIGN_W         720U   /* the panel the layout was drawn for */

static uint32_t d2p(uint32_t design_units, uint32_t panel_w)
{
	return (uint32_t)(((uint64_t)design_units * panel_w) / DESIGN_W);
}

/* Store one pixel. Both surfaces this project boots on are described by the
 * simple-framebuffer binding: ginkgo is "a8r8g8b8" (4 bytes, xRGB in a
 * little-endian word) and daisy is "r8g8b8" (3 bytes, which on little-endian
 * is B,G,R). A live MDP pipe may also report RGB565 (2 bytes); that is what
 * lk2nd's continuous-splash console draws with. bpp is BYTES per pixel, not
 * bits, and 0 means the caller did not know — treat that as the 32bpp default
 * so an old caller keeps working. */
static inline void mk_menu_put_px(const mk_menu_surface_t *s,
                                  volatile uint8_t *line,
                                  uint32_t x, uint32_t argb)
{
	if (s->bpp == 3U) {
		volatile uint8_t *p = line + ((uint64_t)x * 3U);
		p[0] = (uint8_t)(argb & 0xFFU);
		p[1] = (uint8_t)((argb >> 8) & 0xFFU);
		p[2] = (uint8_t)((argb >> 16) & 0xFFU);
	} else if (s->bpp == 2U) {
		uint32_t r = (argb >> 16) & 0xFFU;
		uint32_t g = (argb >> 8) & 0xFFU;
		uint32_t b = argb & 0xFFU;
		((volatile uint16_t *)line)[x] =
			(uint16_t)(((r & 0xF8U) << 8) | ((g & 0xFCU) << 3) | (b >> 3));
	} else {
		((volatile uint32_t *)line)[x] = argb;
	}
}

/* 5x7 bitmap font, both cases.
 *
 * This is the union of the two tables that used to exist: mk_ui.c's menu font
 * (uppercase, digits, punctuation) and its separate wordmark font, which had
 * lowercase i/n/e/r/l so "MinKernel" read correctly. Those lowercase glyphs
 * below are the originals. */
static uint8_t mk_menu_glyph_row(char c, uint32_t row)
{
	static const uint8_t font5x7[128][7] = {
		['A'] = {0x0eU, 0x11U, 0x11U, 0x1fU, 0x11U, 0x11U, 0x11U},
		['B'] = {0x1eU, 0x11U, 0x11U, 0x1eU, 0x11U, 0x11U, 0x1eU},
		['C'] = {0x0eU, 0x11U, 0x10U, 0x10U, 0x10U, 0x11U, 0x0eU},
		['D'] = {0x1eU, 0x11U, 0x11U, 0x11U, 0x11U, 0x11U, 0x1eU},
		['E'] = {0x1fU, 0x10U, 0x10U, 0x1eU, 0x10U, 0x10U, 0x1fU},
		['F'] = {0x1fU, 0x10U, 0x10U, 0x1eU, 0x10U, 0x10U, 0x10U},
		['G'] = {0x0fU, 0x10U, 0x10U, 0x13U, 0x11U, 0x11U, 0x0fU},
		['H'] = {0x11U, 0x11U, 0x11U, 0x1fU, 0x11U, 0x11U, 0x11U},
		['I'] = {0x1fU, 0x04U, 0x04U, 0x04U, 0x04U, 0x04U, 0x1fU},
		['J'] = {0x01U, 0x01U, 0x01U, 0x01U, 0x11U, 0x11U, 0x0eU},
		['K'] = {0x11U, 0x12U, 0x14U, 0x18U, 0x14U, 0x12U, 0x11U},
		['L'] = {0x10U, 0x10U, 0x10U, 0x10U, 0x10U, 0x10U, 0x1fU},
		['M'] = {0x11U, 0x1bU, 0x15U, 0x15U, 0x11U, 0x11U, 0x11U},
		['N'] = {0x11U, 0x11U, 0x19U, 0x15U, 0x13U, 0x11U, 0x11U},
		['O'] = {0x0eU, 0x11U, 0x11U, 0x11U, 0x11U, 0x11U, 0x0eU},
		['P'] = {0x1eU, 0x11U, 0x11U, 0x1eU, 0x10U, 0x10U, 0x10U},
		['Q'] = {0x0eU, 0x11U, 0x11U, 0x11U, 0x15U, 0x12U, 0x0dU},
		['R'] = {0x1eU, 0x11U, 0x11U, 0x1eU, 0x14U, 0x12U, 0x11U},
		['S'] = {0x0fU, 0x10U, 0x10U, 0x0eU, 0x01U, 0x01U, 0x1eU},
		['T'] = {0x1fU, 0x04U, 0x04U, 0x04U, 0x04U, 0x04U, 0x04U},
		['U'] = {0x11U, 0x11U, 0x11U, 0x11U, 0x11U, 0x11U, 0x0eU},
		['V'] = {0x11U, 0x11U, 0x11U, 0x11U, 0x11U, 0x0aU, 0x04U},
		['W'] = {0x11U, 0x11U, 0x11U, 0x15U, 0x15U, 0x15U, 0x0aU},
		['X'] = {0x11U, 0x11U, 0x0aU, 0x04U, 0x0aU, 0x11U, 0x11U},
		['Y'] = {0x11U, 0x11U, 0x0aU, 0x04U, 0x04U, 0x04U, 0x04U},
		['Z'] = {0x1fU, 0x01U, 0x02U, 0x04U, 0x08U, 0x10U, 0x1fU},
		['0'] = {0x0eU, 0x11U, 0x13U, 0x15U, 0x19U, 0x11U, 0x0eU},
		['1'] = {0x04U, 0x0cU, 0x04U, 0x04U, 0x04U, 0x04U, 0x0eU},
		['2'] = {0x0eU, 0x11U, 0x01U, 0x02U, 0x04U, 0x08U, 0x1fU},
		['3'] = {0x1eU, 0x01U, 0x01U, 0x0eU, 0x01U, 0x01U, 0x1eU},
		['4'] = {0x02U, 0x06U, 0x0aU, 0x12U, 0x1fU, 0x02U, 0x02U},
		['5'] = {0x1fU, 0x10U, 0x10U, 0x1eU, 0x01U, 0x01U, 0x1eU},
		['6'] = {0x0eU, 0x10U, 0x10U, 0x1eU, 0x11U, 0x11U, 0x0eU},
		['7'] = {0x1fU, 0x01U, 0x02U, 0x04U, 0x08U, 0x08U, 0x08U},
		['8'] = {0x0eU, 0x11U, 0x11U, 0x0eU, 0x11U, 0x11U, 0x0eU},
		['9'] = {0x0eU, 0x11U, 0x11U, 0x0fU, 0x01U, 0x01U, 0x0eU},
		['-'] = {0x00U, 0x00U, 0x00U, 0x0eU, 0x00U, 0x00U, 0x00U},
		[':'] = {0x00U, 0x04U, 0x00U, 0x00U, 0x04U, 0x00U, 0x00U},
		['/'] = {0x01U, 0x02U, 0x02U, 0x04U, 0x08U, 0x08U, 0x10U},
		['('] = {0x02U, 0x04U, 0x08U, 0x08U, 0x08U, 0x04U, 0x02U},
		[')'] = {0x08U, 0x04U, 0x02U, 0x02U, 0x02U, 0x04U, 0x08U},
		['a'] = {0x00U, 0x00U, 0x0eU, 0x01U, 0x0fU, 0x11U, 0x0fU},
		['b'] = {0x10U, 0x10U, 0x1eU, 0x11U, 0x11U, 0x11U, 0x1eU},
		['c'] = {0x00U, 0x00U, 0x0eU, 0x10U, 0x10U, 0x11U, 0x0eU},
		['d'] = {0x01U, 0x01U, 0x0fU, 0x11U, 0x11U, 0x11U, 0x0fU},
		['e'] = {0x00U, 0x00U, 0x0eU, 0x11U, 0x1fU, 0x10U, 0x0fU},
		['f'] = {0x06U, 0x09U, 0x08U, 0x1cU, 0x08U, 0x08U, 0x08U},
		['g'] = {0x00U, 0x00U, 0x0fU, 0x11U, 0x0fU, 0x01U, 0x0eU},
		['h'] = {0x10U, 0x10U, 0x16U, 0x19U, 0x11U, 0x11U, 0x11U},
		['i'] = {0x04U, 0x00U, 0x0cU, 0x04U, 0x04U, 0x04U, 0x0eU},
		['j'] = {0x02U, 0x00U, 0x06U, 0x02U, 0x02U, 0x12U, 0x0cU},
		['k'] = {0x10U, 0x10U, 0x12U, 0x14U, 0x18U, 0x14U, 0x12U},
		['l'] = {0x0cU, 0x04U, 0x04U, 0x04U, 0x04U, 0x04U, 0x0eU},
		['m'] = {0x00U, 0x00U, 0x1aU, 0x15U, 0x15U, 0x15U, 0x15U},
		['n'] = {0x00U, 0x00U, 0x1aU, 0x15U, 0x11U, 0x11U, 0x11U},
		['o'] = {0x00U, 0x00U, 0x0eU, 0x11U, 0x11U, 0x11U, 0x0eU},
		['p'] = {0x00U, 0x00U, 0x1eU, 0x11U, 0x1eU, 0x10U, 0x10U},
		['q'] = {0x00U, 0x00U, 0x0fU, 0x11U, 0x0fU, 0x01U, 0x01U},
		['r'] = {0x00U, 0x00U, 0x16U, 0x19U, 0x10U, 0x10U, 0x10U},
		['s'] = {0x00U, 0x00U, 0x0fU, 0x10U, 0x0eU, 0x01U, 0x1eU},
		['t'] = {0x08U, 0x08U, 0x1cU, 0x08U, 0x08U, 0x09U, 0x06U},
		['u'] = {0x00U, 0x00U, 0x11U, 0x11U, 0x11U, 0x13U, 0x0dU},
		['v'] = {0x00U, 0x00U, 0x11U, 0x11U, 0x11U, 0x0aU, 0x04U},
		['w'] = {0x00U, 0x00U, 0x11U, 0x11U, 0x15U, 0x15U, 0x0aU},
		['x'] = {0x00U, 0x00U, 0x11U, 0x0aU, 0x04U, 0x0aU, 0x11U},
		['y'] = {0x00U, 0x00U, 0x11U, 0x11U, 0x0fU, 0x01U, 0x0eU},
		['z'] = {0x00U, 0x00U, 0x1fU, 0x02U, 0x04U, 0x08U, 0x1fU},
		['>'] = {0x00U, 0x10U, 0x08U, 0x04U, 0x08U, 0x10U, 0x00U},
	};
	uint8_t uc = (uint8_t)c;

	if (row >= 7U) {
		return 0U;
	}
	/* No case folding. mk_ui.c carried a SECOND glyph table purely so the
	 * "MinKernel" wordmark could render in mixed case; folding a-z to A-Z
	 * here is what turned it into "MINKERNEL" when the two fonts were
	 * merged. One table, both cases. */
	if (uc >= 128U) {
		return 0U;
	}
	return font5x7[uc][row];
}

void mk_menu_fill_rect(const mk_menu_surface_t *s, uint32_t x, uint32_t y,
                       uint32_t w, uint32_t h, uint32_t argb)
{
	uint32_t iy;
	uint32_t ix;
	uint32_t x_end;
	uint32_t y_end;

	if (s == 0 || s->fb == 0 || w == 0U || h == 0U ||
	    x >= s->width || y >= s->height) {
		return;
	}

	x_end = x + w;
	y_end = y + h;
	if (x_end > s->width) {
		x_end = s->width;
	}
	if (y_end > s->height) {
		y_end = s->height;
	}

	/* Hoist the bpp branch out of the pixel loop. The menu card is made of
	 * large flat rectangles and the framebuffer is uncached, so a branch per
	 * pixel is a measurable part of a full repaint. */
	if (s->bpp == 3U) {
		uint8_t r = (uint8_t)(argb & 0xFFU);
		uint8_t g = (uint8_t)((argb >> 8) & 0xFFU);
		uint8_t b = (uint8_t)((argb >> 16) & 0xFFU);

		for (iy = y; iy < y_end; iy++) {
			volatile uint8_t *p =
				s->fb + ((uint64_t)iy * s->stride) +
				((uint64_t)x * 3U);
			for (ix = x; ix < x_end; ix++) {
				p[0] = r;
				p[1] = g;
				p[2] = b;
				p += 3;
			}
		}
	} else if (s->bpp == 2U) {
		uint32_t r = (argb >> 16) & 0xFFU;
		uint32_t g = (argb >> 8) & 0xFFU;
		uint32_t b = argb & 0xFFU;
		uint16_t v = (uint16_t)(((r & 0xF8U) << 8) |
		                        ((g & 0xFCU) << 3) | (b >> 3));

		for (iy = y; iy < y_end; iy++) {
			volatile uint16_t *p = (volatile uint16_t *)
				(s->fb + ((uint64_t)iy * s->stride));
			for (ix = x; ix < x_end; ix++) {
				p[ix] = v;
			}
		}
	} else {
		for (iy = y; iy < y_end; iy++) {
			volatile uint32_t *p = (volatile uint32_t *)
				(s->fb + ((uint64_t)iy * s->stride));
			for (ix = x; ix < x_end; ix++) {
				p[ix] = argb;
			}
		}
	}
}

/* Foreground pixels only — the labels sit on top of an already-filled row, and
 * painting a background would punch a rectangle through the highlight. */
void mk_menu_text(const mk_menu_surface_t *s, uint32_t x, uint32_t y,
                  uint32_t scale, uint32_t argb, const char *text)
{
	uint32_t i;
	uint32_t row;
	uint32_t col;
	uint32_t sx;
	uint32_t sy;

	if (s == 0 || s->fb == 0 || text == 0 || scale == 0U) {
		return;
	}

	for (i = 0U; text[i] != '\0'; i++) {
		uint32_t char_x = x + (i * (6U * scale));

		for (row = 0U; row < 7U; row++) {
			uint8_t bits = mk_menu_glyph_row(text[i], row);

			for (col = 0U; col < 5U; col++) {
				if ((bits & (1U << (4U - col))) == 0U) {
					continue;
				}
				for (sy = 0U; sy < scale; sy++) {
					uint32_t py = y + (row * scale) + sy;
					volatile uint8_t *line;

					if (py >= s->height) {
						continue;
					}
					line = s->fb + ((uint64_t)py * s->stride);
					for (sx = 0U; sx < scale; sx++) {
						uint32_t px = char_x + (col * scale) + sx;
						if (px < s->width) {
							mk_menu_put_px(s, line, px, argb);
						}
					}
				}
			}
		}
	}
}

/* Black field with the logo centred. Scaled down by whole-number steps only:
 * a nearest-neighbour minify with a fractional ratio shimmers badly on a
 * high-DPI panel, and the asset (720x1290) already fits most phone screens. */
static void mk_menu_draw_label(const mk_menu_surface_t *s)
{
	static const char text[] = "MinKernel";
	const uint32_t glyph_w = 5U;
	const uint32_t glyph_h = 7U;
	uint32_t scale = d2p(4U, s->width);
	uint32_t spacing = d2p(4U, s->width);
	uint32_t base_y = d2p(56U, s->width);
	uint32_t n = (uint32_t)(sizeof(text) - 1U);
	uint32_t text_w;
	uint32_t base_x = 0U;
	uint32_t i;
	uint32_t row;
	uint32_t col;
	uint32_t sy;
	uint32_t sx;

	if (scale == 0U) {
		scale = 1U;
	}
	text_w = (n * glyph_w * scale) + ((n - 1U) * spacing);
	if (s->width > text_w) {
		base_x = (s->width - text_w) / 2U;
	}
	if ((base_y + (glyph_h * scale)) >= s->height) {
		return;
	}

	for (i = 0U; i < n; i++) {
		uint32_t char_x = base_x + (i * ((glyph_w * scale) + spacing));

		for (row = 0U; row < glyph_h; row++) {
			uint8_t bits = mk_menu_glyph_row(text[i], row);

			for (col = 0U; col < glyph_w; col++) {
				if ((bits & (1U << (glyph_w - 1U - col))) == 0U) {
					continue;
				}
				for (sy = 0U; sy < scale; sy++) {
					volatile uint8_t *line =
						s->fb +
						((uint64_t)(base_y + (row * scale) + sy) * s->stride);
					for (sx = 0U; sx < scale; sx++) {
						uint32_t px = char_x + (col * scale) + sx;
						if (px < s->width) {
							mk_menu_put_px(s, line, px, 0xffffffffU);
						}
					}
				}
			}
		}
	}
}

void mk_menu_draw_background(const mk_menu_surface_t *s)
{
	if (s == 0 || s->fb == 0 || s->width == 0U || s->height == 0U) {
		return;
	}

	mk_menu_fill_rect(s, 0U, 0U, s->width, s->height, 0xff000000U);
	mk_menu_draw_background_precleared(s);
}

void mk_menu_draw_background_precleared(const mk_menu_surface_t *s)
{
	uint32_t dst_w;
	uint32_t dst_h;
	uint32_t logo_x;
	uint32_t logo_y;
	uint32_t x;
	uint32_t y;
	uint32_t xstep;
	uint32_t ystep;
	uint32_t yacc;

	if (s == 0 || s->fb == 0 || s->width == 0U || s->height == 0U) {
		return;
	}

	mk_menu_draw_label(s);

	/* Scale to the panel rather than blitting 1:1. The asset is 720 wide,
	 * drawn for a 720-wide phone; on a 1080-wide one a 1:1 copy leaves a
	 * postage stamp in the middle. Fit to width, then clamp if that would
	 * overflow the height, and keep the aspect ratio either way.
	 *
	 * The logo is a one-bit white mask on a black field, so only lit pixels
	 * are written. The source step is a 16.16 fixed-point accumulator: the
	 * old code did a 64-bit multiply and divide PER OUTPUT PIXEL, which with
	 * caches off was a large part of why the menu took so long to appear. */
	dst_w = s->width;
	dst_h = (uint32_t)(((uint64_t)dst_w * MK_STAGE0_PEACOCK_LOGO_HEIGHT) /
	                   MK_STAGE0_PEACOCK_LOGO_WIDTH);
	if (dst_h > s->height) {
		dst_h = s->height;
		dst_w = (uint32_t)(((uint64_t)dst_h * MK_STAGE0_PEACOCK_LOGO_WIDTH) /
		                   MK_STAGE0_PEACOCK_LOGO_HEIGHT);
	}
	if (dst_w == 0U || dst_h == 0U) {
		return;
	}

	logo_x = (s->width - dst_w) / 2U;
	logo_y = (s->height - dst_h) / 2U;
	xstep = ((uint32_t)MK_STAGE0_PEACOCK_LOGO_WIDTH << 16) / dst_w;
	ystep = ((uint32_t)MK_STAGE0_PEACOCK_LOGO_HEIGHT << 16) / dst_h;
	yacc = 0U;

	if (s->bpp == 3U) {
		for (y = 0U; y < dst_h; y++) {
			const uint8_t *src = &g_peacock_logo_mask[
				(uint64_t)(yacc >> 16) *
				MK_STAGE0_PEACOCK_LOGO_ROW_BYTES];
			volatile uint8_t *p =
				s->fb + ((uint64_t)(logo_y + y) * s->stride) +
				((uint64_t)logo_x * 3U);
			uint32_t xacc = 0U;

			for (x = 0U; x < dst_w; x++) {
				uint32_t sx = xacc >> 16;

				if ((src[sx >> 3] &
				     (0x80U >> (sx & 7U))) != 0U) {
					p[0] = 0xFFU;
					p[1] = 0xFFU;
					p[2] = 0xFFU;
				}
				p += 3;
				xacc += xstep;
			}
			yacc += ystep;
		}
	} else if (s->bpp == 2U) {
		for (y = 0U; y < dst_h; y++) {
			const uint8_t *src = &g_peacock_logo_mask[
				(uint64_t)(yacc >> 16) *
				MK_STAGE0_PEACOCK_LOGO_ROW_BYTES];
			volatile uint16_t *p = (volatile uint16_t *)
				(s->fb + ((uint64_t)(logo_y + y) * s->stride) +
				 ((uint64_t)logo_x * 2U));
			uint32_t xacc = 0U;

			for (x = 0U; x < dst_w; x++) {
				uint32_t sx = xacc >> 16;

				if ((src[sx >> 3] &
				     (0x80U >> (sx & 7U))) != 0U) {
					*p = 0xFFFFU;
				}
				p++;
				xacc += xstep;
			}
			yacc += ystep;
		}
	} else {
		for (y = 0U; y < dst_h; y++) {
			const uint8_t *src = &g_peacock_logo_mask[
				(uint64_t)(yacc >> 16) *
				MK_STAGE0_PEACOCK_LOGO_ROW_BYTES];
			volatile uint32_t *p = (volatile uint32_t *)
				(s->fb + ((uint64_t)(logo_y + y) * s->stride) +
				 ((uint64_t)logo_x * 4U));
			uint32_t xacc = 0U;

			for (x = 0U; x < dst_w; x++) {
				uint32_t sx = xacc >> 16;

				if ((src[sx >> 3] &
				     (0x80U >> (sx & 7U))) != 0U) {
					*p = 0xFFFFFFFFU;
				}
				p++;
				xacc += xstep;
			}
			yacc += ystep;
		}
	}
}

/* Card geometry.
 *
 * The constants below are the MediaTek original verbatim, expressed against the
 * 720-wide panel it was designed on, and EVERYTHING is scaled by one uniform
 * ratio (panel width / 720). An earlier version invented a per-element scale
 * and applied it inconsistently — (scale-1) to rows and pitch, scale to the
 * header and text — which on a 1080 panel meant x2 on some elements and x3 on
 * others. The result was a bloated card with the title floating off its own
 * header strip. One ratio, applied to every dimension, keeps the design
 * identical at any size. */
#define D_CARD_X         20U
#define D_CARD_MARGIN_Y  24U
#define D_HDR_INSET      4U
#define D_HDR_H          26U
#define D_ROW_INSET      12U
#define D_ROW_H          48U
#define D_ROW_PITCH      54U
#define D_ROWS_TOP       44U
#define D_TITLE_Y        10U
#define D_ROW_TEXT_DY    14U
#define D_HELP_GAP       14U
#define D_HELP_TAIL      30U    /* card body kept below the help line */
#define D_TEXT_SCALE     2U     /* the original drew all text at scale 2 */

typedef struct {
	uint32_t x0;
	uint32_t y0;
	uint32_t box_w;
	uint32_t box_h;
	uint32_t hdr_inset;
	uint32_t hdr_h;
	uint32_t row_inset;
	uint32_t row_h;
	uint32_t row_pitch;
	uint32_t rows_top;
	uint32_t title_y;
	uint32_t row_text_dy;
	uint32_t help_y;
	uint32_t help_h;
	uint32_t tscale;
} menu_geom_t;

static int menu_geom(const mk_menu_surface_t *s, const mk_menu_model_t *m,
                     menu_geom_t *g)
{
	uint32_t w;

	if (s == 0 || m == 0 || g == 0 || s->fb == 0 || s->stride < 4U) {
		return 0;
	}
	if (s->width == 0U || s->height == 0U || m->item_count == 0U) {
		return 0;
	}
	w = s->width;

	g->tscale = d2p(D_TEXT_SCALE, w);
	if (g->tscale == 0U) {
		g->tscale = 1U;
	}

	g->x0          = d2p(D_CARD_X, w);
	g->box_w       = w - (2U * g->x0);
	g->hdr_inset   = d2p(D_HDR_INSET, w);
	g->hdr_h       = d2p(D_HDR_H, w);
	g->row_inset   = d2p(D_ROW_INSET, w);
	g->row_h       = d2p(D_ROW_H, w);
	g->row_pitch   = d2p(D_ROW_PITCH, w);
	g->rows_top    = d2p(D_ROWS_TOP, w);
	g->title_y     = d2p(D_TITLE_Y, w);
	g->row_text_dy = d2p(D_ROW_TEXT_DY, w);

	/* Same shape the original derives: rows, then a gap, then the help line,
	 * then a little tail of card below it. */
	g->help_y = g->rows_top + (g->row_pitch * m->item_count)
	            + d2p(D_HELP_GAP, w);
	g->help_h = 7U * g->tscale;
	g->box_h  = g->help_y + g->help_h + d2p(D_HELP_TAIL, w);

	if (g->box_h > s->height) {
		g->box_h = s->height;
	}
	if (s->height > (g->box_h + d2p(D_CARD_MARGIN_Y, w))) {
		g->y0 = s->height - g->box_h - d2p(D_CARD_MARGIN_Y, w);
	} else {
		g->y0 = 0U;
	}

	/* help_y and rows_top are card-relative above; make them absolute now. */
	g->help_y += g->y0;
	return 1;
}

static void menu_footer_text(const mk_menu_surface_t *s,
                             const mk_menu_model_t *m, const menu_geom_t *g)
{
	/* Always the control hints. The original declares a countdown buffer and
	 * deliberately does not draw it ("skip countdown drawing"), so the footer
	 * is a stable legend rather than something that changes every second —
	 * which is also why it never needed repainting. secs_left stays in the
	 * model for a caller that wants it elsewhere. */
	(void)m->counting;
	(void)m->secs_left;
	if (m->help != 0) {
		mk_menu_text(s, g->x0 + g->row_inset, g->help_y, g->tscale,
		             COL_FG, m->help);
	}
}

/* Repaint ONLY the footer strip.
 *
 * The countdown ticks while nothing else on screen changes, and a full card
 * repaint is tens of thousands of uncached pixel writes — enough to see the
 * menu redraw itself every tick. One short strip is a rounding error. */
void mk_menu_render_footer(const mk_menu_surface_t *s, const mk_menu_model_t *m)
{
	menu_geom_t g;

	if (!menu_geom(s, m, &g)) {
		return;
	}
	mk_menu_fill_rect(s, g.x0 + g.row_inset, g.help_y,
	                  g.box_w - (2U * g.row_inset), g.help_h, COL_CARD_BG);
	menu_footer_text(s, m, &g);
}

static void menu_render_row(const mk_menu_surface_t *s,
                            const mk_menu_model_t *m, const menu_geom_t *g,
                            uint32_t i)
{
	uint32_t ry = g->y0 + g->rows_top + (i * g->row_pitch);

	mk_menu_fill_rect(s, g->x0 + g->row_inset, ry,
	                  g->box_w - (2U * g->row_inset), g->row_h,
	                  (i == m->selected) ? COL_ROW_SEL : COL_ROW_UNSEL);
	mk_menu_text(s, g->x0 + g->row_inset + d2p(12U, s->width),
	             ry + g->row_text_dy, g->tscale,
	             (i == m->selected) ? COL_FG_SEL : COL_FG,
	             m->items[i]);
}

void mk_menu_render_selection(const mk_menu_surface_t *s,
                              const mk_menu_model_t *m,
                              uint32_t previous_selected)
{
	menu_geom_t g;

	if (!menu_geom(s, m, &g)) {
		return;
	}

	if (previous_selected < m->item_count) {
		menu_render_row(s, m, &g, previous_selected);
	}
	if (m->selected < m->item_count && m->selected != previous_selected) {
		menu_render_row(s, m, &g, m->selected);
	}
}

void mk_menu_render(const mk_menu_surface_t *s, const mk_menu_model_t *m)
{
	menu_geom_t g;
	uint32_t i;

	if (!menu_geom(s, m, &g)) {
		return;
	}

	mk_menu_fill_rect(s, g.x0, g.y0, g.box_w, g.box_h, COL_CARD_BG);
	mk_menu_fill_rect(s, g.x0 + g.hdr_inset, g.y0 + g.hdr_inset,
	                  g.box_w - (2U * g.hdr_inset), g.hdr_h, COL_ACCENT);

	if (m->title != 0) {
		mk_menu_text(s, g.x0 + g.row_inset, g.y0 + g.title_y, g.tscale,
		             COL_FG_SEL, m->title);
	}

	for (i = 0U; i < m->item_count; i++) {
		menu_render_row(s, m, &g, i);
	}

	mk_menu_fill_rect(s, g.x0 + g.row_inset, g.help_y,
	                  g.box_w - (2U * g.row_inset), g.help_h, COL_CARD_BG);
	menu_footer_text(s, m, &g);
}
