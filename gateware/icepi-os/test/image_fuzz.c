/* 用改坏的图像反复调用 image_show：image_fuzz <文件> <次数> <随机种子> */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gfx.h"
#include "hal.h"
#include "image.h"
#include "ui.h"

uint16_t        fb[LCD_H][LCD_W];
static uint8_t  good[1 << 20], bad[1 << 20];
static int      size, len, pos;

void gfx_rect(int x, int y, int w, int h, uint16_t color) { memset(fb, 0, sizeof(fb)); }
uint8_t *hal_fast(void)
{
	static uint32_t ram[HAL_FAST_SIZE / 4];
	return (uint8_t *)ram;
}
void *hal_spare(uint32_t *size)
{
	static uint8_t ram[1 << 20];
	return *size = sizeof(ram), ram;
}
void gfx_flush(void) {}
int  ui_event(void) { return EV_NONE; }
static int next(const uint8_t **data) /* 每段长短不一 */
{
	int n = 1 + pos * 7 % 300;

	*data = bad + pos;
	n     = n < len - pos ? n : len - pos;
	pos += n;
	return n;
}

int main(int argc, char **argv)
{
	int   results[4] = {0};
	FILE *f          = fopen(argv[1], "rb");

	size = len = fread(good, 1, sizeof(good), f);
	memcpy(bad, good, size);
	printf("原样 %d\n", image_show(next));
	srand(atoi(argv[3]));
	for (int i = atoi(argv[2]); i--;) {
		memcpy(bad, good, size);
		len = rand() % 8 ? size : rand() % size;
		pos = 0;
		for (int k = rand() % 6; k--;)
			bad[rand() % (rand() % 3 ? size : 60)] = rand() % 3 ? rand() : rand() % 2 ? 0 : 255;
		results[image_show(next)]++;
	}
	printf("%d %d %d %d\n", results[0], results[1], results[2], results[3]);
}
