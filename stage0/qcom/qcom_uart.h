#ifndef QCOM_UART_H
#define QCOM_UART_H

/* Debug console. Named uart_puts_all() to match the signature the ported
 * mk_boot/mk_fdt/mk_ext2 code already calls, so those files stay untouched.
 *
 * NOTE: on a retail Redmi Note 8 the UART pads are not exposed, so this is
 * usually a no-op in practice — see qcom_uart.c. It is still worth keeping:
 * it costs nothing, it works on a board with the test points wired, and
 * without it the ported files would not link. */
void uart_puts_all(const char *s);
void uart_put_hex64(unsigned long long v);
void mk_stage0_uart_init(void);

#endif /* QCOM_UART_H */
