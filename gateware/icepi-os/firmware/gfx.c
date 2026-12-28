#include "gfx.h"

#include <stdbool.h>
#include <string.h>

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

/* 在升序码点表里查找，返回下标，没有则返回 -1 */
static int find(const uint16_t *codes, int n, uint32_t c)
{
	int lo = 0, hi = n;

	while (lo < hi) {
		int mid = (lo + hi) / 2;
		if (codes[mid] < c)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < n && codes[lo] == c ? lo : -1;
}

/* 字符的点阵；*w 返回 8 或 16。缺字时用替换符 */
static const uint8_t *glyph(uint32_t c, int *w)
{
	const uint32_t *n      = (const uint32_t *)font_bin;
	const uint16_t *codes  = (const uint16_t *)(n + 2);
	const uint8_t  *bits8  = (const uint8_t *)(codes + n[0] + n[1]);
	const uint8_t  *bits16 = bits8 + 16 * n[0];
	int             i      = c - 0x20 < 95 ? (int)c - 0x20 : find(codes, n[0], c);

	*w = 8;
	if (i >= 0)
		return bits8 + 16 * i;
	*w = 16;
	i  = find(codes + n[0], n[1], c);
	return bits16 + 32 * (i >= 0 ? i : find(codes + n[0], n[1], 0xFFFD));
}

int gfx_char_width(uint32_t c)
{
	int w;

	if (c < 0x20)
		return c == '\t' ? 32 : 0;
	glyph(c, &w);
	return w;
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

static void draw_char(int x, int y, uint32_t c, uint16_t color, int scale)
{
	int            w;
	const uint8_t *bits = glyph(c, &w);

	for (int j = 0; j < 16 * scale; j++) {
		int      r   = j / scale;
		uint32_t row = w == 8 ? bits[r] << 8 : bits[2 * r] << 8 | bits[2 * r + 1];
		for (int i = 0; i < w * scale; i++)
			if (row & (0x8000 >> (i / scale)))
				fb[y + j][x + i] = color;
	}
}

/* 阿拉伯文小块在 U+F000-F8FF（见 tools/mkfont.py），UTF-8 首字节 EF、次字节 80-A3 */
static bool is_rtl(const char *s, int n)
{
	for (int i = 0; i + 1 < n; i++)
		if ((uint8_t)s[i] == 0xEF && (uint8_t)s[i + 1] < 0xA4)
			return true;
	return false;
}

/* 从右往左的一行转成显示顺序：阿拉伯文的词倒排，连续的其他词（路径、数字）保持原顺序 */
static const char *visual_order(const char *s)
{
	static char out[700];
	const char *word[128];
	int         len[128], n = 0, o = 0;

	for (const char *p = s;; p++) {
		word[n] = p;
		while (*p && *p != ' ')
			p++;
		len[n] = p - word[n];
		o += len[n++] + 1;
		if (!*p)
			break;
		if (n == 128)
			return s;
	}
	if (o > (int)sizeof(out))
		return s;

	o = 0;
	for (int i = n - 1; i >= 0; i--) {
		int j = i, l;
		if (len[i] && !is_rtl(word[i], len[i]))
			while (j > 0 && len[j - 1] && !is_rtl(word[j - 1], len[j - 1]))
				j--;
		/* 这一段是 word[j..i]；末尾的冒号、句号在从右往左时要画在左边 */
		l = word[i] + len[i] - word[j];
		if (l > 1 && !is_rtl(word[i], len[i]) && (word[j][l - 1] == ':' || word[j][l - 1] == '.')) {
			out[o++] = word[j][l - 1];
			l--;
		}
		memcpy(out + o, word[j], l);
		o += l;
		out[o++] = ' ';
		i = j;
	}
	out[o - 1] = 0;
	return out;
}

/* 黑底上按 a/256 的亮度画 color */
static uint16_t dim(uint16_t color, int a)
{
	return ((color >> 11) * a + 128) >> 8 << 11 | ((color >> 5 & 63) * a + 128) >> 8 << 5 |
	       ((color & 31) * a + 128) >> 8;
}

void gfx_strip(int x, int y, int w, int h, uint16_t color, int shown)
{
	bool vertical = h > w;
	int  len = vertical ? h : w, fade = len / 3 < STRIP_FADE ? len / 3 : STRIP_FADE;

	for (int p = 0; p < shown; p++) {
		int      d = p < len - 1 - p ? p : len - 1 - p; /* 离最近一端的距离 */
		int      v = d < fade ? 256 - (d + 1) * 256 / (fade + 1) : 0;
		uint16_t c = dim(color, 256 - (v * v >> 8));

		if (vertical)
			for (int i = 0; i < w; i++)
				fb[y + p][x + i] = c;
		else
			for (int j = 0; j < h; j++)
				fb[y + j][x + p] = c;
	}
}

void gfx_icon(int x, int y, int icon, int size, uint16_t color)
{
	extern const uint8_t icons_bin[];
	const uint8_t       *p = icons_bin;
	uint16_t             shade[16];

	/* 跳过前面的图标，再跳过较小的尺寸 */
	for (int s = ICON_MIN; s <= ICON_MAX; s += ICON_STEP)
		p += (s < size ? icon + 1 : icon) * s * s / 2;

	for (int a = 0; a < 16; a++)
		shade[a] = dim(color, a * 256 / 15);
	for (int j = y; j < y + size; j++)
		for (int i = x; i < x + size; i += 2, p++) {
			fb[j][i]     = shade[*p >> 4] + dim(fb[j][i], 256 - (*p >> 4) * 256 / 15);
			fb[j][i + 1] = shade[*p & 15] + dim(fb[j][i + 1], 256 - (*p & 15) * 256 / 15);
		}
}

void gfx_text(int x, int y, int max_w, const char *s, uint16_t color, int scale)
{
	int      end   = x + max_w, w = gfx_text_width(s) * scale;
	int      dots  = 8 * scale; /* 省略号的宽度 */
	bool     clip  = w > max_w;
	uint32_t c;

	if (is_rtl(s, strlen(s))) {
		s = visual_order(s);
		if (!clip)
			x = end - w;
	}
	while ((c = utf8_next(&s))) {
		int w = gfx_char_width(c) * scale;
		if (clip && x + w + dots > end) {
			if (x + dots <= end)
				draw_char(x, y, 0x2026, color, scale);
			return;
		}
		if (w && c != '\t')
			draw_char(x, y, c, color, scale);
		x += w;
	}
}

/* 小字的点阵；*w 是宽度。没有这个字时返回 NULL */
static const uint8_t *small_glyph(uint32_t c, int *w)
{
	extern const uint8_t small_bin[];
	const uint32_t      *n     = (const uint32_t *)small_bin;
	const uint16_t      *codes = (const uint16_t *)(n + 1);
	const uint32_t      *index = (const uint32_t *)(codes + *n);
	int                  i     = find(codes, *n, c);

	if (i < 0)
		return NULL;
	*w = index[i] >> 24;
	return (const uint8_t *)(index + *n) + (index[i] & 0xFFFFFF);
}

int gfx_small_width(const char *s)
{
	int      total = 0, w;
	uint32_t c;

	while ((c = utf8_next(&s)))
		if (small_glyph(c, &w))
			total += w;
	return total;
}

void gfx_small(int x, int y, int max_w, const char *s, uint16_t color)
{
	int      end = x + max_w, w;
	uint32_t c;

	if (is_rtl(s, strlen(s))) {
		s = visual_order(s);
		x = end - gfx_small_width(s);
	}
	while ((c = utf8_next(&s))) {
		const uint8_t *p = small_glyph(c, &w);
		if (!p)
			continue;
		if (x + w > end)
			return;
		for (int j = 0; j < 16; j++, p += (w + 1) / 2)
			for (int i = 0; i < w; i++) {
				int a = i & 1 ? p[i / 2] & 15 : p[i / 2] >> 4;
				if (a)
					fb[y + j][x + i] = dim(color, a * 256 / 15);
			}
		x += w;
	}
}
