/* 文件管理：先选地址（Icepi Zero、ESP32-S3、USB 盘、局域网里的共享主机），再选存储位置，然后是内容 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apps.h"
#include "clock.h"
#include "drive.h"
#include "esp32.h"
#include "file.h"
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

void shorten(char *s, int width)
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

/* ---------------------------------------------------------------- 查看 */

static void view_text(const char *path, const struct entry *e)
{
	static char text[TEXT_MAX + 256];
	const char    *error;
	const uint8_t *data;
	int            n = 0, k;

	ui_message(e->name, T("正在读取…"));
	if (!(error = file_open(path, 0, TEXT_MAX))) {
		while ((k = file_read(&data))) {
			memcpy(text + n, data, k);
			n += k;
		}
		if (file_left())
			error = read_error(path);
		file_close();
	}
	strcpy(text + n, e->size > TEXT_MAX ? T("\n（文件过长，只显示前 64 KB）") : "");
	ui_text(e->name, error              ? error
	                 : memchr(text, 0, n) ? T("这不是文本文件。")
	                 : n                  ? text
	                                      : T("（空文件）"));
}

/* 整屏显示，按任意键返回 */
static void view_image(const char *path, const struct entry *e)
{
	const char       *error;
	enum image_result r = IMAGE_OK;

	ui_message(e->name, T("正在读取…"));
	if (!(error = file_open(path, 0, 0xFFFFFFFF))) {
		r = image_show(file_read);
		if (r == IMAGE_READ && file_left())
			error = read_error(path);
		else if (r == IMAGE_READ || r == IMAGE_BAD)
			error = T("打不开：图像格式不支持，或文件已损坏。");
		file_close();
	}
	if (error)
		ui_text(e->name, error);
	else if (r == IMAGE_OK)
		for (int ev = 0; ev != EV_OK && ev != EV_BACK;)
			ev = ui_wait();
}

/* ---------------------------------------------------------------- 文件和文件夹的操作 */

/* 打开 path 所在的盘；网络主机不用打开 */
static bool mount_for(const char *path)
{
	char     name[60];
	uint32_t sectors;

	return ON_NET(path) || (ON_USB(path) ? fs_mount_usb(name, sizeof(name), &sectors) > 0 : fs_try_mount());
}

/* path 是 top 本身，或者在它里面 */
static bool inside(const char *path, const char *top)
{
	int n = strlen(top);

	return !strncmp(path, top, n) && (!path[n] || path[n] == '/');
}

#define TREE_DEPTH 32 /* 最多几层文件夹 */

/* 正在处理的文件或文件夹。进出下一层时，路径跟着加长、截短 */
static struct {
	char from[PATH_MAX_LEN], to[PATH_MAX_LEN];
	/* 刚取到的一项 */
	char name[FF_LFN_BUF + 1];
	bool dir;
	DIR  dirs[TREE_DEPTH];
	/* 网络主机上的文件夹一次列 512 项：现在列着的是哪一层，从第几项起，共几项，后面还有没有；各层取到第几项 */
	int  listed, first, count, at[TREE_DEPTH];
	bool more;
	bool made; /* 复制文件夹时，最外面那个已由这里建好 */
	bool can_stop; /* 删除时按 K0 能停。清理半份、移动后删原来的不能停 */
} tree;

static bool open_dir(const char *path, int level)
{
	tree.at[level] = 0;
	tree.listed    = -1;
	return ON_NET(path) || f_opendir(&tree.dirs[level], path) == FR_OK;
}

/* 取文件夹 path 的下一项，包括隐藏的。没有了返回 false，出错时 *error 是原因。
 * deleting：取过的都已删掉，重新列时从头开始 */
static bool next_entry(const char *path, int level, bool deleting, const char **error)
{
	static FILINFO info;
	struct entry  *e;

	if (!ON_NET(path)) {
		if (f_readdir(&tree.dirs[level], &info) != FR_OK)
			*error = read_error(path);
		strcpy(tree.name, info.fname);
		tree.dir = info.fattrib & AM_DIR;
		return !*error && *tree.name;
	}
	if (tree.listed != level || (tree.at[level] == tree.first + tree.count && tree.more)) {
		if (deleting)
			tree.at[level] = 0;
		tree.first  = tree.at[level];
		tree.count  = net_list(path, true, tree.first, false, &tree.more, error);
		tree.listed = level;
		if (*error)
			return false;
	}
	if (tree.at[level] >= tree.first + tree.count)
		return false;
	e = dir_list[tree.at[level]++ - tree.first];
	strcpy(tree.name, e->name);
	tree.dir = e->dir;
	return true;
}

