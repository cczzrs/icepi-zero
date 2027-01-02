/* 界面控件。旋钮转动 = 移动，按下 = 确定，K0 = 返回。 */
#ifndef UI_H
#define UI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gfx.h"

/* 黑底，用细线分隔。线条只在靠近交叉处和屏幕边缘时变细、消失；选中的一行是同样画法的白底黑字 */
#define GRAY(v)   RGB(v, v, v) /* 整个界面只用黑白灰 */
#define C_BG      GRAY(0)
#define C_LINE    GRAY(120)
#define C_TEXT    GRAY(255)
#define C_DIM     GRAY(144)
#define C_ICON    GRAY(255)
#define C_SELECT  GRAY(255)
#define C_SELTEXT GRAY(0)

#define BAR_H 24 /* 标题栏和底栏的高度 */
#define GAP   4  /* 线条离交叉处和屏幕边缘的距离 */

enum { EV_NONE, EV_NEXT, EV_PREV, EV_OK, EV_BACK };

#define UI_LEFT  300 /* 列表左列文字缓冲区大小 */
#define UI_RIGHT 96  /* 右列 */

int ui_event(void); /* 不等待 */
int ui_wait(void);  /* 等到有操作 */
bool ui_back(void); /* 刚按下 K0？长时间写文件时用它：不收电脑传来的文件，免得同时动 SD 卡 */

void ui_line(int y, bool split); /* 横贯屏幕的分隔线；split：中间与竖线相交，分成两段 */
void ui_frame(const char *title, const char *hint); /* 清屏，画居中的标题、底栏和分隔线 */

/* 填写第 i 行的左右两列文字，缓冲区已清零 */
typedef void (*ui_item_fn)(int i, char *left, char *right);

/* 选中的行和屏上第一行。调用者留着它再次调用，选中行就还在屏上原来的位置 */
struct ui_pos {
	int  sel, first;
	bool poll; /* 每隔 refresh_ms 返回一次 UI_REFRESH，给行数会变的列表用 */
	bool hold; /* 长按返回 UI_HOLD，选中行在 sel；没有内容的列表也能长按 */
};
#define UI_REFRESH -2
#define UI_HOLD    -3

/* 返回选中的行号，按返回键得 -1。refresh_ms 不为 0 时定时重画 */
int ui_list(const char *title, const char *hint, int count, ui_item_fn item, struct ui_pos *pos,
            uint32_t refresh_ms);

void ui_message(const char *title, const char *text); /* 只显示一行，不等待 */
void ui_text(const char *title, const char *text); /* 可滚动的文本页 */
bool ui_confirm(const char *title, const char *text);
/* 用旋钮输入 ASCII 文字，改写 buf（size 含结尾的 0）。取消返回 false，buf 不变 */
bool ui_input(const char *title, char *buf, int size);
bool ui_input_at(const char *title, char *buf, int size, int cursor); /* 光标先停在第 cursor 个字节前 */
#define UI_INPUT_MAX 1024 /* size 最大值 */
void ui_progress(const char *title, const char *text, uint32_t done, uint32_t total);
void ui_progress_stop(const char *title, const char *text, uint32_t done, uint32_t total); /* 底栏写着 K0 能停止 */

#endif
