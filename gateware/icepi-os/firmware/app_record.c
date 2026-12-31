/* 录制 rom-250 发出的文字：先由监控板写进内存，再存到 TF 卡或 USB 盘的 /rom250/，或者经 ESP32-S3 用 Wi-Fi 发出。
 * 来不及取走时监控板会按住 rom-250，不丢字。 */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "clock.h"
#include "esp32.h"
#include "fs.h"
#include "hal.h"
#include "lang.h"
#include "monitor.h"
#include "store.h"
#include "ui.h"
#include "usbhost.h"

#define DIR   "/rom250"
#define BLOCK 32768 /* 每次写盘的字节数；整除环形内存，不会跨过末尾 */

enum { TO_RAM, TO_SD, TO_USB };

static int            target, size_no = 1;
static bool           verify = true;
static const uint32_t sizes[] = {1000000, 8000000, 100000000, 544000000}; /* 最后一个是内部一秒最多写入的字节数 */

#define N_SIZES (target == TO_RAM ? 2 : 4)

static uint32_t kept; /* 内存里留着的录制内容，0 表示没有 */

/* ---------------------------------------------------------------- 取文字：正在录的，或者内存里留着的 */

static struct {
	bool     live;
	uint32_t pos, size; /* 已取走的；live 时 size 是上限 */
} src;

static void ring_wait_done(void) /* 停下，等监控板把最后几个字写完 */
{
	hal_mon_write(W_RING, RING_STOP);
	while (hal_mon_read(R_RING) & RING_ACTIVE)
		;
}

static void src_open(bool live, uint32_t size)
{
	src.live = live;
	src.pos  = 0;
	src.size = size;
	if (!live)
		return;
	kept = 0;
	ring_wait_done();
	hal_mon_write(W_LIMIT, size);
	hal_mon_write(W_TAKEN, 0);
	hal_mon_write(W_RING, RING_START);
	while (!(hal_mon_read(R_RING) & (RING_ACTIVE | RING_DONE))) /* 刚开始的一两拍 */
		;
}

/* 有 max 字节，或者已到结尾时，返回这一段的长度；还不够返回 0。*end：取完这一段就没有了 */
static uint32_t src_get(const uint8_t **p, uint32_t max, bool *end)
{
	bool     done = !src.live || hal_mon_read(R_RING) == RING_DONE; /* 先看完没完，再看有多少 */
	uint32_t got  = src.live ? hal_mon_read(R_RING_GOT) : src.size, n = got - src.pos;

	*end = done && n <= max;
	if (n > max)
		n = max;
	else if (!done && n < max)
		return 0;
	*p = hal_ring(src.pos);
	return n;
}

static void src_took(uint32_t n)
{
	src.pos += n;
	if (src.live)
		hal_mon_write(W_TAKEN, src.pos);
}

/* ---------------------------------------------------------------- 进度页 */

static uint32_t started, drawn, last_pos;

static void panel_start(void)
{
	started  = hal_ms();
	drawn    = started - 1000;
	last_pos = 0;
}

/* 每半秒重画一次。total 为 0 时不画进度条 */
static void panel(const char *title, const char *line, uint32_t done, uint32_t total, const char *hint)
{
	char     text[2 * UI_RIGHT + 8], rate[UI_RIGHT];
	uint32_t now = hal_ms(), ms = now - started;

	if (now - drawn < 500)
		return;
	drawn = now;
	ui_frame(title, hint);
	gfx_text(20, 56, LCD_W - 40, line, C_TEXT, 1);
	bytes_text(text, done);
	if (total) {
		strcat(text, " / ");
		bytes_text(text + strlen(text), total);
	}
	gfx_text(20, 88, LCD_W - 40, text, C_TEXT, 1);
	rate_text(rate, ms ? (uint64_t)done * 1000 / ms : 0);
	if (total && done && ms >= 2000) /* 还要多久 */
		snprintf(rate + strlen(rate), 24, "   -%u:%02u", (unsigned)((uint64_t)ms * (total - done) / done / 60000),
		         (unsigned)((uint64_t)ms * (total - done) / done / 1000 % 60));
	gfx_text(20, 112, LCD_W - 40, rate, C_DIM, 1);
	if (total) {
		gfx_strip(20, 150, LCD_W - 40, 1, C_LINE, LCD_W - 40);
		gfx_strip(20, 149, LCD_W - 40, 3, C_TEXT, (uint64_t)(LCD_W - 40) * done / total);
	}
	gfx_flush();
}

/* ---------------------------------------------------------------- 录进内存 */

