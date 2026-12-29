/* JPEG 解码（ITU-T T.81）：8 位，哈夫曼编码，基线式和渐进式，灰度和三种颜色。
 * 大图直接解成 1/2、1/4 或 1/8：每个 8×8 的块只用左上角的 4×4、2×2 或 1 个系数 */
#include "decode.h"

#include <string.h>

#include "hal.h"
#include "ui.h"

static uint32_t half(void)
{
	uint32_t v = byte() << 8;
	return v | byte();
}

/* ---------------------------------------------------------------- 图像的组成 */

struct component {
	int      id, h, v;           /* 横向、纵向的采样数 */
	int      fx, fy;             /* 一个样本占图像的几列、几行 */
	int      quant, dc, ac;      /* 用第几张表 */
	uint32_t blocks_w, blocks_h; /* 单独扫描时的块数 */
	uint32_t stride;             /* 存系数时每行的块数 */
	int16_t *store;              /* 渐进式：全部系数，按之字形顺序 */
	uint8_t *row;                /* 正在解的一行单元的样本，每行 stride * size 个 */
	bool     seen;               /* 直流系数（基线式是全部系数）有了 */
};
static struct component comps[3], *scan[3];
static int              n_comps, n_scan, h_max, v_max;
static uint32_t         full_w, full_h, mcus_w, mcus_h; /* 原图大小；一起扫描时的单元数 */
static bool             progressive;
static int              size;        /* 每块解成 size × size：8、4、2 或 1 */
static int              adobe;       /* Adobe 标记里的颜色变换，没有时为 -1 */
static int              orientation;
static uint32_t         restart;     /* 每隔几个单元重新开始，0 表示不 */
static uint16_t         quant[4][64]; /* 之字形顺序 */

/* 函数调用时把寄存器存进 SDRAM 很慢，所以逐个系数用的都展开，下面的解码函数一次解一行 */
#define INLINE static inline __attribute__((always_inline))

