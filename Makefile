CLANG ?= clang
LD_LLD ?= ld.lld

# SoC selects which stage0 tree is built. The trees are intentionally SEPARATE
# COPIES rather than one tree with a platform abstraction: the MediaTek port is
# the only one with hardware that has been booted, and it can no longer be
# tested (the A16 it was written for is gone). Refactoring shared code you
# cannot run is how a working port quietly rots — so mtk is frozen, and qcom
# gets its own copy of the SoC-neutral parts (ext2, FDT, extlinux, zlib).
#
#   make            -> MediaTek  (stage0/aarch64, unchanged)
#   make SOC=qcom   -> Qualcomm  (stage0/qcom, SM6125/trinket)
SOC ?= mtk
ifeq ($(SOC),qcom)
STAGE0_DIR := stage0/qcom
else
STAGE0_DIR := stage0/aarch64
endif
STAGE0_OUT_DIR := out/stage0
STAGE0_ELF := $(STAGE0_OUT_DIR)/mk-stage0.elf
STAGE0_BIN := $(STAGE0_OUT_DIR)/mk-stage0.bin

# Device selection has to happen BEFORE the object list. The qcom tree swaps
# whole drivers per SoC family (the debug UART and USB backends are different
# hardware), so the profile decides which objects are linked, not just which
# packing layout is used.
ifeq ($(SOC),qcom)
DEVICE ?= ginkgo
else
DEVICE ?= oppo-a16
endif
DEVICE_PROFILE_MK := devices/$(DEVICE)/profile.mk
BOOTIMG_OUT_DIR := out/bootimg
BOOTIMG_NOKERNEL := $(BOOTIMG_OUT_DIR)/mk-$(DEVICE)-boot.img
ifneq ("$(wildcard $(DEVICE_PROFILE_MK))","")
include $(DEVICE_PROFILE_MK)
endif

# MediaTek SoC-family plumbing.  This is intentionally empty for the frozen
# MT6765/OPPO A16 build so that its object files and image stay byte-identical.
ifeq ($(SOC),mtk)
ifeq ($(SOC_FAMILY),mt6789)
MTK_SOC_CPPFLAGS := -DMK_SOC_MT6789=1
MTK_SD_OBJ := $(STAGE0_OUT_DIR)/mtk_sd.o
else
MTK_SOC_CPPFLAGS :=
MTK_SD_OBJ :=
endif
else
MTK_SOC_CPPFLAGS :=
MTK_SD_OBJ :=
endif

ifeq ($(SOC),qcom)
# sm6125 is the tree's original target; keep it as the default so a bare
# `make SOC=qcom` still builds the ginkgo image. A device profile that sets
# SOC_FAMILY overrides it before this point.
SOC_FAMILY ?= sm6125
ifeq ($(SOC_FAMILY),msm8953)
QCOM_SOC_CPPFLAGS := -DMK_SOC_MSM8953=1
ifeq ($(DEVICE),daisy)
QCOM_SOC_CPPFLAGS += -DMK_DAISY_VERSION=\"$(MK_DAISY_VERSION)\"
endif
QCOM_UART_OBJ := qcom_uart_blsp.o
# Same dwc3 gadget as SM6125; only the clock/PHY bring-up differs.
QCOM_USB_OBJ := qcom_usb.o
else
QCOM_SOC_CPPFLAGS := -DMK_SOC_SM6125=1
QCOM_UART_OBJ := qcom_uart.o
QCOM_USB_OBJ := qcom_usb.o
endif

