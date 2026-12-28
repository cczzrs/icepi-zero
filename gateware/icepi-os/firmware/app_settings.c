/* 系统设置 */
#include "settings.h"

#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "hal.h"
#include "ui.h"

#define MAGIC 0x31534F49 /* "IOS1" */

static const struct settings defaults = {MAGIC, 80, 0, 0, 0};

struct settings settings;

static void apply(void)
{
	hal_lcd_mode(settings.rotate, settings.invert);
	hal_backlight(settings.brightness);
	gfx_invalidate(); /* 旋转后要重发整屏 */
}

void settings_load(void)
{
	memcpy(&settings, hal_flash(SETTINGS_ADDR), sizeof(settings));
	if (settings.magic != MAGIC || settings.brightness < 10 || settings.brightness > 100 ||
	    settings.rotate > 1 || settings.invert > 1 || settings.knob_reverse > 1)
		settings = defaults;
	apply();
}

static bool save(void)
{
	return hal_flash_erase(SETTINGS_ADDR, sizeof(settings)) &&
	       hal_flash_write(SETTINGS_ADDR, (const uint8_t *)&settings, sizeof(settings));
}

static void item(int i, char *left, char *right)
{
	static const char *const name[] = {"亮度", "屏幕旋转 180°", "反色", "旋钮反向", "恢复默认"};
	const int value[] = {0, settings.rotate, settings.invert, settings.knob_reverse};

	strcpy(left, name[i]);
	if (i == 0)
		snprintf(right, UI_RIGHT, "%d%%", settings.brightness);
	else if (i < 4)
		strcpy(right, value[i] ? "开" : "关");
}

void app_settings(void)
{
	struct settings old = settings;
	int             sel = 0;

	for (;;) {
		switch (ui_list("系统设置", "按下：更改　K0：保存并返回", 5, item, &sel, 0)) {
		case 0:
			settings.brightness = settings.brightness >= 100 ? 10 : settings.brightness + 10;
			break;
		case 1:
			settings.rotate ^= 1;
			break;
		case 2:
			settings.invert ^= 1;
			break;
		case 3:
			settings.knob_reverse ^= 1;
			break;
		case 4:
			settings = defaults;
			break;
		default:
			if (memcmp(&old, &settings, sizeof(settings)) && !save())
				ui_text("系统设置", "设置没有存入 Flash：写入校验失败。\n本次开机内仍然有效。");
			return;
		}
		apply();
	}
}
