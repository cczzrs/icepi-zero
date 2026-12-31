/* 文件管理：先选地址（Icepi Zero、ESP32-S3、USB 盘、局域网里的共享主机），再选存储位置，然后是内容 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apps.h"
#include "clock.h"
#include "esp32.h"
#include "fs.h"
#include "hal.h"
#include "image.h"
#include "lang.h"
#include "resources.h"
#include "settings.h"
#include "store.h"
#include "ui.h"
#include "usbhost.h"

#define SD_NAME  "TF Card"
#define TEXT_MAX 65536 /* 文本文件最多显示的字节数 */

/* ---------------------------------------------------------------- 列表的一行：名称、大小、更新日期 */

static void size_text(char *out, uint64_t size)
{
	static const char unit[] = "KMG";
	int               u      = -1;

	for (; size >= 1024 && u < 2; u++)
		size /= 1024;
	if (u < 0)
		snprintf(out, UI_RIGHT, "%u B", (unsigned)size);
	else
		snprintf(out, UI_RIGHT, "%u %cB", (unsigned)size, unit[u]);
}

/* 太长的名称省略中间：同一批文件往往只有末尾的编号不同 */
static void shorten(char *s, int width)
{
	int         w    = gfx_text_width(s), head = 0;
	const char *tail = s, *p = s, *end = s;

	if (w <= width)
		return;
	while (w > (width - 8) / 2)
		w -= gfx_char_width(utf8_next(&tail));
	while ((head += gfx_char_width(utf8_next(&p))) <= width - 8 - w)
		end = p;
	s += end - s;
	memmove(s + 3, tail, strlen(tail) + 1);
	memcpy(s, "\xE2\x80\xA6", 3); /* 省略号 */
}

static void entry_item(int i, char *left, char *right)
{
	const struct entry *e    = dir_list[i];
	const char         *from = right;

	strcpy(left, e->name);
	if (e->dir)
		strcpy(right, T("目录 >"));
	else
		size_text(right, e->size);
	right += strlen(right);
	if (e->time)
		snprintf(right, 12, " %02u-%02u-%02u", (unsigned)((e->time >> 25) + 1980) % 100, (unsigned)(e->time >> 21 & 15),
		        (unsigned)(e->time >> 16 & 31));
	else if (!e->dir)
		strcpy(right, " -");
	shorten(left, LCD_W - 30 - gfx_text_width(from)); /* 与 ui_list 留的宽度相同 */
}

/* 属性。place 是所在的位置，name 是其中的名字 */
static void view_info(const char *place, const struct entry *e)
{
	static char text[2 * PATH_MAX_LEN + 256];
	char        time[24] = "-";
	uint32_t    t        = e->time;

	if (t)
		snprintf(time, sizeof(time), "%u-%02u-%02u %02u:%02u", (unsigned)(t >> 25) + 1980, (unsigned)(t >> 21 & 15),
		         (unsigned)(t >> 16 & 31), (unsigned)(t >> 11 & 31), (unsigned)(t >> 5 & 63));
	snprintf(text, sizeof(text), T("路径：%s\n大小：%llu 字节\n更新：%s\n只读：%s"), place, (unsigned long long)e->size, time,
	         e->readonly ? T("是") : T("否"));
	ui_text(T("属性"), text);
}

/* ---------------------------------------------------------------- 读文件：SD 卡、USB 盘上的，或者网络主机上的 */

/* 文件由 ip 和 path 指出：ip 为 NULL 时是 SD 卡，path 以 USB_ROOT 开头则是 USB 盘；否则是网络主机，path 里先是共享名 */
#define ON_USB(path) (*(path) != '/')

static struct {
	bool     net;
	uint32_t left; /* 还没读出的字节数 */
	FIL      file;
	uint8_t  buf[32768];
} src;

#define NET_ERROR(line) (!strcmp(line, "err denied") ? T("打不开：要用户名和密码。\n现在只能打开不用密码的共享。") \
                                                     : T("打不开。请检查网络和共享设置。"))

static const char *read_error(const char *ip, const char *path)
{
	return ip             ? T("打不开。请检查网络和共享设置。")
	       : ON_USB(path) ? T("读取失败。请检查 USB 盘。")
	                      : T("读取失败。请检查 SD 卡。");
}