# Bring-up markers for boards whose display is dead by the time stage0 runs.
# BOOT_ENTRY_TEST cuts PS_HOLD as the first instruction (proves ABL jumped to
# us at all); BOOT_LIVENESS_TEST waits ~10 s in C and then resets;
# BOOT_PAINT_TEST paints the candidate framebuffer white from assembly and
# holds ~5 s (answers "is the panel scanning that buffer?" with no C at all).
# BOOT_PREMAIN_PAINT_TEST runs the full entry prologue (stack, vectors,
# cache-off, BSS zero) and paints just before the C call, bisecting a silent
# reset between entry.S and mk_stage0_main. BOOT_SKIP_CACHE_OFF omits the
# entry cache clean/disable (MSM8953 EL1 bring-up probe). BOOT_STAGE_PAINT_TEST
# paints white/red/blue/green at four prologue checkpoints and resets, so the
# last color seen identifies the killing step in one boot. None belong in a
# normal build.
ifeq ($(BOOT_ENTRY_TEST),1)
QCOM_SOC_CPPFLAGS += -DMK_BOOT_ENTRY_TEST=1
endif
ifeq ($(BOOT_LIVENESS_TEST),1)
QCOM_SOC_CPPFLAGS += -DMK_BOOT_LIVENESS_TEST=1
endif
ifeq ($(BOOT_PAINT_TEST),1)
QCOM_SOC_CPPFLAGS += -DMK_BOOT_PAINT_TEST=1
endif
ifeq ($(BOOT_PREMAIN_PAINT_TEST),1)
QCOM_SOC_CPPFLAGS += -DMK_BOOT_PREMAIN_PAINT_TEST=1
endif
ifeq ($(BOOT_STAGE_PAINT_TEST),1)
QCOM_SOC_CPPFLAGS += -DMK_BOOT_STAGE_PAINT_TEST=1
endif
ifeq ($(BOOT_PRE_C_PAINT_TEST),1)
QCOM_SOC_CPPFLAGS += -DMK_BOOT_PRE_C_PAINT_TEST=1
endif
ifeq ($(C_SCREEN_TEST),1)
QCOM_SOC_CPPFLAGS += -DMK_C_SCREEN_TEST=1
endif
ifeq ($(C_STAGE_PAINT_TEST),1)
QCOM_SOC_CPPFLAGS += -DMK_C_STAGE_PAINT_TEST=1
endif
ifeq ($(PROGRESS_TEST),1)
QCOM_SOC_CPPFLAGS += -DMK_PROGRESS_TEST=1
endif
ifeq ($(STEP_DIGIT_TEST),1)
QCOM_SOC_CPPFLAGS += -DMK_STEP_DIGIT_TEST=1
endif
ifeq ($(FDT_FROM_IMAGE),1)
QCOM_SOC_CPPFLAGS += -DMK_FDT_FROM_IMAGE=1
endif
ifeq ($(FB_SKIP_LIVE_MDP),1)
QCOM_SOC_CPPFLAGS += -DMK_FB_SKIP_LIVE_MDP=1
endif
ifeq ($(BOOT_SKIP_CACHE_OFF),1)
QCOM_SOC_CPPFLAGS += -DMK_BOOT_SKIP_CACHE_OFF=1
endif
ifeq ($(BOOT_SKIP_EL2_SAVE),1)
QCOM_SOC_CPPFLAGS += -DMK_BOOT_SKIP_EL2_SAVE=1
endif

# The Qualcomm tree is a single stage0 image: unlike the MediaTek build there is
# no separate kernel_payload with its own main, because ABL hands off with the
# ARM64 Linux boot protocol and this IS the payload.
STAGE0_OBJS := \
	$(STAGE0_OUT_DIR)/entry.o \
	$(STAGE0_OUT_DIR)/qcom_chainload.o \
	$(STAGE0_OUT_DIR)/stage0.o \
	$(STAGE0_OUT_DIR)/mk_boot.o \
	$(STAGE0_OUT_DIR)/mk_ext2.o \
	$(STAGE0_OUT_DIR)/mk_fdt.o \
	$(STAGE0_OUT_DIR)/mk_zlib_gzip.o \
	$(STAGE0_OUT_DIR)/mk_lz4.o \
	$(STAGE0_OUT_DIR)/qcom_storage.o \
	$(STAGE0_OUT_DIR)/$(QCOM_UART_OBJ) \
	$(STAGE0_OUT_DIR)/qcom_fb.o \
	$(STAGE0_OUT_DIR)/qcom_spmi.o \
	$(STAGE0_OUT_DIR)/qcom_keys.o \
	$(STAGE0_OUT_DIR)/qcom_menu.o \
	$(STAGE0_OUT_DIR)/$(QCOM_USB_OBJ) \
	$(STAGE0_OUT_DIR)/qcom_gcc.o \
	$(STAGE0_OUT_DIR)/mk_menu.o \
	$(STAGE0_OUT_DIR)/qcom_compat.o \
	$(STAGE0_OUT_DIR)/inflate.o \
	$(STAGE0_OUT_DIR)/inffast.o \
	$(STAGE0_OUT_DIR)/inftrees.o \
	$(STAGE0_OUT_DIR)/adler32.o \
	$(STAGE0_OUT_DIR)/zutil.o
