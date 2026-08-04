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
void qcom_fb_putc(char c);

/* Clean the framebuffer out of the D-cache so what was written is what is
 * displayed. ABL hands over with the MMU and caches ON (it is UEFI), and the
 * buffer is mapped write-back, so without this the last stores of a frame stay
 * dirty in cache and never reach the panel. */
void qcom_fb_flush(void);

/* SCTLR of the current EL, packed as (EL << 24) | (SCTLR & 0xFFFF).
 * Bit 0 = M (MMU on), bit 2 = C (D-cache on), bit 12 = I (I-cache on). */
uint32_t qcom_sctlr(void);

/* Paint the next band. Colour is 0x00RRGGBB. */
void qcom_fb_band(uint32_t rgb);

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
