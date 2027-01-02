#include "esp32.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clock.h"
#include "hal.h"
#include "usbhost.h"

static uint8_t rx[64];
static int     rx_pos, rx_len;

/* 返回一个字节；到 t0 + timeout 还没有，或者断开，返回 -1 */
static int get(uint32_t t0, uint32_t timeout)
{
	while (rx_pos == rx_len) {
		rx_pos = 0;
		rx_len = usb_read(rx);
		if (rx_len < 0) {
			rx_len = 0;
			return -1;
		}
		if (!rx_len && hal_ms() - t0 >= timeout)
			return -1;
	}
	return rx[rx_pos++];
}

static void delay(uint32_t ms)
{
	uint32_t t0 = hal_ms();
	while (hal_ms() - t0 < ms)
		;
}

/* 与 esptool 的 USBJTAGSerialReset、HardReset 相同 */
void esp_reset(bool download)
{
	usb_lines(false, false);
	if (download) {
		delay(100);
		usb_lines(true, false);
		delay(100);
	}
	usb_lines(false, true);
	delay(100);
	usb_lines(false, false);
	rx_pos = rx_len = 0;
}

/* ---------------------------------------------------------------- 下载程序
 * 协议见 https://docs.espressif.com/projects/esptool/en/latest/esp32s3/advanced-topics/serial-protocol.html */

enum {
	FLASH_BEGIN = 0x02, FLASH_DATA = 0x03, SYNC = 0x08, WRITE_REG = 0x09, READ_REG = 0x0A,
	SET_PARAMS = 0x0B, SPI_ATTACH = 0x0D, READ_FLASH = 0x0E, FLASH_MD5 = 0x13,
};

#define BLOCK 1024 /* 每个 FLASH_DATA 的字节数 */

static uint8_t out[2 * (8 + 16 + BLOCK) + 2];
static int     out_len;

static void put(const void *data, int n)
{
	for (const uint8_t *p = data; n--; p++) {
		if (*p == 0xC0 || *p == 0xDB) {
			out[out_len++] = 0xDB;
			out[out_len++] = *p == 0xC0 ? 0xDC : 0xDD;
		} else {
			out[out_len++] = *p;
		}
	}
}

/* 收一帧（两端是 0xC0），返回长度，超时返回 -1；放不下的部分丢掉 */
static int get_frame(uint8_t *buf, int size, uint32_t t0, uint32_t timeout)
{
	int n = -1, c;

	for (;;) {
		if ((c = get(t0, timeout)) < 0)
			return -1;
		if (c == 0xC0) {
			if (n > 0)
				return n;
			n = 0; /* 帧头 */
			continue;
		}
		if (n < 0)
			continue; /* 帧外的字节：启动信息等 */
		if (c == 0xDB) {
			if ((c = get(t0, timeout)) < 0)
				return -1;
			c = c == 0xDC ? 0xC0 : 0xDB;
		}
		if (n < size)
			buf[n++] = c;
	}
}

/* 命令的参数是 words 个 32 位数，后面可以带 data。应答的数据放到 reply，要正好 reply_len 字节 */
static bool command(uint8_t op, const uint32_t *args, int words, const uint8_t *data, int len, uint32_t timeout,
                    uint32_t *value, uint8_t *reply, int reply_len)
{
	uint8_t  frame[8 + 64 + 4], sum = 0xEF;
	uint16_t size = words * 4 + len;
	uint32_t check, t0 = hal_ms();
	int      n;

	for (int i = 0; i < len; i++)
		sum ^= data[i];
	check   = op == FLASH_DATA ? sum : 0;
	out_len = 0;
	out[out_len++] = 0xC0;
	put((uint8_t[]){0, op, size, size >> 8}, 4);
	put(&check, 4);
	put(args, words * 4);
	put(data, len);
	out[out_len++] = 0xC0;
	if (!usb_write(out, out_len, 1000))
		return false;

	while ((n = get_frame(frame, sizeof(frame), t0, timeout)) >= 0) {
		if (n < 12 || frame[0] != 1 || frame[1] != op) /* 同步时会多答几次 */
			continue;
		if (value)
			memcpy(value, frame + 4, 4);
		if (frame[n - 4] || n != 12 + reply_len) /* 末尾 4 字节是状态，0 = 成功 */
			return false;
		if (reply)
			memcpy(reply, frame + 8, reply_len);
		return true;
	}
	return false;
}

static bool simple(uint8_t op, const uint32_t *args, int words, uint32_t timeout)
{
	return command(op, args, words, NULL, 0, timeout, NULL, NULL, 0);
}

static bool write_reg(uint32_t addr, uint32_t value, uint32_t mask)
{
	return simple(WRITE_REG, (uint32_t[]){addr, value, mask, 0}, 4, 1000);
}

static bool read_reg(uint32_t addr, uint32_t *value)
{
	return command(READ_REG, &addr, 1, NULL, 0, 1000, value, NULL, 0);
}

