/* 硬件资源 → ESP32-S3：Wi-Fi、引脚、串口、烧录。Wi-Fi 和引脚要靠它上面的配套程序（esp32/） */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "esp32.h"
#include "fs.h"
#include "hal.h"
#include "lang.h"
#include "ui.h"
#include "usbhost.h"

#define TITLE   "ESP32-S3"
#define DIR_ESP "/esp32"
#define CHUNK   65536 /* 擦写单位 */
#define NO_ROM  T("进不了下载模式。\n请按住 ESP32-S3 的 BOOT 键，按一下 RESET，再试一次。")
#define HINT    T("按下：选择　K0：返回")

static int version; /* 配套程序的版本，0 = 没有 */

/* 连接设备并查配套程序；没有设备时说明原因 */
static bool attach(uint32_t boot_ms)
{
	char     text[256];
	uint32_t t0 = hal_ms(), id;

	ui_message(TITLE, T("正在连接…"));
	do /* 刚复位时，设备可能要过一会儿才出现 */
		id = usb_open();
	while (id != USB_ESP32S3 && hal_ms() - t0 < boot_ms);
	version = 0;
	if (id == USB_ESP32S3) {
		version = agent_version(boot_ms ? boot_ms : 300);
		return true;
	}
	if (id)
		snprintf(text, sizeof(text), T("接着的 USB 设备是 %04x:%04x，不是 ESP32-S3 自带的 USB 口。"),
		         (unsigned)(id >> 16), (unsigned)(id & 0xFFFF));
	ui_text(TITLE, id ? text : T("没有检测到 ESP32-S3。\n请用数据线把它的 USB 口接到本板标 1 或 2 的 USB-C 口。"));
	return false;
}

static bool need_agent(void)
{
	if (!version)
		ui_text(TITLE, T("ESP32-S3 里没有配套程序，或没有应答。\n请在“烧录程序”里写入 icepi-agent.bin。"));
	return version;
}

static void failed(void)
{
	ui_text(TITLE, T("ESP32-S3 没有应答。"));
}

/* ---------------------------------------------------------------- 十六进制文字 */

static void to_hex(const char *s, char *out)
{
	if (!*s)
		*out++ = '-';
	for (; *s; s++)
		out += snprintf(out, 3, "%02x", (uint8_t)*s);
	*out = 0;
}

static void from_hex(const char *s, char *out, int size)
{
	unsigned v;
	for (; size > 1 && sscanf(s, "%2x", &v) == 1 && s[1]; s += 2, size--)
		*out++ = v;
	*out = 0;
}

/* ---------------------------------------------------------------- Wi-Fi */

#define SSID_MAX 33
#define AP_MAX   32

static struct {
	int  on, rssi;
	char ip[16], ssid[SSID_MAX];
} wifi;

static struct {
	int  rssi, secure;
	char ssid[SSID_MAX];
} aps[AP_MAX];

static bool read_wifi(void)
{
	char line[256], hex[2 * SSID_MAX];
	bool ok;

	memset(&wifi, 0, sizeof(wifi));
	if (!agent_send("wifi"))
		return false;
	while (agent_line(line, sizeof(line), 500, &ok))
		if (sscanf(line, "wifi %d %15s %d %65s", &wifi.on, wifi.ip, &wifi.rssi, hex) == 4)
			from_hex(hex, wifi.ssid, SSID_MAX);
	return ok;
}

static void wifi_item(int i, char *left, char *right)
{
	static const char *const name[] = {"网络", "IP 地址", "信号", "扫描并连接", "断开并忘记密码"};

	if (i == 0)
		read_wifi(); /* 定时重画时更新 */
	strcpy(left, T(name[i]));
	if (i < 3 && !wifi.on)
		strcpy(right, i ? "-" : T("未连接"));
	else if (i == 0)
		strcpy(right, wifi.ssid);
	else if (i == 1)
		strcpy(right, wifi.ip);
	else if (i == 2)
		snprintf(right, UI_RIGHT, "%d dBm", wifi.rssi);
}

