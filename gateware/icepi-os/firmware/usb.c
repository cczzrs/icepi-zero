#include "usb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clock.h"
#include "fs.h"
#include "hal.h"
#include "lang.h"
#include "ui.h"

/* 协议（一问一答，电脑等到应答才发下一帧，所以不需要流控）：
 *   电脑 → "ICEPI-PUT 校验 大小 CRC32 覆盖(0/1) 路径\n"，校验 = "大小"起到行尾的 CRC32。
 *          画屏时会漏收字符，校验不对就不理会，电脑 1 秒没收到应答会重发
 *   板   → "OK\n"（收到命令），然后 "READY\n"，或 "SAME\n"（卡上已有相同文件），或 "ERR 原因\n"
 *   电脑 → 每帧最多 4096 字节内容 + 4 字节 CRC32（小端）
 *   板   → 'K' 收下，'R' 请重发，或 "ERR 原因\n"
 *   板   → 最后一帧之后："DONE\n" 或 "ERR 原因\n"
 *
 * 每次发命令前，电脑先发一行 "ICEPI-TIME 校验 Unix时间\n"，没有应答；文件的更新时间靠它。
 * 先写到 .part 临时文件，读回校验通过才改名，中途出错不影响原有文件。 */

#define CMD       "ICEPI-PUT "
#define CMD_TIME  "ICEPI-TIME "
#define FRAME     4096
#define TIMEOUT   2000 /* 帧内两个字节的最大间隔，毫秒 */
#define RETRIES   5
#define TITLE     T("USB 传文件")

static FIL     file;
static uint8_t buf[FRAME + 4];

uint32_t crc32(uint32_t crc, const uint8_t *p, uint32_t n)
{
	static uint32_t table[256];

	if (!table[1])
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = c & 1 ? c >> 1 ^ 0xEDB88320 : c >> 1;
			table[i] = c;
		}
	crc = ~crc;
	while (n--)
		crc = table[(crc ^ *p++) & 0xFF] ^ crc >> 8;
	return ~crc;
}

static void reply(const char *s)
{
	hal_uart_write(s, strlen(s));
}

/* 收 n 字节；超时返回 false */
static bool receive(uint8_t *p, uint32_t n)
{
	uint32_t t0 = hal_ms();

	while (n) {
		int c = hal_uart_read();
		if (c >= 0) {
			*p++ = c;
			if (--n % 64 == 0)
				t0 = hal_ms();
		} else if (hal_ms() - t0 > TIMEOUT) {
			return false;
		}
	}
	return true;
}

/* 卡上文件的大小和 CRC；打不开或读错返回 false */
static bool file_crc(const char *path, uint32_t *size, uint32_t *crc)
{
	UINT n;
	bool ok = true;

	if (f_open(&file, path, FA_READ) != FR_OK)
		return false;
	*size = f_size(&file);
	*crc  = 0;
	do {
		ok   = f_read(&file, buf, FRAME, &n) == FR_OK;
		*crc = crc32(*crc, buf, ok ? n : 0);
	} while (ok && n);
	f_close(&file);
	return ok;
}

/* 建好路径中的各级目录 */
bool make_dirs(char *path)
{
	static FILINFO info;

	for (char *p = strchr(path + (path[1] == ':' ? 3 : 1), '/'); p; p = strchr(p + 1, '/')) { /* 跳过 USB 盘的 1:/ */
		FRESULT r;
		*p = 0;
		r  = f_mkdir(path);
		if (r == FR_EXIST && f_stat(path, &info) == FR_OK && !(info.fattrib & AM_DIR))
			r = FR_INVALID_NAME;
		*p = '/';
		if (r != FR_OK && r != FR_EXIST)
			return false;
	}
	return true;
}