else
STAGE0_OBJS := \
	$(STAGE0_OUT_DIR)/entry.o \
	$(STAGE0_OUT_DIR)/stage0.o
endif
STAGE0_KPAYLOAD_ELF := $(STAGE0_OUT_DIR)/mk-kpayload.elf
STAGE0_KPAYLOAD_BIN := $(STAGE0_OUT_DIR)/mk-kpayload.bin
STAGE0_KPAYLOAD_GZ := $(STAGE0_OUT_DIR)/mk-kpayload.bin.gz
STAGE0_KPAYLOAD_OBJS := \
	$(STAGE0_OUT_DIR)/kernel_payload.o \
	$(STAGE0_OUT_DIR)/kernel_payload_main.o \
	$(STAGE0_OUT_DIR)/mk_boot.o \
	$(STAGE0_OUT_DIR)/mk_fdt.o \
	$(STAGE0_OUT_DIR)/mk_wdt.o \
	$(STAGE0_OUT_DIR)/mk_pmic.o \
	$(STAGE0_OUT_DIR)/mk_ext2.o \
	$(STAGE0_OUT_DIR)/mk_zlib_gzip.o \
	$(STAGE0_OUT_DIR)/zlib_inflate.o \
	$(STAGE0_OUT_DIR)/zlib_inffast.o \
	$(STAGE0_OUT_DIR)/zlib_inftrees.o \
	$(STAGE0_OUT_DIR)/zlib_zutil.o \
	$(STAGE0_OUT_DIR)/zlib_adler32.o \
	$(STAGE0_OUT_DIR)/mtk_panel.o \
	$(STAGE0_OUT_DIR)/mtk_display.o \
	$(STAGE0_OUT_DIR)/mtk_gpio.o \
	$(STAGE0_OUT_DIR)/mtk_i2c.o \
	$(STAGE0_OUT_DIR)/mtk_dsi.o \
	$(STAGE0_OUT_DIR)/mtk_pwm.o \
	$(STAGE0_OUT_DIR)/mtk_usb.o \
	$(STAGE0_OUT_DIR)/mk_ui.o \
	$(STAGE0_OUT_DIR)/mk_menu.o
ifneq ($(MTK_SD_OBJ),)
STAGE0_KPAYLOAD_OBJS += $(MTK_SD_OBJ)
endif
# Qualcomm ABL loads stage0 itself as the boot payload; there is no separate
# kernel_payload. MediaTek packs the gzipped kpayload as the boot kernel.
ifeq ($(SOC),qcom)
BOOTIMG_STAGE0 := stage0
ifdef DEVICE_APPEND_DTB
# The bootloader needs a DTB in the kernel payload. The image stays a bare
# arm64 Image; the appended trailer and 0x2C offset are what the loader's
# appended-DTB lookup expects on uncompressed payloads.
STAGE0_APPENDED_BIN := $(STAGE0_OUT_DIR)/mk-stage0-dtb.bin
BOOTIMG_KERNEL_PAYLOAD ?= $(STAGE0_APPENDED_BIN)
else
BOOTIMG_KERNEL_PAYLOAD ?= $(STAGE0_BIN)
endif
else
BOOTIMG_STAGE0 := stage0-kpayload
BOOTIMG_KERNEL_PAYLOAD ?= $(STAGE0_KPAYLOAD_GZ)
endif
PACK_BOOTIMG ?= ./tools/pack-bootimg.sh

