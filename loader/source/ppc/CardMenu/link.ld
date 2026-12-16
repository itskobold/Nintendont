OUTPUT_FORMAT("elf32-powerpc")
OUTPUT_ARCH(powerpc:common)

ENTRY(__start)

/* Only .code is kept (objcopy -j .code), like PADReadGC. */
SECTIONS {
	.code 0x93030000 :
	{
		_crt0.o(*)
		*(.text)
		*(.rodata .rodata.*)
		*(.data)
		*(.bss)
		ASSERT(. <= 0x93036000, "CardMenu is too big (CARDMENU_CODE_SIZE)");
		. = 0x6000;
	}
}