/* 寄存器地址和步骤取自 esptool 4.9 的 targets/esp32s3.py */
#define CHIP_MAGIC_REG 0x40001000
#define CHIP_MAGIC     9
#define RTC_OPTION1    0x6000812C
#define RTC_WDT_CONFIG 0x60008098
#define RTC_WDT_LOCK   0x600080B0
#define RTC_WDT_KEY    0x50D83AA1
#define RTC_SWD_CONFIG 0x600080B4
#define RTC_SWD_LOCK   0x600080B8
#define RTC_SWD_KEY    0x8F1D312A
#define SPI_BASE       0x60002000
#define ALL            0xFFFFFFFF

static bool disable_watchdogs(void)
{
	return write_reg(RTC_WDT_LOCK, RTC_WDT_KEY, ALL) && write_reg(RTC_WDT_CONFIG, 0, ALL) &&
	       write_reg(RTC_WDT_LOCK, 0, ALL) && write_reg(RTC_SWD_LOCK, RTC_SWD_KEY, ALL) &&
	       write_reg(RTC_SWD_CONFIG, 1u << 31, 1u << 31) && write_reg(RTC_SWD_LOCK, 0, ALL);
}

/* 发 Flash 的 9F 命令读型号，由第三个字节得到容量 */
static bool flash_id(uint32_t *id)
{
	uint32_t usr, usr2, busy = 1;

	if (!read_reg(SPI_BASE + 0x18, &usr) || !read_reg(SPI_BASE + 0x20, &usr2) ||
	    !write_reg(SPI_BASE + 0x28, 24 - 1, ALL) ||        /* 收 24 位 */
	    !write_reg(SPI_BASE + 0x18, 1u << 31 | 1 << 28, ALL) || /* 只有命令和接收 */
	    !write_reg(SPI_BASE + 0x20, 7u << 28 | 0x9F, ALL) || !write_reg(SPI_BASE + 0x58, 0, ALL) ||
	    !write_reg(SPI_BASE, 1 << 18, ALL))
		return false;
	for (int i = 0; i < 10 && busy; i++)
		if (!read_reg(SPI_BASE, &busy))
			return false;
		else
			busy &= 1 << 18;
	return !busy && read_reg(SPI_BASE + 0x58, id) && write_reg(SPI_BASE + 0x18, usr, ALL) &&
	       write_reg(SPI_BASE + 0x20, usr2, ALL);
}

static bool sync(void)
{
	static const uint8_t data[36] = {
		0x07, 0x07, 0x12, 0x20, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	};
	for (int i = 0; i < 10; i++)
		if (command(SYNC, NULL, 0, data, sizeof(data), 100, NULL, NULL, 0))
			return true;
	return false;
}

bool rom_connect(uint32_t *flash_size)
{
	uint32_t magic, id;
	bool     ok = false;

	for (int i = 0; i < 3 && !ok; i++) {
		if (usb_open() != USB_ESP32S3)
			continue;
		esp_reset(true);
		delay(50);
		ok = sync();
	}
	if (!ok || !read_reg(CHIP_MAGIC_REG, &magic) || magic != CHIP_MAGIC || !disable_watchdogs() ||
	    !simple(SPI_ATTACH, (uint32_t[]){0, 0}, 2, 3000) || !flash_id(&id))
		return false;
	id >>= 16;
	*flash_size = id >= 0x14 && id <= 0x19 ? 1u << id : 0; /* 1～32 MB */
	return simple(SET_PARAMS, (uint32_t[]){0, *flash_size ? *flash_size : 16 << 20, 65536, 4096, 256, 0xFFFF}, 6,
	              3000);
}

bool rom_erase(uint32_t addr, uint32_t len)
{
	return simple(FLASH_BEGIN, (uint32_t[]){len, (len + BLOCK - 1) / BLOCK, BLOCK, addr, 0}, 5, 30000);
}

bool rom_write(const uint8_t *data, uint32_t len)
{
	static uint8_t block[BLOCK];

	for (uint32_t pos = 0; pos < len; pos += BLOCK) {
		uint32_t n = len - pos < BLOCK ? len - pos : BLOCK;
		memset(block, 0xFF, BLOCK);
		memcpy(block, data + pos, n);
		if (!command(FLASH_DATA, (uint32_t[]){BLOCK, pos / BLOCK, 0, 0}, 4, block, BLOCK, 3000, NULL, NULL, 0))
			return false;
	}
	return true;
}

bool rom_read(uint32_t addr, uint8_t buf[ROM_READ])
{
	return command(READ_FLASH, (uint32_t[]){addr, ROM_READ}, 2, NULL, 0, 1000, NULL, buf, ROM_READ);
}

static int hex(int c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 0;
}

bool rom_md5(uint32_t addr, uint32_t len, uint8_t md5[16])
{
	uint8_t text[32];

	if (!command(FLASH_MD5, (uint32_t[]){addr, len, 0, 0}, 4, NULL, 0, 3000 + len / 128, NULL, text, 32))
		return false;
	for (int i = 0; i < 16; i++)
		md5[i] = hex(text[2 * i]) << 4 | hex(text[2 * i + 1]);
	return true;
}

void rom_finish(void)
{
	write_reg(RTC_OPTION1, 0, 1); /* 否则复位后可能仍停在下载模式 */
	esp_reset(false);
}

