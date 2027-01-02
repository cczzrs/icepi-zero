#include "ui.h"

#include <stdio.h>
#include <string.h>

#include "hal.h"
#include "lang.h"
#include "settings.h"
#include "usb.h"

#define ROW_H    24
#define ROWS     8
#define EC11_STEP 4 /* 每格的 A/B 边沿数 */
#define HOLD_MS   600 /* 按住这么久算长按 */

static int base, last_keys; /* 旋钮和按键上次的位置 */

bool ui_back(void)
{
	int keys, pressed;

	base    = hal_encoder(); /* 这时转旋钮不算操作 */
	keys    = hal_keys();
	pressed = keys & ~last_keys;

	last_keys = keys;
	return pressed & KEY_K0;
}

int ui_event(void)
{
	static bool ready;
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

/* 刚按下旋钮：等到松开返回 false，按够时间返回 true */
static bool held(void)
{
	uint32_t t0 = hal_ms();

	while (hal_keys() & KEY_PUSH)
		if (hal_ms() - t0 >= HOLD_MS)
			return true;
	return false;
}

int ui_wait(void)
{
	int ev;
	gfx_flush();
	while (!(ev = ui_event()))
		;
	return ev;
}

void ui_line(int y, bool split)
{
	int parts = split ? 2 : 1, len = LCD_W / parts - 2 * GAP;

	for (int i = 0; i < parts; i++)
		gfx_strip(i * LCD_W / parts + GAP, y, len, 1, C_LINE, len);
}

static void frame(const char *title, const char *hint, bool split_bottom)
{
	int w = gfx_text_width(title);

	if (w > LCD_W - 16)
		w = LCD_W - 16;
	gfx_rect(0, 0, LCD_W, LCD_H, C_BG);
	gfx_text((LCD_W - w) / 2, 3, w, title, C_TEXT, 1);
	ui_line(BAR_H - 1, false);
	ui_line(LCD_H - BAR_H, split_bottom);
	gfx_small(8, LCD_H - BAR_H + 5, LCD_W - 16, hint, C_DIM);
}

void ui_frame(const char *title, const char *hint)
{
	frame(title, hint, false);
}

static void scrollbar(int first, int shown, int total)
{
	int h = LCD_H - 2 * BAR_H, len, y;
	if (total <= shown)
		return;
	len = h * shown / total;
	if (len < 16)
		len = 16;
	y = (h - len) * first / (total - shown);
	gfx_strip(LCD_W - 3, BAR_H + y, 2, len, C_DIM, len);
}

int ui_list(const char *title, const char *hint, int count, ui_item_fn item, struct ui_pos *pos,
            uint32_t refresh_ms)
{
	for (;;) {
		int      ev, first = pos->first, *sel = &pos->sel;
		uint32_t t0;

		if (*sel >= count)
			*sel = count ? count - 1 : 0;
		if (first > count - ROWS) /* 行数变少了，不留空行 */
			first = count > ROWS ? count - ROWS : 0;
		if (*sel < first)
			first = *sel;
		if (*sel >= first + ROWS)
			first = *sel - ROWS + 1;
		pos->first = first;

		ui_frame(title, hint);
		for (int r = 0; r < ROWS && first + r < count; r++) {
			char left[UI_LEFT] = "", right[UI_RIGHT] = "";
			int  y = BAR_H + r * ROW_H, rw, lw;
			bool on = first + r == *sel;

			item(first + r, left, right);
			/* 选中行的底色铺满两条分隔线之间，分隔线照常画；最后一行下面是底栏的线 */
			if (on)
				gfx_strip(0, y, LCD_W - 6, ROW_H - 1, C_SELECT, LCD_W - 6);
			if (r < ROWS - 1)
				gfx_strip(0, y + ROW_H - 1, LCD_W - 6, 1, C_LINE, LCD_W - 6);
			rw = gfx_text_width(right);
			lw = gfx_text_width(left);
			if (lw > LCD_W - 22 - rw - (rw ? 8 : 0))
				lw = LCD_W - 22 - rw - (rw ? 8 : 0);
			/* 阿拉伯语左右对调，名称靠右 */
			gfx_text(settings.language == LANG_AR ? LCD_W - 14 - lw : 8, y + 4, lw, left,
			         on ? C_SELTEXT : C_TEXT, 1);
			gfx_text(settings.language == LANG_AR ? 8 : LCD_W - 14 - rw, y + 4, rw, right,
			         on ? C_SELTEXT : C_DIM, 1);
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
		else if (ev == EV_OK && pos->hold && held())
			return UI_HOLD;
		else if (ev == EV_OK && count)
			return *sel;
		else if (ev == EV_BACK)
			return -1;
		else if (ev == EV_NONE && pos->poll)
			return UI_REFRESH;
	}
}

/* 前后都能折行的字符：汉字、假名等。韩文按空格断；
 * 私用区是印地文、阿拉伯文的小块（见 tools/mkfont.py），词中间不能断 */
static bool breakable(uint32_t c)
{
	return gfx_char_width(c) == 16 && !(c >= 0xAC00 && c < 0xF900);
}

/* 按宽度折行，返回下一行的开头 */
static const char *next_line(const char *s)
{
	const char *brk = NULL;
	int         w   = 0;

	for (;;) {
		const char *p = s;
		uint32_t    c = utf8_next(&s);

		if (c == 0)
			return p;
		if (c == '\n')
			return s;
		if (breakable(c) && w)
			brk = p;
		w += gfx_char_width(c);
		if (w > LCD_W - 24 && c != ' ')
			return brk ? brk : p;
		if (c == ' ' || breakable(c))
			brk = s;
	}
}

static void draw_line(int y, const char *s, const char *end)
{
	char buf[256];
	int  n = end - s;

	while (n && (s[n - 1] == '\n' || s[n - 1] == ' '))
		n--;
	if (n > (int)sizeof(buf) - 1)
		n = sizeof(buf) - 1;
	memcpy(buf, s, n);
	buf[n] = 0;
	gfx_text(8, y, LCD_W - 24, buf, C_TEXT, 1);
}

void ui_message(const char *title, const char *text)
{
	ui_frame(title, "");
	gfx_text(20, 100, LCD_W - 40, text, C_TEXT, 1);
	gfx_flush();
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
		ui_frame(title, n > TEXT_ROWS ? T("转动：滚动　按下/K0：返回") : T("按下/K0：返回"));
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

#define BTN_Y 180 /* 下方两格：取消 | 确定 */

bool ui_confirm(const char *title, const char *text)
{
	static const char *const label[2] = {"取消", "确定"};
	int                      sel      = 0;

	for (;;) {
		const char *s = text;

		frame(title, T("转动：选择　按下：执行　K0：取消"), true);
		for (int r = 0; *s && r < 7; r++) {
			const char *e = next_line(s);
			draw_line(BAR_H + 8 + r * TEXT_ROW_H, s, e);
			s = e;
		}
		ui_line(BTN_Y, true);
		gfx_strip(LCD_W / 2, BTN_Y + GAP, 1, LCD_H - BAR_H - BTN_Y - 2 * GAP, C_LINE,
		          LCD_H - BAR_H - BTN_Y - 2 * GAP);
		for (int i = 0; i < 2; i++) {
			int w;
			if (i == sel)
				gfx_strip(i * LCD_W / 2 + GAP, BTN_Y + 1, LCD_W / 2 - 2 * GAP, LCD_H - BAR_H - BTN_Y - 1,
				          C_SELECT, LCD_W / 2 - 2 * GAP);
			w = gfx_text_width(T(label[i]));
			gfx_text(LCD_W / 4 + i * LCD_W / 2 - w / 2, BTN_Y + 9, w, T(label[i]), i == sel ? C_SELTEXT : C_DIM, 1);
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

#define KEY_COLS 19
#define KEY_H    22

bool ui_input(const char *title, char *buf, int size)
{
	return ui_input_at(title, buf, size, strlen(buf));
}

bool ui_input_at(const char *title, char *buf, int size, int cursor)
{
	static const char        keys[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
	                                  " !\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~";
	static const char *const label[] = {"\xE2\x86\x90", "\xE2\x86\x92", "删除", "完成"}; /* 前两个是左右箭头 */
	enum { LEFT, RIGHT, ERASE, DONE, BUTTONS };
	const int   n_keys = sizeof(keys) - 1; /* 95 个，正好 5 行 */
	const int   y0 = BAR_H + 36, y1 = y0 + 5 * KEY_H + 6, cell = LCD_W / BUTTONS;
	static char text[UI_INPUT_MAX];
	int         sel = 0;

	snprintf(text, sizeof(text), "%s", buf);
	for (;;) {
		const char *from = text, *p, *next;
		char        shown[256];
		int         w = 0, x, before = cursor;

		frame(title, T("转动：选择　按下：输入　K0：取消"), false);
		/* 太长时从左边略去，让光标留在屏上 */
		for (p = text; p < text + cursor;)
			w += gfx_char_width(utf8_next(&p));
		while (w > LCD_W - 32)
			w -= gfx_char_width(utf8_next(&from));
		for (p = next = from, x = 0; *p && next - from < (int)sizeof(shown) - 4; p = next) {
			x += gfx_char_width(utf8_next(&next));
			if (x > LCD_W - 16)
				break;
		}
		memcpy(shown, from, p - from);
		shown[p - from] = 0;
		gfx_text(8, BAR_H + 9, LCD_W - 16, shown, C_TEXT, 1);
		gfx_rect(8 + w, BAR_H + 26, 8, 2, C_TEXT);
		ui_line(y0 - 4, false);
		for (int i = 0; i < n_keys; i++) {
			char c[2] = {keys[i]};
			int  kx = 8 + i % KEY_COLS * 16, y = y0 + i / KEY_COLS * KEY_H;
			if (i == sel)
				gfx_rect(kx, y, 16, KEY_H, C_SELECT);
			if (c[0] == ' ') /* 空格画成一个槽 */
				gfx_rect(kx + 3, y + 15, 10, 2, i == sel ? C_SELTEXT : C_DIM);
			else
				gfx_text(kx + 4, y + 3, 8, c, i == sel ? C_SELTEXT : C_DIM, 1);
		}
		ui_line(y1, false);
		for (int i = 0; i < BUTTONS; i++) {
			const char *name = T(label[i]);
			int         lw = gfx_text_width(name), h = LCD_H - BAR_H - y1 - 1;
			if (sel == n_keys + i)
				gfx_strip(i * cell + GAP, y1 + 1, cell - 2 * GAP, h, C_SELECT, cell - 2 * GAP);
			gfx_text(cell / 2 + i * cell - lw / 2, y1 + 1 + (h - 16) / 2, lw, name, sel == n_keys + i ? C_SELTEXT : C_DIM, 1);
		}
		while (before && (text[--before] & 0xC0) == 0x80) /* 光标前一个字的开头 */
			;

		switch (ui_wait()) {
		case EV_NEXT:
			sel = (sel + 1) % (n_keys + BUTTONS);
			break;
		case EV_PREV: /* 从 a 往回转一格就是“完成” */
			sel = (sel + n_keys + BUTTONS - 1) % (n_keys + BUTTONS);
			break;
		case EV_OK:
			if (sel == n_keys + DONE) {
				strcpy(buf, text);
				return true;
			}
			if (sel == n_keys + LEFT) {
				cursor = before;
			} else if (sel == n_keys + RIGHT) {
				p = text + cursor;
				utf8_next(&p);
				cursor = p - text;
			} else if (sel == n_keys + ERASE) {
				memmove(text + before, text + cursor, strlen(text + cursor) + 1);
				cursor = before;
			} else if ((int)strlen(text) < size - 1) {
				memmove(text + cursor + 1, text + cursor, strlen(text + cursor) + 1);
				text[cursor++] = keys[sel];
			}
			break;
		default:
			return false;
		}
	}
}

static void progress(const char *title, const char *text, uint32_t done, uint32_t total, const char *hint)
{
	ui_frame(title, hint);
	gfx_text(20, 88, LCD_W - 40, text, C_TEXT, 1);
	gfx_strip(20, 120, LCD_W - 40, 1, C_LINE, LCD_W - 40);
	gfx_strip(20, 119, LCD_W - 40, 3, C_TEXT, total ? (uint64_t)(LCD_W - 40) * done / total : 0);
	gfx_flush();
}

void ui_progress(const char *title, const char *text, uint32_t done, uint32_t total)
{
	progress(title, text, done, total, T("请勿断电或拔卡"));
}

void ui_progress_stop(const char *title, const char *text, uint32_t done, uint32_t total)
{
	progress(title, text, done, total, T("K0：停止"));
}
