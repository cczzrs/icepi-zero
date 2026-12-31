/* ICEPi OS：启动和主菜单 */
#include <stdbool.h>
#include <stdint.h>

#include "apps.h"
#include "hal.h"
#include "lang.h"
#include "settings.h"
#include "ui.h"

static const struct app {
	const char *name;
	int         icon;
	void (*run)(void);
} apps[] = {
	{"系统设置",   ICON_SETTINGS, app_settings},
	{"文件管理",   ICON_FILES, app_files},
	{"硬件资源",   ICON_HARDWARE, app_hardware},
	{"自定义程序", ICON_PROGRAMS, app_programs},
	{"监控板",     ICON_MONITOR, app_monitor},
};

#define N_APPS ((int)(sizeof(apps) / sizeof(apps[0])))

/* 每页 2×2 格，格子之间只画线 */
#define PAGE   4
#define CELL_W (LCD_W / 2)
#define CELL_H ((LCD_H - 2 * BAR_H) / 2)

static int size[PAGE]; /* 当前页各图标的大小，动画过程中逐步变化 */

static void draw_cell(int i, bool on)
{
	const struct app *app  = &apps[i];
	const char       *name = T(app->name);
	int               col = i % PAGE % 2, row = i % PAGE / 2;
	int               x = col * CELL_W, y = BAR_H + row * CELL_H;
	int               w = gfx_text_width(name), s = size[i % PAGE];

	/* 格子里不碰分隔线：竖线在右列的第一列，横线在下排的第一行 */
	gfx_rect(x + col, y + row, CELL_W - col, CELL_H - row, C_BG);
	if (on)
		gfx_strip(x + GAP, y + row, CELL_W - 2 * GAP, CELL_H - row, C_SELECT, CELL_W - 2 * GAP);
	gfx_icon(x + (CELL_W - s) / 2, y + 38 - s / 2, app->icon, s, on ? C_SELTEXT : C_ICON);
	gfx_text(x + (CELL_W - w) / 2, y + 75, w, name, on ? C_SELTEXT : C_DIM, 1);
}

/* 图标应有的大小；"关于"设为 CONG 时始终最大 */
static int target_size(bool on)
{
	return on || settings.about ? ICON_MAX : ICON_MIN;
}

/* 选中的图标像放大镜下一样放大，其余缩回；每次调用走一步，全部到位后返回 false */
static bool animate(int sel)
{
	bool moving = false;

	for (int i = sel / PAGE * PAGE; i < N_APPS && i < sel / PAGE * PAGE + PAGE; i++) {
		int *s = &size[i % PAGE], target = target_size(i == sel);
		if (*s == target)
			continue;
		*s += *s < target ? ICON_STEP : -ICON_STEP;
		moving = true;
		draw_cell(i, i == sel);
	}
	return moving;
}

static void draw_menu(int sel)
{
	ui_frame(OS_NAME, T("转动：选择　按下：进入"));
	gfx_rect(0, BAR_H - 3, LCD_W, 5, C_BG); /* 上下两条线也与竖线相交，改成两段 */
	gfx_rect(0, LCD_H - BAR_H - 2, LCD_W, 5, C_BG);
	ui_line(BAR_H - 1, true);
	ui_line(BAR_H + CELL_H, true);
	ui_line(LCD_H - BAR_H, true);
	for (int i = 0; i < 2; i++)
		gfx_strip(CELL_W, BAR_H + i * CELL_H + GAP, 1, CELL_H - 2 * GAP, C_LINE, CELL_H - 2 * GAP);
	for (int i = sel / PAGE * PAGE; i < N_APPS && i < sel / PAGE * PAGE + PAGE; i++) {
		size[i % PAGE] = target_size(i == sel);
		draw_cell(i, i == sel);
	}
}

int main(void)
{
	int sel = 0;

	hal_uart_init();
	hal_lcd_init();
	settings_load();
	hal_log("[os] started\n");
	hal_leds(0); /* 关掉 LiteX 默认的流水灯，免得与别的比特流混淆 */

	draw_menu(sel);
	for (;;) {
		int old = sel, ev;

		gfx_flush();
		while (!(ev = ui_event()))
			if (animate(sel))
				gfx_flush();

		if (ev == EV_NEXT)
			sel = (sel + 1) % N_APPS;
		else if (ev == EV_PREV)
			sel = (sel + N_APPS - 1) % N_APPS;
		else if (ev == EV_OK)
			apps[sel].run();

		if (ev == EV_OK || ev == EV_BACK || sel / PAGE != old / PAGE) {
			draw_menu(sel);
		} else { /* 底色立刻移过去，大小由 animate 逐步变 */
			draw_cell(old, false);
			draw_cell(sel, true);
		}
	}
}
