/* qcom_chainload.S — the jump to Linux.
 *
 * Lifted verbatim from the MediaTek port's kernel_payload.S: it is pure ARM64
 * architectural code (mask interrupts, drop MMU/D-cache/I-cache via SCTLR,
 * branch) with no SoC content whatsoever, so there is nothing to port.
 *
 * ARM64 Linux boot protocol: x0 = FDT physical address, x1..x3 = 0, MMU and
 * caches off, interrupts masked. Getting SCTLR wrong here is the difference
 * between a booting kernel and a silent hang with no console, which is why
 * this is copied rather than rewritten.
 */

.section .text, "ax"

.balign 16
.global __mk_chainload_raw
.type __mk_chainload_raw, %function
__mk_chainload_raw:
	/* x0 = fdt_pa, x1 = entry. */
	mov x4, x1		/* save entry in x4 */
	mov x1, xzr
	mov x2, xzr
	mov x3, xzr
	msr daifset, #0xf
	isb
	mrs x5, CurrentEL
	lsr x5, x5, #2
	cmp x5, #2
	b.ne .Lchainload_el1

	dsb sy
	mrs x5, sctlr_el2
	mov x6, #0x1005		/* M | C | I */
	bic x5, x5, x6
	msr sctlr_el2, x5
	isb
	br x4

.Lchainload_el1:
	cmp x5, #1
	b.ne .Lchainload_hang
	dsb sy
	mrs x5, sctlr_el1
	mov x6, #0x1005
	bic x5, x5, x6
	msr sctlr_el1, x5
	isb
	br x4

.Lchainload_hang:
	wfe
	b .Lchainload_hang

/* EL2 state MK saves on entry and restores just before the kernel jump.
 *
 * ABL may hand off at EL2 (a hypervisor-capable boot), and mk_boot.c's
 * mk_restore_el2_state_for_linux() puts CPTR/VBAR/SCTLR back the way the
 * previous stage had them so Linux finds the EL2 it expects. Architectural,
 * not SoC-specific — same storage as the MediaTek port.
 *
 * Zero-initialised: __mk_saved_el2_valid stays 0 until the entry path fills
 * these in, and mk_boot skips the restore while it is 0. That is the correct
 * behaviour for the current entry.S, which does not yet capture EL2 state —
 * so the restore is a no-op rather than restoring garbage.
 */
.section .bss, "aw", %nobits
.balign 8
.global __mk_saved_el2_valid
__mk_saved_el2_valid:
	.quad 0
.global __mk_saved_cptr_el2
__mk_saved_cptr_el2:
	.quad 0
.global __mk_saved_vbar_el2
__mk_saved_vbar_el2:
	.quad 0
.global __mk_saved_sctlr_el2
__mk_saved_sctlr_el2:
	.quad 0