static void to_ram(void)
{
	src_open(true, sizes[size_no]);
	panel_start();
	while (hal_mon_read(R_RING) & RING_ACTIVE) {
		panel(T("录制"), "SDRAM", hal_mon_read(R_RING_GOT), src.size, T("K0：停下并保存"));
		if (ui_back())
			hal_mon_write(W_RING, RING_STOP);
	}
	kept = hal_mon_read(R_RING_GOT);
	hal_log("[rec] ram %lu bytes\n", (unsigned long)kept);
}

/* ---------------------------------------------------------------- 存成文件 */

static bool verify_progress(uint32_t done, uint32_t total)
{
	panel(T("录制"), T("正在读回校验…"), done, total, T("K0：不再校验"));
	return !ui_back();
}

/* 名字：知道时间就用时间，否则用编号；都不和已有的重名 */
static void file_name(char *path, int size, bool usb)
{
	static FILINFO info;
	uint32_t       t = fat_time(clock_now());

	for (int i = 1; i < 10000; i++) {
		int n = snprintf(path, size, "%s" DIR "/rom250-", usb ? USB_ROOT : "");
		if (t)
			n += snprintf(path + n, size - n, "%u%02u%02u-%02u%02u%02u", (unsigned)(t >> 25) + 1980, (unsigned)(t >> 21 & 15),
			              (unsigned)(t >> 16 & 31), (unsigned)(t >> 11 & 31), (unsigned)(t >> 5 & 63), (unsigned)(t & 31) * 2);
		if (!t || i > 1)
			n += snprintf(path + n, size - n, t ? "-%d" : "%04d", i);
		snprintf(path + n, size - n, ".txt");
		if (f_stat(path, &info) != FR_OK)
			return;
	}
}

/* 剩余空间，字节 */
static uint64_t space(bool usb)
{
	FATFS *fs;
	DWORD  clusters;

	return f_getfree(usb ? USB_ROOT : "", &clusters, &fs) == FR_OK ? (uint64_t)clusters * fs->csize * 512 : 0;
}

/* live：边录边存，否则存内存里留着的 */
static void to_file(bool usb, bool live)
{
	static char    path[64], text[256];
	const char    *error, *place = usb ? T("USB 盘") : "TF Card";
	int            way  = usb ? PATH_USB : PATH_SD;
	uint32_t       size = live ? sizes[size_no] : kept;
	uint64_t       left;
	const uint8_t *p;
	bool           end = false, cancelled = false, verified = false;

	if (usb) {
		char     name[60];
		uint32_t sectors;
		int      r;

		ui_message(place, T("正在读取…"));
		r = fs_mount_usb(name, sizeof(name), &sectors);
		if (r <= 0) {
			usb_close();
			ui_text(place, r < 0 || !sectors ? T("读取失败。请检查 USB 盘。") : T("打不开：没有 FAT32 或 exFAT 分区。"));
			return;
		}
	} else if (!fs_mount()) {
		return;
	}
	ui_message(place, T("正在检查剩余空间…"));
	left = space(usb);
	if (left < size + 262144ull) { /* 目录和取整占一点 */
		snprintf(text, sizeof(text), T("空间不够：要 %d MB，只剩 %d MB。"), (int)((size + 999999) / 1000000), (int)(left / 1000000));
		ui_text(place, text);
		if (usb)
			usb_close();
		return;
	}

	file_name(path, sizeof(path), usb);
	path_state(way, SW_ON);
	error = store_open(path);
	if (!error)
		src_open(live, size);
	panel_start();
	while (!error && !end && !cancelled) {
		uint32_t n = src_get(&p, BLOCK, &end);

		if (n) {
			error = store_write(p, n);
			if (!error)
				path_sent(way, n);
			src_took(n);
		}
		panel(T("录制"), path, src.pos, size, live ? T("K0：停下并保存") : T("K0：取消"));
		if (ui_back()) {
			if (live)
				hal_mon_write(W_RING, RING_STOP); /* 已录的照样存完 */
			else
				cancelled = true;
		}
	}
	if (live)
		ring_wait_done();
	panel_start();
	if (!error && !cancelled)
		error = store_finish(verify, verify_progress, &verified);
	if (error || cancelled)
		store_abort();
	path_state(way, error ? SW_ERROR : SW_OFF);
	if (usb)
		usb_close();
	hal_log("[rec] %s, %lu bytes: %s\n", path, (unsigned long)src.pos, cancelled ? "cancelled" : error ? error : verified ? "verified" : "ok");
	if (cancelled)
		return;
	snprintf(text, sizeof(text), verified ? T("已保存并校验：\n%s\n%lu 字节") : T("已保存，没有校验：\n%s\n%lu 字节"), path,
	         (unsigned long)src.pos);
	ui_text(T("录制"), error ? error : text);
}

/* ---------------------------------------------------------------- 内存里留着的内容 */

#define VIEW_MAX 65536