static void ap_item(int i, char *left, char *right)
{
	strcpy(left, aps[i].ssid);
	snprintf(right, UI_RIGHT, "%s  %d dBm", aps[i].secure ? "" : T("开放"), aps[i].rssi);
}

static void join(void)
{
	char     line[256], hex[2 * SSID_MAX], pass[64] = "", pass_hex[130], ssid_hex[2 * SSID_MAX];
	int      n = 0, i;
	uint32_t t0;
	bool     ok;
	struct ui_pos pos = {0, 0};

	ui_message("Wi-Fi", T("正在连接…"));
	if (!agent_send("scan")) {
		failed();
		return;
	}
	while (agent_line(line, sizeof(line), 15000, &ok))
		if (n < AP_MAX && sscanf(line, "ap %d %d %65s", &aps[n].rssi, &aps[n].secure, hex) == 3)
			from_hex(hex, aps[n++].ssid, SSID_MAX);
	if (!ok || !n) {
		ui_text("Wi-Fi", ok ? T("没有找到 2.4 GHz 网络。") : T("ESP32-S3 没有应答。"));
		return;
	}
	i = ui_list("Wi-Fi", T("按下：连接　K0：返回"), n, ap_item, &pos, 0);
	if (i < 0 || (aps[i].secure && !ui_input(aps[i].ssid, pass, sizeof(pass))))
		return;

	to_hex(aps[i].ssid, ssid_hex);
	to_hex(pass, pass_hex);
	ui_message("Wi-Fi", T("正在连接…"));
	if (!agent_send("join %s %s", ssid_hex, *pass ? pass_hex : "") || !agent_do(3000)) {
		failed();
		return;
	}
	for (t0 = hal_ms(); hal_ms() - t0 < 15000;)
		if (read_wifi() && wifi.on)
			return; /* 回到列表就能看到结果 */
	ui_text("Wi-Fi", T("没有连上。请检查密码和信号。"));
}

static void wifi_page(void)
{
	struct ui_pos pos = {3, 0};
	int           i;

	while ((i = ui_list("Wi-Fi", HINT, 5, wifi_item, &pos, 2000)) >= 0) {
		if (i == 3)
			join();
		else if (i == 4 && ui_confirm("Wi-Fi", T("断开并忘记密码")) && (!agent_send("leave") || !agent_do(3000)))
			failed();
	}
}

/* ---------------------------------------------------------------- 引脚 */

#define PIN_MAX 48

static struct {
	int  pin, level;
	char mode;
} pins[PIN_MAX];
static int n_pins;

static bool read_pins(void)
{
	char line[512], *p;
	int  used, n = 0;
	bool ok;

	if (!agent_send("pins"))
		return false;
	while (agent_line(line, sizeof(line), 500, &ok))
		if (!strncmp(line, "pins", 4))
			for (p = line + 4; n < PIN_MAX && sscanf(p, " %d:%c%d%n", &pins[n].pin, &pins[n].mode, &pins[n].level,
			                                        &used) == 3; p += used)
				n++;
	if (ok)
		n_pins = n;
	return ok;
}

static void pin_item(int i, char *left, char *right)
{
	static int first; /* 一屏里先画的那行负责更新 */
	const char *mode = "未设置";

	if (i <= first || i >= first + 8)
		first = i, read_pins();
	snprintf(left, UI_LEFT, "GPIO %d", pins[i].pin);
	switch (pins[i].mode) {
	case 'i': mode = "输入"; break;
	case 'u': mode = "输入（上拉）"; break;
	case '0':
	case '1': mode = "输出"; break;
	default: strcpy(right, T(mode)); return;
	}
	snprintf(right, UI_RIGHT, "%s  %d", T(mode), pins[i].mode < 'a' ? pins[i].mode - '0' : pins[i].level);
}