STAGE0_KPAYLOAD_CPPFLAGS :=
ifdef PHOENIX_BOOTSTAGE
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_PHOENIX_BOOTSTAGE=\"$(PHOENIX_BOOTSTAGE)\"
endif
ifdef PHOENIX_PRIMARY_PARTITION
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_PHOENIX_PRIMARY_PARTITION=\"$(PHOENIX_PRIMARY_PARTITION)\"
endif
ifdef PHOENIX_FALLBACK_PARTITION
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_PHOENIX_FALLBACK_PARTITION=\"$(PHOENIX_FALLBACK_PARTITION)\"
endif
ifdef PHOENIX_UFS_OFFSET
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_PHOENIX_UFS_OFFSET=$(PHOENIX_UFS_OFFSET)
endif
ifdef PHOENIX_EMMC_OFFSET
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_PHOENIX_EMMC_OFFSET=$(PHOENIX_EMMC_OFFSET)
endif
ifdef PHOENIX_RECORD_MAGIC
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_PHOENIX_RECORD_MAGIC=\"$(PHOENIX_RECORD_MAGIC)\"
endif
ifdef BCB_PARA_LBA
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_BCB_PARA_LBA=$(BCB_PARA_LBA)
endif
ifdef BCB_PARA_LABEL
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_BCB_PARA_LABEL=\"$(BCB_PARA_LABEL)\"
endif
ifdef BOOT_LABEL
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_BOOT_LABEL=\"$(BOOT_LABEL)\"
endif
ifdef ROOT_LABEL
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_ROOT_LABEL=\"$(ROOT_LABEL)\"
endif
# Pseudo recovery region inside a container partition (daisy: boot_a). Both
# values are byte offsets/sizes; stage0 maps them to sectors at runtime.
ifdef RECOVERY_OFFSET
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_RECOVERY_OFFSET=$(RECOVERY_OFFSET)
endif
ifdef RECOVERY_SIZE
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_RECOVERY_SIZE=$(RECOVERY_SIZE)
endif
ifdef LCM_BOOT_NAME
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_LCM_BOOT_NAME=\"$(LCM_BOOT_NAME)\"
endif
ifeq ($(HAS_FASTBOOT_USB),y)
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_DEVICE_HAS_FASTBOOT_USB=1
endif
# Menu auto-boot countdown in poll ticks. 0xFFFFFFFF means wait for a key.
ifdef MENU_TIMEOUT_USB
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_MENU_TIMEOUT_USB=$(MENU_TIMEOUT_USB)
endif
# Devices that want the fastboot window to end at enumeration instead of
# parking until a key press. Opt-in: ginkgo's fastboot loop doubles as its
# interactive console and must keep its existing behaviour.
ifeq ($(USB_AUTO_EXIT),y)
STAGE0_KPAYLOAD_CPPFLAGS += -DMK_USB_AUTO_EXIT=1
endif

.PHONY: all clean stage0 stage0-clean stage0-kpayload bootimg-nokernel

all: stage0 bootimg-nokernel

# On Qualcomm there is no separate kernel_payload: ABL hands off with the ARM64
# Linux boot protocol, so stage0 IS the payload and builds as one image.
ifeq ($(SOC),qcom)
ifdef DEVICE_APPEND_DTB
stage0: $(STAGE0_ELF) $(STAGE0_BIN) $(STAGE0_APPENDED_BIN)
else
stage0: $(STAGE0_ELF) $(STAGE0_BIN)
endif
else
stage0: $(STAGE0_ELF) $(STAGE0_BIN) stage0-kpayload
endif

$(STAGE0_OUT_DIR):
	mkdir -p $@

$(BOOTIMG_OUT_DIR):
	mkdir -p $@

