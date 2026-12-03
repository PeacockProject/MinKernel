#ifndef QCOM_SOC_H
#define QCOM_SOC_H

/* Per-SoC hardware constants for the Qualcomm stage0 tree.
 *
 * The object list already swaps whole drivers per SoC family (see the
 * Makefile), because the debug UART and USB backends are different hardware.
 * This header covers the remaining differences that are just addresses: the
 * SDHCI host, the SPMI arbiter geometry, PON/restart registers, the APSS
 * watchdog, TLMM, and the fallback framebuffer.
 *
 * Only one of MK_SOC_SM6125 / MK_SOC_MSM8953 is defined by the build.
 */

#if defined(MK_SOC_MSM8953)

/* --- MSM8953 (Xiaomi Mi A2 Lite / daisy) -------------------------------- */

#define QCOM_SOC_NAME               "MSM8953/msm8953"

/* mmc@7824900: the "hc" register window starts at +0x4900. The legacy
 * MCI/vendor window sits 0x900 below it ("core" in the DT), and holds
 * SDCC_MCI_HC_MODE (0x78) and the core version (0x50). */
#define QCOM_SDHC1_BASE             0x07824900UL
#define QCOM_SDHC1_CORE_BASE        0x07824000UL

/* spmi@200f000: core/chnls/obsrvr/cnfg windows from msm8953.dtsi.
 * This is a v2/v3 arbiter: the APID map lives at core+0x800 and channels
 * are 0x8000 apart with a 0x1000-per-EE term. */
#define QCOM_SPMI_CORE              0x0200F000UL
#define QCOM_SPMI_CHNLS             0x02400000UL
#define QCOM_SPMI_OBSRVR            0x02C00000UL
#define QCOM_SPMI_CNFG              0x0200A000UL
#define QCOM_SPMI_LEGACY_ARB        1
#define QCOM_SPMI_MAP_OFFSET        0x0800UL
/* chnls and obsrvr are 0x800000 long: 256 channels at 0x8000. Scanning
 * beyond that walks out of the window and aborts the bus. */
#define QCOM_SPMI_MAX_APID          256U
#define QCOM_SPMI_OBS_STRIDE        0x8000UL
#define QCOM_SPMI_RW_STRIDE         0x8000UL
#define QCOM_SPMI_EE_STRIDE         0x1000UL

/* APSS watchdog: qcom,wdt@b017000. */
#define QCOM_WDT_BASE               0x0B017000UL

/* msm_restart_prepare(): IMEM restart reason and PS_HOLD. */
#define QCOM_IMEM_RESTART_REASON    0x0860065CULL
#define QCOM_PSHOLD_BASE            0x004AB000ULL
#define QCOM_RESTART_BOOTLOADER     0x77665500U

/* PM8953 PON is "qcom,pm8916-pon" (GEN1): reason << 2 under mask 0xFC. */
#define QCOM_PON_SID                0x0U
#define QCOM_PON_BASE               0x0800U
#define QCOM_PON_SOFT_RB_SPARE      0x088FU
#define QCOM_PON_REASON_SHIFT       2U
#define QCOM_PON_REASON_MASK        0xFCU
#define QCOM_PON_REASON_BOOTLOADER  0x02U

/* Remaining PON registers used by bring-up diagnostics. Offsets are from the
 * stock qpnp-power-on.c definitions; the reset-type register is what stock
 * Android programs before dropping PS_HOLD. */
#define QCOM_PON_REVISION2          0x0801U
#define QCOM_PON_PERPH_SUBTYPE      0x0805U
#define QCOM_PON_REASON1            0x0808U
#define QCOM_PON_WARMBOOT_STATUS1   0x080AU
#define QCOM_PON_WARMBOOT_STATUS2   0x080BU
#define QCOM_PON_POFF_REASON1       0x080CU
#define QCOM_PON_POFF_REASON2       0x080DU
#define QCOM_PON_PS_HOLD_RESET_CTL  0x085AU
#define QCOM_PON_PS_HOLD_RESET_CTL2 0x085BU
#define QCOM_PON_RESET_ENABLE       0x80U
#define QCOM_PON_RESET_TYPE_MASK    0x0FU
#define QCOM_PON_PSHOLD_WARM_RESET  0x01U
#define QCOM_PON_PSHOLD_SHUTDOWN    0x04U
#define QCOM_PON_PSHOLD_HARD_RESET  0x07U

