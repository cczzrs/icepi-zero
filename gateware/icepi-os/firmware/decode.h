/* image.c 与各格式的解码器（png.c、jpeg.c）之间的接口 */
#ifndef DECODE_H
#define DECODE_H

#include <stdbool.h>
#include <stdint.h>

#include "gfx.h"
#include "image.h"

/* CPU 的每次写都直达二级缓存（8 KB），与写几个字节无关：命中约 5 个周期，不命中约 37 个（2026-12-29 时序仿真）。
 * 所以逐字节的循环里状态都放在局部变量里，常写的小块数据放在片上内存（hal_fast），
 * 同时用的两块数据不要正好相隔 8 KB 的整数倍，那样会互相挤出缓存 */

void png_decode(void);
void jpeg_decode(void);

/* ---- 读文件 */
extern const uint8_t    *in, *in_end; /* 已读到、还没用的一段 */
extern enum image_result result;      /* 不是 IMAGE_OK 时各层尽快返回 */
void    fail(enum image_result r);
uint8_t byte(void); /* 没有了返回 0 */

/* ---- 像素：累加到屏上对应的点，最后取平均 */
enum colors { MONO, COLOR, YCC }; /* MONO 是灰度，只用 v[0]；YCC 是 JPEG 的亮度和色差 */
struct sum {
	uint32_t v[3];
};
extern uint32_t width, height; /* 解码器给出的图像大小 */
extern int      out_w, out_h;  /* 屏上占的大小，按图像自己的方向 */
extern int      step_x;        /* 图像往右一点，在 sum 里走几项 */
/* 屏上第 i 列、第 i 行从图像的哪一列、哪一行起；第 out_w、out_h 项是图像的宽、高 */
extern uint32_t col[LCD_W + 2], line[LCD_W + 2];

void        fit(uint32_t w, uint32_t h, bool swap, int *to_w, int *to_h); /* 缩小到放得下。swap：要转 90 度 */
void        start_image(enum colors c, int orientation); /* 设好 width、height 后调用；方向是 EXIF 的 1～8 */
struct sum *sum_at(int x, int y);                        /* 屏上第 x 列、第 y 行，按图像自己的方向 */
void        rows_ready(uint32_t y);                      /* 图像的前 y 行都已累加：够 16 行就画出来 */

#endif
