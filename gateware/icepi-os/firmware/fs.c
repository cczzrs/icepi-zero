#include "fs.h"

#include <string.h>

#include "diskio.h"
#include "hal.h"
#include "lang.h"
#include "ui.h"
#include "usbhost.h"

/* ---------------------------------------------------------------- FatFs 底层接口 */

enum { SD, USB }; /* 与 USB_ROOT 里的编号一致 */
static DSTATUS status[2] = {STA_NOINIT, STA_NOINIT};

static DSTATUS disk_init(BYTE drv)
{
	status[drv] = drv == USB || hal_sd_init() ? 0 : STA_NOINIT; /* USB 盘已由 fs_mount_usb 打开 */
	return status[drv];
}

static DSTATUS disk_stat(BYTE drv)
{
	return status[drv];
}

static DRESULT disk_rd(BYTE drv, BYTE *buf, LBA_t sector, UINT count)
{
	if (sector + count > 0xFFFFFFFF)
		return RES_PARERR;
	return (drv == USB ? usb_disk_read : hal_sd_read)(buf, sector, count) ? RES_OK : RES_ERROR;
}

static DRESULT disk_wr(BYTE drv, const BYTE *buf, LBA_t sector, UINT count)
{
	if (sector + count > 0xFFFFFFFF)
		return RES_PARERR;
	return (drv == USB ? usb_disk_write : hal_sd_write)(buf, sector, count) ? RES_OK : RES_ERROR;
}

static DRESULT disk_ctl(BYTE drv, BYTE cmd, void *buf)
{
	if (cmd != CTRL_SYNC)
		return RES_PARERR;
	return drv != USB || usb_disk_sync() ? RES_OK : RES_ERROR; /* hal_sd_write 返回时已写完 */
}

static DISKOPS ops = {disk_init, disk_stat, disk_rd, disk_wr, disk_ctl};

/* ---------------------------------------------------------------- 挂载 */

static FRESULT mount(int drv)
{
	static FATFS fs[2];

	FfDiskOps   = &ops;
	status[drv] = STA_NOINIT; /* 可能换过卡，每次都重新初始化 */
	return f_mount(&fs[drv], drv == USB ? USB_ROOT : "", 1);
}

int fs_mount_usb(char *name, int size, uint32_t *sectors)
{
	if (!usb_disk_open(name, size, sectors))
		return -1;
	return *sectors && mount(USB) == FR_OK;
}

bool fs_try_mount(void)
{
	return mount(SD) == FR_OK;
}

bool fs_mount(void)
{
	for (;;) {
		FRESULT r;

		ui_frame(T("SD 卡"), "");
		gfx_text(20, 100, LCD_W - 40, T("正在读取 SD 卡…"), C_TEXT, 1);
		gfx_flush();

		r = mount(SD);
		if (r == FR_OK)
			return true;
		if (!ui_confirm(T("SD 卡"), r == FR_NOT_READY ? T("没有检测到 SD 卡。\n插好卡后选“确定”重试。")
		                       : r == FR_NO_FILESYSTEM
		                           ? T("卡上没有 FAT32 或 exFAT 分区。\n请在电脑上格式化。\n选“确定”重试。")
		                           : T("读卡出错。\n选“确定”重试。")))
			return false;
	}
}

/* ---------------------------------------------------------------- 目录 */

/* 1.0.1 版以前没有时钟，写的文件都是 2026-01-01 00:00 */
#define NO_TIME ((46u << 9 | 1 << 5 | 1) << 16)

static struct entry pool[DIR_MAX];
struct entry       *dir_list[DIR_MAX];

static int lower(int c)
{
	return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static int compare(const struct entry *a, const struct entry *b)
{
	const unsigned char *p = (const unsigned char *)a->name, *q = (const unsigned char *)b->name;

	if (a->dir != b->dir)
		return a->dir ? -1 : 1;
	while (*p && lower(*p) == lower(*q))
		p++, q++;
	return lower(*p) - lower(*q);
}

struct entry *dir_item(int n)
{
	dir_list[n] = &pool[n];
	memset(&pool[n], 0, sizeof(pool[n]));
	return &pool[n];
}

void dir_sort(int n)
{
	struct entry *e = dir_list[n];

	for (; n > 0 && compare(e, dir_list[n - 1]) < 0; n--)
		dir_list[n] = dir_list[n - 1];
	dir_list[n] = e;
}

bool has_ext(const char *name, const char *ext)
{
	int n = strlen(name), k = strlen(ext);

	if (n <= k)
		return false;
	for (name += n - k; *ext && lower(*name) == *ext; name++, ext++)
		;
	return !*ext;
}

bool path_join(char *path, const char *name)
{
	int n = strlen(path);
	if (n + 1 + strlen(name) >= PATH_MAX_LEN)
		return false;
	if (n == 0 || path[n - 1] != '/')
		path[n++] = '/';
	strcpy(path + n, name);
	return true;
}

int dir_read(const char *path, const char *ext, bool *truncated)
{
	static FILINFO info;
	DIR            dir;
	FRESULT        r;
	int            n = 0;

	*truncated = false;
	if (f_opendir(&dir, path) != FR_OK)
		return -1;
	while ((r = f_readdir(&dir, &info)) == FR_OK && info.fname[0]) {
		struct entry *e;

		if (info.fname[0] == '.' || (info.fattrib & (AM_HID | AM_SYS)))
			continue;
		if (ext && ((info.fattrib & AM_DIR) || !(*ext == '*' ? has_ext(info.fname, ".img") || has_ext(info.fname, ".bin")
		                                                            : has_ext(info.fname, ext))))
			continue;
		if (n == DIR_MAX) {
			*truncated = true;
			break;
		}
		e = dir_item(n);
		strcpy(e->name, info.fname);
		e->size     = info.fsize;
		e->time     = (uint32_t)info.fdate << 16 | info.ftime;
		e->dir      = info.fattrib & AM_DIR;
		e->readonly = info.fattrib & AM_RDO;
		if (e->time == NO_TIME)
			e->time = 0;
		dir_sort(n++);
	}
	f_closedir(&dir);
	return r == FR_OK ? n : -1;
}
