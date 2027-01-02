/* 写一个文件：先写到 .part，读回校验，再改成正式的名字。一次只能写一个 */
#ifndef STORE_H
#define STORE_H

#include <stdbool.h>
#include <stdint.h>

/* 各函数成功返回 NULL，否则返回原因；出错后要调用 store_abort */
const char *store_open(const char *path, bool replace); /* 已有同名文件时：replace 在最后才换掉它，否则不动它，返回原因 */
const char *store_write(const uint8_t *p, uint32_t n);
/* 关上文件；verify：读回整个文件比对。progress(done, total) 返回 false 就不再读，文件照样留下，*verified 为 false */
const char *store_finish(bool verify, bool (*progress)(uint32_t done, uint32_t total), bool *verified);
void        store_abort(void); /* 删掉没写完的 .part */

#endif
