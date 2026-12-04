#ifndef QCOM_FB_H
#define QCOM_FB_H

#include <stdint.h>

/* Framebuffer progress bands — the only debugging channel this phone has.
 *
 * A retail Redmi Note 8 exposes no UART pads, so uart_puts_all() writes into
 * the void and a failed boot is an indistinguishable black screen. But ABL
 * leaves the panel lit with its splash still displayed (that is what you see
 * frozen on a hung boot), so the framebuffer is live and ours to write.
 *
 * Each call to qcom_fb_band() fills the next horizontal stripe down the screen.
 * Counting stripes tells you exactly how far stage0 got — no console needed. */

void qcom_fb_init(const void *fdt);

/* Text console. This is the real debugging channel: colour bands cannot be
 * read by everyone, and they carry one bit each where a line of text carries a
 * sentence. uart_puts_all() mirrors into here, so every existing message in
 * mk_boot/mk_ext2/stage0 appears on screen with no call-site changes. */
void qcom_fb_puts(const char *s);

/* Draw at an explicit character cell, with colours. Used by the menu, which
 * redraws rows in place rather than scrolling. */
void qcom_fb_puts_at(uint32_t col, uint32_t row, const char *s,
                     uint32_t fg, uint32_t bg);
uint32_t qcom_fb_rows(void);

/* Panel geometry, so callers can lay out against the real size instead of
 * hardcoding one. */
/* Hand the raw surface to the shared menu renderer (stage0/common/mk_menu.c),
 * which is the same code the MediaTek port draws with. Stride is in BYTES and
 * bpp is BYTES per pixel. */
void qcom_fb_surface(volatile uint8_t **fb, uint32_t *stride,
                     uint32_t *w, uint32_t *h, uint32_t *bpp);

uint32_t qcom_fb_width(void);
uint32_t qcom_fb_height(void);
uint32_t qcom_fb_bpp(void);    /* bytes per pixel: 2, 3 or 4 */
uint32_t qcom_fb_stride(void); /* bytes per line */
uint64_t qcom_fb_base(void);   /* physical address of the live scanout */

/* Where the geometry came from: "mdp-live" (read back from the running MDP5
 * pipe), "fdt-simplefb", "fallback", or "none". */
const char *qcom_fb_origin(void);
void qcom_fb_putc(char c);

/* Clean the framebuffer out of the D-cache so what was written is what is
 * displayed. ABL hands over with the MMU and caches ON (it is UEFI), and the
 * buffer is mapped write-back, so without this the last stores of a frame stay
 * dirty in cache and never reach the panel. */
void qcom_fb_flush(void);

/* Suppress framebuffer mirroring. Printing is far too slow to do inside a USB
 * transfer: each string flushes the whole framebuffer out of cache. */
void qcom_fb_set_quiet(int quiet);

/* Debug switch for the UART→framebuffer mirror. OFF by default: every line
 * flushes the entire 10 MB framebuffer, which is tens of milliseconds and
 * stalls fastboot transfers. The exception handler turns it on explicitly so
 * crash output still reaches the screen. */
void qcom_fb_set_console_mirror(int on);
int qcom_fb_console_mirror_enabled(void);

/* Filled rectangle, for drawing the menu card and its row highlights. */
void qcom_fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                       uint32_t rgb);

/* Text at PIXEL coordinates with a transparent background — only lit pixels
 * are written, so a label can sit on top of a filled row without punching a
 * rectangle through it. qcom_fb_puts_at() paints its background and would. */
void qcom_fb_text_px(uint32_t px, uint32_t py, uint32_t scale, uint32_t fg,
                     const char *s);

/* SCTLR of the current EL, packed as (EL << 24) | (SCTLR & 0xFFFF).
 * Bit 0 = M (MMU on), bit 2 = C (D-cache on), bit 12 = I (I-cache on). */
uint32_t qcom_sctlr(void);

/* Paint the next band. Colour is 0x00RRGGBB. */
void qcom_fb_band(uint32_t rgb);

#if defined(MK_C_STAGE_PAINT_TEST)
/* Debug-only checkpoint dwell, shared with stage0.c so the C-entry fill
 * stays on screen long enough to count. */
void c_stage_hold(void);
#endif

#if defined(MK_PROGRESS_TEST)
/* Debug-only persistent progress meter. Repaints the panel with `step`/8 of
 * the visible 7 MiB white over gray. No delay loop: the last completed
 * checkpoint remains on screen, so a hang is read off the white fraction. */
void qcom_fb_progress(unsigned step);
#endif

#if defined(MK_STEP_DIGIT_TEST)
/* Debug-only: paint one huge digit (0-9) on the raw panel. Every checkpoint
 * repaints the screen with its step number, so the last number visible is
 * the exact checkpoint reached. No timing and nothing to estimate. */
void qcom_fb_step_digit(unsigned step);
#endif

/* Fill the whole screen — used to clear ABL's splash so the bands are the only
 * thing on screen and cannot be confused with the stock logo. */
void qcom_fb_clear(uint32_t rgb);

#define FB_RED     0x00FF0000U
#define FB_GREEN   0x0000FF00U
#define FB_BLUE    0x000000FFU
#define FB_YELLOW  0x00FFFF00U
#define FB_CYAN    0x0000FFFFU
#define FB_MAGENTA 0x00FF00FFU
#define FB_WHITE   0x00FFFFFFU

#endif /* QCOM_FB_H */
