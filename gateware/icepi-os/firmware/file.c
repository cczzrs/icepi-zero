#include "file.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clock.h"
#include "esp32.h"
#include "fs.h"
#include "hal.h"
#include "lang.h"
#include "usbhost.h"

const char *read_error(const char *path)
{
	return ON_NET(path)   ? T("打不开。请检查网络和共享设置。")
	       : ON_USB(path) ? T("读取失败。请检查 USB 盘。")
	                      : T("读取失败。请检查 SD 卡。");
}

const char *write_error(const char *path)
{
	return ON_NET(path)   ? T("写入失败。请检查网络和共享设置。")
	       : ON_USB(path) ? T("写 USB 盘失败，可能空间不够或有写保护。")
	                      : T("写 SD 卡失败，可能空间不够。");
}

#define SAME_NAME T("那里已有同名的文件，没有覆盖。")

/* ---------------------------------------------------------------- 配套程序的命令 */

static char reply[256]; /* 最后一行应答 */

static const char *net_error(bool write)
{
	if (!strcmp(reply, "err denied"))
		return write ? T("没有写入权限。\n请在主机上允许访客写入这个共享。") : T("打不开：要用户名和密码。\n现在只能打开不用密码的共享。");
	if (!strcmp(reply, "err exists"))
		return SAME_NAME;
	if (!strcmp(reply, "err full"))
		return T("网络主机的空间不够。");
	if (!strcmp(reply, "err busy"))
		return T("文件正被别的程序使用。");
	return write ? write_error(NET_ROOT) : read_error(NET_ROOT);
}

/* 拼一条命令：名字、IP、十六进制的路径（//IP 后面的部分）、同一台主机上的第二个路径（可以没有）、其余参数 */
static const char *command(const char *name, const char *path, const char *to, const char *more)
{
	static char out[4 * PATH_MAX_LEN + 64], hex[2][2 * PATH_MAX_LEN];
	const char *ip = path + 2, *slash = strchr(ip, '/');

	to_hex(slash ? slash + 1 : "", hex[0]);
	hex[1][0] = 0;
	if (to)
		to_hex(strchr(to + 2, '/') + 1, hex[1]);
	snprintf(out, sizeof(out), "%s %.*s %s%s%s%s", name, slash ? (int)(slash - ip) : (int)strlen(ip), ip, hex[0], to ? " " : "",
	         hex[1], more);
	return out;
}

/* 等命令结束。中间的应答留在 value 里 */
static bool wait_reply(char *value, int size, uint32_t timeout_ms)
{
	bool ok;

	while (agent_line(reply, sizeof(reply), timeout_ms, &ok))
		if (value)
			snprintf(value, size, "%s", reply);
	return ok;
}

/* 执行一条改动共享的命令；to 不为 NULL 时是第二个路径 */
static const char *net_do(const char *name, const char *path, const char *to, const char *more, char *value, int size)
{
	if (agent_number < AGENT_WRITE)
		return T("配套程序太旧，不能写网络共享。\n请在“自定义程序 → 系统镜像”里更新它。");
	reply[0] = 0;
	return agent_send("%s", command(name, path, to, more)) && wait_reply(value, size, 30000) ? NULL : net_error(true);
}

int agent_list(const char *line_out, bool sort, bool *truncated, const char **error)
{
	static char line[640];
	int         n = 0;
	bool        ok;

	*truncated = false;
	line[0]    = 0;
	if (agent_send("%s", line_out))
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
	snprintf(reply, sizeof(reply), "%s", line);
	*error = net_error(false);
	return strcmp(line, "err denied") && strcmp(line, "err missing") ? -2 : -1;
}

int net_list(const char *path, bool hidden, int skip, bool sort, bool *truncated, const char **error)
{
	char more[24];

	snprintf(more, sizeof(more), " %d %d", hidden, skip);
	return agent_list(command("ls", path, NULL, more), sort, truncated, error);
}

/* ---------------------------------------------------------------- 读 */

static struct {
	bool     net;
	uint32_t left;
	FIL      file;
	uint8_t  buf[32768];
} src;

const char *file_open(const char *path, uint32_t offset, uint32_t limit)
{
	char more[24];
	bool ok;

	src.net  = ON_NET(path);
	src.left = 0;
	if (!src.net) {
		if (f_open(&src.file, path, FA_READ) != FR_OK)
			return read_error(path);
		if (offset && f_lseek(&src.file, offset) != FR_OK) {
			f_close(&src.file);
			return read_error(path);
		}
		src.left = f_size(&src.file) - f_tell(&src.file) < limit ? f_size(&src.file) - f_tell(&src.file) : limit;
		return NULL;
	}
	snprintf(more, sizeof(more), " %u %u", (unsigned)limit, (unsigned)offset);
	reply[0] = 0;
	if (!agent_send("%s", command("read", path, NULL, more)) || !agent_line(reply, sizeof(reply), 15000, &ok) ||
	    sscanf(reply, "size %u", (unsigned *)&src.left) != 1)
		return net_error(false);
	return NULL;
}

int file_read(const uint8_t **data)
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

uint32_t file_left(void)
{
	return src.left;
}

