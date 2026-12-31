/* 320×240 RGB565 帧缓存和 16 点阵文字（UTF-8）。 */
#ifndef GFX_H
#define GFX_H

#include <stdint.h>

#define LCD_W 320
#define LCD_H 240

#define RGB(r, g, b) ((uint16_t)(((r) & 0xF8) << 8 | ((g) & 0xFC) << 3 | (b) >> 3))

extern uint16_t fb[LCD_H][LCD_W];

/* 取下一个 Unicode 字符并前移指针；字符串结束返回 0，非法字节返回 0xFFFD */
uint32_t utf8_next(const char **s);
int      gfx_char_width(uint32_t c); /* 0、8、16 或 32（制表符） */
int      gfx_text_width(const char *s);

void gfx_rect(int x, int y, int w, int h, uint16_t color);
/* 透明背景；超过 max_w 时截断并加省略号。含阿拉伯文时从右往左，并靠右对齐 */
void gfx_text(int x, int y, int max_w, const char *s, uint16_t color, int scale);
/* 线条图标，由 tools/mkicons.py 从 SVG 生成。size 是 ICON_MIN 到 ICON_MAX，步长 ICON_STEP。
 * 边缘与已有的底色混合 */
enum { ICON_SETTINGS, ICON_FILES, ICON_HARDWARE, ICON_PROGRAMS, ICON_MONITOR };
#define ICON_MIN  40
#define ICON_MAX  68
#define ICON_STEP 4
void gfx_icon(int x, int y, int icon, int size, uint16_t color);

/* 底栏的 12 像素平滑小字；只有 small.bin 里的字，见 tools/mkfont.py */
int  gfx_small_width(const char *s);
void gfx_small(int x, int y, int max_w, const char *s, uint16_t color);

/* 线条和选中行的底色都用它画：全程一样粗、一样亮，只在两端 STRIP_FADE 像素内渐变到消失。
 * 长的一边是走向。只画前 shown 个像素，但渐变按整条的长度算（进度条用） */
#define STRIP_FADE 24
void gfx_strip(int x, int y, int w, int h, uint16_t color, int shown);

void gfx_flush(void);      /* 只发送与屏上不同的行 */
void gfx_invalidate(void); /* 下次 gfx_flush 发送整屏 */

#endif
