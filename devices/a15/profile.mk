DEVICE_NAME := a15
SOC_FAMILY := mt6789

# Galaxy A15 4G (SM-A155F/M) stage0 profile.
BOOT_LABEL := boot
ROOT_LABEL := root

# Touch control is still not implemented.
# Display is framebuffer-only: the S6E8FC3 panel and MT6789 DSI/DSC setup are
# owned by the bootloader; stage0 renders into the bootloader's OVL framebuffer.
# USB fastboot uses the MT6789 clock/TPHY paths; Type-C/PD is left to the
# bootloader (the A15 uses an MT6375 TCPC, not the A16 SGM7220).
HAS_TOUCH := n
HAS_FB := y
HAS_FASTBOOT_USB := y

# The A15 bootloader LCM tag still carries the legacy NT36672E name even though
# the board's actual panel driver is Samsung S6E8FC3 (s6e8fc3_a15).
LCM_BOOT_NAME := nt36672e_fhdp_dsi_vdo_60hz_jdi_dphy_drv

# The Galaxy A15 stores the Samsung BCB in the "para" GPT partition.  Resolve
# it at runtime instead of guessing a sector LBA; the legacy eMMC path still
# owns the write.  This is device-untested.  Some public A15 dumps report UFS
# while the DTS also contains an mmc0/eMMC node, so the actual variant is not
# confirmed; recovery-BCB writes may remain unavailable on UFS variants.
BCB_PARA_LABEL := para

# No A15 source evidence was found for OPPO Phoenix reserve partitions.
# Leave the Phoenix fields unset so they disable cleanly.
