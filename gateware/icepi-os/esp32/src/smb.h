/* 列出和读取局域网里 SMB 共享的内容。只做匿名登录、只读；用 BSD 套接字，电脑上也能编译测试 */
#pragma once
#include <stdint.h>

extern uint16_t smb_port; /* 测试时才改 */

struct smb_entry {
	char     name[256]; /* UTF-8 */
	bool     dir, readonly;
	uint64_t size;
	int64_t  mtime; /* Unix 时间，0 表示没有 */
};

/* path 是 "共享名/目录/…"，空字符串列出共享名。每项调用一次 each，它返回 false 时提前结束。
 * 成功返回 NULL，否则返回原因："connect" 连不上，"denied" 要密码，"missing" 没有这个目录，"protocol" 其他 */
const char *smb_list(const char *ip, const char *path, bool (*each)(const smb_entry &));

/* 读一个文件的前 limit 字节。先调用一次 start，参数是要读的字节数；然后内容分几次交给 data。
 * 它们返回 false 时停下，原因是 "stopped"；其他返回值同上 */
const char *smb_read(const char *ip, const char *path, uint32_t limit, bool (*start)(uint32_t),
                     bool (*data)(const uint8_t *, uint32_t));