# These explicit rules are the MediaTek build's (they predate the qcom
# pattern rules). They must not apply to SOC=qcom: an explicit rule wins over
# the qcom pattern rule, which would silently drop MK_SOC_MSM8953 and
# MK_DEVICE_NAME and build stage0.c for the wrong SoC.
ifneq ($(SOC),qcom)
$(STAGE0_OUT_DIR)/entry.o: $(STAGE0_DIR)/entry.S | $(STAGE0_OUT_DIR)
	$(CLANG) -target aarch64-none-elf -ffreestanding -fno-stack-protector -nostdlib -c $< -o $@

$(STAGE0_OUT_DIR)/stage0.o: $(STAGE0_DIR)/stage0.c | $(STAGE0_OUT_DIR)
	$(CLANG) -target aarch64-none-elf -ffreestanding -fno-builtin -fno-stack-protector -nostdlib -std=c11 -Wall -Wextra -Werror -O2 -c $< -o $@
endif

# qcom links against kernel_payload.ld: the image ABL loads must carry the ARM64
# Linux header and sit at text_offset, which linker.ld (a bare stage0 script)
# does not arrange.
ifeq ($(SOC),qcom)
$(STAGE0_ELF): $(STAGE0_OBJS) $(STAGE0_DIR)/kernel_payload.ld
	$(LD_LLD) -nostdlib -T $(STAGE0_DIR)/kernel_payload.ld -o $@ $(STAGE0_OBJS)
else
$(STAGE0_ELF): $(STAGE0_OBJS) $(STAGE0_DIR)/linker.ld
	$(LD_LLD) -nostdlib -T $(STAGE0_DIR)/linker.ld -o $@ $(STAGE0_OBJS)
endif

$(STAGE0_BIN): $(STAGE0_ELF)
	llvm-objcopy -O binary $< $@

stage0-kpayload: $(STAGE0_KPAYLOAD_ELF) $(STAGE0_KPAYLOAD_BIN) $(STAGE0_KPAYLOAD_GZ)

bootimg-nokernel: $(BOOTIMG_STAGE0) | $(BOOTIMG_OUT_DIR)
	$(PACK_BOOTIMG) --device "$(DEVICE)" --kernel "$(BOOTIMG_KERNEL_PAYLOAD)" --out "$(BOOTIMG_NOKERNEL)"
ifeq ($(DEVICE),daisy)
	python3 tools/seal-daisy.py "$(BOOTIMG_NOKERNEL)" "$(MK_DAISY_VERSION)"
endif
	@echo "bootimg-nokernel: $(BOOTIMG_NOKERNEL)"

$(STAGE0_OUT_DIR)/kernel_payload.o: $(STAGE0_DIR)/kernel_payload.S | $(STAGE0_OUT_DIR)
	$(CLANG) -target aarch64-none-elf -ffreestanding -fno-stack-protector -nostdlib -c $< -o $@

$(STAGE0_OUT_DIR)/kernel_payload_main.o: $(STAGE0_DIR)/kernel_payload_main.c $(STAGE0_DIR)/mtk_panel.h $(STAGE0_DIR)/mtk_display.h stage0/common/peacock_logo_asset.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) $(STAGE0_KPAYLOAD_CPPFLAGS) -c $< -o $@

# MediaTek-only: prerequisites name headers that exist only in that tree.
ifneq ($(SOC),qcom)
$(STAGE0_OUT_DIR)/mk_boot.o: $(STAGE0_DIR)/mk_boot.c $(STAGE0_DIR)/mk_boot.h $(STAGE0_DIR)/mk_ext2.h $(STAGE0_DIR)/mk_ui.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) $(STAGE0_KPAYLOAD_CPPFLAGS) -c $< -o $@
endif

ifneq ($(SOC),qcom)
$(STAGE0_OUT_DIR)/mk_fdt.o: $(STAGE0_DIR)/mk_fdt.c $(STAGE0_DIR)/mk_fdt.h $(STAGE0_DIR)/mk_common.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) $(STAGE0_KPAYLOAD_CPPFLAGS) -c $< -o $@
endif

$(STAGE0_OUT_DIR)/mk_wdt.o: $(STAGE0_DIR)/mk_wdt.c $(STAGE0_DIR)/mk_wdt.h $(STAGE0_DIR)/mk_common.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) $(STAGE0_KPAYLOAD_CPPFLAGS) -c $< -o $@

