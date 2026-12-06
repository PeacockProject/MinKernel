#ifndef QCOM_USB_H
#define QCOM_USB_H

#include <stdint.h>

/* USB/dwc3 support, on the way to a fastboot implementation.
 *
 * qcom_usb_probe() is READ-ONLY. It answers the question that decides how much
 * work fastboot actually is: did ABL leave the USB island clocked and the PHY
 * up? ABL runs its own fastboot, so it might have. If it did, we skip writing a
 * clock-controller driver entirely and go straight to the gadget side.
 *
 * Returns 1 if a dwc3 core responded with a valid Synopsys ID. */
int qcom_usb_probe(void);

/* Soft-reset the core, select device mode, install an event buffer and set
 * RUN_STOP (which asserts the D+ pull-up). Returns 1 if the core started. */
/* Bring up the QUSB2 PHY (sm6115 tuning table). Returns 1 if the PLL locked. */
int qcom_usb_phy_init(void);

/* QSCRATCH wrapper: UTMI-as-pipe-clock, and the VBUS/session-valid override
 * without which the core never believes a host is attached. */
void qcom_usb_qscratch_init(void);

int qcom_usb_start_device(void);

/* Drain posted controller events, printing each. A non-zero return with a cable
 * connected proves power, clocks, core init and the event buffer are all right
 * — everything short of the gadget logic. */
uint32_t qcom_usb_poll_events(void);

/* Print the in-memory USB trace. Call AFTER the USB window, never during. */
void qcom_usb_dump_trace(void);

/* Draw the poll-loop iteration count. Distinguishes 'slow' from 'frozen'. */
void qcom_usb_show_progress(uint32_t n);

/* Progress marker from the PREVIOUS boot, read out of IMEM (survives reset). */
uint32_t qcom_usb_last_step(void);

/* Current DSTS link state (4 = DISCONNECTED, 14 = RESET, 0 = ON). */
uint32_t qcom_usb_link_state(void);

/* EP0: configure the control endpoint and arm a SETUP receive. */
void qcom_usb_ep0_init(void);
/* Dispatch one raw controller event word. */
void qcom_usb_handle_event(uint32_t evt);

uint32_t qcom_usb_cmd_count(void);

/* Non-zero once the host has sent SET_CONFIGURATION and the bulk pair is live.
 * This is the "enumeration is over" signal: control transfers are done, so the
 * USB window can hand the device over to the menu without stranding it behind
 * a key press. */
int qcom_usb_bulk_ready(void);

/* Fastboot "oem boot" set this: the host asked for an immediate extlinux
 * boot, so the caller should skip the menu and go straight to handoff. */
int qcom_usb_boot_requested(void);

/* Optional kernel file selected by "oem boot /path", or NULL to use the
 * kernel named in extlinux.conf. */
const char *qcom_usb_boot_kernel_path(void);

/* "oem recovery" / "reboot recovery" set this: the host asked for an immediate
 * boot of the PRP recovery image in the pseudo recovery region. */
int qcom_usb_recovery_requested(void);

#endif /* QCOM_USB_H */
