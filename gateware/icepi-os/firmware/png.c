/* PNG 解码（RFC 2083） */
#include "decode.h"

#include <string.h>

#include "hal.h"
#include "ui.h"

#define WIDTH_MAX 16384

static uint32_t word(void)
{
	uint32_t v = 0;
	for (int i = 0; i < 4; i++)
		v = v << 8 | byte();
	return v;
}

/* ---------------------------------------------------------------- 像素 */

static int     depth, color, channels, bits; /* bits：每像素位数 */
static bool    interlaced;
static uint8_t palette[256][4];

/* 第 i 个样本，换算成 8 位；调色板的编号不换算 */
static int sample(const uint8_t *row, uint32_t i)
{
	int v;

	if (depth == 8)
		return row[i];
	if (depth == 16)
		return row[2 * i];
	v = row[i * depth / 8] >> (8 - depth - i * depth % 8) & ((1 << depth) - 1);
	return color == 3 ? v : v * 255 / ((1 << depth) - 1);
}

/* 一行的 n 个像素，第一个在图像的 (x, y)，横向间隔 step。透明的部分叠在黑底上 */
static void add_row(const uint8_t *row, uint32_t n, uint32_t x, uint32_t y, int step)
{
	struct sum *to = sum_at(0, y * out_h / height);
	uint32_t    i = 0, ox = x * out_w / width;

	if (!interlaced)
		rows_ready(y);
	while (i < n) { /* 落在屏上同一点的像素先在寄存器里加好 */
		uint32_t r = 0, g = 0, b = 0, end = i;

		while (x >= col[ox + 1])
			ox++;
		if (step == 1)
			end += col[ox + 1] - x, x = col[ox + 1];
		else
			for (; end < n && x < col[ox + 1]; end++)
				x += step;
		if (color == 0 && depth == 8) /* 最常见的灰度图 */
			while (i < end)
				r += row[i++];
		for (; i < end; i++) {
			int v[3], a = 255;

			if (color == 3) {
				const uint8_t *p = palette[sample(row, i)];
				v[0] = p[0], v[1] = p[1], v[2] = p[2], a = p[3];
			} else {
				v[0] = v[1] = v[2] = sample(row, i * channels);
				if (color & 2) {
					v[1] = sample(row, i * channels + 1);
					v[2] = sample(row, i * channels + 2);
				}
			}
			if (color & 4)
				a = sample(row, i * channels + channels - 1);
			if (a != 255)
				v[0] = v[0] * a / 255, v[1] = v[1] * a / 255, v[2] = v[2] * a / 255;
			r += v[0], g += v[1], b += v[2];
		}
		to[ox].v[0] += r;
		if (color & 2) {
			to[ox].v[1] += g;
			to[ox].v[2] += b;
		}
	}
}

/* ---------------------------------------------------------------- 行：去掉每行的预测 */

/* 隔行图像分 7 遍，各遍的起点和间隔；不隔行的用最后一项 */
static const uint8_t passes[8][4] = {
	{0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4}, {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}, {0, 0, 1, 1},
};
static uint8_t  rows[2][WIDTH_MAX * 8], *row, *above; /* 不含开头的预测方式 */
static uint32_t row_len, pass_w, pass_h, pass_y;       /* row_len 含它 */
static int      pass;
static bool     finished; /* 所有行都有了 */

static void start_pass(void)
{
	for (;; pass++) {
		if (pass == (interlaced ? 7 : 8)) {
			finished = true;
			return;
		}
		const uint8_t *p = passes[pass];
		pass_w = (width + p[2] - 1 - p[0]) / p[2];
		pass_h = (height + p[3] - 1 - p[1]) / p[3];
		if (pass_w && pass_h)
			break;
	}
	row_len = 1 + (pass_w * bits + 7) / 8;
	pass_y  = 0;
	row     = rows[0];
	above   = rows[1];
	if (2 * row_len <= HAL_FAST_SIZE) {
		row   = hal_fast();
		above = row + HAL_FAST_SIZE / 2;
	}
	memset(above, 0, row_len);
}

