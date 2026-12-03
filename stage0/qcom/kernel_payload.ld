ENTRY(_start)

SECTIONS
{
	. = 0;

	.text.boot : {
		*(.text.boot)
	}

	.text : {
		*(.text*)
	}

	.rodata : {
		*(.rodata*)
	}

	/* .data, the early payload stack and BSS all live in one PROGBITS
	 * output section. A bootloader that maps only what it loaded then
	 * still maps BSS and the stack; on MSM8953/stock ABL a NOBITS BSS
	 * tail was neither copied nor mapped, so the entry code faulted on
	 * its first BSS store (the EL2 state save) or while zeroing BSS.
	 *
	 * Keeping the stack here (rather than in anonymous location-counter
	 * space after BSS) also emits its bytes into the flat Image. */
	.data : {
		*(.data*)
		. = ALIGN(16);
		__mk_stack_bottom = .;
		. += 0x4000;
		__mk_stack_top = .;
		. = ALIGN(8);

		__mk_bss_start = .;
		*(.bss*)
		*(COMMON)
		. = ALIGN(8);
		__mk_bss_end = .;
	}

	_image_end = .;
}