static void mode_item(int i, char *left, char *right)
{
	static const char *const name[] = {"输出", "输出", "输入", "输入（上拉）"};
	strcpy(left, T(name[i]));
	if (i < 2)
		strcpy(right, i ? "0" : "1");
}

static void pins_page(void)
{
	struct ui_pos pos = {0, 0};
	int           i, m;

	if (!read_pins()) {
		failed();
		return;
	}
	while ((i = ui_list(T("引脚控制"), HINT, n_pins, pin_item, &pos, 300)) >= 0) {
		char title[16];
		/* 已是输出时，光标先放在相反的电平上，方便来回切换；否则放在“输入”上，免得误输出 */
		struct ui_pos mode = {pins[i].mode == '1' ? 1 : pins[i].mode == '0' ? 0 : 2, 0};

		snprintf(title, sizeof(title), "GPIO %d", pins[i].pin);
		m = ui_list(title, HINT, 4, mode_item, &mode, 0);
		if (m >= 0 && (!agent_send("pin %d %c", pins[i].pin, "10iu"[m]) || !agent_do(500)))
			failed();
	}
}

/* ---------------------------------------------------------------- 串口终端 */

#define TERM_ROWS 12
#define TERM_SIZE 4096

static char term[TERM_SIZE + 1];
static int  term_len;

static void term_add(const char *s, int n)
{
	for (; n--; s++) {
		if (!*s || *s == '\r')
			continue;
		if (term_len == TERM_SIZE) { /* 满了丢掉前一半 */
			term_len = TERM_SIZE / 2;
			memmove(term, term + TERM_SIZE - term_len, term_len);
		}
		term[term_len++] = *s;
	}
	term[term_len] = 0;
}

static void draw_term(void)
{
	const char *lines[TERM_ROWS + 1], *s = term, *start = term;
	int         n = 0, w = 0;

	/* 按宽度和换行符分行，只留最后几行的开头 */
	while (*s) {
		const char *p = s;
		uint32_t    c = utf8_next(&s);
		int         cw = c == '\n' ? 0 : gfx_char_width(c);
		if (w + cw > LCD_W || (p > start && p[-1] == '\n')) {
			lines[n++ % TERM_ROWS] = start;
			start = p;
			w     = 0;
		}
		w += cw;
	}
	lines[n++ % TERM_ROWS] = start;

	ui_frame(T("串口终端"), T("按下：发送　K0：返回"));
	for (int r = 0, i = n > TERM_ROWS ? n - TERM_ROWS : 0; i < n; r++, i++) {
		const char *from = lines[i % TERM_ROWS], *to = i + 1 < n ? lines[(i + 1) % TERM_ROWS] : s;
		char        buf[LCD_W];
		int         len = to - from;

		if (len && from[len - 1] == '\n')
			len--;
		memcpy(buf, from, len);
		buf[len] = 0;
		if (len)
			gfx_text(0, BAR_H + r * 16, LCD_W, buf, C_TEXT, 1);
	}
	gfx_flush();
}

static void terminal(void)
{
	uint8_t  buf[64];
	char     text[128] = "";
	uint32_t drawn = 0;
	bool     dirty = true;
	int      ev, n;

	for (;;) {
		n = usb_read(buf);
		if (n < 0) { /* ESP32 复位时会断开一下 */
			if (usb_open() != USB_ESP32S3 && !attach(0))
				return;
			continue;
		}
		if (n) {
			term_add((char *)buf, n);
			dirty = true;
		}
		if (dirty && hal_ms() - drawn >= 100) {
			draw_term();
			drawn = hal_ms();
			dirty = false;
		}
		ev = ui_event();
		if (ev == EV_BACK)
			return;
		if (ev == EV_OK) {
			if (ui_input(T("发送文字"), text, sizeof(text) - 1)) {
				n = strlen(text);
				term_add("> ", 2);
				term_add(text, n);
				term_add("\n", 1);
				text[n] = '\n';
				if (!usb_write(text, n + 1, 1000))
					failed();
				text[n] = 0;
			}
			dirty = true;
			drawn = 0; /* 马上重画 */
		}
	}
}

