/* 界面控件。旋钮转动 = 移动，按下 = 确定，K0 = 返回。 */
#ifndef UI_H
#define UI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gfx.h"

#define C_BG     RGB(16, 20, 28)
#define C_BAR    RGB(32, 40, 56)
#define C_TEXT   RGB(232, 236, 240)
#define C_DIM    RGB(144, 156, 172)
#define C_ACCENT RGB(40, 120, 232)
#define C_WARN   RGB(232, 88, 64)

enum { EV_NONE, EV_NEXT, EV_PREV, EV_OK, EV_BACK };

#define UI_LEFT  300 /* 列表左列文字缓冲区大小 */
#define UI_RIGHT 40  /* 右列 */

int ui_event(void); /* 不等待 */
int ui_wait(void);  /* 等到有操作 */

void ui_frame(const char *title, const char *hint); /* 清屏，画标题栏和底栏 */

/* 填写第 i 行的左右两列文字，缓冲区已清零 */
typedef void (*ui_item_fn)(int i, char *left, char *right);

/* 返回选中的行号，按返回键得 -1。refresh_ms 不为 0 时定时重画 */
int ui_list(const char *title, const char *hint, int count, ui_item_fn item, int *sel,
            uint32_t refresh_ms);

void ui_text(const char *title, const char *text); /* 可滚动的文本页 */
bool ui_confirm(const char *title, const char *text);
void ui_progress(const char *title, const char *text, uint32_t done, uint32_t total);

#endif
