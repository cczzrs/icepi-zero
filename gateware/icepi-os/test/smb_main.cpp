/* 电脑端运行 esp32/src/smb.cpp：
 *   smb <IP> [共享名/目录] [最多几项]
 *   smb read <IP> <共享名/文件> <最多几字节> <存到哪里>
 * 环境变量 SMB_PORT 换端口 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../esp32/src/smb.h"

static int   left = 1000;
static FILE *out;

int main(int argc, char **argv)
{
	const char *e;

	if (getenv("SMB_PORT"))
		smb_port = atoi(getenv("SMB_PORT"));
	if (argc == 6 && !strcmp(argv[1], "read")) {
		out = fopen(argv[5], "wb");
		e   = smb_read(argv[2], argv[3], atoi(argv[4]),
		               [](uint32_t n) { return printf("%u\n", n) > 0; },
		               [](const uint8_t *p, uint32_t n) { return fwrite(p, 1, n, out) == n; });
		fclose(out);
	} else {
		if (argc > 3)
			left = atoi(argv[3]);
		e = smb_list(argv[1], argc > 2 ? argv[2] : "", [](const smb_entry &e) {
			printf("%d %d %llu %lld %s\n", e.dir, e.readonly, (unsigned long long)e.size, (long long)e.mtime, e.name);
			return --left > 0;
		});
	}
	printf("%s\n", e ? e : "ok");
}