#define STOPPED T("已停止，没有留下不完整的内容。")
#define TOO_LONG T("路径太长，打不开。")
#define TOO_DEEP T("文件夹层数太多。")

/* 删除 path，文件夹连同里面的全部内容。出错或停下时返回原因，path 停在那一项 */
static const char *delete_tree(char *path, bool dir, int level)
{
	const char *error = NULL;
	int         len   = strlen(path);

	if (tree.can_stop && ui_back())
		return ""; /* 自己停的，不用说明 */
	if (dir) {
		if (level == TREE_DEPTH)
			return TOO_DEEP;
		if (!open_dir(path, level))
			return read_error(path);
		while (next_entry(path, level, true, &error)) {
			if (!path_join(path, tree.name))
				return TOO_LONG;
			if ((error = delete_tree(path, tree.dir, level + 1)))
				return error;
			path[len] = 0;
		}
	}
	return error ? error : file_remove(path);
}

static const char *job; /* 正在做什么，作进度页的标题 */

/* 复制和上传时的进度。一次要传很多的，每 0.2 秒画一次；返回 true 表示按了 K0，按得再短也不漏 */
static bool stopped(const char *text, uint32_t done, uint32_t total)
{
	static uint32_t drawn;
	bool            stop = ui_back();

	if (!done || hal_ms() - drawn >= 200) {
		ui_progress_stop(job, text, done, total);
		drawn = hal_ms();
		stop |= ui_back();
	}
	return stop;
}

static bool copying(uint32_t done, uint32_t total)
{
	return !stopped(T("正在读回校验…"), done, total);
}

/* 网络主机和 USB 盘都要用 USB，来回切换慢，所以有网络主机时一次读很多，读完再写 */
#define CHUNK 0x400000

/* 读文件 tree.from：从第 done 字节起的 n 字节，放到 buf。网络主机上的每次现开现关，别的已经打开了 */
static const char *read_part(uint8_t *buf, uint32_t done, uint32_t n, uint32_t size, const char *name)
{
	const bool     net   = ON_NET(tree.from);
	const char    *error = net ? file_open(tree.from, done, n) : NULL;
	const bool     opened = net && !error;
	const uint8_t *data;

	for (uint32_t got = 0, k; !error && got < n; got += k) {
		if (!(k = file_read(&data)) || k > n - got)
			error = read_error(tree.from);
		else
			memcpy(buf + got, data, k);
		if (!error && stopped(name, done + got / 2, size))
			error = STOPPED;
	}
	if (opened)
		file_close();
	return error;
}

/* 把文件 tree.from 复制成新文件 tree.to */
static const char *copy_file(void)
{
	const bool     net = ON_NET(tree.from);
	const char    *error = NULL;
	uint32_t       room, chunk = net || ON_NET(tree.to) ? CHUNK : 32768;
	uint8_t       *buf = hal_spare(&room);
	uint64_t       size;
	char           name[UI_LEFT];
	bool           dir, verified;

	if (chunk > room)
		chunk = room & ~0xFFFFu;
	if (file_stat(tree.from, &size, &dir, &error) <= 0)
		return error ? error : read_error(tree.from);
	if (size > 0xFFFFFFFF)
		return T("超过 4 GB 的文件不能复制。");
	snprintf(name, sizeof(name), "%s", strrchr(tree.to, '/') + 1);
	shorten(name, LCD_W - 40);
	if (!net && (error = file_open(tree.from, 0, 0xFFFFFFFF)))
		return error;
	error = store_open(tree.to, false);
	for (uint32_t done = 0, n; !error && done < size; done += n) {
		n     = size - done < chunk ? size - done : chunk;
		error = read_part(buf, done, n, size, name);
		for (uint32_t pos = 0, k; !error && pos < n; pos += k) {
			k     = n - pos < 32768 ? n - pos : 32768;
			error = store_write(buf + pos, k);
			if (!error && stopped(name, done + (n + pos + k) / 2, size))
				error = STOPPED;
		}
	}
	if (!net)
		file_close();
	if (!error)
		error = store_finish(true, copying, &verified);
	if (error) {
		store_abort();
	} else if (!verified) {
		file_remove(tree.to);
		error = STOPPED;
	}
	return error;
}

