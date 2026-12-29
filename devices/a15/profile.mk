DEVICE_NAME := a15
SOC_FAMILY := mt6789

# Galaxy A15 4G (SM-A155F/M) stage0 profile.
BOOT_LABEL := boot
ROOT_LABEL := root

# No verified A15 panel/LCM profile and no A15 USB fastboot PHY bring-up yet.
HAS_TOUCH := n
HAS_FB := n
HAS_FASTBOOT_USB := n

# The Galaxy A15 stores the Samsung BCB in the "para" GPT partition.  Resolve
# it at runtime instead of guessing a sector LBA; the legacy eMMC path still
# owns the write.  This is device-untested.  Some public A15 dumps report UFS
# while the DTS also contains an mmc0/eMMC node, so the actual variant is not
# confirmed; recovery-BCB writes may remain unavailable on UFS variants.
BCB_PARA_LABEL := para

# No A15 source evidence was found for OPPO Phoenix reserve partitions.
# Leave the Phoenix fields unset so they disable cleanly.
