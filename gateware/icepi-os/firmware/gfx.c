#include "gfx.h"
#include "hal.h"

uint16_t fb[LCD_H][LCD_W] __attribute__((aligned(4)));

static uint16_t shown[LCD_H][LCD_W] __attribute__((aligned(4))); /* 屏上现有的内容 */
static bool     resend = true;

/* font.bin 的格式见 tools/mkfont.py */
extern const uint8_t font_bin[];

/* 与屏上内容不同则复制并返回 true */
static bool row_changed(int y)
{
	uint32_t *now = (uint32_t *)fb[y], *old = (uint32_t *)shown[y];
	int       i   = 0;

	if (!resend) {
		while (i < LCD_W / 2 && now[i] == old[i])
			i++;
		if (i == LCD_W / 2)
			return false;
	}
	for (; i < LCD_W / 2; i++)
		old[i] = now[i];
	return true;
}

void gfx_flush(void)
{
	for (int y = 0; y < LCD_H; y++) {
		int y0 = y;
		while (y < LCD_H && row_changed(y))
			y++;
		if (y > y0)
			hal_lcd_flush(y0, y);
	}
	resend = false;
}

void gfx_invalidate(void)
{
	resend = true;
}

uint32_t utf8_next(const char **s)
{
	const uint8_t *p = (const uint8_t *)*s;
	uint32_t       c = *p;
	int            n;

	if (c == 0)
		return 0;
	p++;
	if (c < 0x80)
		n = 0;
	else if (c >> 5 == 0x06)
		c &= 0x1F, n = 1;
	else if (c >> 4 == 0x0E)
		c &= 0x0F, n = 2;
	else if (c >> 3 == 0x1E)
		c &= 0x07, n = 3;
	else
		c = 0xFFFD, n = 0;
	for (; n; n--) {
		if (*p >> 6 != 2) {
			c = 0xFFFD;
			break;
		}
		c = c << 6 | (*p++ & 0x3F);
	}
	*s = (const char *)p;
	return c;
}

int gfx_char_width(uint32_t c)
{
	return c == '\t' ? 32 : c < 0x20 ? 0 : c < 0x7F ? 8 : 16;
}

int gfx_text_width(const char *s)
{
	int      w = 0;
	uint32_t c;
	while ((c = utf8_next(&s)))
		w += gfx_char_width(c);
	return w;
}

void gfx_rect(int x, int y, int w, int h, uint16_t color)
{
	for (int j = y; j < y + h; j++)
		for (int i = x; i < x + w; i++)
			fb[j][i] = color;
}

static const uint8_t *wide_glyph(uint32_t c)
{
	uint32_t        n     = *(const uint32_t *)(font_bin + 95 * 16);
	const uint16_t *codes = (const uint16_t *)(font_bin + 95 * 16 + 4);
	const uint8_t  *bits  = (const uint8_t *)(codes + n);
	uint32_t        lo = 0, hi = n;

	while (lo < hi) {
		uint32_t mid = (lo + hi) / 2;
		if (codes[mid] < c)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < n && codes[lo] == c)
		return bits + 32 * lo;
	return c == 0xFFFD ? font_bin : wide_glyph(0xFFFD); /* 缺字显示替换符 */
}

static void draw_char(int x, int y, uint32_t c, uint16_t color, int scale)
{
	int            w    = gfx_char_width(c);
	const uint8_t *bits = w == 8 ? font_bin + (c - 0x20) * 16 : wide_glyph(c);

	for (int j = 0; j < 16 * scale; j++) {
		int      r   = j / scale;
		uint32_t row = w == 8 ? bits[r] << 8 : bits[2 * r] << 8 | bits[2 * r + 1];
		for (int i = 0; i < w * scale; i++)
			if (row & (0x8000 >> (i / scale)))
				fb[y + j][x + i] = color;
	}
}

void gfx_text(int x, int y, int max_w, const char *s, uint16_t color, int scale)
{
	int      end  = x + max_w;
	bool     clip = gfx_text_width(s) * scale > max_w;
	uint32_t c;

	while ((c = utf8_next(&s))) {
		int w = gfx_char_width(c) * scale;
		if (clip && x + w + 16 * scale > end) {
			if (x + 16 * scale <= end)
				draw_char(x, y, 0x2026, color, scale);
			return;
		}
		if (w && c != '\t')
			draw_char(x, y, c, color, scale);
		x += w;
	}
}