/* 把 tree.from 复制成 tree.to */
static const char *copy_tree(bool dir, int level)
{
	const char *error;
	int         from = strlen(tree.from), to = strlen(tree.to);

	if (!dir)
		return copy_file();
	if (level == TREE_DEPTH)
		return TOO_DEEP;
	if (ui_back())
		return STOPPED;
	if ((error = file_mkdir(tree.to)))
		return error;
	tree.made = true;
	if (!open_dir(tree.from, level))
		return read_error(tree.from);
	while (!error && next_entry(tree.from, level, false, &error)) {
		if (!path_join(tree.from, tree.name) || !path_join(tree.to, tree.name))
			error = TOO_LONG;
		else
			error = copy_tree(tree.dir, level + 1);
		tree.from[from] = tree.to[to] = 0;
	}
	return error;
}

/* 复制，失败时不留下半份 */
static const char *copy_all(bool dir)
{
	const char *error;
	int         to = strlen(tree.to);

	job = T("复制");
	ui_message(job, T("正在读取…"));
	tree.made = false;
	error     = copy_tree(dir, 0);
	if (error && tree.made) { /* 不是自己建的不能删 */
		tree.to[to] = 0;
		delete_tree(tree.to, true, 0);
	}
	return error;
}

/* 复制到另一张盘的根目录，同名的不覆盖 */
static void copy_over(const char *from, const struct entry *e)
{
	const bool  usb = !ON_USB(from); /* 目的地 */
	const char *error;

	ui_message(T("复制"), T("正在读取…"));
	snprintf(tree.from, sizeof(tree.from), "%s", from);
	snprintf(tree.to, sizeof(tree.to), "%s/%s", usb ? USB_ROOT : "", e->name);
	if (!mount_for(tree.to))
		error = read_error(tree.to);
	else
		error = copy_all(false);
	ui_text(T("复制"), error ? error : usb ? T("已复制到 USB 盘的根目录，并读回校验。") : T("已复制到 TF 卡的根目录，并读回校验。"));
}

/* ---- 上传到 Google Drive */

static struct {
	char     name[UI_LEFT];
	uint32_t done, size; /* done：正在传的这一段的开头 */
} up;

static bool uploading(uint32_t sent) /* 每一段先读后传，各算一半 */
{
	return !stopped(up.name, up.done + (sent - up.done) / 2 + (up.size - up.done < DRIVE_SMALL ? up.size - up.done : DRIVE_SMALL) / 2, up.size);
}

static bool waiting(uint32_t sent)
{
	return !ui_back();
}

static const char *upload_file(const char *name)
{
	const bool  net = ON_NET(tree.from);
	const char *error = NULL;
	uint32_t    room, n;
	uint8_t    *buf = hal_spare(&room); /* 有十几 MB */
	uint64_t    size;
	bool        dir, quit = false;

	if (file_stat(tree.from, &size, &dir, &error) <= 0)
		return error ? error : read_error(tree.from);
	if (size > 0xFFFFFFFF)
		return T("超过 4 GB 的文件不能复制。");
	error = drive_open(name, waiting, &quit);
	if (quit)
		return STOPPED;
	if (error || (!net && (error = file_open(tree.from, 0, 0xFFFFFFFF))))
		return error;
	up.size = size;
	up.done = 0;
	do {
		n     = size - up.done < DRIVE_SMALL ? size - up.done : DRIVE_SMALL;
		error = read_part(buf, up.done, n, size, up.name);
		if (!error)
			error = drive_write(buf, n, up.done + n == size, uploading, &quit);
		if (quit)
			error = STOPPED;
		up.done += n;
	} while (!error && up.done < size);
	if (!net)
		file_close();
	return error;
}

static void upload(const char *path, const struct entry *e)
{
	static char text[PATH_MAX_LEN + 256], name[FF_LFN_BUF + 1];
	const char *error;

	strcpy(name, e->name); /* 列表会更新 */
	strcpy(tree.from, path);
	snprintf(up.name, sizeof(up.name), "%s", name);
	shorten(up.name, LCD_W - 40);
	if (!esp32_online())
		return;
	job = T("上传到 Google Drive");
	ui_message(job, T("正在连接…"));
	error = upload_file(name);
	hal_log("[drive] %s: %s\n", path, error ? error : "verified");
	snprintf(text, sizeof(text), T("已上传，大小和 MD5 都对：\n%s\n%lu 字节"), name, (unsigned long)up.size);
	ui_text(job, error ? error : text);
}

