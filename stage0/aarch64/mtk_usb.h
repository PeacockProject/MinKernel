#ifndef MK_STAGE0_MTK_USB_H
#define MK_STAGE0_MTK_USB_H

#include <stdint.h>

int mk_stage0_mtk_usb_fastboot_init(void);
void mk_stage0_mtk_usb_fastboot_poll(void);
uint8_t mk_stage0_mtk_usb_fastboot_downloading(void);
uint8_t mk_stage0_mtk_usb_fastboot_take_action(void);
void mk_stage0_mtk_usb_set_serial_ascii(const char *serial);
void mk_stage0_fastboot_action_immediate(uint8_t action);

#define MK_FASTBOOT_ACTION_NONE 0U
#define MK_FASTBOOT_ACTION_REBOOT 1U
#define MK_FASTBOOT_ACTION_REBOOT_BOOTLOADER 2U
#define MK_FASTBOOT_ACTION_CONTINUE 3U
#define MK_FASTBOOT_ACTION_REBOOT_RECOVERY 4U

#endif