/* ---------------------------------------------------------------- 通信测试：发出去再收回来，逐字节核对 */

#define TEST_SIZE   (256 * 1024)
#define TEST_WINDOW 1024 /* 最多有这么多字节在路上 */

static uint8_t test_byte(uint32_t i)
{
	return (i * 2654435761u) >> 24;
}

static void test_link(void)
{
	char     text[256];
	uint8_t  packet[64];
	uint32_t sent = 0, got = 0, t0, last;
	int      wrong = 0, c;

	ui_message(T("通信测试"), T("通信测试"));
	if (!agent_send("echo %d", TEST_SIZE)) {
		failed();
		return;
	}
	t0 = last = hal_ms();
	while (got < TEST_SIZE && hal_ms() - last < 1000) {
		if (sent < TEST_SIZE && sent - got < TEST_WINDOW) {
			for (int i = 0; i < 64; i++)
				packet[i] = test_byte(sent + i);
			if (usb_write(packet, 64, 0)) /* 对方忙时先去收 */
				sent += 64;
		}
		while (got < TEST_SIZE && (c = agent_byte()) >= 0) {
			wrong += c != test_byte(got++);
			if (got % 64 == 0) {
				last = hal_ms();
				break; /* 接着发 */
			}
		}
	}
	t0 = hal_ms() - t0;
	hal_log("[esp] link: sent %lu, got %lu, wrong %d, %lu ms\n", (unsigned long)sent, (unsigned long)got, wrong,
	        (unsigned long)t0);
	if (got < TEST_SIZE || !agent_do(2000)) {
		failed();
		return;
	}
	snprintf(text, sizeof(text), T("往返 %d KB，错 %d 字节。\n每个方向 %d KB/s。"), TEST_SIZE / 1024, wrong,
	         (int)(TEST_SIZE / 1024 * 1000 / t0));
	ui_text(T("通信测试"), text);
}

/* ---------------------------------------------------------------- 烧录和备份 */

static FIL     file;
static uint8_t chunk[CHUNK];

/* 检查 .bin 并决定写到哪里：含分区表的是整片映像，从 0 写；只有应用的写到 0x10000 */
static const char *check(uint32_t size, uint32_t *addr)
{
	UINT n;

	if (f_read(&file, chunk, CHUNK, &n) != FR_OK)
		return T("读取失败。请检查 SD 卡。");
	if (n < 4096 || chunk[0] != 0xE9 || (chunk[12] | chunk[13] << 8) != 9)
		return T("不是 ESP32-S3 的程序。");
	*addr = n >= 0x8002 && chunk[0x8000] == 0xAA && chunk[0x8001] == 0x50 ? 0 : 0x10000;
	return NULL;
}

/* 把文件里 from 到 to 的部分写到 addr + from，并用 MD5 核对 */
static const char *burn_range(uint32_t addr, uint32_t from, uint32_t to, uint32_t size)
{
	uint32_t   pos;
	uint8_t    want[16], got[16];
	struct md5 md5;
	UINT       n;

	md5_init(&md5);
	for (pos = from; pos < to; pos += n) {
		bool blank = true;

		ui_progress(T("烧录程序"), T("1/2 写入"), pos, size);
		if (f_lseek(&file, pos) != FR_OK || f_read(&file, chunk, to - pos < CHUNK ? to - pos : CHUNK, &n) != FR_OK || !n)
			return T("读取失败。请检查 SD 卡。");
		md5_add(&md5, chunk, n);
		for (UINT i = 0; i < n && blank; i++)
			blank = chunk[i] == 0xFF;
		if (!rom_erase(addr + pos, n) || (!blank && !rom_write(chunk, n))) /* 全空的只擦除 */
			return T("ESP32-S3 没有应答。");
	}
	ui_progress(T("烧录程序"), T("2/2 校验"), to, size);
	md5_end(&md5, want);
	return !rom_md5(addr + from, to - from, got) || memcmp(want, got, 16) ? T("校验不一致。") : NULL;
}