/* 只读前 limit 字节。成功返回 NULL，否则返回原因 */
static const char *src_open(const char *ip, const char *path, uint32_t limit)
{
	static char hex[2 * PATH_MAX_LEN];
	char        line[256];
	bool        ok;

	src.net = ip;
	src.left = 0;
	if (!ip) {
		if (f_open(&src.file, path, FA_READ) != FR_OK)
			return read_error(ip, path);
		src.left = f_size(&src.file) < limit ? f_size(&src.file) : limit;
		return NULL;
	}
	line[0] = 0;
	to_hex(path + 1, hex);
	if (!agent_send("read %s %s %u", ip, hex, (unsigned)limit) || !agent_line(line, sizeof(line), 15000, &ok) ||
	    sscanf(line, "size %u", (unsigned *)&src.left) != 1)
		return NET_ERROR(line);
	return NULL;
}

/* 读下一段，让 *data 指向它，返回字节数。读完或出错返回 0，出错时 src.left 不为 0 */
static int src_read(const uint8_t **data)
{
	UINT n = 0, want = src.net ? 1024 : sizeof(src.buf); /* 网络慢，每次少读些，图像出得快 */

	*data = src.buf;
	if (want > src.left)
		want = src.left;
	if (!src.net) {
		if (f_read(&src.file, src.buf, want, &n) != FR_OK)
			n = 0;
	} else {
		for (uint32_t t0 = hal_ms(); n < want && hal_ms() - t0 < 10000;)
			for (int c; n < want && (c = agent_byte()) >= 0;)
				src.buf[n++] = c;
		if (n < want)
			n = 0;
	}
	src.left -= n;
	return n;
}

static void src_close(void)
{
	if (!src.net)
		f_close(&src.file);
	else if (src.left || !agent_do(1000))
		agent_abort();
}

static void view_text(const char *ip, const char *path, const struct entry *e)
{
	static char text[TEXT_MAX + 256];
	const char    *error;
	const uint8_t *data;
	int            n = 0, k;

	ui_message(e->name, T("正在读取…"));
	if (!(error = src_open(ip, path, TEXT_MAX))) {
		while ((k = src_read(&data))) {
			memcpy(text + n, data, k);
			n += k;
		}
		if (src.left)
			error = read_error(ip, path);
		src_close();
	}
	strcpy(text + n, e->size > TEXT_MAX ? T("\n（文件过长，只显示前 64 KB）") : "");
	ui_text(e->name, error              ? error
	                 : memchr(text, 0, n) ? T("这不是文本文件。")
	                 : n                  ? text
	                                      : T("（空文件）"));
}

/* 整屏显示，按任意键返回 */
static void view_image(const char *ip, const char *path, const struct entry *e)
{
	const char       *error;
	enum image_result r = IMAGE_OK;

	ui_message(e->name, T("正在读取…"));
	if (!(error = src_open(ip, path, 0xFFFFFFFF))) {
		r = image_show(src_read);
		if (r == IMAGE_READ && src.left)
			error = read_error(ip, path);
		else if (r == IMAGE_READ || r == IMAGE_BAD)
			error = T("打不开：图像格式不支持，或文件已损坏。");
		src_close();
	}
	if (error)
		ui_text(e->name, error);
	else if (r == IMAGE_OK)
		for (int ev = 0; ev != EV_OK && ev != EV_BACK;)
			ev = ui_wait();
}

/* ---------------------------------------------------------------- 文件的操作 */

static void delete_file(const char *path, const char *name)
{
	static char text[PATH_MAX_LEN + 512];
	FRESULT     r;

	snprintf(text, sizeof(text), T("删除后不能恢复：\n%s"), name);
	if (!ui_confirm(T("删除文件"), text))
		return;
	r = f_unlink(path);
	if (r != FR_OK)
		ui_text(T("删除文件"), r == FR_DENIED ? T("没有删除：文件是只读的。") : ON_USB(path) ? T("删除失败。请检查 USB 盘。") : T("删除失败。请检查 SD 卡。"));
}

static bool copying(uint32_t done, uint32_t total)
{
	ui_progress(T("复制"), T("正在读回校验…"), done, total);
	return true;
}