static const uint8_t zigzag[64] = {
	0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
	41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
	30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* ---------------------------------------------------------------- 一块：反变换 */

#define QUICK 8 /* 不超过这么长的码直接查表 */

struct huffman {
	uint16_t quick[1 << QUICK]; /* 符号 << 5 | 码长，0 表示码更长 */
	uint16_t count[17];
	uint8_t  symbol[256];
};

/* 逐块用到的都放在片上内存：写起来快，也不会把 4 KB 的数据缓存挤满 */
struct fast {
	struct huffman tables[2][4]; /* 直流、交流 */
	int            pred[3];      /* 各颜色上一块的直流系数 */
	int32_t        basis[8][8];  /* [位置][频率]，放大 4096 倍 */
	int32_t        part[8][8];   /* [行][横向频率]：已在纵向上变换过 */
	uint32_t       used;         /* part 的哪几列不为 0 */
};
_Static_assert(sizeof(struct fast) <= HAL_FAST_SIZE, "片上内存不够");
static struct fast *fast;

static void make_basis(void)
{
	/* 2048 × cos(k π / 16) */
	static const int16_t cosine[9] = {2048, 2009, 1892, 1703, 1448, 1138, 784, 400, 0};

	for (int x = 0; x < size; x++)
		for (int u = 0; u < size; u++) {
			int k = (2 * x + 1) * u * (8 / size) % 32;
			k     = k > 16 ? 32 - k : k;
			fast->basis[x][u] = !u ? 1448 : k > 8 ? -cosine[16 - k] : cosine[k];
		}
}

/* 加入第 k 个系数（之字形顺序），v 已乘过量化表。损坏的文件会溢出，所以用无符号数算 */
INLINE void add_coefficient(int k, uint32_t v, int n)
{
	int            at = zigzag[k], x = at & 7, y = at >> 3;
	int32_t       *to = &fast->part[0][x];
	const int32_t *b  = &fast->basis[0][y];

	if (x >= n || y >= n)
		return;
	if (fast->used >> x & 1) {
		for (; n--; to += 8, b += 8)
			*to += v * *b;
	} else {
		fast->used |= 1u << x;
		for (; n--; to += 8, b += 8)
			*to = v * *b;
	}
}

INLINE void put_row(uint8_t *to, uint32_t left, uint32_t right)
{
	if (size == 1) {
		*to = left;
	} else if (size == 2) {
		*(uint16_t *)to = left;
	} else {
		*(uint32_t *)to = left;
		if (size == 8)
			((uint32_t *)to)[1] = right;
	}
}

INLINE uint32_t limit(int32_t v)
{
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

/* 其他系数都加好了，dc 是直流系数：算出样本，写到 to */
static void end_block(uint8_t *to, uint32_t stride, uint32_t dc)
{
	struct fast *f = fast;
	int          n = size, columns;

	if (!f->used) { /* 整块一样 */
		uint32_t v = limit(((int32_t)dc + 1028) >> 3) * 0x01010101;
		for (; n--; to += stride)
			put_row(to, v, v);
		return;
	}
	add_coefficient(0, dc, n);
	for (columns = n; !(f->used >> (columns - 1) & 1);)
		columns--;
	for (int y = 0; y < n; y++, to += stride) {
		int32_t *part   = f->part[y];
		uint32_t out[2] = {0, 0};

		for (int u = 0; u < columns; u++)
			part[u] = f->used >> u & 1 ? (int32_t)((uint32_t)part[u] + 32) >> 6 : 0;
		for (int x = 0; x < n; x++) {
			uint32_t v = (128 << 18) + (1 << 17);
			for (int u = 0; u < columns; u++)
				v += (uint32_t)part[u] * f->basis[x][u];
			out[x / 4] |= limit((int32_t)v >> 18) << x % 4 * 8;
		}
		put_row(to, out[0], out[1]);
	}
	f->used = 0;
}

/* ---------------------------------------------------------------- 一行单元的样本：累加到屏上 */

/* 从第 by 行块起的 n 行块，样本在 c->row 里 */
static void add_rows(const struct component *c, uint32_t by, int n)
{
	int            shift = c->fx == 4 ? 2 : c->fx - 1; /* 除以 fx；fx 是 3 时另算 */
	const uint8_t *p     = c->row;

	for (uint32_t y = by * size * c->fy; n > 0 && y < height; y++) {
		uint32_t *to = &sum_at(0, y * out_h / height)->v[c - comps], x = 0;

		for (int ox = 0; ox < out_w; ox++, to += step_x * 3) {
			uint32_t end = col[ox + 1], sum = 0;

			if (c->fx == 3)
				for (; x < end; x++)
					sum += p[x / 3];
			else
				for (; x < end; x++)
					sum += p[x >> shift];
			*to += sum;
		}
		if ((y + 1) % c->fy == 0) {
			p += c->stride * size;
			n -= (y + 1) % (c->fy * size) == 0;
		}
	}
}

/* ---------------------------------------------------------------- 读码 */

static uint32_t hold;          /* 最低的 held 位还没用 */
static int      held;
static int      marker, extra; /* 读到的标记；此后又多要的字节数 */
static uint32_t eob_run;       /* 渐进式：后面还有几块没有新系数 */

/* 压缩数据的下一个字节：FF 后面跟着 00，否则是标记 */
static uint32_t data_byte(void)
{
	uint32_t c;

	if (marker) {
		if (++extra > 8) /* 正常时只会因为预读多要几个 */
			fail(IMAGE_BAD);
		return 0;
	}
	if ((c = byte()) != 0xFF)
		return c;
	do
		c = byte();
	while (c == 0xFF);
	if (!c)
		return 0xFF;
	marker = c;
	return 0;
}

/* 解码函数把读码的状态放在局部变量 bits、n、p 里，开始时取出，结束时存回 */
#define BEGIN uint32_t bits = hold; int n = held; const uint8_t *p = in;
#define END   hold = bits, held = n, in = p;
#define NEED(k)                                     \
	while (n < (k)) {                           \
		uint32_t c_;                        \
		if (!marker && p < in_end && *p != 0xFF) { \
			c_ = *p++;                  \
		} else {                            \
			in = p;                     \
			c_ = data_byte();           \
			p  = in;                    \
		}                                   \
		bits = bits << 8 | c_;              \
		n += 8;                             \
	}
#define TAKE(k) (n -= (k), bits >> n & ((1u << (k)) - 1))
/* 取出一个符号放到 s */
#define SYMBOL(table)                                                 \
	NEED(16)                                                      \
	s = lookup(table, bits >> (n - 16) & 0xFFFF);                 \
	n -= s & 31;                                                  \
	s >>= 5;
/* k 位的带符号数：最高位是 0 的为负 */
#define EXTEND(v, k) ((v) < 1 << ((k) - 1) ? (v) - (1 << (k)) + 1 : (v))

/* v 是后面的 16 位。返回 符号 << 5 | 码长 */
INLINE int lookup(const struct huffman *h, uint32_t v)
{
	int e = h->quick[v >> (16 - QUICK)], code = 0, first = 0, index = 0;

	if (e)
		return e;
	for (int len = 1; len <= 16; len++) {
		code = code << 1 | (v >> (16 - len) & 1);
		first <<= 1;
		if (code - first < h->count[len])
			return h->symbol[index + code - first] << 5 | len;
		index += h->count[len];
		first += h->count[len];
	}
	fail(IMAGE_BAD);
	return 16;
}

/* 解出一行里的第 mx 到 end 个单元。基线式：直接算出样本 */
static void baseline_row(uint32_t mx, uint32_t end)
{
	int s, v, side = size;
	BEGIN

	for (; mx < end; mx++)
		for (int i = 0; i < n_scan; i++) {
			const struct component *c = scan[i];
			const struct huffman   *dc = &fast->tables[0][c->dc], *ac = &fast->tables[1][c->ac];
			const uint16_t         *q  = quant[c->quant];
			int                     w = n_scan == 1 ? 1 : c->h, h = n_scan == 1 ? 1 : c->v, pred = fast->pred[c - comps];
			uint32_t                stride = c->stride * size;
			uint8_t                *to     = c->row + mx * w * size;

			for (int b = 0; b < h; b++, to += stride * size)
				for (int a = 0; a < w; a++) {
					SYMBOL(dc)
					s &= 15;
					if (s) {
						NEED(s)
						v = TAKE(s);
						pred += EXTEND(v, s);
					}
					for (int k = 1; k < 64; k++) {
						SYMBOL(ac)
						k += s >> 4;
						if (s & 15) {
							s &= 15;
							NEED(s)
							v = TAKE(s);
							if (k < 64 && side > 1)
								add_coefficient(k, (uint32_t)EXTEND(v, s) * q[k], side);
						} else if (s != 0xF0) { /* 后面都是 0 */
							break;
						}
					}
					end_block(to + a * size, stride, (uint32_t)pred * q[0]);
				}
			fast->pred[c - comps] = pred;
		}
	END
}

/* 渐进式的直流系数。第一遍存下来，没有地方存就算出样本；high 不为 0 时是补上第 low 位 */
static void dc_row(uint32_t my, uint32_t mx, uint32_t end, bool high, int low)
{
	int s, v;
	BEGIN

	for (; mx < end; mx++)
		for (int i = 0; i < n_scan; i++) {
			const struct component *c = scan[i];
			int                     w = n_scan == 1 ? 1 : c->h, h = n_scan == 1 ? 1 : c->v;

			for (int b = 0; b < h; b++)
				for (int a = 0; a < w; a++) {
					uint32_t bx = mx * w + a;
					int16_t *store = c->store ? c->store + ((my * h + b) * c->stride + bx) * 64 : NULL;

					if (high) {
						NEED(1)
						store[0] |= TAKE(1) << low;
						continue;
					}
					SYMBOL(&fast->tables[0][c->dc])
					s &= 15;
					if (s) {
						NEED(s)
						v = TAKE(s);
						fast->pred[c - comps] += EXTEND(v, s);
					}
					v = fast->pred[c - comps] * (1 << low);
					if (store)
						store[0] = v;
					else
						end_block(c->row + (b * c->stride * size + bx) * size, c->stride * size,
						          (uint32_t)v * quant[c->quant][0]);
				}
		}
	END
}

/* 渐进式的交流系数，第一遍：blocks 块的第 first 到 last 个，低 low 位以后再补 */
static void ac_first(int16_t *store, uint32_t blocks, int first, int last, int low)
{
	const struct huffman *table = &fast->tables[1][scan[0]->ac];
	uint32_t              run   = eob_run;
	int                   s, v;
	BEGIN

	for (; blocks--; store += 64) {
		if (run) {
			run--;
			continue;
		}
		for (int k = first; k <= last; k++) {
			SYMBOL(table)
			int r = s >> 4;
			s &= 15;
			if (s) {
				k += r;
				NEED(s)
				v = TAKE(s);
				if (k < 64)
					store[k] = EXTEND(v, s) * (1 << low);
			} else if (r == 15) {
				k += 15;
			} else {
				NEED(r)
				run = (1u << r) - 1 + TAKE(r);
				break;
			}
		}
	}
	eob_run = run;
	END
}

/* 给已经不为 0 的系数补一位 */
#define REFINE(p)                                                       \
	{                                                               \
		int old = *(p);                                         \
		NEED(1)                                                 \
		if (TAKE(1) && !((old < 0 ? -old : old) & bit))         \
			*(p) = old < 0 ? old - bit : old + bit;         \
	}

/* 渐进式的交流系数，后面各遍：补上第 low 位，也会有新的系数 */
static void ac_refine(int16_t *store, uint32_t blocks, int first, int last, int low)
{
	const struct huffman *table = &fast->tables[1][scan[0]->ac];
	uint32_t              run   = eob_run;
	int                   s, bit = 1 << low;
	BEGIN

	for (; blocks--; store += 64) {
		int k = first;

		for (; !run && k <= last; k++) {
			SYMBOL(table)
			int r = s >> 4, v = 0;
			if (s & 15) {
				NEED(1)
				v = TAKE(1) ? bit : -bit;
			} else if (r != 15) {
				NEED(r)
				run = (1u << r) + TAKE(r);
				break;
			}
			for (; k <= last; k++) /* 跳过 r 个 0，停在下一个 0 上 */
				if (store[k])
					REFINE(&store[k])
				else if (!r--)
					break;
			if (v && k <= last)
				store[k] = v;
		}
		if (run) {
			for (; k <= last; k++)
				if (store[k])
					REFINE(&store[k])
			run--;
		}
	}
	eob_run = run;
	END
}

/* ---------------------------------------------------------------- 一次扫描 */

static void reset(void)
{
	held = extra = eob_run = 0;
	memset(fast->pred, 0, sizeof(fast->pred));
}

static int next_marker(void)
{
	int m = marker;

	marker = 0;
	while (!m && result == IMAGE_OK)
		if (byte() == 0xFF)
			do
				m = byte();
			while (m == 0xFF);
	return m;
}

/* k 到 last 是系数的范围；high 不为 0 时是补低位，low 是还差几位 */
static void decode_scan(int k, int last, bool high, int low)
{
	const struct component *c = scan[0];
	bool     single = n_scan == 1, stored = c->store;
	uint32_t w = single ? c->blocks_w : mcus_w, h = single ? c->blocks_h : mcus_h, left = restart;

	if (progressive && !stored && (k || high)) /* 只要直流系数的第一遍 */
		return;
	reset();
	for (uint32_t my = 0; my < h; my++) {
		for (uint32_t mx = 0, end; mx < w; mx = end) {
			if (restart && !left) {
				if ((next_marker() & 0xF8) != 0xD0)
					fail(IMAGE_BAD);
				reset();
				left = restart;
			}
			end = restart && left < w - mx ? mx + left : w;
			left -= end - mx;
			if (!progressive)
				baseline_row(mx, end);
			else if (!k)
				dc_row(my, mx, end, high, low);
			else
				(high ? ac_refine : ac_first)(c->store + (my * c->stride + mx) * 64, end - mx, k, last, low);
			if (result != IMAGE_OK)
				return;
		}
		if (!stored) {
			for (int i = 0; i < n_scan; i++)
				add_rows(scan[i], single ? my : my * scan[i]->v, single ? 1 : scan[i]->v);
			if (n_scan == n_comps)
				rows_ready((my + 1) * size * v_max);
		}
		if (ui_event() == EV_BACK)
			fail(IMAGE_CANCELLED);
	}
	for (int i = 0; i < n_scan; i++)
		scan[i]->seen = true;
}

static bool all_seen(void)
{
	for (int i = 0; i < n_comps; i++)
		if (!comps[i].seen)
			return false;
	return n_comps;
}

/* 渐进式：各遍都读完了，由存下的系数算出图像 */
static void show_stored(void)
{
	uint8_t wanted[64]; /* 用得到的交流系数 */
	int     n = 0;

	for (int k = 1; k < 64; k++)
		if ((zigzag[k] & 7) < size && zigzag[k] >> 3 < size)
			wanted[n++] = k;
	for (uint32_t my = 0; my < mcus_h && result == IMAGE_OK; my++) {
		for (const struct component *c = comps; c < comps + n_comps; c++) {
			const uint16_t *q = quant[c->quant];

			for (int b = 0; b < c->v; b++) {
				const int16_t *store = c->store + (my * c->v + b) * c->stride * 64;
				uint8_t       *to    = c->row + b * size * c->stride * size;

				for (uint32_t bx = 0; bx < c->blocks_w; bx++, store += 64, to += size) {
					for (int i = 0; i < n; i++) {
						int k = wanted[i];
						if (store[k])
							add_coefficient(k, (uint32_t)store[k] * q[k], size);
					}
					end_block(to, c->stride * size, (uint32_t)store[0] * q[0]);
				}
			}
			add_rows(c, my * c->v, c->v);
		}
		rows_ready((my + 1) * size * v_max);
		if (ui_event() == EV_BACK)
			fail(IMAGE_CANCELLED);
	}
}

/* ---------------------------------------------------------------- 文件的各段 */

static uint8_t seg[2048]; /* 一段的内容，不含长度；放不下的部分丢掉 */
static int     seg_len;

static void read_segment(void)
{
	int len = (int)half() - 2;

	seg_len = 0;
	if (len < 0)
		fail(IMAGE_BAD);
	for (int i = 0; i < len && result == IMAGE_OK; i++) {
		uint8_t b = byte();
		if (i < (int)sizeof(seg))
			seg[seg_len++] = b;
	}
}

static void read_quant(void)
{
	for (int at = 0; at < seg_len;) {
		int wide = seg[at] >> 4, id = seg[at] & 15;

		at++;
		if (wide > 1 || id > 3 || at + 64 * (wide + 1) > seg_len) {
			fail(IMAGE_BAD);
			return;
		}
		for (int i = 0; i < 64; i++, at += wide + 1)
			quant[id][i] = wide ? seg[at] << 8 | seg[at + 1] : seg[at];
	}
}

static void read_huffman(void)
{
	for (int at = 0; at < seg_len;) {
		int             kind = seg[at] >> 4, id = seg[at] & 15, n = 0;
		uint32_t        code = 0;
		struct huffman *h;

		if (kind > 1 || id > 3 || at + 17 > seg_len) {
			fail(IMAGE_BAD);
			return;
		}
		h = &fast->tables[kind][id];
		memset(h, 0, sizeof(*h));
		for (int len = 1; len <= 16; len++, code <<= 1) {
			h->count[len] = seg[at + len];
			n += h->count[len];
			code += h->count[len];
			if (code > 1u << len) { /* 码的个数超出可能 */
				fail(IMAGE_BAD);
				return;
			}
		}
		at += 17;
		if (n > 256 || at + n > seg_len) {
			fail(IMAGE_BAD);
			return;
		}
		memcpy(h->symbol, seg + at, n);
		at += n;
		code = 0;
		for (int len = 1, i = 0; len <= QUICK; len++, code <<= 1)
			for (int k = 0; k < h->count[len]; k++, code++, i++)
				for (int j = 0; j < 1 << (QUICK - len); j++)
					h->quick[(code << (QUICK - len)) + j] = h->symbol[i] << 5 | len;
	}
}

static void read_frame(void)
{
	full_h  = seg[1] << 8 | seg[2];
	full_w  = seg[3] << 8 | seg[4];
	if (seg_len < 6 || n_comps || seg[0] != 8 || !full_w || !full_h || (seg[5] != 1 && seg[5] != 3) ||
	    seg_len < 6 + 3 * seg[5]) {
		fail(IMAGE_BAD);
		return;
	}
	n_comps = seg[5];
	h_max = v_max = 1;
	for (int i = 0; i < n_comps; i++) {
		const uint8_t    *p = seg + 6 + 3 * i;
		struct component *c = &comps[i];

		*c = (struct component){.id = p[0], .h = p[1] >> 4, .v = p[1] & 15, .quant = p[2] & 3};
		if (n_comps == 1)
			c->h = c->v = 1;
		if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4)
			fail(IMAGE_BAD);
		h_max = c->h > h_max ? c->h : h_max;
		v_max = c->v > v_max ? c->v : v_max;
	}
	if (result != IMAGE_OK)
		return;
	mcus_w = (full_w + 8 * h_max - 1) / (8 * h_max);
	mcus_h = (full_h + 8 * v_max - 1) / (8 * v_max);
	for (struct component *c = comps; c < comps + n_comps; c++) {
		c->fx       = h_max / c->h;
		c->fy       = v_max / c->v;
		c->blocks_w = (full_w + 8 * c->fx - 1) / (8 * c->fx);
		c->blocks_h = (full_h + 8 * c->fy - 1) / (8 * c->fy);
		c->stride   = mcus_w * c->h;
		if (h_max % c->h || v_max % c->v)
			fail(IMAGE_BAD);
	}
}

/* EXIF 里的方向：手机竖着拍的照片靠它转正 */
static void read_exif(void)
{
	const uint8_t *t   = seg + 6;
	int            len = seg_len - 6, big, at;
#define SHORT(i) (big ? t[i] << 8 | t[(i) + 1] : t[(i) + 1] << 8 | t[i])

	if (len < 8 || memcmp(seg, "Exif\0", 6))
		return;
	big = t[0] == 'M';
	at  = SHORT(big ? 6 : 4); /* 第一个目录；高 16 位不会用到 */
	if (at + 2 > len)
		return;
	for (int n = SHORT(at), i = at + 2; n-- && i + 12 <= len; i += 12)
		if (SHORT(i) == 0x112 && SHORT(i + 8) >= 1 && SHORT(i + 8) <= 8)
			orientation = SHORT(i + 8);
}

/* 选好解成多大，给渐进式的系数分配内存 */
static void prepare(void)
{
	int      w, h;
	uint32_t room;
	int16_t *store = hal_spare(&room);
	uint64_t need  = 0;

	fit(full_w, full_h, orientation > 4, &w, &h);
	for (size = 1; size < 8; size *= 2)
		if ((full_w * size + 7) / 8 >= (uint32_t)w && (full_h * size + 7) / 8 >= (uint32_t)h)
			break;
	for (int i = 0; i < n_comps; i++)
		need += (uint64_t)comps[i].stride * mcus_h * comps[i].v * 64 * sizeof(int16_t);
	if (progressive && size > 1 && need > room)
		size = 1; /* 放不下：只用直流系数，屏上会小一些 */
	if (progressive && size > 1) {
		memset(store, 0, need);
		for (int i = 0; i < n_comps; i++) {
			comps[i].store = store;
			store += comps[i].stride * mcus_h * comps[i].v * 64;
		}
	}
	/* 解成 1/8 时每块只有一行样本，否则宽不到屏的两倍，所以不会超出；仍检查一下 */
	for (int i = 0; i < n_comps; i++) {
		static uint8_t rows[3][40 << 10] __attribute__((aligned(4)));

		comps[i].row = rows[i];
		if ((uint64_t)comps[i].stride * comps[i].v * size * size > sizeof(rows[0]))
			fail(IMAGE_BAD);
	}
	width  = (full_w * size + 7) / 8;
	height = (full_h * size + 7) / 8;
	make_basis();
	start_image(n_comps == 1 ? MONO
	            : adobe == 0 || (adobe < 0 && comps[0].id == 'R' && comps[1].id == 'G' && comps[2].id == 'B') ? COLOR
	                                                                                                          : YCC,
	            orientation);
}

static void read_scan(void)
{
	int            n = seg_len ? seg[0] : 0;
	const uint8_t *p = seg + 1 + 2 * n;

	if (!n_comps || n < 1 || n > n_comps || seg_len < 4 + 2 * n) {
		fail(IMAGE_BAD);
		return;
	}
	n_scan = n;
	for (int i = 0; i < n; i++) {
		struct component *c = comps;

		while (c < comps + n_comps && c->id != seg[1 + 2 * i])
			c++;
		if (c == comps + n_comps || (!progressive && c->seen) || (i && c <= scan[i - 1])) {
			fail(IMAGE_BAD);
			return;
		}
		scan[i] = c;
		c->dc   = seg[2 + 2 * i] >> 4 & 3;
		c->ac   = seg[2 + 2 * i] & 3;
	}
	if (progressive && (p[1] > 63 || p[0] > p[1] || (p[0] ? n > 1 : p[1]) || (p[2] & 15) > 13)) {
		fail(IMAGE_BAD);
		return;
	}
	if (!size)
		prepare();
	if (result == IMAGE_OK)
		decode_scan(p[0], p[1], p[2] >> 4, p[2] & 15);
}

void jpeg_decode(void)
{
	fast    = (struct fast *)hal_fast();
	n_comps = size = marker = restart = 0;
	orientation = 1;
	adobe       = -1;
	memset(fast, 0, sizeof(*fast));
	memset(quant, 0, sizeof(quant));
	if (byte() != 0xD8) /* 第一个字节 image_show 已看过 */
		fail(IMAGE_BAD);
	while (result == IMAGE_OK) {
		int m = next_marker();

		if (m == 0xD9) { /* 结束 */
			if (!all_seen())
				fail(IMAGE_BAD);
			else
				show_stored();
			return;
		}
		if (m == 0x01 || (m >= 0xD0 && m <= 0xD8)) /* 没有内容 */
			continue;
		read_segment();
		if (result != IMAGE_OK)
			return;
		switch (m) {
		case 0xC0:
		case 0xC1:
		case 0xC2:
			progressive = m == 0xC2;
			read_frame();
			break;
		case 0xC4: read_huffman(); break;
		case 0xDB: read_quant(); break;
		case 0xDD: restart = seg[0] << 8 | seg[1]; break;
		case 0xE1: read_exif(); break;
		case 0xEE:
			if (seg_len >= 12 && !memcmp(seg, "Adobe", 5))
				adobe = seg[11];
			break;
		case 0xDA:
			read_scan();
			if (all_seen() && !comps[0].store) /* 已经画完，后面的不用读 */
				return;
			break;
		default:
			if (m >= 0xC3 && m <= 0xCF) /* 无损、算术编码等 */
				fail(IMAGE_BAD);
		}
	}
}
