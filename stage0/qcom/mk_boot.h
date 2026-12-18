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

/* Read-only probes for the USB console. Neither boots or decompresses
 * anything, so a missing/incomplete install cannot park the phone.
 *
 * mk_boot_prp_probe computes the Android boot image end from the header and
 * looks for the PRP marker footer appended by PRP/scripts/build-bootimg.sh.
 * Returns 1 when the marker is present and its version was copied into
 * version, 2 when the marker is present but the version line is malformed
 * (version is set to an empty string), and 0 when no valid image + marker is
 * found.
 *
 * mk_boot_linux_probe checks peacock_boot for extlinux.conf plus the kernel
 * and initrd it names, using the same size limits as a real boot. Returns 1
 * when a bootable Linux install is present.
 */
int mk_boot_prp_probe(uint64_t recovery_lba, uint64_t recovery_size,
		      char *version, uint32_t version_max);
int mk_boot_linux_probe(uint64_t boot_lba);

void mk_stage0_display_restore_for_linux(void);
void mk_stage0_msdc_snapshot_lk_state(void);
void mk_stage0_msdc_restore_for_linux(void);
void mk_stage0_wdt_restore_for_linux(void);

#endif /* MK_BOOT_H */