/* 复制到另一张盘的根目录，同名的不覆盖 */
static void copy_file(const char *from, const struct entry *e)
{
	static char    to[PATH_MAX_LEN];
	const bool     usb = !ON_USB(from); /* 目的地 */
	const char    *error;
	const uint8_t *data;
	uint32_t       done = 0, sectors;
	char           name[60];
	bool           verified;
	int            n;

	if (e->size > 0xFFFFFFFF) {
		ui_text(T("复制"), T("超过 4 GB 的文件不能复制。"));
		return;
	}
	ui_message(T("复制"), T("正在读取…"));
	if (usb ? fs_mount_usb(name, sizeof(name), &sectors) <= 0 : !fs_try_mount()) {
		ui_text(T("复制"), usb ? T("读取失败。请检查 USB 盘。") : T("读取失败。请检查 SD 卡。"));
		return;
	}
	snprintf(to, sizeof(to), "%s/%s", usb ? USB_ROOT : "", e->name);
	if (!(error = src_open(NULL, from, 0xFFFFFFFF))) {
		error = store_open(to);
		while (!error && (n = src_read(&data))) {
			ui_progress(T("复制"), e->name, done, e->size);
			error = store_write(data, n);
			done += n;
		}
		if (!error && src.left)
			error = read_error(NULL, from);
		src_close();
		if (!error)
			error = store_finish(true, copying, &verified);
		if (error)
			store_abort();
	}
	ui_text(T("复制"), error ? error : usb ? T("已复制到 USB 盘的根目录，并读回校验。") : T("已复制到 TF 卡的根目录，并读回校验。"));
}

static enum action { RUN, BURN, IMAGE, TEXT, INFO, DELETE, TO_USB, TO_SD } actions[5];

static void action_item(int i, char *left, char *right)
{
	static const char *const name[] = {"运行（重启进入）", "烧录到 ESP32-S3", "查看图像", "查看文本", "属性", "删除", "复制到 USB 盘", "复制到 TF 卡"};
	strcpy(left, T(name[actions[i]]));
}

/* 只有 SD 卡上的文件能运行和烧录；SD 卡和 USB 盘上的能复制、删除；网络上的只能看。place 是给人看的完整路径 */
static void file_menu(const char *ip, const char *path, const char *place, const struct entry *e)
{
	struct ui_pos pos = {0, 0};
	bool          card = !ip && !ON_USB(path);
	int           i, n = 0;

	if (card && has_ext(e->name, ".bit"))
		actions[n++] = RUN;
	if (card && has_ext(e->name, ".bin"))
		actions[n++] = BURN;
	actions[n++] = has_ext(e->name, ".png") || has_ext(e->name, ".jpg") || has_ext(e->name, ".jpeg") ? IMAGE : TEXT;
	actions[n++] = INFO;
	if (!ip) {
		actions[n++] = DELETE;
		actions[n++] = card ? TO_USB : TO_SD;
	}
	i = ui_list(e->name, T("按下：执行　K0：返回"), n, action_item, &pos, 0);
	if (i < 0)
		return;
	switch (actions[i]) {
	case RUN: run_bitstream(path); break;
	case BURN: esp32_burn(path, false); break;
	case IMAGE: view_image(ip, path, e); break;
	case TEXT: view_text(ip, path, e); break;
	case INFO: view_info(place, e); break;
	case TO_USB:
	case TO_SD: copy_file(path, e); break;
	case DELETE: delete_file(path, e->name); break;
	}
}

/* ---------------------------------------------------------------- 经 ESP32-S3 取得的内容 */

#define NEED_AGENT T("ESP32-S3 的配套程序没有应答或太旧。\n请在“自定义程序 → 系统镜像”里更新它。")

static int  version; /* 配套程序的版本，0 = 没有应答 */
static bool esp;     /* 接着 ESP32-S3 */

static struct {
	char ip[16], name[64];
} hosts[16]; /* 局域网里有共享文件的主机 */
static int  n_hosts;
static char esp_ip[16]; /* 没连 Wi-Fi 时为空 */

