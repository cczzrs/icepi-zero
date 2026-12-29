/* PNG 解码（RFC 2083） */
#include "decode.h"

#include <string.h>

#include "hal.h"
#include "ui.h"

#define WIDTH_MAX 16384

/* 一次读写字节数组里的两个、四个字节 */
typedef uint16_t __attribute__((may_alias)) half_t;
typedef uint32_t __attribute__((may_alias)) word_t;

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
static bool    packed; /* 8 位彩色：每像素在 row 里占一个字，低位起是红、绿、蓝、透明度（如有） */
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

/* row 里的 n 个像素，第一个在图像的 (x, y)，横向间隔 step。透明的部分叠在黑底上 */
static void add_row(const uint32_t *pixels, uint32_t n, uint32_t x, uint32_t y, int step)
{
	const uint8_t *row = (const uint8_t *)pixels;
	struct sum    *to  = sum_at(0, y * out_h / height);
	uint32_t       i = 0, ox = x * out_w / width;

	if (!interlaced)
		rows_ready(y);
	while (i < n) { /* 落在屏上同一点的像素先在寄存器里加好 */
		uint32_t r = 0, g = 0, b = 0, end = i;

		while (x >= col[ox + 1])
			ox++;
		if (step == 1)
			end += col[ox + 1] - x, x = col[ox + 1], end = end < n ? end : n;
		else
			for (; end < n && x < col[ox + 1]; end++)
				x += step;
		if (color == 0 && depth == 8) /* 最常见的灰度图 */
			while (i < end)
				r += row[i++];
		for (; packed && i < end; i++) {
			uint32_t v = pixels[i], k;

			if (color & 4 && !(k = v >> 24))
				continue;
			if (!(color & 4) || k == 255) {
				r += v & 0xFF, g += v >> 8 & 0xFF, b += v >> 16 & 0xFF;
			} else {
				r += (v & 0xFF) * k / 255;
				g += (v >> 8 & 0xFF) * k / 255;
				b += (v >> 16 & 0xFF) * k / 255;
			}
		}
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

/* ---------------------------------------------------------------- 码表，见后面的解压 */

#define FAST 9 /* 不超过这么长的码直接查表 */

/* 码表的一项：值 << 16 | 后面再加几位 << 8 | 类别 | 码长。0 表示没有这样的码 */
#define LITERAL 0x10 /* 值就是一个字节；没有类别的，值是长度或距离 */
#define END     0x20

struct huffman {
	uint32_t fast[1 << FAST];        /* 0 表示码更长 */
	uint16_t count[16], symbol[288]; /* 各码长的个数；按码排好的符号 */
	bool     distance;
};

/* 片上内存里先放两张码表，剩下的放行 */
#define FAST_ROWS (2 * sizeof(struct huffman))

/* ---------------------------------------------------------------- 行：去掉每行的预测 */

/* 隔行图像分 7 遍，各遍的起点和间隔；不隔行的用最后一项 */
static const uint8_t passes[8][4] = {
	{0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4}, {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}, {0, 0, 1, 1},
};
/* 一行分成几段，解压出一段就处理一段，那时它还在缓存里。
 * PART 是一段在解压后的字节数，各种像素大小都能整除它 */
#define PART      1536
#define PART_SIZE (PART / 3 * 4) /* 8 位彩色每像素占一个字，最多变成这么长 */
static uint32_t rows[WIDTH_MAX * 2];             /* 还原好的一行，下一行直接写在它上面；前几段放在片上内存 */
static uint32_t left[2], corner[2];              /* 下一段左边、左上的像素 */
static uint32_t row_len, pass_w, pass_h, pass_y; /* row_len 是解压出的一行的字节数，不含开头的预测方式 */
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
	row_len = (pass_w * bits + 7) / 8;
	pass_y  = 0;
	memset(hal_fast() + FAST_ROWS, 0, HAL_FAST_SIZE - FAST_ROWS);
	memset(rows, 0, packed ? pass_w * 4 : row_len);
}

/* PNG 规定：a、b、c 中取离 a + b - c 最近的，一样近时 a 先于 b 先于 c。
 * 由此推出 c 不在 a、b 之间时取离 c 远的那个，不用算距离 */
static inline int paeth(int a, int b, int c)
{
	int to_a, to_b; /* a + b - c 到 a、b 的距离 */

	if (a <= b) {
		if (c <= a)
			return b;
		if (c >= b)
			return a;
		to_a = b - c, to_b = c - a;
	} else {
		if (c <= b)
			return a;
		if (c >= a)
			return b;
		to_a = c - b, to_b = a - c;
	}
	return 2 * to_a <= to_b ? a : 2 * to_b <= to_a ? b : c;
}

/* 四个字节各自相加，不进位到旁边 */
static inline uint32_t add4(uint32_t x, uint32_t y)
{
	return ((x & 0x7F7F7F7F) + (y & 0x7F7F7F7F)) ^ ((x ^ y) & 0x80808080);
}

static inline uint32_t paeth4(uint32_t a, uint32_t b, uint32_t c, bool alpha)
{
	if (b == c) /* 平坦的地方大多如此 */
		return a;
	if (a == c)
		return b;
#define AT(mask) paeth(a & (mask), b & (mask), c & (mask))
	return AT(0xFF) | AT(0xFF00) | AT(0xFF0000) | (alpha ? (uint32_t)paeth(a >> 24, b >> 24, c >> 24) << 24 : 0);
#undef AT
}

/* a、b、c 是左边、上面、左上的值。每种预测方式一个循环，NEXT 取出这一点的差值 d */
#define EACH_TYPE                                      \
	switch (type) {                                \
	case 1: EACH(a)                                \
	case 2: EACH(b)                                \
	case 3: EACH(AVERAGE)                          \
	case 4: EACH(PAETH)                            \
	default: EACH(0)                               \
	}

static void restore_pixels(int type, const uint8_t *p, uint32_t *to, uint32_t n, bool alpha)
{
	uint32_t *end = to + n, a = left[0], c = corner[0];

	corner[0] = end[-1];
#define AVERAGE ((a & b) + ((a ^ b) >> 1 & 0x7F7F7F7F))
#define PAETH paeth4(a, b, c, alpha)
#define EACH(guess)                       \
	for (; to < end; to++) {          \
		uint32_t b = *to, d;      \
		NEXT                      \
		*to = a = add4(d, guess); \
		c       = b;              \
	}                                 \
	break;
	if (alpha) { /* 从对齐的字里拼出来 */
		const word_t *w = (const word_t *)((uintptr_t)p & ~3);
		int           s = (uintptr_t)p % 4 * 8;
		uint32_t      v = *w++;
#define NEXT d = v >> s, v = *w++, d |= v << 1 << (31 - s);
		EACH_TYPE
#undef NEXT
	} else {
#define NEXT d = p[0] | p[1] << 8 | p[2] << 16, p += 3;
		EACH_TYPE
#undef NEXT
	}
#undef AVERAGE
#undef PAETH
#undef EACH
	(void)c;
	left[0] = a;
}

static void restore_bytes(int type, const uint8_t *p, uint8_t *to, uint32_t n)
{
	uint32_t bpp = bits < 8 ? 1 : bits / 8;

	for (uint32_t k = 0; k < bpp; k++) { /* 每种颜色一趟，左边、左上的值留在寄存器里 */
		uint8_t *l = (uint8_t *)left + k, *u = (uint8_t *)corner + k;
		int      a = *l, c = *u;

		*u = to[n - bpp + k];
#define AVERAGE ((a + b) / 2)
#define PAETH paeth(a, b, c)
#define EACH(guess)                                  \
	for (uint32_t i = k; i < n; i += bpp) {      \
		int b = to[i];                       \
		to[i] = a = (p[i] + (guess)) & 0xFF; \
		c         = b;                       \
	}                                            \
	break;
		EACH_TYPE
		(void)c;
		*l = a;
	}
}

/* 处理一行里从 at 字节起的一段，data 是解压出的这一行 */
static void end_part(const uint8_t *data, uint32_t at)
{
	const uint8_t *p     = passes[pass];
	uint32_t       first = at * 8 / bits, n = pass_w - first, put = packed ? first * 4 : at;
	uint32_t      *row   = put + PART_SIZE <= HAL_FAST_SIZE - FAST_ROWS ? (uint32_t *)(hal_fast() + FAST_ROWS) : rows;

	if (n > PART * 8 / bits)
		n = PART * 8 / bits;
	row += put / 4;
	if (*data > 4)
		fail(IMAGE_BAD);
	if (!at) {
		memset(left, 0, sizeof(left));
		memset(corner, 0, sizeof(corner));
	}
	if (packed)
		restore_pixels(*data, data + 1 + at, row, n, color & 4);
	else
		restore_bytes(*data, data + 1 + at, (uint8_t *)row, (n * bits + 7) / 8);
	add_row(row, n, p[0] + first * p[2], p[1] + pass_y * p[3], p[2]);
	if (at + PART < row_len)
		return;
	if (ui_event() == EV_BACK)
		fail(IMAGE_CANCELLED);
	if (++pass_y == pass_h) {
		pass++;
		start_pass();
	}
}

/* ---------------------------------------------------------------- 解压：zlib、DEFLATE（RFC 1950、1951） */

/* 解压出的内容，写到末尾时把还要用的移到开头：没处理的行，和能往回引用的 32 KB */
#define OUT_SIZE (1 << 20)
static uint8_t out[OUT_SIZE] __attribute__((aligned(4)));

static uint32_t chunk_left, hold;
static uint32_t out_pos, row_at, part_at; /* out 里解压到哪里；没处理完的行从哪里起，处理到它的第几个字节 */
static int      held, extra;              /* extra：数据块用完后又多要的字节数 */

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

/* 解压到 out 的哪里就够处理下一段 */
static uint32_t part_end(void)
{
	return row_at + 1 + (row_len - part_at < PART ? row_len : part_at + PART);
}

static void end_parts(void)
{
	while (!finished && out_pos >= part_end() && result == IMAGE_OK) {
		const uint8_t *p  = out + row_at;
		uint32_t       at = part_at;

		part_at += PART;
		if (part_at >= row_len) {
			row_at += 1 + row_len; /* end_part 可能换下一遍，行长会变 */
			part_at = 0;
		}
		end_part(p, at);
	}
	if (row_at + row_len + 300 > OUT_SIZE) { /* 300：最后一次复制会多出 258 字节 */
		uint32_t from = row_at + 32768 < out_pos ? row_at : out_pos - 32768;
		from &= ~3;
		memmove(out, out + from, out_pos - from);
		row_at -= from;
		out_pos -= from;
	}
}

/* 长度和距离的编码：基数，后面再加几位 */
static const uint16_t length_base[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                         31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t  length_bits[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};

static uint32_t entry(const struct huffman *h, int s, int len)
{
	if (h->distance) {
		if (s < 4)
			return (s + 1) << 16 | len;
		return s < 30 ? (((2 + (s & 1)) << (s / 2 - 1)) + 1) << 16 | (s / 2 - 1) << 8 | len : 0;
	}
	if (s < 256)
		return s << 16 | LITERAL | len;
	if (s == 256)
		return END | len;
	return s < 257 + 29 ? length_base[s - 257] << 16 | length_bits[s - 257] << 8 | len : 0;
}

static void build(struct huffman *h, const uint8_t *lengths, int n, bool distance)
{
	uint16_t at[16] = {0};
	uint32_t code   = 0;
	int      left   = 1;

	memset(h, 0, sizeof(*h));
	h->distance = distance;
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
				h->fast[reversed] = entry(h, h->symbol[i], len);
		}
}

/* v 低位上的码在表里的那一项 */
static uint32_t long_code(const struct huffman *h, uint32_t v)
{
	int code = 0, first = 0, index = 0;

	for (int len = 1; len < 16; len++, v >>= 1) {
		code = code << 1 | (v & 1);
		first <<= 1;
		if (code - first < h->count[len])
			return entry(h, h->symbol[index + code - first], len);
		index += h->count[len];
		first += h->count[len];
	}
	return 0;
}

static inline uint32_t lookup(const struct huffman *h, uint32_t v)
{
	uint32_t e = h->fast[v & ((1 << FAST) - 1)];
	return e ? e : long_code(h, v);
}

static uint32_t symbol(const struct huffman *h)
{
	uint32_t e = lookup(h, peek(15));

	if (!e)
		fail(IMAGE_BAD);
	take(e & 15);
	return e;
}

/* 把 back 字节之前的 len 字节复制到 to */
static inline uint8_t *copy(uint8_t *to, uint32_t back, uint32_t len)
{
	const uint8_t *from = to - back;
	uint8_t       *end  = to + len;

	if (back % 4 && len >= 8 + 3 * back) /* 短的片段不断重复：先写出四遍，往后的距离就是 4 的倍数 */
		for (back *= 4; to < from + back; to++)
			*to = *(to - back / 4);
	if (end - to >= 8 && (back % 4 == 0 || back >= 8)) {
		while ((uintptr_t)to % 4)
			*to++ = *from++;
		if (back % 4 == 0)
			for (; end - to >= 4; to += 4, from += 4)
				*(word_t *)to = *(const word_t *)from;
		else { /* 从对齐的字里拼出来 */
			int           s = (uintptr_t)from % 4 * 8;
			const word_t *w = (const word_t *)(from - s / 8);
			for (uint32_t v = *w++, next; end - to >= 4; to += 4, from += 4, v = next) {
				next          = *w++;
				*(word_t *)to = v >> s | next << (32 - s);
			}
		}
	}
	while (to < end)
		*to++ = *from++;
	return to;
}

/* 解一个符号，遇到重复的片段就复制。块结束返回 false */
static bool code(const struct huffman *literal, const struct huffman *distance)
{
	uint32_t e = symbol(literal), len, back;

	if (e & LITERAL) {
		out[out_pos++] = e >> 16;
		return result == IMAGE_OK;
	}
	if (!e || e & END)
		return false;
	len  = (e >> 16) + take(e >> 8 & 15);
	e    = symbol(distance);
	back = (e >> 16) + take(e >> 8 & 15);
	if (back > out_pos)
		fail(IMAGE_BAD);
	if (result != IMAGE_OK)
		return false;
	copy(out + out_pos, back, len);
	out_pos += len;
	return true;
}

/* 与 code 相同，但一直解到够一段；输入快用完，或遇到块结束、错误时停下，留给 code */
static void fast_codes(const struct huffman *literal, const struct huffman *distance)
{
	uint32_t       h = hold, e;
	int            n = held;
	const uint8_t *p = in, *end = in_end, *stop = out + part_end();
	uint8_t       *to = out + out_pos;

/* 一次取两个字节，之后至少有 16 位 */
#define FILL                                                       \
	if (n < 16) {                                              \
		h |= (uint32_t)*(const half_t *)p << n;            \
		p += 2;                                            \
		n += 16;                                           \
	}
#define DROP(k) h >>= (k), n -= (k)
	if ((uint32_t)(end - p) > chunk_left)
		end = p + chunk_left;
	if ((uintptr_t)p % 2) {
		if (n > 24 || p == end)
			return;
		h |= (uint32_t)*p++ << n;
		n += 8;
	}
	while (end - p >= 8 && to < stop) {
		FILL
		e = lookup(literal, h);
		if (e & LITERAL) {
			DROP(e & 15);
			*to++ = e >> 16;
			continue;
		}
		if (!e || e & END)
			break;
		DROP(e & 15);
		FILL
		uint32_t len = (e >> 16) + (h & ((1 << (e >> 8 & 15)) - 1));
		DROP(e >> 8 & 15);
		FILL
		e = lookup(distance, h);
		DROP(e & 15);
		FILL
		uint32_t back = (e >> 16) + (h & ((1 << (e >> 8 & 15)) - 1));
		DROP(e >> 8 & 15);
		if (!e || back > (uint32_t)(to - out)) {
			fail(IMAGE_BAD);
			break;
		}
		to = copy(to, back, len);
	}
	chunk_left -= p - in;
	in      = p;
	hold    = h;
	held    = n;
	out_pos = to - out;
}

static void inflate(void)
{
	struct huffman *literal = (struct huffman *)hal_fast(), *distance = literal + 1;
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
				out[out_pos++] = take(8);
				end_parts();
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
			build(literal, lengths, 19, false);
			for (int i = 0; i < n_literal + n_distance && result == IMAGE_OK;) {
				int s = symbol(literal) >> 16, repeat = 1, value = s;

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
		build(literal, lengths, n_literal, false);
		build(distance, lengths + n_literal, n_distance, true);
		do {
			fast_codes(literal, distance);
			end_parts();
		} while (!finished && code(literal, distance));
		end_parts();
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
	packed   = depth == 8 && color & 2 && color != 3;
	pass     = interlaced ? 0 : 7;
	finished = false;
	start_pass();
	out_pos = row_at = part_at = hold = held = extra = 0;
	inflate();
	if (!finished)
		fail(IMAGE_BAD);
}
