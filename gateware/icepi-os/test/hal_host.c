/* 电脑端硬件实现：SD 卡是镜像文件，Flash 是内存，操作来自脚本。
 *
 * 用法：fw <SD 镜像> <Flash 镜像> <脚本>      运行固件，镜像会被改写
 *       fw --mkfs <SD 镜像> -                 建 64 MB 的 FAT32 镜像，文件清单来自标准输入
 *       fw --cat <镜像> <路径>                把镜像里的一个文件写到标准输出；--ls 列出一个目录
 *       fw --mkfs-exfat <镜像> -              建 128 MB 的 exFAT 镜像，分区表是 GPT
 *
 * 脚本是空格分隔的操作：
 *   n p o b    旋钮下一格、上一格、按下、K0
 *   h          长按旋钮
 *   s:名字     输出屏幕文字；同时把屏幕存成 名字.ppm
 *   x X        拔卡、插卡
 *   f:N        再读 N 个扇区后拔卡
 *   c          下一次写 Flash 悄悄写错一位
 *   e u U      ESP32 悄悄写错一位；拔掉 ESP32；插拔 1 号口上的设备（见 esp32_model.c）
 *   t:文字     等到屏幕上出现这段文字（空格写成 _）
 *   m:N        监控板的模型：0 正常 1 溢出 2 多根线 3 时钟未稳定 4 有帧不对 5 单字符不对 6 多出一帧 7 编号丢过 8 发送路径跟不上
 *   i          等到不再读卡、读 USB（图像显示完）
 *   w:N        等电脑传完 N 个文件（成功或失败都算）
 *
 * 环境变量 FW_UART=端口：把 USB 串口接到本机 TCP 端口，此时用真实时间。
 */
#include <arpa/inet.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "diskio.h"
#include "fs.h"
#include "gfx.h"
#include "hal.h"

extern int  firmware_main(void);
extern void esp_model_open(void), esp_model_close(void), esp_model_corrupt(void), esp_model_unplug(void),
	esp_model_plug_other(void);
extern void gfx_flush_real(void);
extern void gfx_small_real(int x, int y, int max_w, const char *s, uint16_t color);
extern void gfx_text_real(int x, int y, int max_w, const char *s, uint16_t color, int scale);

static FILE    *sd;
static uint32_t sd_count;
static bool     card = true;
static long     fail_after = -1;
static uint8_t  flash[16 << 20];
static char    *flash_path, *script;
static bool     corrupt;
static int      quiet; /* 上次读卡或读 USB 之后，查了几次旋钮 */
static int      enc, keys;
static bool     holding, released;
static uint32_t ms;
uint32_t model_ms(void) { return ms; } /* 看时间，但不让它前进 */

/* MD5 电路 */
#include "esp32.h"
static struct md5 md5_unit;
void hal_md5_start(const uint32_t s[4], const void *p, uint32_t blocks)
{
	if ((uintptr_t)p & 3)
		printf("ERROR MD5 的地址没对齐\n"), exit(1);
	md5_init(&md5_unit);
	memcpy(md5_unit.s, s, 16);
	md5_add(&md5_unit, p, blocks * 64);
}
void hal_md5_wait(uint32_t s[4]) { memcpy(s, md5_unit.s, 16); }
static char     screen[65536];
static bool     changing; /* 上次读旋钮之后屏幕变过（动画还在走） */
static bool     idle; /* 画完并发送后才推进脚本 */

/* ---------------------------------------------------------------- 屏幕 */

void gfx_text(int x, int y, int max_w, const char *s, uint16_t color, int scale)
{
	idle = false;
	if (gfx_text_width(s) * scale > max_w)
		printf("CLIP %d/%d %s\n", gfx_text_width(s) * scale, max_w, s);
	if (x < 0 || y < 0 || x + max_w > LCD_W || y + 16 * scale > LCD_H) {
		printf("ERROR 文字越界 x=%d y=%d w=%d %s\n", x, y, max_w, s);
		exit(1);
	}
	if (y < 24)
		screen[0] = 0; /* 新的一屏从标题开始 */
	snprintf(screen + strlen(screen), sizeof(screen) - strlen(screen), "|%s", s);
	gfx_text_real(x, y, max_w, s, color, scale);
}

void gfx_flush(void)
{
	gfx_flush_real();
	idle = true;
}

