DEVICE_NAME := ginkgo
SOC_FAMILY := sm6125

# Runtime defaults for the Qualcomm chainloader. stage0/qcom looks up the
# nested Peacock GPT label directly in C, so these are informational here;
# keep them in sync with the qcom boot path.
BOOT_LABEL := peacock_boot
ROOT_LABEL := root

# Device-specific toggles (consumed by platform code where it applies).
HAS_TOUCH := y
HAS_FB := y
HAS_FASTBOOT_USB := y
