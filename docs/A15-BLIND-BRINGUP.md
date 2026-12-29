# Galaxy A15 4G (SM-A155F/M, MT6789) blind MinKernel bring-up

This document records the A15 4G port and, more importantly, the values that
could not be checked against a physical handset.  It is deliberately written
so a later tester can distinguish source-derived facts from assumptions.

## Scope

Implemented:

- SD-card boot/root delivery for the Galaxy A15 4G (`a15`, MT6789).
- MT6789 MSDC1 bring-up, 4-bit SD identification, standard-capacity and
  SDHC/SDXC PIO reads, and CSD capacity parsing.
- MT6366 VMC/VMCH power sequencing through the MT6789 ARB PWRAP.
- MT6789 PWRAP/MT6366 key, charger, and power-off register paths.
- Runtime active-storage selection: a bootable SD card is preferred; the
  existing eMMC path remains the fallback and the only write/BCB medium.
- A15 profile, boot-image layout, and vendored TWRP `dtb.img`.
- A15 profile has no verified display/LCM, touch, or USB-fastboot hardware
  bring-up.  It boots automatically once the Peacock boot/root labels are
  found instead of entering a silent interactive menu.

Explicitly excluded:

- Galaxy A15 5G (SM-A156x / MT6835).  No MT6835 or A15 5G code is added.
- UFS support.  Public A15 firmware extracts have been reported as UFS (for
  example the UFS/LU dump output reported at
  <https://gsmforum.ru/resources/samsung-a155f.30083/>), while this tree's
  legacy MediaTek storage code is eMMC-only and the A15 DTS also carries an
  enabled-looking `mmc0` eMMC node.  The retail variant is not confirmed.
  The A15 profile therefore relies on the SD card for boot/root.  The existing
  eMMC path is preserved, but no UFS support is added.

## Sources used

- Kernel source: `poqdavid/android_kernel_samsung_sma155f`, branch `kernelsu`.
  Relevant files include:
  - `drivers/mmc/host/mtk-mmc.c` and `mtk-mmc.h`
  - `drivers/pinctrl/mediatek/pinctrl-mt6789.c`
  - `drivers/clk/mediatek/clk-mt6789.c` and `clk-mt6789-bus.c`
  - `drivers/mfd/mtk-pmic-wrap.c`
  - `drivers/regulator/mt6358-regulator.c`, `mt6358-registers.h`
  - `drivers/misc/mediatek/pmic/mtk-pmic-keys.c`
  - `include/linux/mfd/mt6358/registers.h` / `upmu_hw_mt6358.h`
- A15 DTS/DTSIs for the `mmc1` node, regulators, pinctrl, pwrap, and clock
  controllers.
- TWRP device trees:
  - `devhunter1/android_device_samsung_a15`, branch `android-12.1`
  - `twrpdtgen/android_device_samsung_a15`, branch
    `a15nsxx-user-12-SP1A.210812.016-A155FXXU6CYE3-release-keys`
- Stock A15 `boot.img` (header version 4) and TWRP's `prebuilt/dtb.img`
  (188001-byte Android dt_table, vendored as `devices/a15/dtb.img`).

## A15 boot image values

From `BoardConfig.mk` and the stock/TWRP boot image:

| Item | Value |
| --- | --- |
| Base | `0x3fff8000` |
| Kernel offset | `0x00008000` |
| Ramdisk offset | `0x26f08000` |
| Second offset | `0xc0008000` |
| Tags offset | `0x07c88000` |
| DTB offset | `0x07c88000` |
| Page size | `4096` |
| Header version used by this port | `2` (TWRP boot target) |
| Board | `SRPWI18B003` |
| Partition size | `83886080` |
| OS version | `12.0.0` |
| Patch level | `2025-08` |
| DTB size | `188001` bytes |
| Kernel command line | `androidboot.selinux=permissive bootopt=64S3,32N2,64N2 loop.max_part=7` |
| Footer | literal `SEANDROIDENFORCE` |

The stock A15 boot image is header version **4** and carries a Samsung signing
block / AVB footer.  The TWRP boot target uses header version 2 and only
appends `SEANDROIDENFORCE`; this port follows the TWRP boot target.  The
resulting image is **not** a stock-signed or AVB-signed boot image and must be
used with the bootloader unlocked as appropriate for the device.

`tools/pack-bootimg.sh --device a15` resolves the cached
`devices/a15/dtb.img` before it would extract a stock DTB or build one from
DTS.  The generated image's header was verified with `unpackbootimg`.

## MT6789/MT6366 values

### PWRAP

- Base: `0x10026000`
- Register map:
  - `INIT_DONE2 = 0x0`
  - `TIMER_EN = 0x3e4`
  - `INT_EN = 0x450`
  - `WACS2_CMD = 0x880`
  - `SWINF_2_WDATA_31_0 = 0x884`
  - `SWINF_2_RDATA_31_0 = 0x894`
  - `WACS2_VLDCLR = 0x8a4`
  - `WACS2_RDATA = 0x8a8`
- ARB read:
  - wait idle (`((WACS2_RDATA >> 1) & 7) == 0`)
  - write the raw register address to `WACS2_CMD`
  - wait for `WFVLDCLR` (6)
  - read `SWINF_2_RDATA_31_0 & 0xffff`
  - write `1` to `WACS2_VLDCLR`
- ARB write:
  - wait idle
  - write data to `SWINF_2_WDATA_31_0`
  - write `(1 << 29) | address` to `WACS2_CMD` (no post-write wait, matching
    the vendor driver)
- Readiness requires both `INIT_DONE2 != 0` and the ARB init-done state bit
  (`WACS2_RDATA` bit 15), matching the vendor probe's final state check.

The vendor `mt6789_regs[]` table does **not** provide offsets for
`WRAP_EN`, `HIPRIO_ARB_EN`, `WACS2_EN`, `STAUPD_*`, `INIT_DONE0/1`, and other
generic init registers.  A generic init fallback would write some of those to
offset 0.  This port intentionally does not attempt that fallback.  If the A15
bootloader leaves `INIT_DONE2 == 0` or `WACS2_RDATA` bit 15 clear, SD
power-up will fail and the SD path is not available until a validated PWRAP
init sequence is added.

### MT6366 / MT6358 PMIC

- `TOPSTATUS = 0x28`
- `PONSTS = 0x0c`: PWRKEY bit 0, CHRIN bit 2
- `POFFSTS = 0x0e`
- `TOP_RST_STATUS = 0x152`
- `CHR_CON0 = 0xa88`, `RGS_CHRDET` bit 5
- `PPCCTL0 = 0xa08`, `RG_PWRHOLD` bit 0
- `STRUP_CON7 = 0xa22`, `PWROFF_SEQ_EN` bit 0, `PWROFF_PREOFF_EN` bit 1
- Keys use the `upmu_hw_mt6358.h` layout: PWRKEY debounce bit 1, HOMEKEY
  debounce bit 3, bit value 0 = pressed (matching the existing MT6357
  polarity).

SD power:

- VMC (VQMMC) selector `0xb00` = 3.0 V; `LDO_VMC_CON0` bit 0 enable.
- VMCH (VMMC) selector `3` in bits 8..10 of `VMCH_ANA_CON0` = 3.0 V.
- A15 uses `vmch_eint_low`, so the VMCH EINT polarity bit is cleared.
- VMCH is enabled before VMC; `LDO_VMCH_CON0` bit 0 is set before the EINT
  enable bit.
- The vendor A15 DTS gives VMC 1.8-3.3 V and VMCH 2.9-3.3 V; 3.0 V is inside
  both ranges.

## MT6789 MSDC1 / SD

### Pins (corrected field positions)

The pin field tables, not the older summary notes, determine the mode fields:

| Function | Register | Bits |
| --- | --- | --- |
| Pin 71 mode (clock) | `0x10005380` | 28..31 |
| Pins 72..76 mode (CMD/DAT0..3) | `0x10005390` | 0..19 (4 bits each) |
| Pins 64..95 direction | `0x10005020` | 0..31 |
| Pins 64..95 input-enable (IES) | `0x11ea0080` | 1..6 for pins 71..76 |
| Pins 71..76 PUPD | `0x11ea00b0` | 0..5 |
| Pins 71..76 R0 | `0x11ea00e0` | 0..5 |
| Pins 71..76 R1 | `0x11ea00f0` | 0..5 |
| Pins 71..76 drive | `0x11ea0030` | 9, 12, 15, 18, 21, 24 (3 bits each) |
| GPIO7 mode | `0x10005300` | 28..31 |
| GPIO7 direction | `0x10005000` | 7 |
| GPIO7 IES | `0x11ea0070` | 30 |
| GPIO7 PU / PD | `0x11ea00c0` / `0x11ea0090` | 30 |

Configuration:

- CMD/DAT pull-up with bias argument `0x65` (`R1R0_01`): PUPD=0, R0=1, R1=0.
- Clock pull-down with bias argument `0x66` (`R1R0_10`): PUPD=1, R0=0, R1=1.
- Drive-strength 3 is written raw because MT6789 has
  `FLAG_DRIVE_SET_RAW`.
- The DT's `cd-gpios` is GPIO7, active low.  GPIO7 is configured explicitly
  as an input with a pull-up because the A15 DT has no GPIO7 pinctrl node.
- The GPIO7 value is logged but is not used as a hard gate before probing;
  that avoids permanently losing SD boot if a blind pinmux assumption is
  wrong.

### Clock

- MSDC1 source is the 26 MHz parent, index 0 of `msdc30_1_parents[]`.
- `CLK_CFG_7` is at topckgen `0x80`, with set/clear at `0x84`/`0x88`.
  The MSDC30_1 field is bits 8..10; the update bit is 29 of
  `CLK_CFG_UPDATE` (`0x04`); the mux power-down/gate bit is 15.
- `CLK_IFRAO_MSDC1` (bit 4) and `CLK_IFRAO_MSDC1_SRC` (bit 16) are enabled
  through IFRAO1 set `0x88`.
- Identification uses mode 0 with divider 17 at 26 MHz (~382 kHz).
- After identification the host runs mode 0 with divider 0 (13 MHz) and a
  4-bit bus.  UHS, high-speed switch, and tuning are intentionally not used.

### Card protocol

- CMD0, CMD8 (2.7-3.6 V check), CMD55/ACMD41, CMD2, CMD3, CMD9, CMD7,
  optional CMD16 for standard-capacity cards, and CMD55/ACMD6 for 4-bit.
- SDHC/SDXC use block addressing; standard-capacity cards use byte addressing.
- Reads are single-block CMD17 PIO.  No SD writes are implemented.
- The CSD parser supports CSD v1 and v2.  If the CSD cannot be parsed, the
  card can still be read; capacity reporting then returns 0.
- Card-init failures are non-fatal: the storage layer falls back to eMMC.

## Active storage and boot flow

- `mk_stage0_storage_prepare()` initializes SD first.  If the SD GPT contains
  the configured Peacock `boot` and `root` labels, SD becomes active.
  Otherwise it tries eMMC.  If eMMC is unavailable but SD initialized, SD is
  kept active for discovery.
- `msdc0_read_sector()` routes reads to SD when SD is active.  GPT, ext2,
  extlinux, kernel, and initrd reads therefore all use the selected medium.
- Writes and BCB operations call `stage0_storage_ensure_emmc_write()` and stay
  on the eMMC path.  eMMC is selected lazily if SD booted first.
- BCB: the A15 profile has no hard-coded `BCB_PARA_LBA`.  It sets
  `BCB_PARA_LABEL := para`; `mk_stage0_write_para_bcb()` scans the eMMC GPT at
  runtime for that label.  If the label cannot be found, BCB writing is
  skipped.  This deliberately avoids inventing a sector number.  A tester who
  derives a real sector number can override `BCB_PARA_LBA` on the make command
  line.
- A15 boot flow: direct volume-down boot remains; otherwise, when both
  labels are present and USB fastboot is disabled, the A15 profile auto-boots
  after discovery.  This is because there is no verified A15 display or
  USB-fastboot hardware path.  Enabling `HAS_FASTBOOT_USB` removes this
  auto-boot so the menu/fastboot path can be brought up deliberately.
- A15 Linux placement: the legacy `MK_KERNEL_BASE = 0x49000000` and
  `MK_INITRD_ADDR = 0x50000000` are not safe on A15.  The A15 DTS reserves the
  CCCI dump at `0x4ae3e000-0x4ae7e640` and Samsung secdbg logs at
  `0x4f700000-0x50300000`; a ~42 MiB A15 kernel at `0x49000000` would overlap
  the CCCI dump, and `0x50000000` overlaps the secdbg region.  The A15 payload
  BSS ends near `0x44107a40`.  The A15 build therefore loads the decompressed
  kernel at `0x44400000` and the initrd at `0x49000000`, caps the kernel at
  48 MiB so the relocated image stays below the LK FDT at `0x47c80000`, keeps
  the gzip stage at `0x4C000000` (inside the reserved gap), and keeps the FDT
  copy at `0x54000000`.  That leaves the high-memory window above
  `0x50300000` available for the 256 MiB `ssmr_cma_mem` pool.

## Blind assumptions and unresolved issues

These are the items that cannot be proven without hardware or a full A15
firmware dump:

1. **No A15 execution test.**  All behavior is source-review and host-build
   verified only.
2. **Internal storage variant is unconfirmed.**  Public dumps report UFS,
   while the A15 DTS contains both an `mmc0` eMMC node and a `ufshci` node.
   The preserved eMMC path may reach an eMMC variant but cannot reach UFS.
   UFS boot/root and UFS BCB are out of scope.  SD boot is the intended
   bootstrap for either variant.
3. **PWRAP is assumed bootloader-initialized.**  No safe fallback for the
   implicit-offset `mt6789_regs[]` gaps is implemented.
4. **PWRAP ARB register offsets** are taken from the eight-entry vendor table.
   The A15 `pwrap@10026000` node matches the base and vendor compatible.
5. **PMIC rail sequencing/order** (VMCH before VMC at 3.0 V) is a conservative
   assumption; both rails are within their DT ranges.
6. **MSDC1 26 MHz clock parent** is used instead of a PLL parent.  Card speed
   is limited to 13 MHz and UHS/HS switch is not attempted.
7. **SD pin field offsets** are derived from `pinctrl-mt6789.c` tables.  The
   earlier research summary's mode field for pin 71/pins 72..76 was wrong and
   has been corrected in the implementation.
8. **Card detect is diagnostic only.**  A wrong GPIO7 configuration cannot
   suppress card probing.
9. **A15 boot image packaging**: header v2 plus `SEANDROIDENFORCE` follows the
   TWRP boot target, not the stock header v4 image.  Samsung signing/AVB and
   the relationship to stock `vendor_boot` v4 remain unverified.  The image
   is not stock-signed.
10. **A15 DTB provenance**: `devices/a15/dtb.img` is the cached TWRP
    `prebuilt/dtb.img` (dt_table, 188001 bytes).  It has not been regenerated
    from a current Samsung firmware release.
11. **BCB `para` label** is assumed.  On a UFS A15 the legacy eMMC GPT cannot
    be read, so recovery BCB writes will be skipped.  The actual Samsung
    `para` partition layout was not recovered from a full GPT dump.  On an
    eMMC variant the runtime lookup may work, but it is untested.
12. **Phoenix reserve fields** are disabled because A15 has no
    `oplusreserve1`/`opporeserve1`; this matches the lack of source evidence
    for an A15 OPPO-style reserve partition.
13. **Display/touch/fastboot** are intentionally unsupported.  There is no
    A15 LCM/panel profile or MT6789 USB PHY/Type-C implementation in this
    tree.  The DTS runtime LCM string is
    `nt36672e_fhdp_dsi_vdo_60hz_jdi_dphy_drv`, but no panel init data was
    added.
14. **A15 menu behavior**: with labels present and USB fastboot disabled, the
    port auto-boots instead of waiting in a menu that cannot be shown.  If
    labels are missing it still enters the existing menu fallback, which has
    no useful USB/display input path on this profile.
15. **SD card compatibility** is limited to default-speed 4-bit cards and
    512-byte logical sectors.  No UHS/1.8 V signaling, tuning, or multi-block
    read path is implemented.
16. **SD power-off / handoff** is not implemented.  The rails are left at
    3.0 V and Linux is expected to reinitialize MSDC1; this was not observed
    on hardware.
17. **A15 Linux placement** is derived from the A15 DTS fixed reserved ranges
    (`0x44400000` kernel, `0x49000000` initrd, 48 MiB kernel cap), but the
    dynamic `ssmr_cma_mem` pool and any bootloader-only carveouts were not
    observed on hardware.  This also assumes the A15 kernel is relocatable,
    as the existing MinKernel A16 path already assumes.
18. **A155F vs A155M** differences are not modeled.  They share MT6789 and the
    `a15` family, but no per-model hardware difference was found in the
    sources used.
19. **Offline charging / auto-boot interaction**: the A15 auto-boot happens
    before the charger-only branch.  With valid SD labels, inserting a charger
    boots Linux instead of entering the silent charging screen.  This is a
    consequence of having no verified A15 display path.

## First hardware checks

1. Capture UART0.  The first useful lines are the PWRAP readiness result and
   `[mk] sd: card init begin`.
2. Confirm `INIT_DONE2` and `WACS2_RDATA` bit 15 are both set before blaming
   the SD driver; the current code intentionally refuses PMIC writes
   otherwise.
3. Confirm the SD GPT contains `boot` and `root` labels and that the `boot`
   partition has `extlinux/extlinux.conf`, a kernel, and an initrd.
4. If the unit is an eMMC variant, derive the real `para` start LBA from its
   GPT and either rely on the runtime label lookup or pass
   `BCB_PARA_LBA=<lba>` at build time.  If the unit is UFS, recovery-BCB
   writes are expected to remain unavailable until UFS support is added.
5. Try the produced header-v2 image first.  If the bootloader rejects it,
   compare against a stock header-v4 image and add Samsung signing/AVB only
   after obtaining a valid signing path; do not treat the current image as
   stock-signed.
6. Bring up display and USB fastboot separately.  Enabling
   `HAS_FASTBOOT_USB` disables the A15 auto-boot path and returns to the
   normal menu flow.

## Build and static checks

OPPO A16 behavior is gated off for A15.  The current A16 payload hashes match
`origin/master` after the upstream WinUSB/version commits:

```text
out/stage0/mk-kpayload.bin      44352109d397bcc82189944f0f2a22e63ea385c1f55b68bb28de96298cd54f24
out/stage0/mk-kpayload.bin.gz   065902e4e5b1abf2e7e33c6c37efa67d3ddc6661f7b5df1d72b52f86e8baaa34
```

The historical pre-A15 baseline at `aa3a52c` was
`c2d280bb... / 42ba13bc... / 79afe35f...` (with the older cached A16 DTB).
The A16 boot-image hash also depends on the untracked
`out/dtb/oppo-a16.dtb` cache: a fresh DTS build gives `e73bc9f1...`, while the
older cached DTB gives `32081c1d...`; the payload hashes are identical.

A15 build:

```sh
make clean
make DEVICE=a15 -j2
```

Fully clean A15 build hashes from this run:

```text
out/stage0/mk-kpayload.bin      f1dc2ef7defb0a4f3ae806f4d4fdda31255d4f4367f65089a095c39e5bc99b6c
out/stage0/mk-kpayload.bin.gz   9f948e47b7edd482ed0cc22b86a514dd1feca5685c8995f27dbe92937e9b3ef0
out/bootimg/mk-a15-boot.img     edc7d7beb71843680490daa029eac8f0a266678eb4bdae439914f252211fa2b9
```

Observed A15 boot image properties from `unpackbootimg`:

```text
BOARD_KERNEL_CMDLINE androidboot.selinux=permissive bootopt=64S3,32N2,64N2 loop.max_part=7
BOARD_KERNEL_BASE 0x3fff8000
BOARD_NAME SRPWI18B003
BOARD_PAGE_SIZE 4096
BOARD_KERNEL_OFFSET 0x00008000
BOARD_RAMDISK_OFFSET 0x26f08000
BOARD_SECOND_OFFSET 0xc0008000
BOARD_TAGS_OFFSET 0x07c88000
BOARD_OS_VERSION 12.0.0
BOARD_OS_PATCH_LEVEL 2025-08
BOARD_HEADER_VERSION 2
BOARD_HEADER_SIZE 1660
BOARD_DTB_SIZE 188001
BOARD_DTB_OFFSET 0x07c88000
```

The image ends with the literal `SEANDROIDENFORCE` marker.  It has no Samsung
signature block and no AVB footer.