$(STAGE0_OUT_DIR)/mk_pmic.o: $(STAGE0_DIR)/mk_pmic.c $(STAGE0_DIR)/mk_pmic.h $(STAGE0_DIR)/mk_common.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) $(STAGE0_KPAYLOAD_CPPFLAGS) -c $< -o $@

# MediaTek-only: prerequisites name headers that exist only in that tree.
ifneq ($(SOC),qcom)
$(STAGE0_OUT_DIR)/mk_ext2.o: $(STAGE0_DIR)/mk_ext2.c $(STAGE0_DIR)/mk_ext2.h $(STAGE0_DIR)/mtk_storage.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) $(STAGE0_KPAYLOAD_CPPFLAGS) -c $< -o $@
endif

STAGE0_CFLAGS := -target aarch64-none-elf -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -nostdlib -std=c11 -Wall -Wextra -Werror -O2 -mgeneral-regs-only -Istage0/common
STAGE0_CFLAGS += $(MTK_SOC_CPPFLAGS)

ZLIB_STAGE0_CFLAGS := -target aarch64-none-elf -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -nostdlib -std=c11 -Wall -Wextra -Werror -Wno-unused-parameter -Wno-sign-compare -O2 -mgeneral-regs-only -mstrict-align -DZ_SOLO -I$(STAGE0_DIR)

ifneq ($(SOC),qcom)
$(STAGE0_OUT_DIR)/mk_zlib_gzip.o: $(STAGE0_DIR)/mk_zlib_gzip.c $(STAGE0_DIR)/mk_zlib_gzip.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(ZLIB_STAGE0_CFLAGS) -c $< -o $@
endif

$(STAGE0_OUT_DIR)/zlib_inflate.o: $(STAGE0_DIR)/inflate.c | $(STAGE0_OUT_DIR)
	$(CLANG) $(ZLIB_STAGE0_CFLAGS) -c $< -o $@

$(STAGE0_OUT_DIR)/zlib_inffast.o: $(STAGE0_DIR)/inffast.c | $(STAGE0_OUT_DIR)
	$(CLANG) $(ZLIB_STAGE0_CFLAGS) -c $< -o $@

$(STAGE0_OUT_DIR)/zlib_inftrees.o: $(STAGE0_DIR)/inftrees.c | $(STAGE0_OUT_DIR)
	$(CLANG) $(ZLIB_STAGE0_CFLAGS) -c $< -o $@

$(STAGE0_OUT_DIR)/zlib_zutil.o: $(STAGE0_DIR)/zutil.c | $(STAGE0_OUT_DIR)
	$(CLANG) $(ZLIB_STAGE0_CFLAGS) -c $< -o $@

$(STAGE0_OUT_DIR)/zlib_adler32.o: $(STAGE0_DIR)/adler32.c | $(STAGE0_OUT_DIR)
	$(CLANG) $(ZLIB_STAGE0_CFLAGS) -c $< -o $@

$(STAGE0_OUT_DIR)/mtk_panel.o: $(STAGE0_DIR)/mtk_panel.c $(STAGE0_DIR)/mtk_panel.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) -c $< -o $@

$(STAGE0_OUT_DIR)/mtk_display.o: $(STAGE0_DIR)/mtk_display.c $(STAGE0_DIR)/mtk_display.h $(STAGE0_DIR)/mtk_panel.h $(STAGE0_DIR)/mtk_gpio.h $(STAGE0_DIR)/mtk_i2c.h $(STAGE0_DIR)/mtk_dsi.h $(STAGE0_DIR)/mtk_pwm.h $(STAGE0_DIR)/panel_nt35695b_init.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) -c $< -o $@

$(STAGE0_OUT_DIR)/mtk_gpio.o: $(STAGE0_DIR)/mtk_gpio.c $(STAGE0_DIR)/mtk_gpio.h $(STAGE0_DIR)/mtk_panel.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) -c $< -o $@

