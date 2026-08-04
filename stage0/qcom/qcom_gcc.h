#ifndef QCOM_GCC_H
#define QCOM_GCC_H

#include <stdint.h>

/* Power up and ungate the USB island (GDSC + branch clocks).
 *
 * Must be called BEFORE any access to dwc3, QSCRATCH or the QUSB2 PHY. On this
 * SoC a read of a collapsed power domain aborts the bus and hangs the CPU — it
 * is not a safe way to probe whether the block is alive.
 *
 * Returns 1 if the domain powered on. */
int qcom_gcc_usb_enable(void);

#endif /* QCOM_GCC_H */
