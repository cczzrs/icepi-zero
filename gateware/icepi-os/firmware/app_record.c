/* 录制 rom-250 发出的文字：先由监控板写进内存，再存到 TF 卡、USB 盘或网络主机上选好的文件夹，或者经 ESP32-S3 用 Wi-Fi 发出。
 * 来不及取走时监控板会按住 rom-250，不丢字。 */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "clock.h"
#include "drive.h"
#include "esp32.h"
#include "file.h"
#include "fs.h"
#include "hal.h"
#include "lang.h"
#include "monitor.h"
#include "store.h"
#include "ui.h"
#include "usbhost.h"

#define KEEP_DIR "/rom250" /* 内存里的内容存到这里 */
#define BLOCK 32768 /* 每次写盘的字节数；整除环形内存，不会跨过末尾 */

static char           target[PATH_MAX_LEN], target_shown[PATH_MAX_LEN + 64] = "SDRAM"; /* 录到哪个文件夹，见 files_pick */
static int            size_no = 1;
static bool           verify = true;
static const uint32_t sizes[] = {1000000, 8000000, 100000000, 544000000}; /* 最后一个是内部一秒最多写入的字节数 */

#define TO_RAM  (!*target)
#define TO_DRIVE ON_DRIVE(target)
#define N_SIZES (TO_RAM ? 2 : 4)

static uint32_t kept; /* 内存里留着的录制内容，0 表示没有 */

/* ---------------------------------------------------------------- 取文字：正在录的，或者内存里留着的 */

static struct {
	bool     live, stopping;
	uint32_t unused; /* 环形内存里不让用的字节数。监控板写到“已取走 + 环形内存大小”就等着，所以把已取走的报少这么多 */
	uint32_t pos, size; /* 已取走的；live 时 size 是上限 */
} src;

static void ring_wait_done(void) /* 停下，等监控板把最后几个字写完 */
{
	hal_mon_write(W_RING, RING_STOP);
	while (hal_mon_read(R_RING) & RING_ACTIVE)
		;
}

/* ahead：最多提前录多少。停下时已录的都要存完，存得慢的要少录些，按 K0 才能很快停 */
static void src_open(bool live, uint32_t size, uint32_t ahead)
{
	src.live     = live;
	src.stopping = false;
	src.pos      = 0;
	src.size     = size;
	src.unused   = ahead < hal_ring_size() ? hal_ring_size() - ahead : 0;
	if (!live)
		return;
	kept = 0;
	ring_wait_done();
	hal_mon_write(W_LIMIT, size);
	hal_mon_write(W_TAKEN, -src.unused);
	hal_mon_write(W_RING, RING_START);
	while (!(hal_mon_read(R_RING) & (RING_ACTIVE | RING_DONE))) /* 刚开始的一两拍 */
		;
}

/* 超过 max 字节，或者已到结尾时，返回这一段的长度；还不够返回 0。*end：取完这一段就没有了。
 * 正好 max 字节时也等：多等到一个字节，或等到结尾，才知道这是不是最后一段 */
static uint32_t src_get(const uint8_t **p, uint32_t max, bool *end)
{
	bool     done = !src.live || hal_mon_read(R_RING) == RING_DONE; /* 先看完没完，再看有多少 */
	uint32_t got  = src.live ? hal_mon_read(R_RING_GOT) : src.size, n = got - src.pos;

	*end = done && n <= max;
	if (n > max)
		n = max;
	else if (!done)
		return 0;
	*p = hal_ring(src.pos);
	return n;
}

static void src_took(uint32_t n)
{
	src.pos += n;
	if (src.live)
		hal_mon_write(W_TAKEN, src.pos - src.unused);
}

/* ---------------------------------------------------------------- 进度页 */

static uint32_t started, drawn, last_pos;

static void panel_start(void)
{
	started  = hal_ms();
	drawn    = started - 1000;
	last_pos = 0;
}