void gfx_small(int x, int y, int max_w, const char *s, uint16_t color)
{
	idle = false;
	if (gfx_small_width(s) > max_w)
		printf("CLIP %d/%d %s\n", gfx_small_width(s), max_w, s);
	for (const char *p = s; *p;) { /* 每个字小字库里都要有 */
		const char *q = p;
		char        one[8] = "";
		utf8_next(&p);
		memcpy(one, q, p - q);
		if (!gfx_small_width(one))
			printf("CLIP 小字库缺字 %s\n", one);
	}
	snprintf(screen + strlen(screen), sizeof(screen) - strlen(screen), "|%s", s);
	gfx_small_real(x, y, max_w, s, color);
}

static void snapshot(const char *name)
{
	char  path[256];
	FILE *f;

	snprintf(path, sizeof(path), "%s.ppm", name);
	f = fopen(path, "wb");
	fprintf(f, "P6 %d %d 255\n", LCD_W, LCD_H);
	for (int i = 0; i < LCD_W * LCD_H; i++) {
		uint16_t c = fb[i / LCD_W][i % LCD_W];
		fputc((c >> 11) * 255 / 31, f);
		fputc((c >> 5 & 63) * 255 / 63, f);
		fputc((c & 31) * 255 / 31, f);
	}
	fclose(f);
	for (char *p = screen; *p; p++)
		if (*p == '\n')
			*p = ' ';
	printf("SCREEN %s %s\n", name, screen);
}

uint8_t *hal_fast(void)
{
	static uint32_t ram[HAL_FAST_SIZE / 4];
	return (uint8_t *)ram;
}
uint32_t hal_ram_used(void) { return 3000000; }
void *hal_spare(uint32_t *size)
{
	static uint8_t ram[28 << 20];
	return *size = sizeof(ram), ram;
}
void hal_lcd_init(void) {}
void hal_lcd_mode(bool rotate, bool invert) { printf("MODE %d %d\n", rotate, invert); }
void hal_backlight(int percent) { printf("BACKLIGHT %d\n", percent); }
void hal_leds(int mask) { printf("LEDS %d\n", mask); }

void hal_lcd_flush(int y0, int y1)
{
	if (y0 < 0 || y1 > LCD_H || y0 >= y1)
		exit(1);
	changing = true;
}

/* ---------------------------------------------------------------- USB 串口 */

static int listener = -1, conn = -1, finals;

static void uart_open(void)
{
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	int                one = 1;

	if (!getenv("FW_UART"))
		return;
	a.sin_port = htons(atoi(getenv("FW_UART")));
	listener   = socket(AF_INET, SOCK_STREAM, 0);
	setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(listener, (struct sockaddr *)&a, sizeof(a)) || listen(listener, 4))
		exit(3);
	fcntl(listener, F_SETFL, O_NONBLOCK);
}

void hal_uart_init(void) {}

int hal_uart_read(void)
{
	uint8_t c;
	ssize_t n;

	if (listener < 0)
		return -1;
	if (conn < 0) {
		conn = accept(listener, NULL, NULL);
		if (conn < 0)
			return -1;
		fcntl(conn, F_SETFL, O_NONBLOCK);
	}
	n = recv(conn, &c, 1, 0);
	if (n == 1)
		return c;
	if (n == 0) { /* 电脑端程序退出 */
		close(conn);
		conn = -1;
	}
	return -1;
}

void hal_uart_write(const char *s, int n)
{
	if (!strncmp(s, "DONE", 4) || !strncmp(s, "SAME", 4) || !strncmp(s, "ERR ", 4))
		finals++;
	if (conn >= 0)
		send(conn, s, n, 0);
}

void hal_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

/* ---------------------------------------------------------------- 监控板 */

/* 文字是 "ni hao" 一直重复，每 6 个字节算一个字符串。FW_RING=N：环形内存 N 字节（默认 8 MB）；FW_SLOW=1：来得慢 */
static int      mon_case;
static uint8_t  mon_ctrl = 1;
static uint32_t mon_reg[43], mon_pins = 3 << 8, mon_limit, mon_taken, mon_got, mon_state;
static bool     mon_active, mon_done, mon_stop;
static uint64_t mon_sum[4]; /* 内存和三条路径累计的字节数 */
static uint8_t  mon_ring[8 << 20];

uint32_t hal_ring_size(void) { return getenv("FW_RING") ? atoi(getenv("FW_RING")) : sizeof(mon_ring); }

const uint8_t *hal_ring(uint32_t pos)
{
	if (pos > mon_got)
		printf("ERROR 读了还没写进内存的内容\n"), exit(1);
	return mon_ring + pos % hal_ring_size();
}