/* ---------------------------------------------------------------- 配套程序 */

bool agent_send(const char *fmt, ...)
{
	static char buf[2400] = "\n@"; /* 先结束可能留下的半行 */
	va_list ap;
	int     n;

	va_start(ap, fmt);
	n = 2 + vsnprintf(buf + 2, sizeof(buf) - 3, fmt, ap);
	va_end(ap);
	if (n >= (int)sizeof(buf) - 1)
		return false;
	buf[n++] = '\n';
	return usb_write(buf, n, 500);
}

bool agent_line(char *buf, int size, uint32_t timeout_ms, bool *ok)
{
	uint32_t t0 = hal_ms();
	int      n = 0, c;

	*ok = false;
	while ((c = get(t0, timeout_ms)) >= 0) {
		if (c == '\r')
			continue;
		if (c != '\n') {
			if (n < size - 1)
				buf[n++] = c;
			continue;
		}
		buf[n] = 0;
		n      = 0;
		if (buf[0] != '@') /* ESP32 上别的输出 */
			continue;
		memmove(buf, buf + 1, strlen(buf));
		*ok = !strcmp(buf, "ok");
		return !*ok && strncmp(buf, "err", 3);
	}
	buf[0] = 0;
	return false;
}

int agent_byte(void)
{
	return get(0, 0);
}

void agent_abort(void)
{
	uint32_t t0 = hal_ms();

	usb_write("\n", 1, 200);
	while (hal_ms() - t0 < 500)
		if (agent_byte() >= 0)
			t0 = hal_ms();
}

bool agent_do(uint32_t timeout_ms)
{
	char line[256];
	bool ok;

	while (agent_line(line, sizeof(line), timeout_ms, &ok))
		;
	return ok;
}

void to_hex(const char *s, char *out)
{
	if (!*s)
		*out++ = '-';
	for (; *s; s++)
		out += snprintf(out, 3, "%02x", (uint8_t)*s);
	*out = 0;
}

void from_hex(const char *s, char *out, int size)
{
	unsigned v;
	for (; size > 1 && sscanf(s, "%2x", &v) == 1 && s[1]; s += 2, size--)
		*out++ = v;
	*out = 0;
}

char agent_release[16];
int  agent_number;

int agent_version(uint32_t timeout_ms)
{
	uint32_t t0 = hal_ms();
	char     line[256];
	int      version = 0;
	bool     ok;

	agent_release[0] = 0;
	do {
		if (!agent_send("id"))
			return agent_number = 0;
		while (agent_line(line, sizeof(line), 200, &ok))
			sscanf(line, "id icepi-agent %d %15s", &version, agent_release);
	} while (!version && hal_ms() - t0 < timeout_ms);
	if (version >= AGENT_FILES && agent_send("time"))
		while (agent_line(line, sizeof(line), 500, &ok))
			if (!strncmp(line, "time ", 5))
				clock_set(strtoul(line + 5, NULL, 10));
	return agent_number = version;
}

/* ---------------------------------------------------------------- MD5（RFC 1321） */

static void md5_block(uint32_t s[4], const uint8_t *p)
{
	static const uint32_t K[64] = {
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
		0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
		0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
		0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
		0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
		0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
		0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
		0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
	};
	static const uint8_t R[4][4] = {{7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};
	uint32_t             a = s[0], b = s[1], c = s[2], d = s[3], w[16];

	memcpy(w, p, 64);
	for (int i = 0; i < 64; i++) {
		uint32_t f, t, g;
		int      r = R[i / 16][i % 4];
		switch (i / 16) {
		case 0:  f = (b & c) | (~b & d); g = i; break;
		case 1:  f = (d & b) | (~d & c); g = (5 * i + 1) % 16; break;
		case 2:  f = b ^ c ^ d; g = (3 * i + 5) % 16; break;
		default: f = c ^ (b | ~d); g = 7 * i % 16; break;
		}
		t = d;
		d = c;
		c = b;
		f += a + K[i] + w[g];
		b += f << r | f >> (32 - r);
		a = t;
	}
	s[0] += a;
	s[1] += b;
	s[2] += c;
	s[3] += d;
}

void md5_init(struct md5 *m)
{
	*m = (struct md5){{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476}, 0, {0}};
}

void md5_add(struct md5 *m, const uint8_t *p, uint32_t n)
{
	while (n) {
		uint32_t at = m->n % 64, k = 64 - at < n ? 64 - at : n;
		memcpy(m->buf + at, p, k);
		m->n += k;
		p += k;
		n -= k;
		if (at + k == 64)
			md5_block(m->s, m->buf);
	}
}

void md5_end(struct md5 *m, uint8_t out16[16])
{
	uint64_t bits = (uint64_t)m->n * 8;

	md5_add(m, (const uint8_t[]){0x80}, 1);
	while (m->n % 64 != 56)
		md5_add(m, (const uint8_t[]){0}, 1);
	md5_add(m, (const uint8_t *)&bits, 8);
	memcpy(out16, m->s, 16);
}
