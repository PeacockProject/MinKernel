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

	.data : {
		*(.data*)
	}

	__mk_bss_start = .;
	.bss : {
		*(.bss*)
		*(COMMON)
	}
	. = ALIGN(8);
	__mk_bss_end = .;

	. = ALIGN(16);
	__mk_stack_bottom = .;
	/* Early payload stack before any runtime is set up. */
	. += 0x4000;
	__mk_stack_top = .;

	_image_end = .;
}