/* 配套程序分区表里的 nvs 分区，存着 Wi-Fi 名称和密码 */
#define NVS_START 0x9000
#define NVS_END   0xE000

static const char *burn(uint32_t addr, uint32_t size, bool keep_nvs)
{
	const char *error;
	uint32_t    flash_size;

	ui_message(T("烧录程序"), T("正在连接…"));
	if (!rom_connect(&flash_size))
		return NO_ROM;
	hal_log("[esp] flash %lu MB\n", (unsigned long)(flash_size >> 20));
	if (flash_size && addr + size > flash_size)
		return T("文件比 ESP32-S3 的 Flash 大。");
	if (addr || !keep_nvs)
		return burn_range(addr, 0, size, size);
	error = burn_range(0, 0, NVS_START, size);
	return error ? error : burn_range(0, NVS_END, size, size);
}

void esp32_burn(const char *path, bool keep_nvs)
{
	static char text[PATH_MAX_LEN + 256];
	const char *error;
	uint32_t    addr = 0, size;

	if (f_open(&file, path, FA_READ) != FR_OK) {
		ui_text(T("烧录程序"), T("打不开文件。请检查 SD 卡。"));
		return;
	}
	size  = f_size(&file);
	error = check(size, &addr);
	if (!error) {
		snprintf(text, sizeof(text), T("%s\n从 0x%x 写起。\n会覆盖 ESP32-S3 现有的程序。"), path, (unsigned)addr);
		if (!ui_confirm(T("烧录程序"), text)) {
			f_close(&file);
			return;
		}
		error = burn(addr, size, keep_nvs);
		rom_finish();
		hal_log("[esp] burn %s at 0x%lx: %s\n", path, (unsigned long)addr, error ? error : "ok");
	}
	f_close(&file);
	ui_text(T("烧录程序"), error ? error : T("已写入并校验，ESP32-S3 已重新启动。"));
}

static void burn_item(int i, char *left, char *right)
{
	strcpy(left, dir_list[i]->name);
	snprintf(right, UI_RIGHT, "%lu KB", (unsigned long)(dir_list[i]->size / 1024));
}

static void burn_page(void)
{
	static char path[PATH_MAX_LEN];
	struct ui_pos pos = {0, 0};
	int         i, n;
	bool        truncated;

	if (!fs_mount())
		return;
	n = dir_read(DIR_ESP, ".bin", &truncated);
	if (n <= 0) {
		ui_text(T("烧录程序"), T("SD 卡的 esp32 文件夹里没有 .bin 文件。"));
		return;
	}
	i = ui_list(T("烧录程序"), T("按下：烧录　K0：返回"), n, burn_item, &pos, 0);
	if (i < 0)
		return;
	strcpy(path, DIR_ESP);
	path_join(path, dir_list[i]->name);
	esp32_burn(path, false);
}

/* 返回 NULL 表示成功；*cancelled 表示用户中途取消 */
static const char *backup(uint32_t *size, bool *cancelled)
{
	uint8_t    want[16], got[16];
	struct md5 md5;
	uint32_t   pos;
	UINT       n;

	ui_message(T("备份程序"), T("正在连接…"));
	if (!rom_connect(size))
		return NO_ROM;
	if (!*size)
		return T("ESP32-S3 没有应答。");
	md5_init(&md5);
	for (pos = 0; pos < *size; pos += CHUNK) {
		ui_progress(T("备份程序"), T("1/2 读取（按 K0 取消）"), pos, *size);
		if (ui_event() == EV_BACK) {
			*cancelled = true;
			return NULL;
		}
		for (n = 0; n < CHUNK; n += ROM_READ)
			if (!rom_read(pos + n, chunk + n) && !rom_read(pos + n, chunk + n))
				return T("ESP32-S3 没有应答。");
		md5_add(&md5, chunk, CHUNK);
		if (f_write(&file, chunk, CHUNK, &n) != FR_OK || n != CHUNK)
			return T("写 SD 卡失败，可能空间不够。");
	}
	ui_progress(T("备份程序"), T("2/2 校验"), *size, *size);
	md5_end(&md5, want);
	return !rom_md5(0, *size, got) || memcmp(want, got, 16) ? T("校验不一致。") : NULL;
}