/* 选了“复制”或“移动”的文件或文件夹，等着粘贴。path 为空表示没有 */
static struct {
	char path[PATH_MAX_LEN];
	bool dir, cut;
} clip;

static void forget(const char *path) /* path 已改名或删除 */
{
	if (inside(clip.path, path))
		*clip.path = 0;
}

/* path 指的已有同名的，就在名称后面加编号 */
static const char *free_name(char *path, bool dir)
{
	static char ext[FF_LFN_BUF + 1];
	const char *error = NULL;
	char       *name = strrchr(path, '/') + 1, *end = dir ? NULL : strrchr(name, '.');
	uint64_t    size;
	bool        is_dir;

	if (!end || end == name)
		end = path + strlen(path);
	snprintf(ext, sizeof(ext), "%s", end);
	for (int i = 2; file_stat(path, &size, &is_dir, &error) > 0 && i < 1000; i++)
		snprintf(end, path + PATH_MAX_LEN - end, " (%d)%s", i, ext);
	return error;
}

/* 把 clip 粘贴到文件夹 dir。成功返回 NULL，tree.to 是新的路径 */
static const char *paste(const char *dir)
{
	const bool  same = same_disk(dir, clip.path);
	const char *error;

	if (clip.dir && inside(dir, clip.path))
		return T("不能放进它自己里面。");
	strcpy(tree.to, dir);
	if (!path_join(tree.to, strrchr(clip.path, '/') + 1))
		return TOO_LONG;
	if (clip.cut && !strcmp(tree.to, clip.path))
		return T("它已经在这里了。");
	ui_message(T("粘贴"), T("正在读取…"));
	if (!same && !mount_for(clip.path))
		return read_error(clip.path);
	if ((error = free_name(tree.to, clip.dir)))
		return error;
	strcpy(tree.from, clip.path);
	if (clip.cut && same) {
		if ((error = file_move(tree.from, tree.to)))
			return error;
	} else {
		if ((error = copy_all(clip.dir)))
			return error;
		if (clip.cut && delete_tree(tree.from, clip.dir, 0)) {
			static char text[PATH_MAX_LEN + 256];
			snprintf(text, sizeof(text), T("已复制过来，但原来的没有删完：\n%s"), tree.from);
			*clip.path = 0;
			return text;
		}
	}
	if (clip.cut)
		*clip.path = 0;
	return NULL;
}

static void delete_entry(char *path, const struct entry *e)
{
	static char text[PATH_MAX_LEN + 768];
	const bool  dir   = e->dir; /* 列网络文件夹时 e 会被覆盖 */
	const char *title = dir ? T("删除") : T("删除文件");
	const char *error;

	snprintf(text, sizeof(text), dir ? T("文件夹和里面的全部内容都会删除，不能恢复：\n%s") : T("删除后不能恢复：\n%s"), e->name);
	if (!ui_confirm(title, text))
		return;
	forget(path);
	ui_frame(title, T("K0：停止"));
	gfx_text(20, 100, LCD_W - 40, T("正在删除…"), C_TEXT, 1);
	gfx_flush();
	tree.can_stop = true;
	error         = delete_tree(path, dir, 0);
	tree.can_stop = false;
	if (!error)
		return;
	if (dir)
		snprintf(text + snprintf(text, sizeof(text), T("删除没有完成，停在：\n%s"), path), 256, "\n%s", error);
	ui_text(title, dir ? text : error);
}

/* 让用户输入名称，接在文件夹 dir 后面成为 path。name 是原来的名称，光标停在第 cursor 个字节前 */
static bool ask_name(const char *title, const char *dir, char *name, int cursor, char *path)
{
	static const char bad[] = "\\ / : * ? \" < > |";
	static char       text[256];

	while (ui_input_at(title, name, FF_LFN_BUF + 1, cursor)) {
		cursor = strlen(name);
		strcpy(path, dir);
		if (!name[strspn(name, " ")] || *name == '.' || strpbrk(name, "\\/:*?\"<>|")) {
			snprintf(text, sizeof(text), T("名称不能为空，不能以 . 开头，也不能含有：\n%s"), bad);
			ui_text(title, text);
		} else if (!path_join(path, name)) {
			ui_text(title, T("路径太长，打不开。"));
		} else {
			return true;
		}
	}
	return false;
}