static bool read_hosts(void)
{
	char line[256], hex[128];
	int  on = 0, n = 0;
	bool ok;

	if (!agent_send("hosts"))
		return false;
	while (agent_line(line, sizeof(line), 500, &ok)) {
		if (sscanf(line, "hosts %d %15s", &on, esp_ip) == 2)
			continue;
		if (n < 16 && sscanf(line, "host %15s %127s", hosts[n].ip, hex) == 2) {
			from_hex(hex, hosts[n].name, sizeof(hosts[0].name));
			if (!*hosts[n].name)
				strcpy(hosts[n].name, hosts[n].ip);
			n++;
		}
	}
	n_hosts = n;
	if (!on)
		esp_ip[0] = 0;
	return ok;
}

/* 两个 USB 口的电平：变了说明插拔过 */
static int plugged(void)
{
	return hal_usb_line(0) | hal_usb_line(1) << 2;
}

static int      disk; /* USB 盘：-1 没有，0 有但打不开，1 能打开 */
static char     disk_name[64];
static uint32_t disk_sectors; /* 读不了时为 0 */

static void open_disk(void)
{
	char name[60];

	disk = fs_mount_usb(name, sizeof(name), &disk_sectors);
	if (disk < 0)
		return;
	if (!*name)
		strcpy(name, T("USB 设备"));
	snprintf(disk_name, sizeof(disk_name), "%s%s", strncmp(name, "USB", 3) ? "USB " : "", name);
}

/* 每秒一次：查 USB 盘和 ESP32-S3 还在不在，更新主机列表 */
static void scan(bool first)
{
	static int last, tries;
	int        lines = plugged(), devices = (hal_usb_line(0) == 1) + (hal_usb_line(1) == 1);
	bool       settled;

	if (first || lines != last) { /* 刚进来，或插拔过 */
		version = tries = esp = 0;
		disk = -1;
	}
	last = lines;
	/* 刚插上的设备可能还没准备好，没认出来的多试几次 */
	settled = version >= AGENT_FILES && (tries == 3 || devices == esp + (disk >= 0));
	if (settled && read_hosts())
		return;
	if (settled) /* 复位过，重新连接 */
		tries = 0;
	n_hosts = 0;
	if (tries == 3)
		return;
	tries++;
	if (disk < 0)
		open_disk();
	esp     = usb_open() == USB_ESP32S3; /* 每次只能用一个 USB 设备，所以放在最后 */
	version = esp ? agent_version(300) : 0;
	if (version >= AGENT_FILES)
		read_hosts();
}

/* 执行一条列目录的命令，结果放进 dir_list。返回项数；出错时说明原因，连不上返回 -2，其他返回 -1 */
static int read_remote(const char *title, const char *command, bool sort, bool *truncated)
{
	char line[640];
	int  n     = 0;
	bool ok;

	*truncated = false;
	ui_message(title, T("正在读取…"));
	line[0] = 0;
	if (agent_send("%s", command))
		while (agent_line(line, sizeof(line), 15000, &ok)) {
			struct entry *e;
			char         *p = line + 6;

			if (strncmp(line, "entry ", 6))
				continue;
			if (n == DIR_MAX) {
				*truncated = true;
				continue;
			}
			e           = dir_item(n);
			e->dir      = strtoul(p, &p, 10);
			e->readonly = strtoul(p, &p, 10);
			e->size     = strtoull(p, &p, 10);
			e->time     = fat_time(strtoul(p, &p, 10));
			from_hex(p + (*p == ' '), e->name, sizeof(e->name));
			if (sort)
				dir_sort(n);
			n++;
		}
	if (!strcmp(line, "ok"))
		return n;
	ui_text(title, NET_ERROR(line));
	return strcmp(line, "err denied") && strcmp(line, "err missing") ? -2 : -1;
}

/* ---------------------------------------------------------------- 浏览目录 */