static void backup_page(void)
{
	char        path[40], text[256];
	const char *error;
	uint32_t    size      = 0;
	bool        cancelled = false;
	FRESULT     r         = FR_EXIST;

	if (!fs_mount())
		return;
	f_mkdir(DIR_ESP);
	for (int i = 1; i < 1000 && r == FR_EXIST; i++) {
		snprintf(path, sizeof(path), DIR_ESP "/backup-%d.bin", i);
		r = f_open(&file, path, FA_WRITE | FA_CREATE_NEW);
	}
	if (r != FR_OK) {
		ui_text(T("备份程序"), T("写 SD 卡失败，可能空间不够。"));
		return;
	}
	error = backup(&size, &cancelled);
	rom_finish();
	if (f_close(&file) != FR_OK && !error)
		error = T("写 SD 卡失败，可能空间不够。");
	if (error || cancelled)
		f_unlink(path); /* 不留下不完整的备份 */
	hal_log("[esp] backup %s, %lu bytes: %s\n", path, (unsigned long)size, cancelled ? "cancelled" : error ? error : "ok");
	if (cancelled)
		return;
	snprintf(text, sizeof(text), T("已保存并校验：\n%s，%d MB。\n要恢复时，在“烧录程序”里选它。"), path, (int)(size >> 20));
	ui_text(T("备份程序"), error ? error : text);
}

bool esp32_online(void)
{
	if (!attach(0) || !need_agent())
		return false;
	if (version < 2) {
		ui_text(TITLE, T("配套程序太旧，不能下载。\n请在“烧录程序”里写入新的 icepi-agent.bin。"));
		return false;
	}
	for (uint32_t t0 = hal_ms(); hal_ms() - t0 < 5000;) /* 刚上电时要等它自动重连 */
		if (read_wifi() && wifi.on)
			return true;
	join();
	return wifi.on;
}

/* ---------------------------------------------------------------- 菜单 */

static void menu_item(int i, char *left, char *right)
{
	static const char *const name[] = {"配套程序", "Wi-Fi", "引脚控制", "串口终端",
	                                   "通信测试", "烧录程序",   "备份程序", "重启 ESP32-S3"};
	strcpy(left, T(name[i]));
	if (i == 0 && version > 1)
		strcpy(right, agent_release);
	else if (i == 0 && version)
		strcpy(right, "V1");
	else if (i == 0)
		strcpy(right, T("没有"));
	else if (i == 1 && version)
		strcpy(right, wifi.on ? wifi.ssid : T("未连接"));
}

void app_esp32(void)
{
	struct ui_pos pos = {0, 0};
	int           i;

	if (!attach(0))
		return;
	for (;;) {
		if (version)
			read_wifi();
		i = ui_list(TITLE, HINT, 8, menu_item, &pos, 0);
		switch (i) {
		case 0:
			if (need_agent())
				ui_text(T("配套程序"), T("配套程序运行正常。"));
			break;
		case 1:
			if (need_agent())
				wifi_page();
			break;
		case 2:
			if (need_agent())
				pins_page();
			break;
		case 3:
			terminal();
			break;
		case 4:
			if (need_agent())
				test_link();
			break;
		case 5:
			burn_page();
			break;
		case 6:
			backup_page();
			break;
		case 7:
			esp_reset(false);
			break;
		default:
			usb_close();
			return;
		}
		if (i >= 5 && !attach(4000)) /* 复位过，重新连接 */
			return;
	}
}
