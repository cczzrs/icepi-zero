/* 系统设置 */
#include "settings.h"

#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "clock.h"
#include "esp32.h"
#include "hal.h"
#include "lang.h"
#include "ui.h"
#include "usbhost.h"

#define MAGIC 0x31534F49 /* "IOS1" */
#define TZ_MIN -24 /* UTC-12:00 到 UTC+14:00 */
#define TZ_MAX 28

static const struct settings defaults = {.magic = MAGIC, .brightness = 80};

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
	if (settings.language >= N_LANGS) /* 旧版没有这些项，读到的是 0xFF 或 0 */
		settings.language = settings.timezone = 0;
	if (settings.about > 1)
		settings.about = 0;
	if (settings.timezone < TZ_MIN || settings.timezone > TZ_MAX)
		settings.timezone = 0;
	settings.reserved = 0;
	for (int i = 0; i < N_AREAS; i++)
		if (settings.updated[i] == 0xFFFFFFFF)
			settings.updated[i] = 0;
	apply();
}

static bool save(void)
{
	settings.updated[AREA_SETTINGS] = clock_now();
	return hal_flash_erase(SETTINGS_ADDR, sizeof(settings)) &&
	       hal_flash_write(SETTINGS_ADDR, (const uint8_t *)&settings, sizeof(settings));
}

void settings_updated(int areas)
{
	struct settings old = settings;

	if (!clock_now()) { /* 问一下 ESP32-S3 */
		if (usb_open() == USB_ESP32S3)
			agent_version(300);
		usb_close();
	}
	for (int i = 0; i < N_AREAS; i++)
		if (areas & 1 << i)
			settings.updated[i] = clock_now();
	if (memcmp(&old, &settings, sizeof(settings)))
		save();
}

static void timezone_item(int i, char *left, char *right)
{
	int half = i + TZ_MIN, n = half < 0 ? -half : half;

	snprintf(left, UI_RIGHT, "UTC%c%d:%02d", half < 0 ? '-' : '+', n / 2, n % 2 * 30);
}

static void item(int i, char *left, char *right)
{
	static const char *const name[] = {"语言", "亮度", "屏幕旋转 180°", "反色", "旋钮反向", "时区", "恢复默认", "关于"};
	const int value[] = {0, 0, settings.rotate, settings.invert, settings.knob_reverse};

	/* 语言一项总带英文，选错语言也能找回来 */
	snprintf(left, UI_LEFT, i == 0 && strcmp(T(name[0]), "Language") ? "%s / Language" : "%s", T(name[i]));
	if (i == 0)
		strcpy(right, lang_names[settings.language]);
	else if (i == 1)
		snprintf(right, UI_RIGHT, "%d%%", settings.brightness);
	else if (i < 5)
		strcpy(right, value[i] ? T("开") : T("关"));
	else if (i == 5)
		timezone_item(settings.timezone - TZ_MIN, right, NULL);
	else if (i == 7)
		strcpy(right, settings.about ? "CONG" : "0-0.cc");
}

static void language_item(int i, char *left, char *right)
{
	strcpy(left, lang_names[i]);
}

static void choose_timezone(void)
{
	struct ui_pos pos = {settings.timezone - TZ_MIN, 0};
	int           i   = ui_list(T("时区"), T("按下：选用　K0：返回"), TZ_MAX - TZ_MIN + 1, timezone_item, &pos, 0);
	if (i >= 0)
		settings.timezone = i + TZ_MIN;
}

static void choose_language(void)
{
	struct ui_pos pos = {settings.language, 0};
	int           i   = ui_list(T("语言"), T("按下：选用　K0：返回"), N_LANGS, language_item, &pos, 0);
	if (i >= 0)
		settings.language = i;
}

void app_settings(void)
{
	struct settings old = settings, now;
	struct ui_pos   pos = {0, 0};

	for (;;) {
		switch (ui_list(T("系统设置"), T("按下：更改　K0：保存并返回"), 8, item, &pos, 0)) {
		case 0:
			choose_language();
			break;
		case 1:
			settings.brightness = settings.brightness >= 100 ? 10 : settings.brightness + 10;
			break;
		case 2:
			settings.rotate ^= 1;
			break;
		case 3:
			settings.invert ^= 1;
			break;
		case 4:
			settings.knob_reverse ^= 1;
			break;
		case 5:
			choose_timezone();
			break;
		case 6: /* 语言、时区和更新时间不变 */
			now               = settings;
			settings          = defaults;
			settings.language = now.language;
			settings.timezone = now.timezone;
			memcpy(settings.updated, now.updated, sizeof(now.updated));
			break;
		case 7:
			settings.about ^= 1;
			break;
		default:
			if (memcmp(&old, &settings, sizeof(settings)) && !save())
				ui_text(T("系统设置"), T("设置没有存入 Flash：写入校验失败。\n本次开机内仍然有效。"));
			return;
		}
		apply();
	}
}