/* 网络主机的 ip 不为 NULL，它的第一级是共享名；usb 是 USB 盘，已挂载；其余是 SD 卡。place 是标题里的名字 */
static void browse(const char *ip, bool usb, const char *place)
{
	static char  full[PATH_MAX_LEN + 2] = USB_ROOT; /* USB 盘用全部，其余用 path */
	char *const  path = full + 2, *const file = usb ? full : path;
	static char  name[FF_LFN_BUF + 1], title[PATH_MAX_LEN + 64], command[2 * PATH_MAX_LEN + 32];
	/* 进入下级目录时记下各级的位置，返回时光标回到屏上原处 */
	static struct ui_pos levels[32];
	int                  depth = 0;
	struct ui_pos        pos   = {0, 0};

	if (!ip && !usb && !fs_mount())
		return;
	strcpy(path, "/");
	name[0] = 0;

	for (;;) {
		bool truncated;
		int  n, i = -1, len = strlen(path);

		snprintf(title, sizeof(title), "%s%s", place, len > 1 ? path : "");
		if (ip) {
			i = snprintf(command, sizeof(command), "ls %s ", ip);
			to_hex(path + 1, command + i);
			n = read_remote(place, command, true, &truncated);
			if (n == -2)
				return;
		} else if ((n = dir_read(file, NULL, &truncated)) < 0) { /* 卡被拔出等：重新挂载，回到根目录 */
			if (usb) {
				ui_text(place, read_error(ip, file));
				return;
			}
			if (!fs_mount())
				return;
			strcpy(path, "/");
			pos   = (struct ui_pos){0, 0};
			depth = 0;
			continue;
		}
		for (int k = 0; *name && k < n; k++) /* 从下级回来，光标停在刚离开的目录上 */
			if (!strcmp(dir_list[k]->name, name))
				pos.sel = k;
		name[0] = 0;
		i       = n < 0 ? -1 : ui_list(title,
		                               n == 0      ? T("空目录　K0：上一级")
		                               : truncated ? T("只列出前 512 项　K0：上一级")
		                                           : T("按下：打开　K0：上一级"),
		                               n, entry_item, &pos, 0);
		if (i < 0) {
			char *slash = strrchr(path, '/');
			if (len == 1)
				return;
			strcpy(name, slash + 1);
			slash[slash == path] = 0;
			pos = --depth < 32 ? levels[depth] : (struct ui_pos){0, 0};
			continue;
		}
		if (!path_join(path, dir_list[i]->name)) {
			ui_text(T("文件管理"), T("路径太长，打不开。"));
			continue;
		}
		if (dir_list[i]->dir) {
			if (depth < 32)
				levels[depth] = pos;
			depth++;
			pos = (struct ui_pos){0, 0};
			continue;
		}
		snprintf(title, sizeof(title), "%s%s", place, path);
		file_menu(ip, file, title, dir_list[i]);
		path[len] = 0;
	}
}

/* ---------------------------------------------------------------- Flash 分区和 SDRAM：只能看 */

static void show(const char *title, int n)
{
	static char   path[PATH_MAX_LEN];
	struct ui_pos pos = {0, 0};
	int           i;

	while ((i = ui_list(title, T("按下：属性　K0：返回"), n, entry_item, &pos, 0)) >= 0) {
		snprintf(path, sizeof(path), "%s/%s", title, dir_list[i]->name);
		view_info(path, dir_list[i]);
	}
}

static void add(int n, const char *name, uint32_t size, uint32_t time)
{
	struct entry *e = dir_item(n);

	strcpy(e->name, name);
	e->size     = size;
	e->time     = fat_time(time);
	e->readonly = true;
}

static void show_flash(void)
{
	uint32_t system = settings.updated[AREA_SYSTEM];

	add(0, T("系统比特流"), FIRMWARE_ADDR - SYSTEM_ADDR, system);
	add(1, T("系统固件"), SYSTEM_SIZE - FIRMWARE_ADDR, system);
	add(2, T("程序区"), APP_SIZE, settings.updated[AREA_APP]);
	add(3, T("系统设置"), 0x10000, settings.updated[AREA_SETTINGS]);
	show("Icepi Zero/Flash", 4);
}

static void show_sdram(void)
{
	uint32_t now = clock_now(), used = hal_ram_used();

	add(0, T("系统固件"), used - sizeof(fb), now ? now - hal_ms() / 1000 : 0); /* 开机时载入 */
	add(1, T("屏幕画面"), sizeof(fb), now);
	add(2, T("录制用的内存"), hal_ring_size(), 0);
	add(3, T("空闲"), RES_SDRAM_MB * 1024 * 1024 - used - hal_ring_size(), 0);
	show("Icepi Zero/SDRAM", 4);
}

/* ---------------------------------------------------------------- 前两级：地址、存储位置 */

static char sd_size[UI_RIGHT];

