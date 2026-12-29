/* 显示 PNG 图像：缩小到放得下整屏，不放大；边读边显示 */
#ifndef PNG_H
#define PNG_H

#include <stdint.h>

enum png_result {
	PNG_OK,
	PNG_BAD,       /* 不是 PNG、已损坏，或太宽 */
	PNG_READ,      /* 读取失败 */
	PNG_CANCELLED, /* 用户按了 K0 */
};

/* read 每次给出文件的下一段：让 *data 指向它，返回字节数。出错或读完返回 0 */
enum png_result png_show(int (*read)(const uint8_t **data));

#endif
