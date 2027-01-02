/* 读写局域网里 SMB 共享的内容。只做匿名登录；用 BSD 套接字，电脑上也能编译测试 */
#pragma once
#include <stdint.h>

extern uint16_t smb_port; /* 测试时才改 */

struct smb_entry {
	char     name[256]; /* UTF-8 */
	bool     dir, readonly;
	uint64_t size;
	int64_t  mtime; /* Unix 时间，0 表示没有 */
};

/* 下面的函数成功返回 NULL，否则返回原因：
 *   "connect" 连不上，"denied" 要密码或没有权限，"missing" 没有这一项，"exists" 已有同名的，
 *   "full" 空间不够，"busy" 正被别的程序使用，"stopped" 调用者要求停下，"protocol" 其他
 * path 是 "共享名/目录/…" */

/* 空的 path 列出共享名。每项调用一次 each，它返回 false 时提前结束。all：隐藏的和 . 开头的也列 */
const char *smb_list(const char *ip, const char *path, bool all, bool (*each)(const smb_entry &));

/* 读一个文件从 offset 起的 limit 字节。先调用一次 start，参数是要读的字节数；然后内容分几次交给 data。
 * 它们返回 false 时停下 */
const char *smb_read(const char *ip, const char *path, uint64_t offset, uint32_t limit, bool (*start)(uint32_t),
                     bool (*data)(const uint8_t *, uint32_t));

const char *smb_stat(const char *ip, const char *path, smb_entry &e); /* 只填 dir、readonly、size */
const char *smb_mkdir(const char *ip, const char *path);
const char *smb_remove(const char *ip, const char *path); /* 文件，或者空目录 */
/* 改名或移动，两个路径要在同一个共享里。replace：已有同名的文件就换掉它 */
const char *smb_move(const char *ip, const char *from, const char *to, bool replace);
const char *smb_free(const char *ip, const char *path, uint64_t &bytes); /* path 所在的盘还剩多少 */

/* 写一个文件，已有的清空重写。一次只能写一个，中间可以调用上面那些函数。出错后或写完都要 smb_close */
#define SMB_BLOCK 16384 /* smb_write 每次最多写这么多 */
const char *smb_create(const char *ip, const char *path);
const char *smb_write(const uint8_t *p, uint32_t n);
const char *smb_close(bool keep); /* keep：让对方把内容真正存下，再确认写成 */

uint32_t smb_crc(uint32_t crc, const uint8_t *p, uint32_t n); /* CRC-32，从 0 开始，可以分几次算 */
