/* 电脑端硬件实现：SD 卡是镜像文件，Flash 是内存，操作来自脚本。
 *
 * 用法：fw <SD 镜像> <Flash 镜像> <脚本>      运行固件，镜像会被改写
 *       fw --mkfs <SD 镜像> -                 建 64 MB 的 FAT32 镜像，文件清单来自标准输入
 *       fw --mkfs-exfat <镜像> -              建 128 MB 的 exFAT 镜像，分区表是 GPT
 *
 * 脚本是空格分隔的操作：
 *   n p o b    旋钮下一格、上一格、按下、K0
 *   s:名字     输出屏幕文字；同时把屏幕存成 名字.ppm
 *   x X        拔卡、插卡
 *   f:N        再读 N 个扇区后拔卡
 *   c          下一次写 Flash 悄悄写错一位
 *   e u U      ESP32 悄悄写错一位；拔掉 ESP32；插拔 1 号口上的设备（见 esp32_model.c）
 *   t:文字     等到屏幕上出现这段文字（不能含空格）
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
static uint32_t ms;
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
int      hal_keys(void) { return keys; }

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
	if (keys) {
		keys = 0;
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
	case 'b': keys = KEY_K0; break;
	case 's': snapshot(t + 2); break;
	case 'x': card = false; break;
	case 'X': card = true; break;
	case 'f': fail_after = atol(t + 2); break;
	case 'c': corrupt = true; break;
	case 'e': esp_model_corrupt(); break;
	case 'u': esp_model_unplug(); break;
	case 'U': esp_model_plug_other(); break;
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
