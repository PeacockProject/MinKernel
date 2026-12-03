#ifndef QCOM_MENU_H
#define QCOM_MENU_H

#include <stdint.h>

/* On-screen boot menu: framebuffer out, PMIC keys in.
 *
 * Volume down = next, volume up = previous, power = select. That matches what
 * every Android user already expects from a bootloader, so it needs no
 * on-screen explanation beyond the hint line.
 *
 * Returns the chosen action. Auto-selects the default after a timeout so a
 * phone that boots with nobody watching still boots. */
typedef enum {
	MENU_BOOT_PEACOCK = 0,
	MENU_RECOVERY,
	MENU_REBOOT,
	MENU_POWEROFF,
	MENU_COUNT
} menu_action_t;

/* timeout_ticks == 0 selects the default immediately (no menu).
 * timeout_ticks == QCOM_MENU_NO_AUTOBOOT keeps the menu up until a key is
 * pressed; used while the payload behind the default entry is still being
 * brought up, where an idle phone wandering off is worse than waiting. */
#define QCOM_MENU_NO_AUTOBOOT 0xFFFFFFFFU
menu_action_t qcom_menu_run(uint32_t timeout_ticks);

#endif /* QCOM_MENU_H */