static inline int paeth(int a, int b, int c)
{
	int pa = b - c, pb = a - c, pc = pa + pb;

	pa = pa < 0 ? -pa : pa;
	pb = pb < 0 ? -pb : pb;
	pc = pc < 0 ? -pc : pc;
	return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

/* 解压出的内容，循环使用；大于最长的一行加上能往回引用的 32 KB */
#define OUT_SIZE (1 << 18)
static uint8_t out[OUT_SIZE] __attribute__((aligned(4)));
#define OUT(i) out[(i) & (OUT_SIZE - 1)]

/* out 里从 at 起有完整的一行 */
static void end_row(uint32_t at)
{
	uint32_t       bpp = bits < 8 ? 1 : bits / 8, n = row_len - 1;
	int            type = OUT(at++);
	const uint8_t *p    = passes[pass];
	uint8_t       *t    = row;

	if (type > 4)
		fail(IMAGE_BAD);
	for (uint32_t k = 0; k < bpp && k < n; k++) { /* 每种颜色一趟，左边、左上的值留在寄存器里 */
		int a = 0, c = 0;
#define EACH(guess)                                         \
	for (uint32_t i = k; i < n; i += bpp) {             \
		int b  = above[i];                          \
		a      = (OUT(at + i) + (guess)) & 0xFF;    \
		c      = b;                                 \
		row[i] = a;                                 \
	}                                                   \
	break;
		switch (type) {
		case 1: EACH(a)
		case 2: EACH(b)
		case 3: EACH((a + b) / 2)
		case 4: EACH(paeth(a, b, c))
		default: EACH(0)
		}
	}
	add_row(row, pass_w, p[0], p[1] + pass_y * p[3], p[2]);
	if (ui_event() == EV_BACK)
		fail(IMAGE_CANCELLED);
	row   = above;
	above = t;
	if (++pass_y == pass_h) {
		pass++;
		start_pass();
	}
}

/* ---------------------------------------------------------------- 解压：zlib、DEFLATE（RFC 1950、1951） */

#define FAST 9 /* 不超过这么长的码直接查表 */

struct huffman {
	uint16_t fast[1 << FAST];           /* 符号 << 4 | 码长，0 表示码更长 */
	uint16_t count[16], symbol[288];    /* 各码长的个数；按码排好的符号 */
};

static uint32_t chunk_left, hold, out_pos, row_at; /* 解压到哪里；还没处理的行从哪里起 */
static int      held, extra;                       /* extra：数据块用完后又多要的字节数 */

/* 压缩数据的下一个字节；它们分在连续的几个 IDAT 块里 */
static uint8_t data_byte(void)
{
	while (!chunk_left && !extra) {
		word(); /* 上一块的 CRC。内容在传输中已校验过，不再算 */
		chunk_left = word();
		if (word() != 0x49444154 || result != IMAGE_OK) { /* IDAT */
			chunk_left = 0;
			extra      = 1;
		}
	}
	if (extra) {
		if (extra++ > 8)
			fail(IMAGE_BAD);
		return 0;
	}
	chunk_left--;
	return byte();
}

static uint32_t peek(int n)
{
	for (; held < n; held += 8)
		hold |= (uint32_t)data_byte() << held;
	return hold & ((1u << n) - 1);
}

static uint32_t take(int n)
{
	uint32_t v = peek(n);
	hold >>= n;
	held -= n;
	return v;
}

static void end_rows(void)
{
	while (!finished && out_pos - row_at >= row_len && result == IMAGE_OK) {
		uint32_t at = row_at;
		row_at += row_len; /* end_row 可能换下一遍，行长会变 */
		end_row(at);
	}
}

static void build(struct huffman *h, const uint8_t *lengths, int n)
{
	uint16_t at[16] = {0};
	uint32_t code   = 0;
	int      left   = 1;

	memset(h, 0, sizeof(*h));
	for (int i = 0; i < n; i++)
		h->count[lengths[i]]++;
	h->count[0] = 0;
	for (int len = 1; len < 16; len++) {
		left = 2 * left - h->count[len];
		if (left < 0) { /* 码的个数超出可能 */
			fail(IMAGE_BAD);
			return;
		}
		if (len < 15)
			at[len + 1] = at[len] + h->count[len];
	}
	for (int i = 0; i < n; i++)
		if (lengths[i])
			h->symbol[at[lengths[i]]++] = i;
	for (int len = 1, i = 0; len <= FAST; len++, code <<= 1)
		for (int k = 0; k < h->count[len]; k++, code++, i++) {
			uint32_t reversed = 0; /* 码从高位起存放，读数时先得到低位 */
			for (int b = 0; b < len; b++)
				reversed |= (code >> b & 1) << (len - 1 - b);
			for (; reversed < 1 << FAST; reversed += 1 << len)
				h->fast[reversed] = h->symbol[i] << 4 | len;
		}
}

/* 解出 v 低位上的一个符号。返回 符号 << 4 | 码长，没有这样的码返回 0 */
static inline int lookup(const struct huffman *h, uint32_t v)
{
	int fast = h->fast[v & ((1 << FAST) - 1)], code = 0, first = 0, index = 0;

	if (fast)
		return fast;
	for (int len = 1; len < 16; len++, v >>= 1) {
		code = code << 1 | (v & 1);
		first <<= 1;
		if (code - first < h->count[len])
			return h->symbol[index + code - first] << 4 | len;
		index += h->count[len];
		first += h->count[len];
	}
	return 0;
}

static int symbol(const struct huffman *h)
{
	int s = lookup(h, peek(15));

	if (!s)
		fail(IMAGE_BAD);
	take(s & 15);
	return s >> 4;
}

/* 长度和距离的编码：基数，后面再加几位 */
static const uint16_t length_base[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                         31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t  length_bits[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
#define DISTANCE_BITS(d) ((d) < 4 ? 0 : (d) / 2 - 1)
#define DISTANCE_BASE(d) ((d) < 4 ? (d) + 1 : ((2 + ((d) & 1)) << ((d) / 2 - 1)) + 1)

/* 解一个符号，遇到重复的片段就复制。块结束返回 false */
static bool code(const struct huffman *literal, const struct huffman *distance)
{
	int s = symbol(literal), len, d;

	if (s < 256) {
		OUT(out_pos++) = s;
		return result == IMAGE_OK;
	}
	if (s == 256)
		return false;
	if ((s -= 257) >= 29) {
		fail(IMAGE_BAD);
		return false;
	}
	len = length_base[s] + take(length_bits[s]);
	d   = symbol(distance);
	if (d < 30)
		d = DISTANCE_BASE(d) + take(DISTANCE_BITS(d));
	else
		fail(IMAGE_BAD);
	if ((uint32_t)d > out_pos)
		fail(IMAGE_BAD);
	if (result != IMAGE_OK)
		return false;
	for (; len--; out_pos++)
		OUT(out_pos) = OUT(out_pos - d);
	return true;
}

/* 与 code 相同，但一直解到够一行；输入快用完，或遇到块结束、错误时停下，留给 code */
static void fast_codes(const struct huffman *literal, const struct huffman *distance)
{
	uint32_t       h = hold, pos = out_pos, stop = row_at + row_len;
	int            n = held;
	const uint8_t *p = in, *end = in_end;
	uint32_t      *to = (uint32_t *)&OUT(pos & ~3u), part = *to & ((1u << pos % 4 * 8) - 1);

#define FILL                        \
	for (; n <= 24; n += 8)     \
		h |= (uint32_t)*p++ << n;
#define DROP(k) h >>= (k), n -= (k)
#define PUT(c)                                      \
	part |= (uint32_t)(c) << pos % 4 * 8;       \
	if (++pos % 4 == 0) {                       \
		*to  = part;                        \
		to   = (uint32_t *)&OUT(pos);       \
		part = 0;                           \
	}
	if ((uint32_t)(end - p) > chunk_left)
		end = p + chunk_left;
	while (end - p >= 12 && (int32_t)(stop - pos) > 0) {
		FILL
		int s = lookup(literal, h), v = s >> 4;
		if (s && v < 256) {
			DROP(s & 15);
			PUT(v)
			continue;
		}
		if (v < 257 || v >= 257 + 29)
			break;
		uint32_t       h0 = h; /* 后面不对时退回到这里 */
		int            n0 = n;
		const uint8_t *p0 = p;
		DROP(s & 15);
		int len = length_base[v - 257] + (h & ((1 << length_bits[v - 257]) - 1));
		DROP(length_bits[v - 257]);
		FILL
		int d = lookup(distance, h);
		DROP(d & 15);
		FILL
		uint32_t back = d >> 4 < 30 ? DISTANCE_BASE(d >> 4) + (h & ((1 << DISTANCE_BITS(d >> 4)) - 1)) : 0;
		if (!d || !back || back > pos) {
			h = h0, n = n0, p = p0;
			break;
		}
		DROP(DISTANCE_BITS(d >> 4));
		while (len--) {
			if (back < 4)
				*to = part;
			int c = OUT(pos - back);
			PUT(c)
		}
	}
	if (pos % 4)
		*to = part;
	chunk_left -= p - in;
	in      = p;
	hold    = h;
	held    = n;
	out_pos = pos;
}

static void inflate(void)
{
	static struct huffman literal, distance;
	static const uint8_t  order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
	uint8_t               lengths[320];
	bool                  last = false;

	if ((take(8) & 15) != 8 || take(8) & 32) /* zlib 头 */
		fail(IMAGE_BAD);
	while (!last && !finished && result == IMAGE_OK) {
		int n, n_literal = 288, n_distance = 30;

		last = take(1);
		switch (take(2)) {
		case 0: /* 没有压缩 */
			take(held % 8);
			n = take(16);
			if ((take(16) ^ n) != 0xFFFF)
				fail(IMAGE_BAD);
			while (n-- && result == IMAGE_OK) {
				OUT(out_pos++) = take(8);
				end_rows();
			}
			continue;
		case 1: /* 固定的码 */
			for (int i = 0; i < 288; i++)
				lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
			memset(lengths + 288, 5, 30);
			break;
		case 2:
			n_literal  = 257 + take(5);
			n_distance = 1 + take(5);
			n          = 4 + take(4);
			memset(lengths, 0, 19);
			for (int i = 0; i < n; i++)
				lengths[order[i]] = take(3);
			build(&literal, lengths, 19);
			for (int i = 0; i < n_literal + n_distance && result == IMAGE_OK;) {
				int s = symbol(&literal), repeat = 1, value = s;

				if (s >= 16) {
					value  = s == 16 && i ? lengths[i - 1] : 0;
					repeat = s == 16 ? 3 + take(2) : s == 17 ? 3 + take(3) : 11 + take(7);
				}
				if (s > 18 || (s == 16 && !i) || i + repeat > n_literal + n_distance) {
					fail(IMAGE_BAD);
					return;
				}
				while (repeat--)
					lengths[i++] = value;
			}
			break;
		default: fail(IMAGE_BAD); return;
		}
		if (n_literal > 288)
			fail(IMAGE_BAD);
		if (result != IMAGE_OK)
			return;
		build(&literal, lengths, n_literal);
		build(&distance, lengths + n_literal, n_distance);
		do {
			fast_codes(&literal, &distance);
			end_rows();
		} while (!finished && code(&literal, &distance));
		end_rows();
	}
}

/* ---------------------------------------------------------------- 文件 */

static bool read_header(void)
{
	static const uint8_t n_channels[7] = {1, 0, 3, 1, 2, 0, 4}, magic[7] = {'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};

	for (int i = 0; i < 7; i++) /* 第一个字节 image_show 已看过 */
		if (byte() != magic[i])
			return false;
	if (word() != 13 || word() != 0x49484452) /* IHDR */
		return false;
	width      = word();
	height     = word();
	depth      = byte();
	color      = byte();
	channels   = color < 7 ? n_channels[color] : 0;
	bits       = channels * depth;
	if (byte() || byte())
		return false;
	interlaced = byte();
	word();
	return width && width <= WIDTH_MAX && height && height <= 0xFFFFFF / LCD_H && channels &&
	       (depth == 8 || (depth == 16 && color != 3) ||
	        ((depth == 1 || depth == 2 || depth == 4) && (color == 0 || color == 3)));
}

/* 读到第一个 IDAT 为止，途中记下调色板和它的透明度 */
static void read_chunks(void)
{
	memset(palette, 0xFF, sizeof(palette));
	while (result == IMAGE_OK) {
		uint32_t len = word(), type = word();

		if (type == 0x49444154) { /* IDAT */
			chunk_left = len;
			return;
		}
		if (type == 0x49454E44) /* IEND */
			fail(IMAGE_BAD);
		for (uint32_t i = 0; i < len && result == IMAGE_OK; i++) {
			uint8_t c = byte();
			if (type == 0x504C5445 && i < 768) /* PLTE */
				palette[i / 3][i % 3] = c;
			else if (type == 0x74524E53 && color == 3 && i < 256) /* tRNS */
				palette[i][3] = c;
		}
		word();
	}
}

void png_decode(void)
{
	if (!read_header())
		fail(IMAGE_BAD);
	read_chunks();
	if (result != IMAGE_OK)
		return;

	start_image(color & 2 ? COLOR : MONO, 1);
	pass     = interlaced ? 0 : 7;
	finished = false;
	start_pass();
	out_pos = row_at = hold = held = extra = 0;
	inflate();
	if (!finished)
		fail(IMAGE_BAD);
}
