/* 显示 PNG、JPEG 图像：缩小到放得下整屏，不放大；边读边显示。格式看内容，不看扩展名 */
#ifndef IMAGE_H
#define IMAGE_H

#include <stdint.h>

enum image_result {
	IMAGE_OK,
	IMAGE_BAD,       /* 格式不支持、已损坏，或太宽 */
	IMAGE_READ,      /* 读取失败 */
	IMAGE_CANCELLED, /* 用户按了 K0 */
};

/* read 每次给出文件的下一段：让 *data 指向它，返回字节数。出错或读完返回 0 */
enum image_result image_show(int (*read)(const uint8_t **data));

#endif
