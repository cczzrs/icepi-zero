#ifdef __APPLE__
	.section __TEXT,__const
	.globl _font_bin
	.p2align 2
_font_bin:
#else
	.section .rodata
	.globl font_bin
	.p2align 2
font_bin:
#endif
	.incbin "font.bin"