static void view(void)
{
	static char    text[VIEW_MAX + 1];
	const uint8_t *p = hal_ring(0);
	uint32_t       n = kept < VIEW_MAX ? kept : VIEW_MAX;

	for (uint32_t i = 0; i < n; i++) /* 控制字符显示不了，换行照旧 */
		text[i] = (p[i] >= ' ' && p[i] <= '~') || p[i] == '\n' ? p[i] : '.';
	text[n] = 0;
	ui_text("SDRAM", text);
}

static void wifi_out(bool live);

static void kept_item(int i, char *left, char *right)
{
	static const char *const name[] = {"查看文本", "存到 TF 卡", "存到 USB 盘", "用 Wi-Fi 发出"};
	strcpy(left, T(name[i]));
}

static void kept_menu(void)
{
	struct ui_pos pos = {0, 0};
	int           i;

	while ((i = ui_list(T("内存里的内容"), T("按下：执行　K0：返回"), 4, kept_item, &pos, 0)) >= 0)
		if (i == 0)
			view();
		else if (i == 3)
			wifi_out(false);
		else
			to_file(i == 2, false);
}

/* ---------------------------------------------------------------- 录制页 */

static void size_text(char *out, int i)
{
	snprintf(out, UI_RIGHT, "%d MB", (int)(sizes[i] / 1000000));
}

static void item(int i, char *left, char *right)
{
	static const char *const name[] = {"录到", "最多", "读回校验", "开始录制", "内存里的内容"};

	strcpy(left, T(name[i]));
	switch (i) {
	case 0: strcpy(right, target == TO_RAM ? "SDRAM" : target == TO_SD ? "TF Card" : T("USB 盘")); break;
	case 1: size_text(right, size_no); break;
	case 2: strcpy(right, target == TO_RAM ? "-" : verify ? T("开") : T("关")); break;
	case 4:
		if (kept)
			bytes_text(right, kept);
		else
			strcpy(right, "-");
		break;
	}
}

void app_record(void)
{
	struct ui_pos pos = {0, 0};

	for (;;) {
		switch (ui_list(T("录制"), T("按下：更改或执行　K0：返回"), 5, item, &pos, 0)) {
		case 0:
			target  = (target + 1) % 3;
			size_no = size_no < N_SIZES ? size_no : N_SIZES - 1;
			break;
		case 1: size_no = (size_no + 1) % N_SIZES; break;
		case 2: verify = target == TO_RAM ? verify : !verify; break;
		case 3:
			if (target == TO_RAM)
				to_ram();
			else
				to_file(target == TO_USB, true);
			break;
		case 4:
			if (kept)
				kept_menu();
			break;
		default: return;
		}
	}
}

/* ---------------------------------------------------------------- Wi-Fi 输出：ESP32-S3 上开网页，一次给一个设备 */

#define FEED      4096
#define AP_NAME   "ICEPi-rom250"
#define PASS_MIN  8

static bool hotspot;
static char password[64];
static int  wifi_size = 1;

/* 有没有浏览器在等着收；出错返回 -1 */
static int client(void)
{
	char line[256];
	int  on = -1;
	bool ok;

	if (!agent_send("client"))
		return -1;
	while (agent_line(line, sizeof(line), 1000, &ok))
		sscanf(line, "client %d", &on);
	return ok ? on : -1;
}

static void serve_page(const char *ip, uint32_t sent)
{
	char text[128];

	ui_frame(T("Wi-Fi 输出"), T("K0：停止"));
	gfx_text(20, 36, LCD_W - 40, T("用浏览器打开："), C_DIM, 1);
	snprintf(text, sizeof(text), "http://%s/", ip);
	gfx_text(20, 60, LCD_W - 40, text, C_TEXT, 1);
	if (hotspot) {
		snprintf(text, sizeof(text), "Wi-Fi  %s", AP_NAME);
		gfx_text(20, 92, LCD_W - 40, text, C_TEXT, 1);
		gfx_text(20, 116, LCD_W - 40, password, C_TEXT, 1);
	}
	gfx_text(20, 156, LCD_W - 40, T("等待浏览器连接…"), C_DIM, 1);
	if (sent) {
		char *p = text + snprintf(text, 64, "%s ", T("上次送出"));
		bytes_text(p, sent);
		gfx_text(20, 180, LCD_W - 40, text, C_DIM, 1);
	}
	gfx_flush();
}

