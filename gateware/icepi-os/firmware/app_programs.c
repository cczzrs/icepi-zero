/* 自定义程序：把 SD 卡上的 FPGA 比特流写入 Flash 程序区，重启进入 */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "fs.h"
#include "hal.h"
#include "lang.h"
#include "settings.h"
#include "ui.h"

#define BIT_DIR   "/bit"
#define TITLE     T("自定义程序")
#define IDCODE    0x41111043 /* LFE5U-25F */
#define BLOCK     4096
#define ERASE     65536
/* 比特流前面留 256 字节 0xFF：芯片刚开始读 Flash 时头几个字节可能是乱的，
 * 前导码若在最开头会读坏，芯片就退回 0 地址启动（2026-12-27 实测；ecpmulti 也这样垫） */
#define PAD       256

static FIL     file;
static uint8_t buf[BLOCK] __attribute__((aligned(4)));

static bool read_at(uint32_t pos, uint32_t len)
{
	UINT n;
	return f_lseek(&file, pos) == FR_OK && f_read(&file, buf, len, &n) == FR_OK && n == len;
}

/* 检查 .bit：找到前导码 FF FF BD B3 的位置（*start），核对芯片 ID 和结尾。
 * 返回 NULL 表示可用，否则返回原因。 */
static const char *check(uint32_t size, uint32_t *start)
{
	static const uint8_t preamble[4] = {0xFF, 0xFF, 0xBD, 0xB3};
	static const uint8_t verify_id[4] = {0xE2, 0, 0, 0};
	static const uint8_t done[4] = {0x5E, 0, 0, 0};
	uint32_t             head = size < BLOCK ? size : BLOCK, tail = size < 64 ? size : 64, i, k;

	if (size > APP_SIZE - PAD)
		return T("文件超过 2 MB，放不进程序区。");
	if (!read_at(0, head))
		return T("读取失败。请检查 SD 卡。");
	for (i = 0; i + 64 <= head && memcmp(buf + i, preamble, 4); i++)
		;
	if (i + 64 > head)
		return T("不是 ECP5 比特流：找不到前导码。");
	*start = i;

	for (k = i + 4; k < i + 56 && memcmp(buf + k, verify_id, 4); k++)
		;
	if (k == i + 56)
		return T("比特流里没有芯片 ID，不能确认适用本板。");
	if (((uint32_t)buf[k + 4] << 24 | buf[k + 5] << 16 | buf[k + 6] << 8 | buf[k + 7]) != IDCODE)
		return T("芯片型号不符：本板是 LFE5U-25F。");

	/* 完整的文件以 ISC_PROGRAM_DONE 加若干 FF 结尾 */
	if (!read_at(size - tail, tail))
		return T("读取失败。请检查 SD 卡。");
	for (i = tail; i > 0 && buf[i - 1] == 0xFF; i--)
		;
	if (i < 4 || memcmp(buf + i - 4, done, 4))
		return T("文件不完整：缺少结尾。");
	return NULL;
}

static const char *program(uint32_t start, uint32_t len)
{
	uint32_t pos, n;

	for (pos = 0; pos < PAD + len; pos += ERASE) {
		ui_progress(TITLE, T("1/3 擦除"), pos, PAD + len);
		if (!hal_flash_erase(APP_ADDR + pos, 1))
			return T("擦除失败。");
	}
	for (pos = 0; pos < len; pos += n) {
		n = len - pos < BLOCK ? len - pos : BLOCK;
		if (pos % ERASE == 0)
			ui_progress(TITLE, T("2/3 写入"), pos, len);
		if (!read_at(start + pos, n))
			return T("读取失败。请检查 SD 卡。");
		if (!hal_flash_write(APP_ADDR + PAD + pos, buf, n))
			return T("写入 Flash 失败。");
	}
	/* 重新读一遍文件，与 Flash 比对：同时查出读卡和写入的错误 */
	for (pos = 0; pos < len; pos += n) {
		n = len - pos < BLOCK ? len - pos : BLOCK;
		if (pos % ERASE == 0)
			ui_progress(TITLE, T("3/3 校验"), pos, len);
		if (!read_at(start + pos, n))
			return T("读取失败。请检查 SD 卡。");
		if (memcmp(buf, hal_flash(APP_ADDR + PAD + pos), n))
			return T("校验不一致。");
	}
	return NULL;
}

void run_bitstream(const char *path)
{
	static char text[PATH_MAX_LEN + 512];
	const char *error;
	uint32_t    size, start = 0;

	if (f_open(&file, path, FA_READ) != FR_OK) {
		ui_text(TITLE, T("打不开文件。请检查 SD 卡。"));
		return;
	}
	size  = f_size(&file);
	error = check(size, &start);
	hal_log("[run] %s, %lu bytes, check: %s\n", path, (unsigned long)size, error ? error : "ok"); /* 串口日志 */
	if (!error) {
		snprintf(text, sizeof(text), T("%s\n写入后重启进入。\n断电再上电可回到本系统。"), path);
		if (!ui_confirm(T("运行比特流"), text)) {
			f_close(&file);
			hal_log("[run] cancelled\n");
			return;
		}
		error = program(start, size - start);
		settings_updated(1 << AREA_APP);
		hal_log("[run] program: %s\n", error ? error : "ok, pulling PROGRAMN");
	}
	f_close(&file);
	if (error) {
		snprintf(text, sizeof(text), T("%s\n没有重启。"), error);
		ui_text(TITLE, text);
		return;
	}

	ui_message(TITLE, T("正在重启…"));
	hal_reboot();
	hal_log("[run] still running\n");
	ui_text(TITLE, T("比特流已写好，但没有重启。\n请检查飞线：R48 的 2 号焊盘经电阻接排针 38 脚。"));
}

static void item(int i, char *left, char *right)
{
	if (i == 0) {
		strcpy(left, T("系统镜像"));
		strcpy(right, T("目录 >"));
		return;
	}
	strcpy(left, dir_list[i - 1]->name);
	snprintf(right, UI_RIGHT, "%lu KB", (unsigned long)(dir_list[i - 1]->size / 1024));
}

void app_programs(void)
{
	static char   path[PATH_MAX_LEN];
	struct ui_pos pos = {0, 0};

	if (!fs_mount())
		return;
	for (;;) {
		bool truncated;
		int  n = dir_read(BIT_DIR, ".bit", &truncated), i;

		if (n < 0) /* 还没有 bit 文件夹 */
			n = 0;
		i = ui_list(TITLE, truncated ? T("只列出前 512 项　K0：返回") : T("按下：运行　K0：返回"), n + 1, item,
		            &pos, 0);
		if (i < 0)
			return;
		if (i == 0) {
			app_system();
			continue;
		}
		strcpy(path, BIT_DIR);
		path_join(path, dir_list[i - 1]->name);
		run_bitstream(path);
	}
}