/* 新建文件或文件夹，path 是它的路径 */
static const char *create(const char *path, bool dir)
{
	const char *error;
	bool        verified;

	if (dir)
		return file_mkdir(path);
	error = store_open(path, false);
	if (!error)
		error = store_finish(false, NULL, &verified);
	if (error)
		store_abort();
	return error;
}

static enum action { RUN, BURN, IMAGE, TEXT, INFO, DELETE, TO_USB, TO_SD, EDIT, COPY, MOVE, PASTE, RENAME, NEW_FILE, NEW_DIR, UPLOAD } actions[9];

static void action_item(int i, char *left, char *right)
{
	static const char *const name[] = {"运行（重启进入）", "烧录到 ESP32-S3", "查看图像", "查看文本", "属性", "删除", "复制到 USB 盘", "复制到 TF 卡",
	                                   "编辑文本", "复制", "移动", "粘贴", "重命名", "新建文件", "新建文件夹", "上传到 Google Drive"};
	static char              text[FF_LFN_BUF + 1];

	strcpy(left, T(name[actions[i]]));
	if (actions[i] == PASTE) { /* 右边写要粘贴的是什么 */
		strcpy(text, strrchr(clip.path, '/') + 1);
		shorten(text, 160);
		strcpy(right, text);
	}
}

/* 短按文件。只有 SD 卡上的文件能运行和烧录；网络上的在这里只能看，改动用长按。place 是给人看的完整路径 */
static void file_menu(char *path, const char *place, const struct entry *e)
{
	struct ui_pos pos = {0, 0};
	const bool    net = ON_NET(path), card = !net && !ON_USB(path);
	int           i, n = 0;

	if (card && has_ext(e->name, ".bit"))
		actions[n++] = RUN;
	if (card && has_ext(e->name, ".bin"))
		actions[n++] = BURN;
	actions[n++] = has_ext(e->name, ".png") || has_ext(e->name, ".jpg") || has_ext(e->name, ".jpeg") ? IMAGE : TEXT;
	actions[n++] = INFO;
	if (!net) {
		actions[n++] = DELETE;
		actions[n++] = card ? TO_USB : TO_SD;
	}
	i = ui_list(e->name, T("按下：执行　K0：返回"), n, action_item, &pos, 0);
	if (i < 0)
		return;
	switch (actions[i]) {
	case RUN: run_bitstream(path); break;
	case BURN: esp32_burn(path, false); break;
	case IMAGE: view_image(path, e); break;
	case TEXT: view_text(path, e); break;
	case INFO: view_info(place, e); break;
	case TO_USB:
	case TO_SD: copy_over(path, e); break;
	default: delete_entry(path, e); break;
	}
}

/* 长按。e 是选中的一项，没有时为 NULL；dir 是所在的文件夹，粘贴和新建都在这里面。
 * 换了名称或多出一项时写进 focus，光标停在它上面 */
