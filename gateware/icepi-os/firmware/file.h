/* 文件操作，不管它在哪里。路径：/… 在 SD 卡上，1:/…（USB_ROOT）在 USB 盘上，//IP/共享名/… 在网络主机上。
 * SD 卡和 USB 盘要先挂载；网络主机由 ESP32-S3 上的配套程序读写。返回 const char * 的，成功是 NULL，否则是原因 */
#ifndef FILE_H
#define FILE_H

#include <stdbool.h>
#include <stdint.h>

#define NET_ROOT     "//"
#define ON_NET(path) ((path)[0] == '/' && (path)[1] == '/')
#define ON_USB(path) (*(path) != '/')

const char *read_error(const char *path);
const char *write_error(const char *path);

/* 读一个文件：从 offset 起最多 limit 字节。一次只能开一个，用完要关 */
const char *file_open(const char *path, uint32_t offset, uint32_t limit);
int         file_read(const uint8_t **data); /* 让 *data 指向下一段，返回字节数。读完或出错返回 0 */
uint32_t    file_left(void);                 /* 还没读出的字节数。file_read 返回 0 而它不为 0，就是出错了 */
void        file_close(void);

/* 有这一项返回 1，没有返回 0，出错返回 -1 */
int         file_stat(const char *path, uint64_t *size, bool *dir, const char **error);
const char *file_mkdir(const char *path);
const char *file_remove(const char *path); /* 文件，或者空文件夹 */
bool        same_disk(const char *a, const char *b); /* 在同一张盘或同一个共享里，能直接改名 */
const char *file_move(const char *from, const char *to); /* 两个要在同一张盘里；已有同名的不动它 */
const char *file_space(const char *dir, uint64_t *bytes);

/* 列网络主机上的文件夹，跳过前 skip 项，放进 dir_list。hidden：隐藏的也列；sort：排序。
 * 返回项数；出错返回负数，-2 表示连不上 */
int net_list(const char *path, bool hidden, int skip, bool sort, bool *truncated, const char **error);
int agent_list(const char *line_out, bool sort, bool *truncated, const char **error); /* 执行一条列出内容的命令，同上 */

/* 写网络主机上的文件，给 store.c 用 */
const char *net_create(const char *path);
const char *net_write(const uint8_t *p, uint32_t n);
const char *net_finish(bool keep); /* keep：让对方真正存下，再关上 */
const char *net_replace(const char *from, const char *to); /* 改名，换掉已有的 to */
/* 让 ESP32-S3 把文件读一遍，算出大小和 CRC。progress 返回 false 就停下，*stopped 为 true */
const char *net_crc(const char *path, uint32_t total, bool (*progress)(uint32_t done, uint32_t total), uint32_t *size,
                    uint32_t *crc, bool *stopped);

#endif