/* 监控板又写了一些：不能追上系统还没取走的 */
static void ring_step(void)
{
	uint32_t end = mon_limit - mon_limit % 6, n = getenv("FW_SLOW") ? 996 : 60000, room = hal_ring_size() - (mon_stop ? 0 : 64) - (mon_got - mon_taken); /* 停下时，留的 64 字节用来写完最后一个字符串 */

	if (mon_got - mon_taken > hal_ring_size()) /* 两者之差最多是环形内存的大小，见 app_record.c 的 unused */
		printf("ERROR 取走的比写进的多\n"), exit(1);
	if (!mon_active)
		return;
	if (mon_stop)
		end = (mon_got + 5) / 6 * 6;
	n = n > end - mon_got ? end - mon_got : n;
	n = n > room ? room & ~3u : n;
	for (uint32_t i = mon_got; i < mon_got + n; i++)
		mon_ring[i % hal_ring_size()] = "ni hao"[i % 6];
	mon_got += n;
	mon_sum[0] += n;
	if (mon_got == end)
		mon_active = false, mon_done = true;
}

void hal_mon_snap(void)
{
	static const struct { uint32_t bad, first, got_lo, got_hi, should; } wrong[] = {
		{3, 1u << 31 | 590 << 16 | 41, 0x6E6F687A, 0x66, 26 << 25 | 8 << 20 | 15 << 15 | 14 << 10 | 7 << 5}, /* zhong */
		{1, 1u << 31 | 10 << 16 | 9, 'A', 0, 10},
		{1, 3u << 30 | 1, 0, 0, 0},
	};
	bool run = mon_ctrl & 1, pins = mon_pins & 1, slow = mon_case == 8;

	memset(mon_reg, 0, sizeof(mon_reg));
	mon_reg[0]  = 0x4D4F4E31;
	mon_reg[1]  = (mon_case != 3) | run << 1 | (mon_case == 1 || mon_case == 2) << 2 | (mon_case == 2) << 3 |
	             (mon_case == 7) << 4 | (mon_ctrl >> 1 & 3) << 8 | (mon_ctrl >> 3 & 3) << 12 | (run ? 960 : 0) << 16;
	mon_reg[2]  = 200000;
	mon_reg[3]  = run ? 960 : 0; /* 高位在 4，验证 64 位拼接 */
	mon_reg[4]  = mon_reg[6] = 2;
	mon_reg[7]  = run ? 2019865 : 0;
	mon_reg[9]  = 5;
	mon_reg[10] = 0x6E6F687A;
	mon_reg[11] = 'g';
	if (mon_case >= 4 && mon_case <= 6) {
		mon_reg[8]  = wrong[mon_case - 4].bad;
		mon_reg[12] = wrong[mon_case - 4].first;
		mon_reg[13] = wrong[mon_case - 4].got_lo;
		mon_reg[14] = wrong[mon_case - 4].got_hi;
		mon_reg[15] = wrong[mon_case - 4].should;
	}
	mon_reg[18] = run ? 5492688 : 0;
	mon_reg[19] = run ? 2019865 : 0;
	mon_reg[20] = run ? 0 : 50000000;
	mon_reg[22] = slow ? 20000000 : 0;
	mon_reg[23] = run ? 49000000 - mon_reg[22] : 0;
	mon_reg[25] = pins && run ? 43941504 : 0;
	mon_reg[26] = 0x80000000; /* 6 GB 多，验证 48 位拼接 */
	mon_reg[27] = 1;
}

uint32_t hal_mon_read(int reg)
{
	if (reg == 24)
		return (mon_pins & 1) * 3 | (mon_pins >> 4 & 7) << 8 | (mon_pins >> 8 & 7) << 12 | 20 << 16;
	if (reg == 28 || reg == 29)
		ring_step();
	if (reg == 28)
		return mon_active | mon_done << 1;
	if (reg == 29)
		return mon_got;
	if (reg >= 31 && reg <= 32)
		return mon_sum[0] >> 32 * (reg - 31);
	if (reg == 33 || reg == 36 || reg == 39)
		return 500000;
	if (reg >= 33 && reg < 42)
		return mon_sum[1 + (reg - 33) / 3] >> 32 * ((reg - 33) % 3 - 1);
	return reg == 42 ? mon_state : mon_reg[reg];
}