ifneq ($(SOC),qcom)
$(STAGE0_OUT_DIR)/mtk_sd.o: $(STAGE0_DIR)/mtk_sd.c $(STAGE0_DIR)/mtk_sd.h $(STAGE0_DIR)/mk_pmic.h $(STAGE0_DIR)/mtk_gpio.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) -c $< -o $@
endif

$(STAGE0_OUT_DIR)/mtk_i2c.o: $(STAGE0_DIR)/mtk_i2c.c $(STAGE0_DIR)/mtk_i2c.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) -c $< -o $@

$(STAGE0_OUT_DIR)/mtk_dsi.o: $(STAGE0_DIR)/mtk_dsi.c $(STAGE0_DIR)/mtk_dsi.h $(STAGE0_DIR)/mtk_panel.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) -c $< -o $@

$(STAGE0_OUT_DIR)/mtk_pwm.o: $(STAGE0_DIR)/mtk_pwm.c $(STAGE0_DIR)/mtk_pwm.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) -c $< -o $@

$(STAGE0_OUT_DIR)/mtk_usb.o: $(STAGE0_DIR)/mtk_usb.c $(STAGE0_DIR)/mtk_usb.h stage0/common/mk_winusb.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) -c $< -o $@

# SoC-independent code shared with the Qualcomm port.
ifneq ($(SOC),qcom)
$(STAGE0_OUT_DIR)/mk_menu.o: stage0/common/mk_menu.c stage0/common/mk_menu.h stage0/common/peacock_logo_asset.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) -c $< -o $@
endif

$(STAGE0_OUT_DIR)/mk_ui.o: $(STAGE0_DIR)/mk_ui.c $(STAGE0_DIR)/mk_ui.h $(STAGE0_DIR)/mk_common.h stage0/common/peacock_logo_asset.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(STAGE0_CFLAGS) $(STAGE0_KPAYLOAD_CPPFLAGS) -c $< -o $@

$(STAGE0_KPAYLOAD_ELF): $(STAGE0_KPAYLOAD_OBJS) $(STAGE0_DIR)/kernel_payload.ld
	$(LD_LLD) -nostdlib -T $(STAGE0_DIR)/kernel_payload.ld -o $@ $(STAGE0_KPAYLOAD_OBJS)

$(STAGE0_KPAYLOAD_BIN): $(STAGE0_KPAYLOAD_ELF)
	llvm-objcopy -O binary $< $@

$(STAGE0_KPAYLOAD_GZ): $(STAGE0_KPAYLOAD_BIN)
	gzip -n -c $< > $@

stage0-clean:
	rm -rf $(STAGE0_OUT_DIR)

clean:
	rm -rf $(STAGE0_OUT_DIR)

# ---------------------------------------------------------------------------
# Qualcomm (SOC=qcom) build rules.
#
# The MediaTek tree uses explicit per-object rules naming each header; those
# stay authoritative for it. The qcom tree is small and uniform, so pattern
# rules are enough — and keeping them inside this guard means nothing here can
# change how the MediaTek image is built.
ifeq ($(SOC),qcom)

$(STAGE0_OUT_DIR)/qcom_usb.o: stage0/common/mk_winusb.h

ifeq ($(DEVICE),daisy)
$(STAGE0_OUT_DIR)/entry.o $(STAGE0_OUT_DIR)/qcom_usb.o: $(DEVICE_PROFILE_MK)
endif

QCOM_CFLAGS := -target aarch64-none-elf -ffreestanding -fno-builtin \
	-fno-stack-protector -fno-pic -nostdlib -std=c11 -Wall -Wextra -Werror \
	-Wno-unused-parameter -Wno-sign-compare -O2 -mgeneral-regs-only \
	-mstrict-align \
	-DZ_SOLO -DMK_DEVICE_NAME=\"$(DEVICE)\" \
	$(QCOM_SOC_CPPFLAGS) $(STAGE0_KPAYLOAD_CPPFLAGS) \
	-I$(STAGE0_DIR) -Istage0/common

