OUTPUT_ARCH(sh4)
ENTRY(_start)
SECTIONS
{
	/* the ROM: the start, then what runs from it */
	.boot 0xA0000000 : { *(.boot) *(.rom.text) *(.rom.data) *menu.o(.text* .rodata*) . = ALIGN(32); }
	__low_load = LOADADDR(.low);
	/* low RAM up to H'8C004000: some games put code of their own from there on */
	.low 0x8C000000 : AT(ADDR(.boot) + SIZEOF(.boot)) { *(.low) *(.text*) *(.rodata*) *(.data*) . = ALIGN(4); __low_end = .; }
	.bss (NOLOAD) : { *(.bss*) *(COMMON) . = ALIGN(4); __bss_end = .; }
	ASSERT(__bss_end <= 0x8C004000, "the services don't fit under H'8C004000")
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
