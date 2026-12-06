#ifndef MK_MENU_H
#define MK_MENU_H

#include <stdint.h>

/* The MinKernel on-screen menu, drawn identically on every SoC.
 *
 * This used to live inside mk_ui.c, tangled up with MediaTek display-controller
 * work, and the Qualcomm port grew a second menu that merely LOOKED like it.
 * Two renderers that must be kept in step by hand drift apart the first time
 * one of them is touched, so the drawing is here and the SoC code supplies only
 * a surface.
 *
 * Everything below is plain pixel work against a linear framebuffer: no MMIO,
 * no display controller, nothing platform-specific. The caller resolves where
 * the framebuffer is, how wide a line is and how many BYTES a pixel is — that
 * part legitimately differs (MediaTek reads it out of the OVL registers,
 * Qualcomm inherits ABL's simplefb, which is 32bpp on ginkgo but 24bpp on
 * daisy) — and everything after that is shared.
 */

typedef struct {
	volatile uint8_t *fb;   /* base of the visible surface       */
	uint32_t stride;        /* bytes per line, NOT pixels        */
	uint32_t width;         /* visible pixels per line           */
	uint32_t height;        /* visible lines                     */
	uint32_t bpp;           /* BYTES per pixel: 3 or 4           */
} mk_menu_surface_t;

/* Labels are a 2D char array, NOT an array of pointers, and that is load-bearing.
 * stage0 is linked at address 0 and loaded elsewhere, so a pointer table in
 * .rodata holds link-time addresses that are wrong at runtime — the row labels
 * silently drew nothing while the title (a literal, reached PC-relative via
 * adrp) rendered fine. A 2D array is addressed as base + i*stride from a
 * PC-relative base, so it needs no relocation. Do not "tidy" this into
 * const char *const *. */
#define MK_MENU_LABEL_MAX 24

typedef struct {
	const char *title;                 /* header strip text            */
	const char (*items)[MK_MENU_LABEL_MAX];  /* one label per row      */
	uint32_t item_count;
	uint32_t selected;                 /* index to highlight           */
	const char *help;                  /* footer line, may be 0        */
	uint32_t secs_left;                /* countdown digit, 0 = none    */
	uint8_t counting;                  /* draw the countdown at all    */
} mk_menu_model_t;

/* Draw the whole menu. Safe to call repeatedly; every element is repainted, so
 * a shorter string cannot leave the tail of a longer one behind. */
void mk_menu_render(const mk_menu_surface_t *s, const mk_menu_model_t *m);

/* Repaint only the two rows whose selection changed. A row is ~1/8th of the
 * card, so scrolling costs two row paints instead of a full card repaint.
 * Pass the selection the screen was last drawn with. */
void mk_menu_render_selection(const mk_menu_surface_t *s,
                              const mk_menu_model_t *m,
                              uint32_t previous_selected);

/* Repaint only the footer strip. The current footer is a fixed control hint,
 * so this is only needed if a caller starts putting changing text here. */
void mk_menu_render_footer(const mk_menu_surface_t *s, const mk_menu_model_t *m);

/* Paint the background: black, with the Peacock logo centred. Separate from
 * mk_menu_render() on purpose — the logo is large and the framebuffer is
 * uncached here, so redrawing it on every selection change would make the menu
 * crawl. Call it once when the menu opens. */
void mk_menu_draw_background(const mk_menu_surface_t *s);

/* Same, but the caller has already filled the panel black (the Qualcomm port
 * has a faster full-screen zero path than the generic rectangle fill). Skips
 * the redundant full-screen clear and only draws the wordmark and logo. */
void mk_menu_draw_background_precleared(const mk_menu_surface_t *s);

/* Primitives, exposed because both ports already had their own copies and the
 * boot-status and charging screens use them too. */
void mk_menu_fill_rect(const mk_menu_surface_t *s, uint32_t x, uint32_t y,
                       uint32_t w, uint32_t h, uint32_t argb);
void mk_menu_text(const mk_menu_surface_t *s, uint32_t x, uint32_t y,
                  uint32_t scale, uint32_t argb, const char *text);

#endif /* MK_MENU_H */