$(STAGE0_OUT_DIR)/%.o: $(STAGE0_DIR)/%.S | $(STAGE0_OUT_DIR)
	$(CLANG) -target aarch64-none-elf -ffreestanding -fno-stack-protector \
		-nostdlib $(QCOM_SOC_CPPFLAGS) -c $< -o $@

$(STAGE0_OUT_DIR)/%.o: $(STAGE0_DIR)/%.c | $(STAGE0_OUT_DIR)
	$(CLANG) $(QCOM_CFLAGS) -c $< -o $@

# SoC-independent code shared with the MediaTek port. Kept in its own directory
# so neither tree owns it and neither can quietly fork it.
$(STAGE0_OUT_DIR)/%.o: stage0/common/%.c | $(STAGE0_OUT_DIR)
	$(CLANG) $(QCOM_CFLAGS) -c $< -o $@

# Pattern rules cannot see files pulled in with #include. mk_menu.c embeds the
# generated logo; without this, regenerating the asset would leave a stale
# object behind until someone thought to run make clean.
$(STAGE0_OUT_DIR)/mk_menu.o: stage0/common/mk_menu.h stage0/common/peacock_logo_asset.h
$(STAGE0_OUT_DIR)/qcom_compat.o: $(STAGE0_DIR)/qcom_font.h $(STAGE0_DIR)/mk_common.h

# Inflate is the single hottest loop in the boot path and the one place where
# -O3 pays for its extra code: inffast's copy loops benefit from the extra
# unrolling, and the image has megabytes of headroom. Keep the rest at -O2.
QCOM_ZLIB_CFLAGS := $(QCOM_CFLAGS) -O3
$(STAGE0_OUT_DIR)/inflate.o: $(STAGE0_DIR)/inflate.c | $(STAGE0_OUT_DIR)
	$(CLANG) $(QCOM_ZLIB_CFLAGS) -c $< -o $@
$(STAGE0_OUT_DIR)/inffast.o: $(STAGE0_DIR)/inffast.c | $(STAGE0_OUT_DIR)
	$(CLANG) $(QCOM_ZLIB_CFLAGS) -c $< -o $@
$(STAGE0_OUT_DIR)/inftrees.o: $(STAGE0_DIR)/inftrees.c | $(STAGE0_OUT_DIR)
	$(CLANG) $(QCOM_ZLIB_CFLAGS) -c $< -o $@
$(STAGE0_OUT_DIR)/adler32.o: $(STAGE0_DIR)/adler32.c | $(STAGE0_OUT_DIR)
	$(CLANG) $(QCOM_ZLIB_CFLAGS) -c $< -o $@
$(STAGE0_OUT_DIR)/zutil.o: $(STAGE0_DIR)/zutil.c | $(STAGE0_OUT_DIR)
	$(CLANG) $(QCOM_ZLIB_CFLAGS) -c $< -o $@
$(STAGE0_OUT_DIR)/mk_zlib_gzip.o: $(STAGE0_DIR)/mk_zlib_gzip.c | $(STAGE0_OUT_DIR)
	$(CLANG) $(QCOM_ZLIB_CFLAGS) -c $< -o $@

# LZ4 decode is the other hot loop. It is a handful of 64-bit copy loops, so
# -O3 is cheap here and keeps the match/literal paths tight.
$(STAGE0_OUT_DIR)/mk_lz4.o: $(STAGE0_DIR)/mk_lz4.c $(STAGE0_DIR)/mk_lz4.h | $(STAGE0_OUT_DIR)
	$(CLANG) $(QCOM_CFLAGS) -O3 -c $< -o $@

# The loader reads a 32-bit appended-DTB offset from the arm64 Image header at
# 0x2C. Leave the bare Image untouched and make a trailer copy.
ifdef DEVICE_APPEND_DTB
APPEND_DTB ?= ./tools/append-dtb.py

$(STAGE0_APPENDED_BIN): $(STAGE0_BIN) $(DEVICE_APPEND_DTB) $(APPEND_DTB)
	python3 $(APPEND_DTB) --kernel $(STAGE0_BIN) --dtb $(DEVICE_APPEND_DTB) --out $@
endif

endif
