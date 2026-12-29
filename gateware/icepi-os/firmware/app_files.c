/* 文件管理 */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "fs.h"
#include "lang.h"
#include "ui.h"

#define TEXT_MAX 65536 /* 文本文件最多显示的字节数 */

static void size_text(char *out, FSIZE_t size)
{
	if (size < 1024)
		snprintf(out, UI_RIGHT, "%lu B", (unsigned long)size);
	else if (size < 1024 * 1024)
		snprintf(out, UI_RIGHT, "%lu KB", (unsigned long)(size / 1024));
	else
		snprintf(out, UI_RIGHT, "%lu MB", (unsigned long)(size / (1024 * 1024)));
}

static void entry_item(int i, char *left, char *right)
{
	strcpy(left, dir_list[i]->name);
	if (dir_list[i]->dir)
		strcpy(right, T("目录 >"));
	else
		size_text(right, dir_list[i]->size);
}

static void view_text(const char *path, const char *name)
{
	static char text[TEXT_MAX + 256];
	static FIL  file;
	UINT        n = 0;
	FRESULT     r = f_open(&file, path, FA_READ);

	if (r == FR_OK) {
		r = f_read(&file, text, TEXT_MAX, &n);
		if (r == FR_OK && f_size(&file) > n)
			strcpy(text + n, T("\n（文件过长，只显示前 64 KB）"));
		else
			text[n] = 0;
		f_close(&file);
	}
	if (r != FR_OK)
		ui_text(name, T("读取失败。请检查 SD 卡。"));
	else if (memchr(text, 0, n))
		ui_text(name, T("这不是文本文件。"));
	else
		ui_text(name, n ? text : T("（空文件）"));
}

static void view_info(const char *path)
{
	static FILINFO info;
	static char    text[PATH_MAX_LEN + 512];

	if (f_stat(path, &info) != FR_OK) {
		ui_text(T("属性"), T("读取失败。请检查 SD 卡。"));
		return;
	}
	snprintf(text, sizeof(text), T("路径：%s\n大小：%lu 字节\n修改：%d-%02d-%02d %02d:%02d\n只读：%s"),
	         path, (unsigned long)info.fsize, 1980 + (info.fdate >> 9), info.fdate >> 5 & 15,
	         info.fdate & 31, info.ftime >> 11, info.ftime >> 5 & 63,
	         info.fattrib & AM_RDO ? T("是") : T("否"));
	ui_text(T("属性"), text);
}

static void delete_file(const char *path, const char *name)
{
	static char text[PATH_MAX_LEN + 512];
	FRESULT     r;

	snprintf(text, sizeof(text), T("删除后不能恢复：\n%s"), name);
	if (!ui_confirm(T("删除文件"), text))
		return;
	r = f_unlink(path);
	if (r != FR_OK)
		ui_text(T("删除文件"), r == FR_DENIED ? T("没有删除：文件是只读的。") : T("删除失败。请检查 SD 卡。"));
}

static enum { PLAIN, BIT, BIN } menu_kind; /* .bit、.bin 比其他文件多第一项 */

static void action_item(int i, char *left, char *right)
{
	static const char *const name[] = {"运行（重启进入）", "查看文本", "属性", "删除"};
	strcpy(left, menu_kind == BIN && i == 0 ? T("烧录到 ESP32-S3") : T(name[menu_kind ? i : i + 1]));
}

static void file_menu(const char *path, const char *name)
{
	struct ui_pos pos = {0, 0};
	int           i;

	menu_kind = has_ext(name, ".bit") ? BIT : has_ext(name, ".bin") ? BIN : PLAIN;
	i         = ui_list(name, T("按下：执行　K0：返回"), menu_kind ? 4 : 3, action_item, &pos, 0);
	if (i < 0)
		return;
	switch (menu_kind ? i : i + 1) {
	case 0:
		if (menu_kind == BIT)
			run_bitstream(path);
		else
			esp32_burn(path, false);
		break;
	case 1:
		view_text(path, name);
		break;
	case 2:
		view_info(path);
		break;
	case 3:
		delete_file(path, name);
		break;
	}
}

void app_files(void)
{
	static char path[PATH_MAX_LEN];
	static char name[FF_LFN_BUF + 1];
	/* 进入下级目录时记下各级的位置，返回时光标回到屏上原处 */
	static struct ui_pos levels[32];
	int                  depth = 0;
	struct ui_pos        pos   = {0, 0};

	if (!fs_mount())
		return;
	strcpy(path, "/");

	for (;;) {
		bool truncated;
		int  n = dir_read(path, NULL, &truncated), i, len;

		if (n < 0) { /* 卡被拔出等：重新挂载，回到根目录 */
			if (!fs_mount())
				return;
			strcpy(path, "/");
			pos   = (struct ui_pos){0, 0};
			depth = 0;
			continue;
		}
		i = ui_list(path,
		            n == 0      ? T("空目录　K0：上一级")
		            : truncated ? T("只列出前 512 项　K0：上一级")
		                        : T("按下：打开　K0：上一级"),
		            n, entry_item, &pos, 0);
		len = strlen(path);
		if (i < 0) {
			char *slash = strrchr(path, '/');
			if (len == 1)
				return;
			/* 回到上一级，光标停在刚离开的目录上 */
			strcpy(name, slash + 1);
			slash[slash == path] = 0;
			n   = dir_read(path, NULL, &truncated);
			pos = --depth < 32 ? levels[depth] : (struct ui_pos){0, 0};
			for (int k = 0; k < n; k++)
				if (!strcmp(dir_list[k]->name, name))
					pos.sel = k;
			continue;
		}
		strcpy(name, dir_list[i]->name);
		if (!path_join(path, name)) {
			ui_text(T("文件管理"), T("路径太长，打不开。"));
			continue;
		}
		if (dir_list[i]->dir) {
			if (depth < 32)
				levels[depth] = pos;
			depth++;
			pos = (struct ui_pos){0, 0};
		} else {
			file_menu(path, name);
			path[len] = 0;
		}
	}
}