/* 把文字送给正在等的浏览器。返回送出的字节数；*lost：和 ESP32-S3 断了，*quit：按了 K0 */
static uint32_t stream(bool live, bool *lost, bool *quit)
{
	const uint8_t *p;
	bool           end = false, gone = false;

	src_open(live, live ? sizes[wifi_size] : kept);
	path_state(PATH_WIFI, SW_ON);
	panel_start();
	while (!end && !gone && !*lost && !*quit) {
		uint32_t n = src_get(&p, FEED, &end);

		if (n) {
			char line[256];
			bool ok;

			if (!agent_send("feed %u", (unsigned)n) || !usb_write(p, n, 10000)) {
				*lost = true;
				break;
			}
			while (agent_line(line, sizeof(line), 20000, &ok))
				;
			if (ok) { /* 已交给网络 */
				src_took(n);
				path_sent(PATH_WIFI, n);
			} else {
				gone  = *line; /* 浏览器关了；没有应答则是断了 */
				*lost = !*line;
			}
		}
		panel(T("Wi-Fi 输出"), T("正在发送…"), src.pos, src.size, T("K0：停止"));
		*quit = ui_back();
	}
	if (live)
		ring_wait_done();
	if (!*lost && (!agent_send("done") || !agent_do(3000)))
		*lost = true;
	path_state(PATH_WIFI, *lost ? SW_ERROR : SW_WAIT);
	hal_log("[wifi] sent %lu bytes%s\n", (unsigned long)src.pos, *lost ? ", lost" : gone ? ", closed by browser" : "");
	return src.pos;
}

static void serve(bool live)
{
	char     line[256], ip[16] = "", name[2 * sizeof(AP_NAME)], pass[2 * sizeof(password)];
	uint32_t sent = 0;
	bool     ok, lost = false, quit = false;

	if (hotspot ? !esp32_ready() : !esp32_online())
		return;
	if (agent_version(300) < AGENT_SERVE) {
		ui_text(T("Wi-Fi 输出"), T("配套程序太旧，不能输出。\n请在“自定义程序 → 系统镜像”里更新它。"));
		usb_close();
		return;
	}
	ui_message(T("Wi-Fi 输出"), T("正在连接…"));
	to_hex(AP_NAME, name);
	to_hex(password, pass);
	ok = hotspot ? agent_send("serve ap %s %s", name, pass) : agent_send("serve sta");
	while (ok && agent_line(line, sizeof(line), 10000, &ok)) {
		sscanf(line, "serve %15s", ip);
		ok = true;
	}
	if (!ok || !*ip) {
		ui_text(T("Wi-Fi 输出"), T("ESP32-S3 没有应答。"));
		usb_close();
		return;
	}
	path_state(PATH_WIFI, SW_WAIT);
	serve_page(ip, 0);
	while (!lost && !quit) {
		int on = client();
		if (on < 0) {
			lost = true;
		} else if (on) {
			sent = stream(live, &lost, &quit);
			if (!lost && !quit)
				serve_page(ip, sent);
		}
		for (uint32_t t0 = hal_ms(); !quit && !lost && hal_ms() - t0 < 300;)
			quit = ui_back();
	}
	if (!lost)
		agent_send("unserve") && agent_do(3000);
	path_state(PATH_WIFI, lost ? SW_ERROR : SW_OFF);
	usb_close();
	if (lost)
		ui_text(T("Wi-Fi 输出"), T("ESP32-S3 没有应答。"));
}

static void wifi_item(int i, char *left, char *right)
{
	static const char *const name[] = {"连接方式", "热点密码", "最多", "开始"};

	strcpy(left, T(name[i]));
	if (i == 0)
		strcpy(right, hotspot ? T("ESP32-S3 的热点") : T("经路由器"));
	else if (i == 1)
		strcpy(right, *password ? password : T("未设置"));
	else if (i == 2 && !src.live)
		bytes_text(right, kept);
	else if (i == 2)
		size_text(right, wifi_size);
}

static void set_password(void)
{
	char text[sizeof(password)];

	strcpy(text, password);
	while (ui_input(T("热点密码"), text, sizeof(text))) {
		if (strlen(text) >= PASS_MIN) {
			strcpy(password, text);
			return;
		}
		ui_text(T("热点密码"), T("密码至少要 8 个字符。"));
	}
}

/* live：现场的文字；否则是内存里留着的 */
static void wifi_out(bool live)
{
	struct ui_pos pos = {3, 0};

	for (;;) {
		src.live = live; /* 只为显示大小 */
		switch (ui_list(T("Wi-Fi 输出"), T("按下：更改或执行　K0：返回"), 4, wifi_item, &pos, 0)) {
		case 0: hotspot = !hotspot; break;
		case 1: set_password(); break;
		case 2: wifi_size = (wifi_size + live) % 4; break;
		case 3:
			if (hotspot && !*password)
				set_password();
			if (!hotspot || *password)
				serve(live);
			break;
		default: return;
		}
	}
}

void app_wifi_out(void)
{
	wifi_out(true);
}
