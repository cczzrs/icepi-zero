/* 电脑端运行 esp32/src/smb.cpp：
 *   smb <IP> [共享名/目录] [最多几项]
 *   smb all <IP> <共享名/目录>                         隐藏的也列
 *   smb read <IP> <共享名/文件> <最多几字节> <存到哪里> [<从第几字节起>]
 *   smb stat|free|mkdir|del <IP> <路径>
 *   smb move <IP> <从> <到> <0/1>
 *   smb put <IP> <路径> <本机文件> <close|drop> [<另一个文件>]   给了另一个文件时，写到一半先读它
 * 环境变量 SMB_PORT 换端口 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../esp32/src/smb.h"

static int      left = 1000;
static FILE    *out;
static uint32_t crc;

static bool show(const smb_entry &e)
{
	printf("%d %d %llu %lld %s\n", e.dir, e.readonly, (unsigned long long)e.size, (long long)e.mtime, e.name);
	return --left > 0;
}

static const char *put(char **argv, const char *between)
{
	static uint8_t buf[SMB_BLOCK];
	FILE          *in    = fopen(argv[4], "rb");
	const char    *error = smb_create(argv[2], argv[3]);

	for (size_t n; !error && (n = fread(buf, 1, sizeof(buf), in));) {
		error = smb_write(buf, n);
		if (!error && between) {
			smb_entry e;
			error = smb_stat(argv[2], between, e);
		}
	}
	fclose(in);
	if (error)
		smb_close(false);
	return error ? error : smb_close(!strcmp(argv[5], "close"));
}

int main(int argc, char **argv)
{
	const char *e, *what = argc > 1 ? argv[1] : "";
	smb_entry   item;
	uint64_t    bytes;

	if (getenv("SMB_PORT"))
		smb_port = atoi(getenv("SMB_PORT"));
	if (argc >= 6 && !strcmp(what, "read")) {
		out = fopen(argv[5], "wb");
		e   = smb_read(argv[2], argv[3], argc > 6 ? strtoull(argv[6], nullptr, 10) : 0, strtoul(argv[4], nullptr, 10),
		               [](uint32_t n) { return printf("%u\n", n) > 0; },
		               [](const uint8_t *p, uint32_t n) {
			               crc = smb_crc(crc, p, n);
			               return fwrite(p, 1, n, out) == n;
		               });
		fclose(out);
		if (!e)
			printf("%08x\n", crc);
	} else if (argc == 4 && !strcmp(what, "all")) {
		e = smb_list(argv[2], argv[3], true, show);
	} else if (argc == 4 && !strcmp(what, "stat")) {
		if (!(e = smb_stat(argv[2], argv[3], item)))
			printf("%d %d %llu\n", item.dir, item.readonly, (unsigned long long)item.size);
	} else if (argc == 4 && !strcmp(what, "free")) {
		if (!(e = smb_free(argv[2], argv[3], bytes)))
			printf("%llu\n", (unsigned long long)bytes);
	} else if (argc == 4 && !strcmp(what, "mkdir")) {
		e = smb_mkdir(argv[2], argv[3]);
	} else if (argc == 4 && !strcmp(what, "del")) {
		e = smb_remove(argv[2], argv[3]);
	} else if (argc == 6 && !strcmp(what, "move")) {
		e = smb_move(argv[2], argv[3], argv[4], *argv[5] == '1');
	} else if (argc >= 6 && !strcmp(what, "put")) {
		e = put(argv, argc > 6 ? argv[6] : nullptr);
	} else {
		if (argc > 3)
			left = atoi(argv[3]);
		e = smb_list(argv[1], argc > 2 ? argv[2] : "", false, show);
	}
	printf("%s\n", e ? e : "ok");
}
