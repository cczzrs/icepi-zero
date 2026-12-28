/* icepi-os：启动和主菜单 */
#include <stdint.h>

#include "apps.h"
#include "hal.h"
#include "settings.h"
#include "ui.h"

static const struct app {
	const char *name;
	const char *icon; /* 一个汉字 */
	uint16_t    color;
	void (*run)(void);
} apps[] = {
	{"系统设置",   "设", RGB(88, 104, 128), app_settings},
	{"文件管理",   "文", RGB(216, 144, 32), app_files},
	{"硬件资源",   "硬", RGB(32, 152, 112), app_hardware},
	{"自定义程序", "程", RGB(136, 80, 200), app_programs},
};

#define N_APPS ((int)(sizeof(apps) / sizeof(apps[0])))

/* 每页 2×2 个图标 */
static void draw_menu(int sel)
{
	int first = sel / 4 * 4;

	ui_frame("Icepi Zero", "转动：选择　按下：进入");
	for (int i = first; i < N_APPS && i < first + 4; i++) {
		int x = 8 + (i - first) % 2 * 156, y = 30 + (i - first) / 2 * 92;
		int w = gfx_text_width(apps[i].name);

		if (i == sel)
			gfx_rect(x, y, 148, 88, C_ACCENT);
		gfx_rect(x + 3, y + 3, 142, 82, C_BAR);
		gfx_rect(x + 50, y + 10, 48, 48, apps[i].color);
		gfx_text(x + 58, y + 18, 32, apps[i].icon, C_TEXT, 2);
		gfx_text(x + 74 - w / 2, y + 63, w, apps[i].name, C_TEXT, 1);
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

	for (;;) {
		draw_menu(sel);
		switch (ui_wait()) {
		case EV_NEXT:
			sel = (sel + 1) % N_APPS;
			break;
		case EV_PREV:
			sel = (sel + N_APPS - 1) % N_APPS;
			break;
		case EV_OK:
			apps[sel].run();
			break;
		}
	}
}
