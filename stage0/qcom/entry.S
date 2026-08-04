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

	/* Mask interrupts. ABL configured the GIC for its own fastboot, and any
	 * SPI it left enabled (the dwc3 wrapper alone declares four) would fire
	 * into a handler that no longer exists. */
	msr daifset, #0xf

	/* Stack, before any C. */
	adrp x1, __mk_stack_top
	add x1, x1, :lo12:__mk_stack_top
	mov sp, x1

	/* Our own exception vectors, BEFORE any C runs.
	 *
	 * VBAR_EL2 was saved above and then left pointing at ABL's table. Any
	 * fault — including an external abort from a bad DMA the USB controller
	 * performs on our behalf — therefore vanished into dead firmware, which
	 * is why a hardware bug presented as "the phone stops printing". Now it
	 * prints ESR/FAR/ELR and parks. */
	mrs x20, CurrentEL
	lsr x21, x20, #2
	cmp x21, #2
	b.ne .Lskip_vbar
	adrp x22, mk_vectors
	add x22, x22, :lo12:mk_vectors
	msr vbar_el2, x22
	isb
.Lskip_vbar:

	/* Turn the D-cache OFF for the whole of stage0.
	 *
	 * ABL is UEFI and hands over with MMU and caches enabled, so every buffer
	 * the USB controller reads by DMA is incoherent with our writes. Adding
	 * dc cvac/ivac around each one worked in principle but wedged the CPU in
	 * practice — under ABL's page tables we do not know the memory type of
	 * our own BSS, and cache maintenance on Device-mapped memory is not
	 * architecturally guaranteed.
	 *
	 * Clean+invalidate everything by set/way, then clear SCTLR_EL2.C. From
	 * here all Normal memory is Non-cacheable: DMA is coherent by
	 * construction, no maintenance is needed anywhere, and the framebuffer
	 * flushing becomes unnecessary too. Slower, and correct.
	 */
	mrs x0, clidr_el1
	and w3, w0, #0x07000000
	lsr w3, w3, #23
	cbz w3, .Lcache_done
	mov w10, #0
	mov w8, #1
.Lcache_loop1:
	add w2, w10, w10, lsr #1
	lsr w1, w0, w2
	and w1, w1, #7
	cmp w1, #2
	b.lt .Lcache_skip
	msr csselr_el1, x10
	isb
	mrs x1, ccsidr_el1
	and w2, w1, #7
	add w2, w2, #4
	ubfx w4, w1, #3, #10
	clz w5, w4
	ubfx w7, w1, #13, #15
.Lcache_loop2:
	mov w9, w4
.Lcache_loop3:
	lsl w6, w9, w5
	orr w11, w10, w6
	lsl w6, w7, w2
	orr w11, w11, w6
	dc cisw, x11
	subs w9, w9, #1
	b.ge .Lcache_loop3
	subs w7, w7, #1
	b.ge .Lcache_loop2
.Lcache_skip:
	add w10, w10, #2
	cmp w3, w10
	b.gt .Lcache_loop1
.Lcache_done:
	dsb sy
	isb
	mrs x0, CurrentEL
	lsr x1, x0, #2
	cmp x1, #2
	b.ne .Lno_cache_off
	mrs x0, sctlr_el2
	bic x0, x0, #(1 << 2)
	msr sctlr_el2, x0
	isb
	dsb sy
.Lno_cache_off:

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


/* ------------------------------------------------------------------------
 * Exception vectors. 16 entries, 0x80 bytes apart, table 2 KiB aligned.
 * Every one funnels into the same reporter: at this stage any exception at
 * all is fatal, and which one it was is carried in ESR.
 * ------------------------------------------------------------------------ */
	.align 11
	.global mk_vectors
mk_vectors:
	.rept 16
	b mk_exception_entry
	.align 7
	.endr

mk_exception_entry:
	mrs x0, esr_el2
	mrs x1, far_el2
	mrs x2, elr_el2
	bl mk_stage0_fault
1:	wfe
	b 1b
