DEVICE_NAME := daisy
MK_DAISY_VERSION := 0.0.22
SOC_FAMILY := msm8953

# Runtime defaults for the Qualcomm chainloader. stage0/qcom looks up the
# nested Peacock GPT label directly in C, so these are informational here;
# keep them in sync with the qcom boot path.
BOOT_LABEL := peacock_boot
ROOT_LABEL := root

# ABL's boot image path expects a device tree inside the image. The packed
# payload is a bare arm64 Image, so the build appends this DTB and puts its
# offset in the ARM64 header at 0x2C (see tools/append-dtb.py). This is the
# same DTB PRP carries; ABL passes it in x0 and MK patches the memory node
# before the kernel handoff.
DEVICE_APPEND_DTB := devices/daisy/msm8953-xiaomi-daisy.dtb

# The Mi A2 Lite has a live simple-framebuffer handed over by ABL, so the
# bootloader menu is usable. USB fastboot is proven on MSM8953 (dwc3 backend,
# same gadget as SM6125) and is the only log channel the device has.
HAS_TOUCH := n
HAS_FB := y
HAS_FASTBOOT_USB := y

# The USB fastboot window is a handoff, not a parking spot: the menu keeps
# draining USB events, so daisy must reach the menu at enumeration instead of
# waiting for a Power press.
USB_AUTO_EXIT := y

# Auto-boot PeacockOS from the menu after the standard 36-tick countdown, so
# an unattended phone still comes up. A key press or live fastboot traffic
# cancels the countdown (see the menu loop in stage0/qcom/qcom_menu.c).
MENU_TIMEOUT_USB := 36

# Pseudo recovery partition. daisy is A/B with no recovery partition; ABL loads
# the MinKernel boot image from the start of boot_a (64 MiB). Reserve the next
# 32 MiB of boot_a for the PRP Android boot image. mk exposes this region to
# fastboot as "recovery" and the RECOVERY menu entry boots it directly.
RECOVERY_OFFSET := 0x00800000
RECOVERY_SIZE := 0x02000000