/* TLMM: volume-up is GPIO85, active low. */
#define QCOM_TLMM_BASE              0x01000000UL
#define QCOM_VOLUP_TLMM_GPIO        85U
#define QCOM_VOLUP_IS_TLMM          1

/* BLSP1 UART1 debug console (serial@78af000, gpio4/5). */
#define QCOM_UART_BASE              0x078AF000UL

/* GCC is always clocked; every register below lives in it. */
#define QCOM_GCC_BASE               0x01800000UL
#define QCOM_UART_GCC_BASE          QCOM_GCC_BASE

/* dwc3 (usb@7000000) and its Qualcomm wrapper (usb@70f8800), plus the QUSB2
 * PHY (phy@79000). msm8953.dtsi puts the wrapper 0xf8800 above the core, the
 * same relative layout SM6125 uses. High-speed only: the SS QMP PHY at
 * 0x78000 is left alone because the port is USB 2.0. */
#define QCOM_USB_DWC3_BASE          0x07000000UL
#define QCOM_USB_QSCRATCH_BASE      0x070F8800UL
#define QCOM_USB_QUSB2_PHY_BASE     0x00079000UL

/* AHB2PHY must be put in wait state before the PHY registers are reachable;
 * 0x11 is lk2nd's qusb2_phy_reset() value. */
#define QCOM_USB_AHB2PHY_TOP_CFG    0x0007E010UL
#define QCOM_USB_AHB2PHY_WAIT_STATE 0x11U

/* USB clock controller (drivers/clk/qcom/gcc-msm8953.c). USB30_GDSC is marked
 * ALWAYS_ON in mainline, but ABL is free to have collapsed it before boot. */
#define QCOM_GCC_USB30_GDSCR          0x3F078UL
#define QCOM_GCC_USB30_BCR            0x3F070UL
#define QCOM_GCC_USB30_MASTER_CBCR    0x3F000UL
#define QCOM_GCC_USB30_SLEEP_CBCR     0x3F004UL
#define QCOM_GCC_USB30_MOCK_UTMI_CBCR 0x3F008UL
#define QCOM_GCC_PCNOC_USB3_AXI_CBCR  0x3F038UL
#define QCOM_GCC_USB_PHY_CFG_AHB_CBCR 0x3F080UL
#define QCOM_GCC_QUSB_REF_CBCR        0x41030UL
#define QCOM_GCC_QUSB2_PHY_BCR        0x4103CUL

/* MDSS/MDP5 register window (msm8953.dtsi: mdss@1a00000) and the GCC GDSC
 * status bit that says the MDP power domain is still on. The bootloader's
 * splash/fastboot UI is scanned out by an MDP pipe whose framebuffer base is
 * NOT guaranteed to be any address in the device tree; lk2nd reads it back
 * from the pipe (lk2nd/display/cont-splash/pipe.c). MK does the same now. */
#define QCOM_MDP_BASE               0x01A00000UL
#define QCOM_MDP_GDSCR              0x0184D078UL
#define QCOM_MDP_GDSC_POWER_ON      0x80000000U

/* Fallback panel if neither MDP detection nor a simplefb node succeeds. */
#define QCOM_FB_FALLBACK_BASE       0x90001000ULL
#define QCOM_FB_FALLBACK_WIDTH      1080U
#define QCOM_FB_FALLBACK_HEIGHT     2280U
#define QCOM_FB_FALLBACK_STRIDE     3240U
#define QCOM_FB_FALLBACK_BPP        3U

#else /* SM6125 / ginkgo */

#define QCOM_SOC_NAME               "SM6125/trinket"

#define QCOM_SDHC1_BASE             0x04744000UL

#define QCOM_SPMI_CORE              0x01C40000UL
#define QCOM_SPMI_CHNLS             0x01E00000UL
#define QCOM_SPMI_OBSRVR            0x03E00000UL
#define QCOM_SPMI_CNFG              0x01C0A000UL
#define QCOM_SPMI_LEGACY_ARB        0
#define QCOM_SPMI_MAP_OFFSET        0x0900UL
#define QCOM_SPMI_MAX_APID          128U
#define QCOM_SPMI_OBS_STRIDE        0x0080UL
#define QCOM_SPMI_RW_STRIDE         0x10000UL
#define QCOM_SPMI_EE_STRIDE         0x10000UL

