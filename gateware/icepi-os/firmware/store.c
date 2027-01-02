#include "store.h"

#include <stdio.h>
#include <string.h>

#include "file.h"
#include "fs.h"
#include "lang.h"
#include "usb.h"

static FIL      file;
static char     name[PATH_MAX_LEN], part[PATH_MAX_LEN + 8];
static uint32_t size, crc;
static bool     opened, made, replacing;
static uint8_t  buf[32768] __attribute__((aligned(4)));

#define FAILED   write_error(name)
#define MISMATCH T("读回的内容和写入的不一致。")

const char *store_open(const char *path, bool replace)
{
	const char *error = NULL;
	uint64_t    old;
	bool        dir;
	int         found;

	opened = made = replacing = false;
	size = crc = 0;
	snprintf(name, sizeof(name), "%s", path);
	snprintf(part, sizeof(part), "%s.part", path);
	if ((found = file_stat(name, &old, &dir, &error)) < 0)
		return error;
	if (found && (!replace || dir))
		return T("那里已有同名的文件，没有覆盖。");
	replacing = found;
	if (ON_NET(name)) {
		error  = net_create(part);
		opened = made = !error;
		return error;
	}
	if (!make_dirs(part) || f_open(&file, part, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
		return FAILED;
	opened = made = true;
	return NULL;
}

const char *store_write(const uint8_t *p, uint32_t n)
{
	const char *error = ON_NET(name) ? net_write(p, n) : NULL;
	UINT        done;

	if (error)
		return error;
	if (!ON_NET(name) && (f_write(&file, p, n, &done) != FR_OK || done != n))
		return FAILED;
	size += n;
	crc = crc32(crc, p, n);
	return NULL;
}

static const char *finish_net(bool verify, bool (*progress)(uint32_t done, uint32_t total), bool *verified)
{
	const char *error = net_finish(true);
	uint32_t    got_size, got_crc;
	bool        stopped;

	if (!error && verify) {
		error = net_crc(part, size, progress, &got_size, &got_crc, &stopped);
		if (!error && !stopped && (got_size != size || got_crc != crc))
			return MISMATCH;
		*verified = !error && !stopped;
	}
	if (!error)
		error = replacing ? net_replace(part, name) : file_move(part, name);
	made = error;
	return error;
}

const char *store_finish(bool verify, bool (*progress)(uint32_t done, uint32_t total), bool *verified)
{
	uint32_t got = 0, pos = 0;
	UINT     n   = 1;

	opened    = false;
	*verified = false;
	if (ON_NET(name))
		return finish_net(verify, progress, verified);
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
	if (replacing && f_unlink(name) != FR_OK)
		return FAILED;
	made = false;
	if (f_rename(part, name) != FR_OK)
		return T("改名失败，内容在 .part 文件里。");
	return NULL;
}

void store_abort(void)
{
	if (opened && ON_NET(name))
		net_finish(false);
	else if (opened)
		f_close(&file);
	if (made)
		file_remove(part);
	opened = made = false;
}