void file_close(void)
{
	if (!src.net)
		f_close(&src.file);
	else if (src.left || !agent_do(1000))
		agent_abort();
}

/* ---------------------------------------------------------------- 查看和改动 */

int file_stat(const char *path, uint64_t *size, bool *dir, const char **error)
{
	static FILINFO info;
	char           value[64] = "";
	int            is_dir, readonly;
	FRESULT        r;

	if (!ON_NET(path)) {
		r     = f_stat(path, &info);
		*size = info.fsize;
		*dir  = info.fattrib & AM_DIR;
		if (r != FR_OK && r != FR_NO_FILE && r != FR_NO_PATH)
			*error = read_error(path);
		return r == FR_OK ? 1 : *error ? -1 : 0;
	}
	*error = net_do("stat", path, NULL, "", value, sizeof(value));
	if (*error && !strcmp(reply, "err missing")) {
		*error = NULL;
		return 0;
	}
	if (!*error && sscanf(value, "stat %d %d %llu", &is_dir, &readonly, (unsigned long long *)size) != 3)
		*error = read_error(path);
	*dir = !*error && is_dir;
	return *error ? -1 : 1;
}

const char *file_mkdir(const char *path)
{
	FRESULT r;

	if (ON_NET(path))
		return net_do("mkdir", path, NULL, "", NULL, 0);
	r = f_mkdir(path);
	return r == FR_OK ? NULL : r == FR_EXIST ? SAME_NAME : write_error(path);
}

const char *file_remove(const char *path)
{
	FRESULT r;

	if (ON_NET(path))
		return net_do("del", path, NULL, "", NULL, 0);
	r = f_unlink(path);
	return r == FR_OK       ? NULL
	       : r == FR_DENIED ? T("没有删除：文件是只读的。")
	       : ON_USB(path)   ? T("删除失败。请检查 USB 盘。")
	                        : T("删除失败。请检查 SD 卡。");
}

bool same_disk(const char *a, const char *b)
{
	if (ON_NET(a) != ON_NET(b) || ON_USB(a) != ON_USB(b))
		return false;
	if (!ON_NET(a))
		return true;
	for (int slashes = 0;; a++, b++) { /* IP 和共享名都要相同 */
		bool end = !*a || (*a == '/' && ++slashes == 4);
		if (end || !*b || *a != *b)
			return end && (!*b || *b == '/');
	}
}

const char *file_move(const char *from, const char *to)
{
	FRESULT r;

	if (ON_NET(from))
		return net_do("move", from, to, " 0", NULL, 0);
	r = f_rename(from, to);
	return r == FR_OK ? NULL : r == FR_EXIST ? SAME_NAME : write_error(from);
}

const char *file_space(const char *dir, uint64_t *bytes)
{
	const char *error;
	char        value[64] = "";
	FATFS      *fs;
	DWORD       clusters;

	*bytes = 0;
	if (ON_NET(dir)) {
		error = net_do("free", dir, NULL, "", value, sizeof(value));
		return error ? error : sscanf(value, "free %llu", (unsigned long long *)bytes) == 1 ? NULL : read_error(dir);
	}
	if (f_getfree(ON_USB(dir) ? USB_ROOT : "", &clusters, &fs) != FR_OK)
		return read_error(dir);
	*bytes = (uint64_t)clusters * fs->csize * 512;
	return NULL;
}

/* ---------------------------------------------------------------- 写网络主机上的文件 */

#define NET_BLOCK 16384 /* @data 一次最多这么多 */

const char *net_create(const char *path)
{
	return net_do("put", path, NULL, "", NULL, 0);
}

const char *net_write(const uint8_t *p, uint32_t n)
{
	while (n) {
		uint32_t k = n < NET_BLOCK ? n : NET_BLOCK;

		reply[0] = 0;
		if (!agent_send("data %u", (unsigned)k) || !usb_write(p, k, 10000) || !wait_reply(NULL, 0, 30000))
			return net_error(true);
		p += k;
		n -= k;
	}
	return NULL;
}

const char *net_finish(bool keep)
{
	reply[0] = 0;
	return agent_send(keep ? "close" : "drop") && wait_reply(NULL, 0, 30000) ? NULL : net_error(true);
}

const char *net_replace(const char *from, const char *to)
{
	return net_do("move", from, to, " 1", NULL, 0);
}

const char *net_crc(const char *path, uint32_t total, bool (*progress)(uint32_t done, uint32_t total), uint32_t *size,
                    uint32_t *crc, bool *stopped)
{
	unsigned done, sum;
	bool     ok = false, got = false;

	*stopped = false;
	reply[0] = 0;
	if (agent_send("%s", command("crc", path, NULL, "")))
		while (agent_line(reply, sizeof(reply), 30000, &ok)) {
			if (sscanf(reply, "at %u", &done) == 1 && !progress(done, total)) {
				agent_abort();
				*stopped = true;
				return NULL;
			}
			if (sscanf(reply, "crc %u %x", &done, &sum) == 2)
				*size = done, *crc = sum, got = true;
		}
	return ok && got ? NULL : net_error(false);
}