void hal_mon_write(int reg, uint32_t v)
{
	switch (reg) {
	case 0:
		mon_ctrl = v & 0x7F;
		if (v & 0x80)
			mon_case = 0;
		printf("MON %02x\n", v);
		break;
	case 1:
		mon_pins = v;
		printf("PINS %03x\n", v);
		break;
	case 2: mon_limit = v; break;
	case 3: mon_taken = v; break;
	case 4:
		if (v & 1 && !mon_active)
			mon_active = true, mon_done = mon_stop = false, mon_got = 0;
		if (v & 2)
			mon_stop = true;
		break;
	case 5: mon_sum[1 + (v >> 30)] += v & 0x3FFFFFFF; break;
	case 6:
		if (v != mon_state)
			printf("PATHS %02x\n", v);
		mon_state = v;
		break;
	}
}

/* ---------------------------------------------------------------- 脚本 */

static void finish(void)
{
	FILE *f = fopen(flash_path, "wb");
	fwrite(flash, 1, sizeof(flash), f);
	fclose(f);
	if (sd)
		fclose(sd);
	esp_model_close();
	printf("END\n");
	exit(0);
}

uint32_t hal_ms(void)
{
	struct timespec t;
	if (listener < 0)
		return ms += 5;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int hal_keys(void) /* 短按只读到一次按下 */
{
	int k = keys;
	if (k && !holding)
		keys = 0, released = true;
	return k;
}

int hal_encoder(void) /* ui_event 每次先读旋钮，在这里推进脚本 */
{
	char *t;
	static bool started;

	if (!idle)
		return enc;
	if (changing) {
		changing = false;
		return enc;
	}
	if (!started) {
		started = true;
		return enc;
	}
	if (keys || released) {
		keys    = 0;
		holding = released = false;
		return enc;
	}
	if (script && script[0] == 'w') {
		if (finals < atoi(script + 2)) {
			usleep(200);
			return enc;
		}
	}
	if (script && !strncmp(script, "t:", 2)) {
		char text[64] = "";
		sscanf(script + 2, "%63s", text);
		for (char *p = text; *p; p++)
			if (*p == '_')
				*p = ' ';
		if (!strstr(screen, text)) {
			static int count;
			if (++count > 300000) {
				printf("ERROR 等不到 %s，屏幕上是 %s\n", text, screen);
				exit(1);
			}
			return enc;
		}
	}
	if (script && script[0] == 'i' && ++quiet < 3000)
		return enc;
	t = strsep(&script, " ");
	if (!t)
		finish();
	switch (*t) {
	case 'n': enc += 4; break;
	case 'p': enc -= 4; break;
	case 'o': keys = KEY_PUSH; break;
	case 'h': keys = KEY_PUSH, holding = true; break;
	case 'b': keys = KEY_K0; break;
	case 's': snapshot(t + 2); break;
	case 'x': card = false; break;
	case 'X': card = true; break;
	case 'f': fail_after = atol(t + 2); break;
	case 'c': corrupt = true; break;
	case 'e': esp_model_corrupt(); break;
	case 'u': esp_model_unplug(); break;
	case 'U': esp_model_plug_other(); break;
	case 'm': mon_case = atoi(t + 2); quiet = 0; break; /* 后面跟 i，等界面刷新 */
	}
	return enc;
}

/* ---------------------------------------------------------------- Flash、重启 */

const uint8_t *hal_flash(uint32_t addr) { return flash + addr; }

bool hal_flash_erase(uint32_t addr, uint32_t len)
{
	if (!flash_range_ok(addr, len))
		return false;
	for (uint32_t a = addr & ~0xFFFFu; a < addr + len; a += 0x10000)
		memset(flash + a, 0xFF, 0x10000);
	return true;
}

bool hal_flash_write(uint32_t addr, const uint8_t *data, uint32_t len)
{
	if (!flash_range_ok(addr, len))
		return false;
	for (uint32_t i = 0; i < len; i++)
		flash[addr + i] &= data[i]; /* NOR 只能把 1 写成 0 */
	if (memcmp(flash + addr, data, len))
		return false;
	if (corrupt)
		flash[addr] ^= 1;
	corrupt = false;
	return true;
}

void hal_reboot(void) { printf("REBOOT\n"); }

/* ---------------------------------------------------------------- SD 卡 */

bool     hal_sd_init(void) { return card; }
uint32_t hal_sd_sectors(void) { return sd_count; }

void hal_host_busy(void) { quiet = 0; }

bool hal_sd_read(uint8_t *buf, uint32_t sector, uint32_t count)
{
	hal_host_busy();
	if (fail_after >= 0 && (fail_after -= count) < 0)
		card = false;
	return card && !fseeko(sd, (off_t)sector * 512, SEEK_SET) && fread(buf, 512, count, sd) == count;
}

bool hal_sd_write(const uint8_t *buf, uint32_t sector, uint32_t count)
{
	return card && !fseeko(sd, (off_t)sector * 512, SEEK_SET) && fwrite(buf, 512, count, sd) == count;
}

/* ---------------------------------------------------------------- 建镜像 */

static DSTATUS mk_init(BYTE d) { return 0; }
static DRESULT mk_read(BYTE d, BYTE *b, LBA_t s, UINT n) { return hal_sd_read(b, s, n) ? RES_OK : RES_ERROR; }
static DRESULT mk_write(BYTE d, const BYTE *b, LBA_t s, UINT n) { return hal_sd_write(b, s, n) ? RES_OK : RES_ERROR; }
static DRESULT mk_ctl(BYTE d, BYTE cmd, void *b)
{
	if (cmd == GET_SECTOR_COUNT)
		*(LBA_t *)b = sd_count;
	if (cmd == GET_BLOCK_SIZE)
		*(DWORD *)b = 1;
	return RES_OK;
}
static DISKOPS mk_ops = {mk_init, mk_init, mk_read, mk_write, mk_ctl};

static void must(int r, const char *what)
{
	if (r != FR_OK) {
		printf("ERROR %s: %d\n", what, r);
		exit(1);
	}
}

/* 标准输入每行一项："d 目标" 建目录，"f 目标<TAB>主机文件" 复制文件 */
static void copy_files(void)
{
	static char line[4096];

	while (fgets(line, sizeof(line), stdin)) {
		static BYTE buf[1 << 16];
		FIL         out;
		FILE       *in;
		size_t      n;
		UINT        w;
		char       *host;

		line[strcspn(line, "\n")] = 0;
		if (line[0] == 'd') {
			must(f_mkdir(line + 2), line);
			continue;
		}
		host    = strchr(line, '\t');
		*host++ = 0;
		in      = fopen(host, "rb");
		must(f_open(&out, line + 2, FA_WRITE | FA_CREATE_NEW), line);
		while ((n = fread(buf, 1, sizeof(buf), in)))
			must(f_write(&out, buf, n, &w), line);
		must(f_close(&out), line);
		fclose(in);
	}
}

int main(int argc, char **argv)
{
	if (argc != 4)
		return 2;
	if (!strncmp(argv[1], "--mkfs", 6)) {
		bool            exfat = argv[1][6];
		static BYTE    work[4096];
		static FATFS   fs;
		const MKFS_PARM opt = {exfat ? FM_EXFAT : FM_FAT32, 0, 0, 0, 0};

		sd       = fopen(argv[2], "w+b");
		sd_count = (exfat ? 128 : 64) * 2048;
		ftruncate(fileno(sd), (off_t)sd_count * 512);
		FfDiskOps = &mk_ops;
		must(f_mkfs("", &opt, work, sizeof(work)), "mkfs");
		must(f_mount(&fs, "", 1), "mount");
		copy_files();
		must(f_mount(NULL, "", 0), "umount");
		fclose(sd);
		return 0;
	}
	if (!strcmp(argv[1], "--cat") || !strcmp(argv[1], "--ls")) {
		static FATFS   fs;
		static BYTE    buf[1 << 16];
		static FILINFO info;
		FIL            file;
		DIR            dir;
		UINT           n;

		sd = fopen(argv[2], "rb");
		fseeko(sd, 0, SEEK_END);
		sd_count  = ftello(sd) / 512;
		FfDiskOps = &mk_ops;
		must(f_mount(&fs, "", 1), "mount");
		if (argv[1][2] == 'l') {
			must(f_opendir(&dir, argv[3]), argv[3]);
			while (f_readdir(&dir, &info) == FR_OK && info.fname[0])
				printf("%s\n", info.fname);
			return 0;
		}
		must(f_open(&file, argv[3], FA_READ), argv[3]);
		while (f_read(&file, buf, sizeof(buf), &n) == FR_OK && n)
			fwrite(buf, 1, n, stdout);
		return 0;
	}
	sd = fopen(argv[1], "r+b");
	fseeko(sd, 0, SEEK_END);
	sd_count   = ftello(sd) / 512;
	flash_path = argv[2];
	memset(flash, 0xFF, sizeof(flash));
	FILE *f = fopen(flash_path, "rb");
	if (f) {
		fread(flash, 1, sizeof(flash), f);
		fclose(f);
	}
	script = argv[3];
	uart_open();
	esp_model_open();
	signal(SIGPIPE, SIG_IGN);
	return firmware_main();
}