static void storage_item(int i, char *left, char *right)
{
	static const char *const name[] = {"Flash", "SDRAM", SD_NAME};

	strcpy(left, name[i]);
	if (i == 2)
		strcpy(right, sd_size);
	else
		snprintf(right, UI_RIGHT, "%d MB", i ? RES_SDRAM_MB : RES_FLASH_MB);
}

static void board(void)
{
	struct ui_pos pos = {0, 0};
	int           i;

	for (;;) {
		ui_message("Icepi Zero", T("正在读取 SD 卡…"));
		if (fs_try_mount())
			size_text(sd_size, (uint64_t)hal_sd_sectors() * 512);
		else
			strcpy(sd_size, T("无卡或不可读"));
		i = ui_list("Icepi Zero", T("按下：打开　K0：返回"), 3, storage_item, &pos, 0);
		if (i == 0)
			show_flash();
		else if (i == 1)
			show_sdram();
		else if (i == 2)
			browse(NULL, false, SD_NAME);
		else
			return;
	}
}

static void usb_disk(void)
{
	ui_message(disk_name, T("正在读取…"));
	open_disk();
	if (disk > 0)
		browse(NULL, true, disk_name);
	else
		ui_text(disk_name, disk < 0 || !disk_sectors ? T("读取失败。请检查 USB 盘。")
		                                             : T("打不开：没有 FAT32 或 exFAT 分区。"));
}

static void esp_item(int i, char *left, char *right)
{
	strcpy(left, "Flash");
}

static void esp_board(void)
{
	struct ui_pos pos = {0, 0};
	bool          truncated;
	int           n;

	if (version < AGENT_FILES) {
		ui_text("ESP32-S3", NEED_AGENT);
		return;
	}
	while (ui_list("ESP32-S3", T("按下：打开　K0：返回"), 1, esp_item, &pos, 0) >= 0)
		if ((n = read_remote("ESP32-S3", "parts", false, &truncated)) >= 0)
			show("ESP32-S3/Flash", n);
}

/* 第一级的各行：Icepi Zero、ESP32-S3、USB 盘、各主机；没接的不列 */
enum { BOARD, ESP, DISK, HOST };

static int address(int i, int *host)
{
	if (i == 0)
		return BOARD;
	if (esp && i == 1)
		return ESP;
	if (disk >= 0 && i == 1 + esp)
		return DISK;
	*host = i - 1 - esp - (disk >= 0);
	return HOST;
}

static void address_item(int i, char *left, char *right)
{
	int host;

	switch (address(i, &host)) {
	case BOARD: strcpy(left, "Icepi Zero"); break;
	case ESP:
		strcpy(left, "ESP32-S3");
		strcpy(right, version < AGENT_FILES ? T("要更新配套程序") : *esp_ip ? esp_ip : T("Wi-Fi 未连接"));
		break;
	case DISK:
		strcpy(left, disk_name);
		if (disk_sectors)
			size_text(right, (uint64_t)disk_sectors * 512);
		else
			strcpy(right, T("无卡或不可读"));
		break;
	case HOST:
		strcpy(left, hosts[host].name);
		strcpy(right, hosts[host].ip);
		break;
	}
	shorten(left, LCD_W - 30 - gfx_text_width(right));
}

void app_files(void)
{
	struct ui_pos pos = {0, 0, true};
	char          ip[16], name[64];

	ui_message(T("文件管理"), T("正在连接…"));
	scan(true);
	for (;;) {
		int  host, i = ui_list(T("文件管理"), T("按下：打开　K0：返回"), 1 + esp + (disk >= 0) + n_hosts, address_item,
		                       &pos, 1000);
		bool again = false;

		if (i == UI_REFRESH) {
			scan(false);
			continue;
		}
		if (i < 0) {
			usb_close();
			return;
		}
		switch (address(i, &host)) {
		case BOARD: board(); break;
		case ESP: esp_board(); break;
		case DISK:
			usb_disk();
			again = true; /* 要重新连接 ESP32-S3 */
			break;
		case HOST:
			strcpy(ip, hosts[host].ip); /* 列表会更新 */
			strcpy(name, hosts[host].name);
			browse(ip, false, name);
			break;
		}
		scan(again);
	}
}
