#include "image.h"

#include <string.h>

#include "decode.h"
#include "ui.h"

static int (*source)(const uint8_t **data);
const uint8_t    *in, *in_end;
enum image_result result;

void fail(enum image_result r)
{
	if (result == IMAGE_OK)
		result = r;
}

uint8_t byte(void)
{
	if (in == in_end) {
		int n = result == IMAGE_OK ? source(&in) : 0;
		if (!n) {
			fail(IMAGE_READ);
			in_end = in;
			return 0;
		}
		in_end = in + n;
	}
	return *in++;
}

/* ---------------------------------------------------------------- 像素 */

uint32_t           width, height, col[LCD_W + 2], line[LCD_W + 2];
int                out_w, out_h, step_x;
static int         step_y, origin, shown; /* shown：已画出的行数 */
static enum colors colors;
static struct sum  sums[LCD_H * LCD_W]; /* 与屏上的点一一对应 */

void fit(uint32_t w, uint32_t h, bool swap, int *to_w, int *to_h)
{
	uint32_t max_w = swap ? LCD_H : LCD_W, max_h = swap ? LCD_W : LCD_H;

	*to_w = w;
	*to_h = h;
	if (w * max_h > h * max_w && w > max_w) {
		*to_w = max_w;
		*to_h = h * max_w / w;
	} else if (h > max_h) {
		*to_h = max_h;
		*to_w = w * max_h / h;
	}
	if (!*to_w)
		*to_w = 1;
	if (!*to_h)
		*to_h = 1;
}

void start_image(enum colors c, int orientation)
{
	int  o    = orientation - 1;
	bool swap = o >= 4;

	colors = c;
	shown  = 0;
	fit(width, height, swap, &out_w, &out_h);
	for (int i = 0; i <= out_w; i++)
		col[i] = (i * width + out_w - 1) / out_w;
	for (int i = 0; i <= out_h; i++)
		line[i] = (i * height + out_h - 1) / out_h;

	step_x = swap ? LCD_W : 1;
	step_y = swap ? 1 : LCD_W;
	origin = (LCD_H - (swap ? out_w : out_h)) / 2 * LCD_W + (LCD_W - (swap ? out_h : out_w)) / 2;
	if (0xC6 >> o & 1) { /* 方向 2、3、7、8：左右相反 */
		origin += (out_w - 1) * step_x;
		step_x = -step_x;
	}
	if (0x6C >> o & 1) { /* 方向 3、4、6、7：上下相反 */
		origin += (out_h - 1) * step_y;
		step_y = -step_y;
	}
	memset(sums, 0, sizeof(sums));
	gfx_rect(0, 0, LCD_W, LCD_H, C_BG);
}

struct sum *sum_at(int x, int y)
{
	return &sums[origin + y * step_y + x * step_x];
}

static int limit(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

static void draw_rows(int end)
{
	for (; shown < end; shown++) {
		const struct sum *s  = sum_at(0, shown);
		uint16_t         *to = &fb[0][0] + (s - sums);
		uint32_t          n  = line[shown + 1] - line[shown];

		for (int x = 0; x < out_w; x++, s += step_x, to += step_x) {
			uint32_t k = n * (col[x + 1] - col[x]);
			int      r = s->v[0] / k, g = r, b = r;

			if (colors != MONO) {
				g = s->v[1] / k;
				b = s->v[2] / k;
			}
			if (colors == YCC) {
				int y = (r << 16) + 32768, cb = g - 128, cr = b - 128;
				r = limit((y + 91881 * cr) >> 16);
				g = limit((y - 22554 * cb - 46802 * cr) >> 16);
				b = limit((y + 116130 * cb) >> 16);
			}
			*to = RGB(r, g, b);
		}
	}
}

void rows_ready(uint32_t y)
{
	int end = shown;

	while (end < out_h && line[end + 1] <= y)
		end++;
	if (end >= shown + 16) {
		draw_rows(end);
		gfx_flush();
	}
}

enum image_result image_show(int (*read)(const uint8_t **data))
{
	uint8_t first;

	source = read;
	result = IMAGE_OK;
	in = in_end = NULL;
	first = byte();
	if (first == 0x89)
		png_decode();
	else if (first == 0xFF)
		jpeg_decode();
	else
		fail(IMAGE_BAD);
	if (result == IMAGE_OK) {
		draw_rows(out_h);
		gfx_flush();
	}
	return result;
}
