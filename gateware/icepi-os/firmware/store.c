#include "store.h"

#include <stdio.h>
#include <string.h>

#include "fs.h"
#include "lang.h"
#include "usb.h"

static FIL      file;
static char     name[PATH_MAX_LEN], part[PATH_MAX_LEN + 8];
static uint32_t size, crc;
static bool     opened, made;
static uint8_t  buf[32768] __attribute__((aligned(4)));

#define ON_USB   (*name != '/')
#define FAILED   (ON_USB ? T("写 USB 盘失败，可能空间不够或有写保护。") : T("写 SD 卡失败，可能空间不够。"))
#define MISMATCH T("读回的内容和写入的不一致。")

const char *store_open(const char *path)
{
	static FILINFO info;

	opened = made = false;
	size = crc = 0;
	snprintf(name, sizeof(name), "%s", path);
	snprintf(part, sizeof(part), "%s.part", path);
	if (f_stat(name, &info) == FR_OK)
		return T("那里已有同名的文件，没有覆盖。");
	if (!make_dirs(part) || f_open(&file, part, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
		return FAILED;
	opened = made = true;
	return NULL;
}

const char *store_write(const uint8_t *p, uint32_t n)
{
	UINT done;

	if (f_write(&file, p, n, &done) != FR_OK || done != n)
		return FAILED;
	size += n;
	crc = crc32(crc, p, n);
	return NULL;
}

const char *store_finish(bool verify, bool (*progress)(uint32_t done, uint32_t total), bool *verified)
{
	uint32_t got = 0, pos = 0;
	UINT     n   = 1;

	opened    = false;
	*verified = false;
	if (f_close(&file) != FR_OK)
		return FAILED;
	if (verify) {
		if (f_open(&file, part, FA_READ) != FR_OK)
			return MISMATCH;
		opened = true;
		while (pos < size && n && progress(pos, size)) {
			if (f_read(&file, buf, sizeof(buf), &n) != FR_OK)
				n = 0;
			got = crc32(got, buf, n);
			pos += n;
		}
		opened = false;
		if (n && pos == size && f_size(&file) == size && got == crc)
			*verified = true;
		else if (!n || pos >= size)
			n = 0; /* 读错了，或内容不同 */
		f_close(&file);
		if (!n)
			return MISMATCH;
	}
	made = false;
	if (f_rename(part, name) != FR_OK)
		return T("改名失败，内容在 .part 文件里。");
	return NULL;
}

void store_abort(void)
{
	if (opened)
		f_close(&file);
	if (made)
		f_unlink(part);
	opened = made = false;
}
