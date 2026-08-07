#ifndef QCOM_UART_H
#define QCOM_UART_H

/* GENI debug UART (uart4 @ 0x4a90000, gpio16/17, 115200 8n1).
 *
 * Named uart_puts_all() to match the signature the ported mk_boot/mk_fdt/
 * mk_ext2 code already calls, so those files stay untouched. Also mirrors to
 * the framebuffer console as a fallback. */
void uart_puts_all(const char *s);
void uart_put_hex64(unsigned long long v);
void mk_stage0_uart_init(void);

#endif /* QCOM_UART_H */
