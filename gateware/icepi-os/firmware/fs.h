/* SD 卡和 USB 盘的文件系统：FAT32、exFAT */
#ifndef FS_H
#define FS_H

#include <stdbool.h>

#include "ff.h"

#define PATH_MAX_LEN 512
#define DIR_MAX      512
#define IMAGES       "*"

struct entry {
	char     name[FF_LFN_BUF + 1];
	uint64_t size;
	uint32_t time; /* 最后更新时间，FAT 格式，见 clock.h；0 表示不知道 */
	bool     dir, readonly;
};

extern struct entry *dir_list[DIR_MAX];

/* 列表的第 n 项，由调用者填写；填好后 dir_sort 把它排到前 n 项里：目录在前，再按名称 */
struct entry *dir_item(int n);
void          dir_sort(int n);

bool fs_try_mount(void); /* 重新初始化卡并挂载，不提示 */

/* 同上；失败时显示原因，由用户选择重试或返回 false */
bool fs_mount(void);

/* USB 盘上的路径以它开头；只读 */
#define USB_ROOT "1:"
/* 重新打开 USB 盘并挂载。没有盘返回 -1；盘读不了，或没有认识的分区返回 0；成功返回 1。
 * name、sectors 见 usb_disk_open */
int fs_mount_usb(char *name, int size, uint32_t *sectors);

/* 读目录到 dir_list 并排序，返回项数，出错返回 -1。ext：只要这种扩展名的文件（如 ".bit"），NULL 不限，IMAGES 是 .img 和 .bin。
 * 跳过隐藏项和以 . 开头的项（macOS 会产生 ._ 文件） */
int  dir_read(const char *path, const char *ext, bool *truncated);
bool has_ext(const char *name, const char *ext); /* 不分大小写 */
bool path_join(char *path, const char *name); /* 太长时返回 false，path 不变 */

#endif
