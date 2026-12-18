#ifndef MK_BOOT_H
#define MK_BOOT_H

#include <stdint.h>

/*
 * Attempt to boot the Linux kernel from the Peacock boot partition.
 * Reads extlinux/extlinux.conf, loads and decompresses the kernel,
 * loads the initramfs, patches the FDT, and jumps.
 * Does not return on success. Returns on failure.
 */
void mk_boot_linux(uint64_t fdt_ptr, uint64_t boot_lba);
/* Boot an alternate kernel file from peacock_boot, using extlinux.conf for
 * initrd/cmdline/FDT. Intended for testing a new kernel format without
 * editing the installed extlinux entry. */
void mk_boot_linux_file(uint64_t fdt_ptr, uint64_t boot_lba,
			const char *kernel_path);

/* Load kernel/initrd/FDT but stop before the jump. Returns 1 when everything
 * was ready. Keeps USB alive; used to diagnose a chainload that resets. */
int mk_boot_linux_dryrun(uint64_t fdt_ptr, uint64_t boot_lba);
int mk_boot_linux_file_dryrun(uint64_t fdt_ptr, uint64_t boot_lba,
			      const char *kernel_path);
void mk_boot_linux_override_kernel(uint64_t fdt_ptr, uint64_t boot_lba,
				   const uint8_t *kernel_buf,
				   uint32_t kernel_size);

/* Boot an Android boot image (v0/v1/v2 header layout) from the recovery
 * region. Reads the image's kernel and ramdisk straight from eMMC, then uses
 * the same decompress/FDT/jump path as the extlinux loader. Does not return on
 * success; the dry-run variant stops before the jump and returns 1 when
 * ready. */
int mk_boot_android(uint64_t fdt_ptr, uint64_t recovery_lba,
		    uint64_t recovery_size);
int mk_boot_android_dryrun(uint64_t fdt_ptr, uint64_t recovery_lba,
			   uint64_t recovery_size);
void mk_stage0_display_restore_for_linux(void);
void mk_stage0_msdc_snapshot_lk_state(void);
void mk_stage0_msdc_restore_for_linux(void);
void mk_stage0_wdt_restore_for_linux(void);

#endif /* MK_BOOT_H */
