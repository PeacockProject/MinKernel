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

#ifdef MK_DAISY_VERSION
    /* The entry branch skips this record at Image+64. */
    .ascii "MKDSYv1:"
    .asciz MK_DAISY_VERSION
    .balign 16
#endif
.Lentry:
#ifdef MK_BOOT_PAINT_TEST
	/* Debug-only: paint the candidate framebuffer window white, hold, then
	 * reset. Deliberately no C, no stack, no MMIO read and no cache/MMU
	 * fiddling: if the screen stays black, the panel is not scanning this
	 * memory at handoff and no amount of drawing code can help. If it goes
	 * white, the handoff display is alive and the bug is in stage0's C.
	 *
	 * 16 MiB at 0x90000000 covers both known candidates: ABL's
	 * MIPI_FB_ADDR 0x90000000 and lk2nd's simplefb 0x90001000. */
	movz x0, #0x0000
	movk x0, #0x9000, lsl #16
	movn x1, #0
	mov x2, #0x200000		/* 2M qwords = 16 MiB */
1:	str x1, [x0], #8
	subs x2, x2, #1
	b.ne 1b
	dsb sy

	mov x2, #0x10000000		/* ~5 s at 2 GHz */
2:	mov x3, #0x10
3:	subs x3, x3, #1
	b.ne 3b
	subs x2, x2, #1
	b.ne 2b

	mov w0, #0x9			/* PSCI SYSTEM_RESET */
	movk w0, #0x8400, lsl #16
	smc #0

	movz x0, #0xB000			/* fallback: PS_HOLD low */
	movk x0, #0x4A, lsl #16
	str wzr, [x0]
	dsb sy
4:	wfe
	b 4b
#endif
#ifdef MK_BOOT_ENTRY_TEST
	/* Debug-only: drop PS_HOLD from the first instruction, before the
	 * stack, BSS, caches or any C runs. If the phone cuts power right
	 * after "Booting", ABL jumped to this image. If it stays frozen, it
	 * never did — no later code can be blamed.
	 *
	 * PS_HOLD is the qcom,pshold register at 0x4ab000 on MSM8953;
	 * writing zero there is the same thing the downstream restart driver
	 * does. */
	movz x0, #0xB000
	movk x0, #0x4A, lsl #16
	str wzr, [x0]
	dsb sy
1:	wfe
	b 1b
#endif
	/* x0 is the FDT and every step below may clobber it. */
	mov x19, x0

#ifdef MK_BOOT_STAGE_PAINT_TEST
	/* Stage A: reached the entry point and saved the FDT. White on both
	 * 16bpp and 32bpp. */
	movz x0, #0x0000
	movk x0, #0x9000, lsl #16
	movn x1, #0
	mov x2, #0x200000
6:	str x1, [x0], #8
	subs x2, x2, #1
	b.ne 6b
	dsb sy
#endif

	/* Capture EL2 state if ABL handed off at EL2, so the restore before the
	 * kernel jump puts back what ABL had. At EL1 __mk_saved_el2_valid stays
	 * 0 and mk_boot's restore correctly does nothing. */
	mrs x20, CurrentEL
	lsr x21, x20, #2
	cmp x21, #2
	b.ne .Lskip_el2_save

#ifndef MK_BOOT_SKIP_EL2_SAVE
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
#endif /* !MK_BOOT_SKIP_EL2_SAVE */
.Lskip_el2_save:

	/* Mask interrupts. ABL configured the GIC for its own fastboot, and any
	 * SPI it left enabled (the dwc3 wrapper alone declares four) would fire
	 * into a handler that no longer exists. */
	msr daifset, #0xf

	/* Stack, before any C. */
	adrp x1, __mk_stack_top
	add x1, x1, :lo12:__mk_stack_top
	mov sp, x1

#ifdef MK_BOOT_STAGE_PAINT_TEST
	/* Stage B: EL2 save, DAIF and stack are done. Colors are chosen to be
	 * distinct in both RGB565 and XRGB8888: this word is red on a 16bpp
	 * scanout and green on 32bpp. */
	movz x0, #0x0000
	movk x0, #0x9000, lsl #16
	movz x1, #0xF800
	movk x1, #0xF800, lsl #16
	mov x2, #0x200000
6:	str x1, [x0], #8
	subs x2, x2, #1
	b.ne 6b
	dsb sy
#endif

	/* Our own exception vectors, BEFORE any C runs.
	 *
	 * ABL can hand off either at EL2 (UEFI) or at EL1 (SCM-elexec drops a
	 * level on some builds). Both need a table: with only VBAR_EL2 set, an
	 * EL1 fault at this stage vanished into ABL's dead vectors and the
	 * phone simply froze. Which EL we came in at is recorded in the SCTLR
	 * log line, so this also explains why an exception never printed. */
	mrs x20, CurrentEL
	lsr x21, x20, #2
	cmp x21, #2
	b.ne .Lvbar_check_el1
	adrp x22, mk_vectors
	add x22, x22, :lo12:mk_vectors
	msr vbar_el2, x22
	isb
	b .Lskip_vbar
.Lvbar_check_el1:
	cmp x21, #1
	b.ne .Lskip_vbar
	adrp x22, mk_vectors_el1
	add x22, x22, :lo12:mk_vectors_el1
	msr vbar_el1, x22
	isb
.Lskip_vbar:

#ifdef MK_BOOT_STAGE_PAINT_TEST
	/* Stage C: vectors installed. Blue on 16bpp, purple on 32bpp. */
	movz x0, #0x0000
	movk x0, #0x9000, lsl #16
	movz x1, #0x001F
	movk x1, #0x001F, lsl #16
	mov x2, #0x200000
