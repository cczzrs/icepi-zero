#ifdef __APPLE__
#define SECTION .section __TEXT,__const
#define NAME(x) _##x
#else
#define SECTION .section .rodata
#define NAME(x) x
#endif

	SECTION
	.globl NAME(font_bin)
	.p2align 2
NAME(font_bin):
	.incbin "font.bin"

	.globl NAME(icons_bin)
	.p2align 2
NAME(icons_bin):
	.incbin "icons.bin"

	.globl NAME(small_bin)
	.p2align 2
NAME(small_bin):
	.incbin "small.bin"
