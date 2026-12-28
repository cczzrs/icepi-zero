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
/* 透明背景；超过 max_w 时截断并加省略号 */
void gfx_text(int x, int y, int max_w, const char *s, uint16_t color, int scale);
void gfx_flush(void);      /* 只发送与屏上不同的行 */
void gfx_invalidate(void); /* 下次 gfx_flush 发送整屏 */

#endif