#define QCOM_WDT_BASE               0x0F017000UL

#define QCOM_IMEM_RESTART_REASON    0x0C12565CULL
#define QCOM_PSHOLD_BASE            0x0440B000ULL
#define QCOM_RESTART_BOOTLOADER     0x77665500U

/* PM6125 PON is GEN2: reason << 1 under mask 0xFE. */
#define QCOM_PON_SID                0x0U
#define QCOM_PON_BASE               0x0800U
#define QCOM_PON_SOFT_RB_SPARE      0x088FU
#define QCOM_PON_REASON_SHIFT       1U
#define QCOM_PON_REASON_MASK        0xFEU
#define QCOM_PON_REASON_BOOTLOADER  0x02U

/* Diagnostic PON registers. The shared USB command set can dump these on any
 * SoC; only the reset-type writes are gated to MSM8953. */
#define QCOM_PON_REVISION2          0x0801U
#define QCOM_PON_PERPH_SUBTYPE      0x0805U
#define QCOM_PON_REASON1            0x0808U
#define QCOM_PON_WARMBOOT_STATUS1   0x080AU
#define QCOM_PON_WARMBOOT_STATUS2   0x080BU
#define QCOM_PON_POFF_REASON1       0x080CU
#define QCOM_PON_POFF_REASON2       0x080DU
#define QCOM_PON_PS_HOLD_RESET_CTL  0x085AU
#define QCOM_PON_PS_HOLD_RESET_CTL2 0x085BU
#define QCOM_PON_RESET_ENABLE       0x80U
#define QCOM_PON_RESET_TYPE_MASK    0x0FU
#define QCOM_PON_PSHOLD_WARM_RESET  0x01U
#define QCOM_PON_PSHOLD_SHUTDOWN    0x04U
#define QCOM_PON_PSHOLD_HARD_RESET  0x07U

/* ginkgo volume-up is PMIC GPIO5, not a TLMM pin. */
#define QCOM_TLMM_BASE              0x03D00000UL
#define QCOM_VOLUP_TLMM_GPIO        0U
#define QCOM_VOLUP_IS_TLMM          0

#define QCOM_UART_BASE              0x04A90000UL

/* GCC is always clocked; every register below lives in it. */
#define QCOM_GCC_BASE               0x01400000UL
#define QCOM_UART_GCC_BASE          QCOM_GCC_BASE

/* dwc3 (usb@4e00000), wrapper (usb@4ef8800), QUSB2 PHY (phy@1613000). */
#define QCOM_USB_DWC3_BASE          0x04E00000UL
#define QCOM_USB_QSCRATCH_BASE      0x04EF8800UL
#define QCOM_USB_QUSB2_PHY_BASE     0x01613000UL

/* USB clock controller (drivers/clk/qcom/gcc-sm6125.c). */
#define QCOM_GCC_USB30_GDSCR          0x1A004UL
#define QCOM_GCC_USB30_BCR            0x1A000UL
#define QCOM_GCC_USB30_MASTER_CBCR    0x1A010UL
#define QCOM_GCC_USB30_SLEEP_CBCR     0x1A014UL
#define QCOM_GCC_USB30_MOCK_UTMI_CBCR 0x1A018UL
#define QCOM_GCC_SYS_NOC_USB3_AXI_CBCR 0x1A080UL
#define QCOM_GCC_CFG_NOC_USB3_AXI_CBCR 0x1A084UL
#define QCOM_GCC_AHB2PHY_USB_CBCR     0x1D008UL
#define QCOM_GCC_QUSB2_PHY_BCR        0x1C000UL

#define QCOM_FB_FALLBACK_BASE       0x5C000000ULL
#define QCOM_FB_FALLBACK_WIDTH      1080U
#define QCOM_FB_FALLBACK_HEIGHT     2340U
#define QCOM_FB_FALLBACK_STRIDE     (1080U * 4U)
#define QCOM_FB_FALLBACK_BPP        4U

#endif

#endif /* QCOM_SOC_H */
