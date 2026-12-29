/* SD 卡文件系统 */
#ifndef FS_H
#define FS_H

#include <stdbool.h>

#include "ff.h"

#define PATH_MAX_LEN 512
#define DIR_MAX      512
#define IMAGES       "*"

struct entry {
	char    name[FF_LFN_BUF + 1];
	FSIZE_t size;
	bool    dir;
};

extern struct entry *dir_list[DIR_MAX]; /* 已排序：目录在前，再按名称 */

bool fs_try_mount(void); /* 重新初始化卡并挂载，不提示 */

/* 同上；失败时显示原因，由用户选择重试或返回 false */
bool fs_mount(void);

/* 读目录到 dir_list，返回项数，出错返回 -1。ext：只要这种扩展名的文件（如 ".bit"），NULL 不限，IMAGES 是 .img 和 .bin。
 * 跳过隐藏项和以 . 开头的项（macOS 会产生 ._ 文件） */
int  dir_read(const char *path, const char *ext, bool *truncated);
bool has_ext(const char *name, const char *ext); /* 不分大小写 */
bool path_join(char *path, const char *name); /* 太长时返回 false，path 不变 */

#endif
