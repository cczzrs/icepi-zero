/* 固件整体放在 SDRAM；BIOS 从 Flash 或串口载入到 main_ram 起始处 */
INCLUDE generated/output_format.ld
ENTRY(_start)
INCLUDE generated/regions.ld

SECTIONS
{
	.text : {
		_ftext = .;
		KEEP(*crt0*(.text))
		*(.text .text.*)
		_etext = .;
	} > main_ram

	.rodata : {
		. = ALIGN(8);
		*(.rodata .rodata.* .srodata .srodata.*)
	} > main_ram

	.data : {
		. = ALIGN(8);
		_fdata = .;
		*(.data .data.*)
		_gp = ALIGN(16);
		*(.sdata .sdata.*)
		. = ALIGN(8);
		_edata = .;
	} > main_ram

	.bss (NOLOAD) : {
		. = ALIGN(8);
		_fbss = .;
		*(.sbss .sbss.* .bss .bss.* COMMON)
		. = ALIGN(8);
		_ebss = .;
	} > main_ram
}

/* 数据已在原位，crt0 的复制等于原地复制 */
_fdata_rom = _fdata;
_edata_rom = _edata;

__preinit_array_start = 0; __preinit_array_end = 0;
__init_array_start = 0;    __init_array_end = 0;
__fini_array_start = 0;    __fini_array_end = 0;

_fstack = ORIGIN(main_ram) + LENGTH(main_ram);
