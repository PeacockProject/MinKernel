/* entry.S — ARM64 Linux-image entry for the Qualcomm stage0.
 *
 * ABL loads an Android boot image and jumps to its "kernel" using the ARM64
 * Linux boot protocol, so this image must LOOK like a Linux kernel: the 64-byte
 * header below is what ABL parses. Without it the image is rejected, or entered
 * at the wrong offset.
 *
 * On entry: x0 = FDT physical address, MMU off, caches off, interrupts masked.
 *
 * Order matters. The FDT pointer is saved first because everything after may
 * clobber x0; EL2 state is captured before any of our C runs, so mk_boot's
 * restore puts back what ABL left rather than what we did; the stack is set
 * before calling C; BSS is zeroed before C touches a static.
 */

.section .text.boot, "ax"
.global _start
.type _start, %function

_start:
	/* Linux/EFI "MZ" marker in the first instruction word — harmless as an
	 * instruction, and some loaders look for it. */
	.inst 0x91005a4d
	b .Lentry
	.quad 0x0000000000080000	/* text_offset */
	.quad _image_end - _start	/* image_size  */
	.quad 0				/* flags       */
	.quad 0				/* res2        */
	.quad 0				/* res3        */
	.quad 0				/* res4        */
	.word 0x644d5241		/* magic "ARM\x64" */
	.word 0				/* res5        */

.Lentry:
	/* x0 is the FDT and every step below may clobber it. */
	mov x19, x0

	/* Capture EL2 state if ABL handed off at EL2, so the restore before the
	 * kernel jump puts back what ABL had. At EL1 __mk_saved_el2_valid stays
	 * 0 and mk_boot's restore correctly does nothing. */
	mrs x20, CurrentEL
	lsr x21, x20, #2
	cmp x21, #2
	b.ne .Lskip_el2_save

	mrs x22, cptr_el2
	adrp x23, __mk_saved_cptr_el2
	add x23, x23, :lo12:__mk_saved_cptr_el2
	str x22, [x23]

	mrs x22, vbar_el2
	adrp x23, __mk_saved_vbar_el2
	add x23, x23, :lo12:__mk_saved_vbar_el2
	str x22, [x23]

	mrs x22, sctlr_el2
	adrp x23, __mk_saved_sctlr_el2
	add x23, x23, :lo12:__mk_saved_sctlr_el2
	str x22, [x23]

	mov x22, #1
	adrp x23, __mk_saved_el2_valid
	add x23, x23, :lo12:__mk_saved_el2_valid
	str x22, [x23]
.Lskip_el2_save:

	/* Stack, before any C. */
	adrp x1, __mk_stack_top
	add x1, x1, :lo12:__mk_stack_top
	mov sp, x1

	/* Zero BSS before C touches a static. */
	adrp x2, __mk_bss_start
	add x2, x2, :lo12:__mk_bss_start
	adrp x3, __mk_bss_end
	add x3, x3, :lo12:__mk_bss_end
.Lbss_zero:
	cmp x2, x3
	b.hs .Lbss_done
	str xzr, [x2], #8
	b .Lbss_zero
.Lbss_done:

	/* mk_stage0_main(fdt) */
	mov x0, x19
	bl mk_stage0_main

	/* Only reached if the boot failed. Park rather than fall through — a
	 * hung phone is recoverable with a power cycle. */
1:
	wfe
	b 1b