6:	str x1, [x0], #8
	subs x2, x2, #1
	b.ne 6b
	dsb sy
#endif

#ifdef MK_BOOT_PRE_C_PAINT_TEST
	/* Change 1: white fill before the cache-off/BSS steps. No hold: the
	 * next fill overwrites it. Part of the luminance-change counter. */
	movz x0, #0x0000
	movk x0, #0x9000, lsl #16
	movn x1, #0
	mov x2, #0x200000
6:	str x1, [x0], #8
	subs x2, x2, #1
	b.ne 6b
	dsb sy
	mov x2, #0x06000000		/* ~1.5 s hold for the change counter */
7:	mov x3, #0x10
8:	subs x3, x3, #1
	b.ne 8b
	subs x2, x2, #1
	b.ne 7b
#endif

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
	 *
	 * MK_BOOT_SKIP_CACHE_OFF is a bring-up probe: on MSM8953/EL1 the
	 * set/way maintenance and SCTLR write can trap to EL2, and with ABL's
	 * EL2 vectors gone that is an instant silent reset. Skipping the block
	 * answers whether it is the killer. */
#ifndef MK_BOOT_SKIP_CACHE_OFF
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
	b.eq .Lcache_off_el2
	cmp x1, #1
	b.ne .Lno_cache_off
	/* lk2nd's SCM entry can land us at EL1. Turn the D-cache off here
	 * too: the framebuffer console assumes stores reach DRAM without any
	 * cache maintenance (see fb_flush_range). */
	mrs x0, sctlr_el1
	bic x0, x0, #(1 << 2)
	msr sctlr_el1, x0
	isb
	dsb sy
	b .Lno_cache_off
.Lcache_off_el2:
	mrs x0, sctlr_el2
	bic x0, x0, #(1 << 2)
	msr sctlr_el2, x0
	isb
	dsb sy
.Lno_cache_off:
#endif /* !MK_BOOT_SKIP_CACHE_OFF */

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

#ifdef MK_BOOT_PRE_C_PAINT_TEST
	/* Change 2: gray fill after BSS zero, then straight into C with no
	 * hold. Part of the luminance-change counter. */
	movz x0, #0x0000
	movk x0, #0x9000, lsl #16
	movz x1, #0x8080
	movk x1, #0x8080, lsl #16
	movk x1, #0x8080, lsl #32
	movk x1, #0x8080, lsl #48
	mov x2, #0x200000
6:	str x1, [x0], #8
	subs x2, x2, #1
	b.ne 6b
	dsb sy
	mov x2, #0x06000000		/* ~1.5 s hold for the change counter */
7:	mov x3, #0x10
8:	subs x3, x3, #1
	b.ne 8b
	subs x2, x2, #1
	b.ne 7b
#endif

#ifdef MK_BOOT_STAGE_PAINT_TEST
	/* Stage D: BSS zeroed. Green on both 16bpp and 32bpp, then reset. If
	 * this color is reached the whole entry prologue is clean and any
	 * remaining failure is in mk_stage0_main. */
	movz x0, #0x0000
	movk x0, #0x9000, lsl #16
	movz x1, #0x07E0
	movk x1, #0x07E0, lsl #16
	mov x2, #0x200000
6:	str x1, [x0], #8
	subs x2, x2, #1
	b.ne 6b
	dsb sy
	mov x2, #0x18000000		/* long hold: green means prologue done */
7:	mov x3, #0x10
8:	subs x3, x3, #1
	b.ne 8b
	subs x2, x2, #1
	b.ne 7b

	mov w0, #0x9			/* PSCI SYSTEM_RESET */
	movk w0, #0x8400, lsl #16
	smc #0
	movz x0, #0xB000			/* fallback: PS_HOLD low */
	movk x0, #0x4A, lsl #16
	str wzr, [x0]
	dsb sy
9:	wfe
	b 9b
#endif

#ifdef MK_BOOT_PREMAIN_PAINT_TEST
	/* Debug-only bisect: everything above has run (EL2 save, stack,
	 * vectors, cache-off, BSS zero) but no C has been called. Paint the
	 * same window as MK_BOOT_PAINT_TEST, hold, then reset. White screen
	 * means the entry prologue survives and the fault is in C; black
	 * means one of the prologue steps above kills the CPU. */
	movz x0, #0x0000
	movk x0, #0x9000, lsl #16
	movn x1, #0
	mov x2, #0x200000		/* 2M qwords = 16 MiB */
2:	str x1, [x0], #8
	subs x2, x2, #1
	b.ne 2b
	dsb sy

	mov x2, #0x18000000		/* ~7 s at 2 GHz */
3:	mov x3, #0x10
4:	subs x3, x3, #1
	b.ne 4b
	subs x2, x2, #1
	b.ne 3b

	mov w0, #0x9			/* PSCI SYSTEM_RESET */
	movk w0, #0x8400, lsl #16
	smc #0

	movz x0, #0xB000			/* fallback: PS_HOLD low */
	movk x0, #0x4A, lsl #16
	str wzr, [x0]
	dsb sy
5:	wfe
	b 5b
#endif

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

/* Same table for a handoff at EL1. Reading esr_el2 here would fault again
 * and hide the original cause, so it has its own reporter. */
	.align 11
	.global mk_vectors_el1
mk_vectors_el1:
	.rept 16
	b mk_exception_entry_el1
	.align 7
	.endr

mk_exception_entry_el1:
	mrs x0, esr_el1
	mrs x1, far_el1
	mrs x2, elr_el1
	bl mk_stage0_fault
1:	wfe
	b 1b