/* 接收内容写入已打开的 file。返回 NULL 或失败原因 */
static const char *receive_body(const char *path, uint32_t size)
{
	uint32_t pos = 0;
	int      bad = 0;

	ui_progress(TITLE, path, 0, size);
	reply("READY\n");
	while (pos < size) {
		uint32_t n = size - pos < FRAME ? size - pos : FRAME;
		uint32_t crc;
		UINT     written;

		if (!receive(buf, n + 4)) {
			if (++bad >= RETRIES)
				return "传输中断";
			reply("R");
			continue;
		}
		memcpy(&crc, buf + n, 4);
		if (crc32(0, buf, n) != crc) {
			if (++bad >= RETRIES)
				return "数据出错";
			reply("R");
			continue;
		}
		bad = 0;
		if (f_write(&file, buf, n, &written) != FR_OK)
			return "写卡失败";
		if (written != n)
			return "SD 卡空间不够";
		pos += n;
		if (pos % (4 * FRAME) == 0 || pos == size)
			ui_progress(TITLE, path, pos, size);
		reply("K");
	}
	return NULL;
}

static const char *put(char *path, uint32_t size, uint32_t crc, bool overwrite)
{
	static char    part[PATH_MAX_LEN + 8];
	static FILINFO info;
	const char    *error;
	uint32_t       old_size, old_crc;
	bool           exists;

	if (!fs_try_mount())
		return "SD 卡不可用";
	exists = f_stat(path, &info) == FR_OK;
	if (exists) {
		if (info.fattrib & AM_DIR)
			return "同名的是目录";
		if (info.fsize == size && file_crc(path, &old_size, &old_crc) && old_crc == crc) {
			reply("SAME\n");
			return NULL;
		}
		if (!overwrite)
			return "卡上已有同名文件，内容不同（加 -f 覆盖）";
	}
	snprintf(part, sizeof(part), "%s.part", path);
	if (!make_dirs(part) || f_open(&file, part, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
		return "不能在卡上建文件";

	error = receive_body(path, size);
	if (f_close(&file) != FR_OK && !error)
		error = "写卡失败";
	if (!error && (!file_crc(part, &old_size, &old_crc) || old_size != size || old_crc != crc))
		error = "读回校验不一致";
	if (!error && exists && f_unlink(path) != FR_OK)
		error = "不能替换原文件";
	if (!error && f_rename(part, path) != FR_OK)
		error = "改名失败，内容在 .part 文件里";
	else if (error)
		f_unlink(part);
	if (!error)
		reply("DONE\n");
	return error;
}

/* 命令名后面是校验和参数。返回参数，校验不对返回 NULL */
static char *arguments(char *p)
{
	uint32_t crc = strtoul(p, &p, 16);

	return *p++ == ' ' && crc32(0, (const uint8_t *)p, strlen(p)) == crc ? p : NULL;
}

static bool command(char *line)
{
	char         *p = arguments(line + strlen(CMD)), *path;
	uint32_t      size, crc;
	bool          overwrite;
	const char   *error;

	if (!p)
		return false;

	size      = strtoul(p, &p, 10);
	crc       = strtoul(p, &p, 16);
	overwrite = strtoul(p, &p, 10);
	path      = *p == ' ' ? p + 1 : p;
	if (path[0] != '/' || !path[1]) {
		reply("ERR 命令格式不对\n");
		return false;
	}
	reply("OK\n");
	error = put(path, size, crc, overwrite);
	if (error) {
		reply("ERR ");
		reply(error);
		reply("\n");
	}
	return true;
}

bool usb_poll(void)
{
	static char line[PATH_MAX_LEN + 40];
	static int  len;
	int         c;

	while ((c = hal_uart_read()) >= 0) {
		if (c != '\n') {
			if (len < (int)sizeof(line) - 1)
				line[len] = c;
			len++; /* 超长的行整行作废 */
			continue;
		}
		c   = len;
		len = 0;
		if (c >= (int)sizeof(line))
			continue;
		line[c] = 0;
		if (!strncmp(line, CMD, strlen(CMD)))
			return command(line);
		if (!strncmp(line, CMD_TIME, strlen(CMD_TIME))) {
			const char *p = arguments(line + strlen(CMD_TIME));
			clock_set(p ? strtoul(p, NULL, 10) : 0);
		}
	}
	return false;
}