static void hold_menu(const char *dir, const char *place, const struct entry *e, char *focus)
{
	static char   path[PATH_MAX_LEN], name[FF_LFN_BUF + 1];
	struct ui_pos pos   = {0, 0};
	const char   *error = NULL, *title = e ? e->name : place;
	char         *dot;
	const bool    shares = ON_NET(dir) && !strchr(dir + 2, '/'); /* 列着的是共享名，只能复制出来 */
	int           i, n = 0;

	strcpy(path, dir);
	if (e && !path_join(path, e->name)) {
		ui_text(T("文件管理"), T("路径太长，打不开。"));
		return;
	}
	if (e && !e->dir)
		actions[n++] = EDIT;
	if (e)
		actions[n++] = COPY;
	if (e && !shares)
		actions[n++] = MOVE;
	if (!shares && *clip.path)
		actions[n++] = PASTE;
	if (e && !shares) {
		actions[n++] = RENAME;
		actions[n++] = DELETE;
	}
	if (!shares) {
		actions[n++] = NEW_FILE;
		actions[n++] = NEW_DIR;
	}
	if (e && !e->dir)
		actions[n++] = UPLOAD;
	if (!n || (i = ui_list(title, T("按下：执行　K0：返回"), n, action_item, &pos, 0)) < 0)
		return;
	title = T("新建文件");
	switch (actions[i]) {
	case EDIT:
		if (e->readonly)
			ui_text(e->name, T("文件是只读的，不能修改。"));
		else
			edit_text(path, e->name);
		break;
	case COPY:
	case MOVE:
		strcpy(clip.path, path);
		clip.dir  = e->dir;
		clip.cut  = actions[i] == MOVE;
		ui_text(clip.cut ? T("移动") : T("复制"), T("已记下。\n打开要放的文件夹，长按，选“粘贴”。"));
		break;
	case PASTE:
		title = T("粘贴");
		if (!(error = paste(dir)))
			strcpy(focus, strrchr(tree.to, '/') + 1);
		break;
	case RENAME:
		title = T("重命名");
		strcpy(name, e->name);
		dot = e->dir ? NULL : strrchr(name, '.');
		if (!ask_name(title, dir, name, dot ? dot - name : (int)strlen(name), tree.to) || !strcmp(name, e->name))
			break;
		if (!(error = file_move(path, tree.to))) {
			forget(path);
			strcpy(focus, name);
		}
		break;
	case DELETE: delete_entry(path, e); break;
	case UPLOAD: upload(path, e); break;
	case NEW_DIR: title = T("新建文件夹"); /* 往下 */
	default:
		strcpy(name, actions[i] == NEW_DIR ? "" : ".txt");
		if (ask_name(title, dir, name, 0, path) && !(error = create(path, actions[i] == NEW_DIR)))
			strcpy(focus, name);
		break;
	}
	if (error)
		ui_text(title, error);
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

/* ---------------------------------------------------------------- 浏览目录 */

static char *pick, *pick_shown; /* 正在选录到哪里：选好的文件夹和给人看的写法放到这里；平时 pick 为 NULL */
static bool  picked; /* 选好了，一级级退出 */
static int   head;   /* 列表第一行是“录到这里”时为 1 */

static void browse_item(int i, char *left, char *right)
{
	if (i < head)
		strcpy(left, T("录到这里"));
	else
		entry_item(i - head, left, right);
}

/* 从 root 开始逐级看：SD 卡是 "/"；USB 盘是 "1:/"，已挂载；网络主机是 "//IP"，它的第一级是共享名。
 * place 是标题里的名字。选位置时只列文件夹，第一行是“录到这里” */
static void browse(const char *root, const char *place)
{
	static char path[PATH_MAX_LEN], name[FF_LFN_BUF + 1], title[PATH_MAX_LEN + 64];
	/* 进入下级目录时记下各级的位置，返回时光标回到屏上原处 */
	static struct ui_pos levels[32];
	const int            top  = strlen(root);
	const char *const    tail = path + top - (root[top - 1] == '/'); /* 标题里 place 后面的部分 */
	const bool           net = ON_NET(root), card = !net && !ON_USB(root);
	int                  depth = 0;
	struct ui_pos        pos   = {.hold = true};

	if (card && !fs_mount())
		return;
	strcpy(path, root);
	name[0] = 0;

	for (;;) {
		const char *error = NULL;
		bool        truncated;
		int         n, i = -1, len = strlen(path);

		head = pick && !(net && len == top); /* 不能录到共享外面 */
		snprintf(title, sizeof(title), "%s%s", place, len > top ? tail : "");
		if (net) {
			ui_message(place, T("正在读取…"));
			n = net_list(path, false, 0, true, &truncated, &error);
			if (error)
				ui_text(place, error);
			if (n == -2)
				return;
		} else if ((n = dir_read(path, NULL, &truncated)) < 0) { /* 卡被拔出等：重新挂载，回到根目录 */
			if (!card) {
				ui_text(place, read_error(path));
				return;
			}
			if (!fs_mount())
				return;
			strcpy(path, root);
			pos   = (struct ui_pos){.hold = true};
			depth = 0;
			continue;
		}
		for (int k = 0; pick && k < n; k++) /* 文件夹排在前面 */
			if (!dir_list[k]->dir)
				n = k;
		for (int k = 0; *name && k < n; k++) /* 从下级回来，光标停在刚离开的目录上；新建等之后停在新的一项上 */
			if (!strcmp(dir_list[k]->name, name))
				pos.sel = k + head;
		name[0] = 0;
		i       = n < 0 ? -1 : ui_list(title,
		                               n + head == 0 ? T("空目录　长按：操作　K0：上一级")
		                               : truncated   ? T("前 512 项　长按：操作　K0：上一级")
		                                             : T("按下：打开　长按：操作　K0：上一级"),
		                               n + head, browse_item, &pos, 0);
		if (i == UI_HOLD) {
			i = pos.sel - head;
			hold_menu(path, title, i >= 0 && i < n ? dir_list[i] : NULL, name);
			continue;
		}
		if (i < 0) {
			char *slash = strrchr(path, '/');
			if (len == top)
				return;
			strcpy(name, slash + 1);
			if (slash - path < top)
				strcpy(path, root);
			else
				*slash = 0;
			pos = --depth < 32 ? levels[depth] : (struct ui_pos){.hold = true};
			continue;
		}
		if (head && i-- == 0) {
			strcpy(pick, path);
			strcpy(pick_shown, title);
			picked = true;
			return;
		}
		if (!path_join(path, dir_list[i]->name)) {
			ui_text(T("文件管理"), TOO_LONG);
			continue;
		}
		if (dir_list[i]->dir) {
			if (depth < 32)
				levels[depth] = pos;
			depth++;
			pos = (struct ui_pos){.hold = true};
			continue;
		}
		snprintf(title, sizeof(title), "%s%s", place, tail);
		file_menu(path, title, dir_list[i]);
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

	i += !!pick; /* 不能录到 Flash */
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
		i = ui_list("Icepi Zero", T("按下：打开　K0：返回"), 3 - !!pick, storage_item, &pos, 0);
		if (i >= 0)
			i += !!pick;
		if (i == 0)
			show_flash();
		else if (i == 1 && pick)
			*pick = 0, strcpy(pick_shown, "SDRAM"), picked = true;
		else if (i == 1)
			show_sdram();
		else if (i == 2)
			browse("/", SD_NAME);
		if (i < 0 || picked)
			return;
	}
}

static void usb_disk(void)
{
	ui_message(disk_name, T("正在读取…"));
	open_disk();
	if (disk > 0)
		browse(USB_ROOT "/", disk_name);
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
	const char   *error = NULL;
	bool          truncated;
	int           n;

	if (version < AGENT_FILES) {
		ui_text("ESP32-S3", NEED_AGENT);
		return;
	}
	while (ui_list("ESP32-S3", T("按下：打开　K0：返回"), 1, esp_item, &pos, 0) >= 0) {
		ui_message("ESP32-S3", T("正在读取…"));
		if ((n = agent_list("parts", false, &truncated, &error)) >= 0)
			show("ESP32-S3/Flash", n);
		else
			ui_text("ESP32-S3", error);
	}
}

/* 第一级的各行：Icepi Zero、ESP32-S3、USB 盘、各主机；没接的不列。
 * 选录到哪里时，ESP32-S3 那一行换成 Google Drive，经它上传 */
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
		strcpy(left, pick ? DRIVE_NAME : "ESP32-S3");
		strcpy(right, version < (pick ? AGENT_DRIVE : AGENT_FILES) ? T("要更新配套程序") : *esp_ip ? esp_ip : T("Wi-Fi 未连接"));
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

static void run(const char *title)
{
	struct ui_pos pos = {0, 0, true};
	char          ip[32], name[64];

	ui_message(title, T("正在连接…"));
	scan(true);
	for (;;) {
		int  host, i = ui_list(title, T("按下：打开　K0：返回"), 1 + esp + (disk >= 0) + n_hosts, address_item,
		                       &pos, 1000);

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
		case ESP:
			if (!pick)
				esp_board();
			else if (version < AGENT_DRIVE)
				ui_text(DRIVE_NAME, NEED_AGENT);
			else
				strcpy(pick, DRIVE_ROOT), strcpy(pick_shown, DRIVE_NAME), picked = true;
			break;
		case DISK: usb_disk(); break;
		case HOST:
			snprintf(ip, sizeof(ip), NET_ROOT "%s", hosts[host].ip); /* 列表会更新 */
			strcpy(name, hosts[host].name);
			browse(ip, name);
			break;
		}
		if (picked) {
			usb_close();
			return;
		}
		scan(false);
	}
}

void app_files(void)
{
	pick   = NULL;
	picked = false;
	run(T("文件管理"));
}

bool files_pick(char *dir, char *shown)
{
	pick       = dir;
	pick_shown = shown;
	picked     = false;
	run(T("录到"));
	pick = NULL;
	return picked;
}
