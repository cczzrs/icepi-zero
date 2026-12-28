#include "ui.h"

#include <string.h>

#include "hal.h"
#include "settings.h"
#include "usb.h"

#define BAR_H    24
#define ROW_H    24
#define ROWS     8
#define EC11_STEP 4 /* 每格的 A/B 边沿数 */

int ui_event(void)
{
	static bool ready;
	static int  base, last_keys;
	int         pos = hal_encoder(), keys = hal_keys();
	int         pressed = keys & ~last_keys, ev = EV_NONE;

	if (usb_poll()) /* 收过文件：退回上一级，列表会重新读取 */
		return EV_BACK;

	if (!ready) { /* 开机时按着的键和旋钮初值不算操作 */
		ready     = true;
		base      = pos;
		last_keys = keys;
		return EV_NONE;
	}
	last_keys = keys;
	if (pressed & KEY_PUSH)
		return EV_OK;
	if (pressed & KEY_K0)
		return EV_BACK;
	if (pos - base >= EC11_STEP) {
		base += EC11_STEP;
		ev = EV_NEXT;
	} else if (base - pos >= EC11_STEP) {
		base -= EC11_STEP;
		ev = EV_PREV;
	}
	if (ev && settings.knob_reverse)
		ev = ev == EV_NEXT ? EV_PREV : EV_NEXT;
	return ev;
}

int ui_wait(void)
{
	int ev;
	gfx_flush();
	while (!(ev = ui_event()))
		;
	return ev;
}

void ui_frame(const char *title, const char *hint)
{
	gfx_rect(0, 0, LCD_W, BAR_H, C_BAR);
	gfx_text(8, 4, LCD_W - 16, title, C_TEXT, 1);
	gfx_rect(0, BAR_H, LCD_W, LCD_H - 2 * BAR_H, C_BG);
	gfx_rect(0, LCD_H - BAR_H, LCD_W, BAR_H, C_BAR);
	gfx_text(8, LCD_H - BAR_H + 4, LCD_W - 16, hint, C_DIM, 1);
}

static void scrollbar(int first, int shown, int total)
{
	int h = LCD_H - 2 * BAR_H, len, y;
	if (total <= shown)
		return;
	len = h * shown / total;
	if (len < 8)
		len = 8;
	y = (h - len) * first / (total - shown);
	gfx_rect(LCD_W - 4, BAR_H + y, 4, len, C_DIM);
}

int ui_list(const char *title, const char *hint, int count, ui_item_fn item, int *sel,
            uint32_t refresh_ms)
{
	int first = 0;

	for (;;) {
		int      ev;
		uint32_t t0;

		if (*sel >= count)
			*sel = count ? count - 1 : 0;
		if (*sel < first)
			first = *sel;
		if (*sel >= first + ROWS)
			first = *sel - ROWS + 1;

		ui_frame(title, hint);
		for (int r = 0; r < ROWS && first + r < count; r++) {
			char left[UI_LEFT] = "", right[UI_RIGHT] = "";
			int  y = BAR_H + r * ROW_H, rw;
			bool on = first + r == *sel;

			item(first + r, left, right);
			if (on)
				gfx_rect(0, y, LCD_W - 6, ROW_H, C_ACCENT);
			rw = gfx_text_width(right);
			gfx_text(8, y + 4, LCD_W - 22 - rw - (rw ? 8 : 0), left, C_TEXT, 1);
			gfx_text(LCD_W - 14 - rw, y + 4, rw, right, on ? C_TEXT : C_DIM, 1);
		}
		scrollbar(first, ROWS, count);
		gfx_flush();

		t0 = hal_ms();
		while (!(ev = ui_event()))
			if (refresh_ms && hal_ms() - t0 >= refresh_ms)
				break;

		if (ev == EV_NEXT && *sel < count - 1)
			++*sel;
		else if (ev == EV_PREV && *sel > 0)
			--*sel;
		else if (ev == EV_OK && count)
			return *sel;
		else if (ev == EV_BACK)
			return -1;
	}
}

/* 按宽度折行，返回下一行的开头 */
static const char *next_line(const char *s)
{
	int w = 0;
	for (;;) {
		const char *p = s;
		uint32_t    c = utf8_next(&s);
		if (c == 0)
			return p;
		if (c == '\n')
			return s;
		w += gfx_char_width(c);
		if (w > LCD_W - 24)
			return p;
	}
}

static void draw_line(int y, const char *s, const char *end)
{
	char buf[256];
	int  n = end - s;
	if (n > (int)sizeof(buf) - 1)
		n = sizeof(buf) - 1;
	memcpy(buf, s, n);
	buf[n] = 0;
	gfx_text(8, y, LCD_W - 24, buf, C_TEXT, 1);
}

#define TEXT_ROWS  10
#define TEXT_ROW_H 19
#define TEXT_LINES 8192

void ui_text(const char *title, const char *text)
{
	static const char *lines[TEXT_LINES + 1];
	int                n = 0, first = 0;

	for (const char *s = text; *s && n < TEXT_LINES; s = next_line(s))
		lines[n++] = s;
	lines[n] = next_line(n ? lines[n - 1] : text);

	for (;;) {
		ui_frame(title, n > TEXT_ROWS ? "转动：滚动　按下/K0：返回" : "按下/K0：返回");
		for (int r = 0; r < TEXT_ROWS && first + r < n; r++)
			draw_line(BAR_H + 2 + r * TEXT_ROW_H, lines[first + r], lines[first + r + 1]);
		scrollbar(first, TEXT_ROWS, n);

		switch (ui_wait()) {
		case EV_NEXT:
			if (first + TEXT_ROWS < n)
				first++;
			break;
		case EV_PREV:
			if (first > 0)
				first--;
			break;
		default:
			return;
		}
	}
}

bool ui_confirm(const char *title, const char *text)
{
	static const char *const label[2] = {"取消", "确定"};
	int                      sel      = 0;

	for (;;) {
		const char *s = text;

		ui_frame(title, "转动：选择　按下：执行　K0：取消");
		for (int r = 0; *s && r < 7; r++) {
			const char *e = next_line(s);
			draw_line(BAR_H + 8 + r * TEXT_ROW_H, s, e);
			s = e;
		}
		for (int i = 0; i < 2; i++) {
			gfx_rect(40 + i * 130, 176, 110, 28, i == sel ? C_ACCENT : C_BAR);
			gfx_text(79 + i * 130, 182, 32, label[i], C_TEXT, 1);
		}

		switch (ui_wait()) {
		case EV_NEXT:
			sel = 1;
			break;
		case EV_PREV:
			sel = 0;
			break;
		case EV_OK:
			return sel == 1;
		default:
			return false;
		}
	}
}

void ui_progress(const char *title, const char *text, uint32_t done, uint32_t total)
{
	ui_frame(title, "请勿断电或拔卡");
	gfx_text(20, 88, LCD_W - 40, text, C_TEXT, 1);
	gfx_rect(20, 116, LCD_W - 40, 16, C_BAR);
	gfx_rect(20, 116, total ? (uint64_t)(LCD_W - 40) * done / total : 0, 16, C_ACCENT);
	gfx_flush();
}