/* 每秒重画一次：整屏重画要占不少时间，存得越快越明显。total 为 0 时不画进度条 */
static void panel(const char *title, const char *line, uint32_t done, uint32_t total, const char *hint)
{
	char     text[2 * UI_RIGHT + 8], rate[UI_RIGHT];
	uint32_t now = hal_ms(), ms = now - started;

	if (now - drawn < 1000)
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

/* 边录边存的进度。按了 K0 就不再录新的，已录的照样存完，总数改成实际录下的 */
static void live_panel(const char *shown, uint32_t done)
{
	if (ui_back() && !src.stopping) {
		src.stopping = true;
		hal_mon_write(W_RING, RING_STOP);
		drawn = hal_ms() - 1000; /* 马上重画 */
	}
	if (src.stopping)
		panel(T("录制"), T("正在保存…"), done, hal_mon_read(R_RING_GOT), "");
	else
		panel(T("录制"), shown, done, src.size, T("K0：停下并保存"));
}

/* ---------------------------------------------------------------- 录进内存 */

static void to_ram(void)
{
	src_open(true, sizes[size_no], hal_ring_size());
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
static const char *file_name(char *path, int size, const char *dir)
{
	const char *error = NULL;
	uint32_t    t     = fat_time(clock_now());
	uint64_t    old;
	bool        is_dir;

	for (int i = 1; i < 10000; i++) {
		int n = snprintf(path, size, "%s%s", dir, dir[strlen(dir) - 1] == '/' ? "rom250-" : "/rom250-");
		if (t)
			n += snprintf(path + n, size - n, "%u%02u%02u-%02u%02u%02u", (unsigned)(t >> 25) + 1980, (unsigned)(t >> 21 & 15),
			              (unsigned)(t >> 16 & 31), (unsigned)(t >> 11 & 31), (unsigned)(t >> 5 & 63), (unsigned)(t & 31) * 2);
		if (!t || i > 1)
			n += snprintf(path + n, size - n, t ? "-%d" : "%04d", i);
		snprintf(path + n, size - n, ".txt");
		if (ON_DRIVE(dir) || file_stat(path, &old, &is_dir, &error) <= 0) /* Google Drive 里可以重名 */
			break;
	}
	return error;
}

/* 打开 dir 所在的盘，或者连上网络；不行时说明原因 */
static bool connect(const char *dir, const char *place)
{
	char     name[60];
	uint32_t sectors;
	int      r;

	if (ON_NET(dir))
		return esp32_online();
	if (!ON_USB(dir))
		return fs_mount();
	ui_message(place, T("正在读取…"));
	r = fs_mount_usb(name, sizeof(name), &sectors);
	if (r <= 0) {
		usb_close();
		ui_text(place, r < 0 || !sectors ? T("读取失败。请检查 USB 盘。") : T("打不开：没有 FAT32 或 exFAT 分区。"));
	}
	return r > 0;
}

/* 在文件夹 dir 里新建一个文件。live：边录边存，否则存内存里留着的 */
static void to_file(const char *dir, bool live)
{
	static char    path[PATH_MAX_LEN], shown[PATH_MAX_LEN], text[PATH_MAX_LEN + 256];
	const bool     usb = ON_USB(dir) || ON_NET(dir); /* 用着 USB 口 */
	const char    *error, *place = ON_NET(dir) ? "Wi-Fi" : usb ? T("USB 盘") : "TF Card";
	const int      way  = ON_NET(dir) ? PATH_WIFI : usb ? PATH_USB : PATH_SD;
	uint32_t       size = live ? sizes[size_no] : kept;
	uint64_t       left;
	const uint8_t *p;
	bool           end = false, cancelled = false, verified = false;

	if (strlen(dir) > PATH_MAX_LEN - 40) { /* 还要加上文件名 */
		ui_text(place, T("路径太长，打不开。"));
		return;
	}
	if (!connect(dir, place))
		return;
	ui_message(place, T("正在检查剩余空间…"));
	error = file_space(dir, &left);
	if (!error && left < size + 262144ull) { /* 目录和取整占一点 */
		snprintf(text, sizeof(text), T("空间不够：要 %d MB，只剩 %d MB。"), (int)((size + 999999) / 1000000), (int)(left / 1000000));
		error = text;
	}
	if (!error)
		error = file_name(path, sizeof(path), dir);
	if (error) {
		ui_text(place, error);
		if (usb)
			usb_close();
		return;
	}

	strcpy(shown, path);
	shorten(shown, LCD_W - 40);
	path_state(way, SW_ON);
	error = store_open(path, false);
	if (!error)
		src_open(live, size, 2 * BLOCK);
	panel_start();
	while (!error && !end && !cancelled) {
		uint32_t n = src_get(&p, BLOCK, &end);

		if (n) {
			error = store_write(p, n);
			if (!error)
				path_sent(way, n);
			src_took(n);
		}
		if (live) {
			live_panel(shown, src.pos);
		} else {
			panel(T("录制"), shown, src.pos, size, T("K0：取消"));
			cancelled = ui_back();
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

/* ---- 边录边传到 Google Drive */

static char drive_shown[64];

static bool drive_progress(uint32_t sent)
{
	live_panel(drive_shown, sent);
	return true;
}

static bool drive_waiting(uint32_t sent)
{
	return !ui_back();
}

static void to_drive(void)
{
	static char    path[PATH_MAX_LEN], text[PATH_MAX_LEN + 256];
	const char    *error, *name;
	const uint8_t *p;
	bool           end = false, stopped;

	if (!esp32_online())
		return;
	ui_message(DRIVE_NAME, T("正在连接…"));
	file_name(path, sizeof(path), DRIVE_ROOT);
	name = strrchr(path, '/') + 1;
	snprintf(drive_shown, sizeof(drive_shown), "%s/%s", DRIVE_NAME, name);
	error = drive_open(name, drive_waiting, &stopped);
	if (stopped) {
		usb_close();
		return;
	}
	if (!error) {
		path_state(PATH_WIFI, SW_ON);
		src_open(true, sizes[size_no], DRIVE_PART + 4096); /* 比一段多一点，见 src_get */
		panel_start();
		while (!error && !end) {
			uint32_t n = src_get(&p, DRIVE_PART, &end);

			if (n || end)
				error = drive_write(p, n, end, drive_progress, &stopped);
			if (!error && n) {
				src_took(n);
				path_sent(PATH_WIFI, n);
			}
			drive_progress(src.pos);
		}
		ring_wait_done();
		path_state(PATH_WIFI, error ? SW_ERROR : SW_OFF);
	}
	usb_close();
	hal_log("[rec] %s, %lu bytes: %s\n", drive_shown, (unsigned long)src.pos, error ? error : "verified");
	snprintf(text, sizeof(text), T("已上传，大小和 MD5 都对：\n%s\n%lu 字节"), drive_shown, (unsigned long)src.pos);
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
			to_file(i == 2 ? USB_ROOT KEEP_DIR : KEEP_DIR, false);
}

/* ---------------------------------------------------------------- 录制页 */

static void size_text(char *out, int i)
{
	snprintf(out, UI_RIGHT, "%d MB", (int)(sizes[i] / 1000000));
}

static void item(int i, char *left, char *right)
{
	static const char *const name[] = {"录到", "最多", "读回校验", "开始录制", "内存里的内容"};
	static char              text[sizeof(target_shown)];

	strcpy(left, T(name[i]));
	switch (i) {
	case 0:
		strcpy(text, target_shown);
		shorten(text, 160);
		strcpy(right, text);
		break;
	case 1: size_text(right, size_no); break;
	case 2: strcpy(right, TO_RAM ? "-" : TO_DRIVE ? "MD5" : verify ? T("开") : T("关")); break;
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
			files_pick(target, target_shown);
			size_no = size_no < N_SIZES ? size_no : N_SIZES - 1;
			break;
		case 1: size_no = (size_no + 1) % N_SIZES; break;
		case 2: verify = TO_RAM || TO_DRIVE ? verify : !verify; break;
		case 3:
			if (TO_RAM)
				to_ram();
			else if (TO_DRIVE)
				to_drive();
			else
				to_file(target, true);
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

	src_open(live, live ? sizes[wifi_size] : kept, hal_ring_size());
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
