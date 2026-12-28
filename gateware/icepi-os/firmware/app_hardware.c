/* 硬件资源 */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "fs.h"
#include "hal.h"
#include "lang.h"
#include "resources.h" /* 由 tools/mkresources.py 从构建日志生成 */
#include "ui.h"

static char sd_total[UI_RIGHT], sd_free[UI_RIGHT];
static int  led;

static void item(int i, char *left, char *right)
{
	static const char *const name[] = {
		"处理器",   "主频",     "SDRAM",   "Flash",    "SD 卡容量", "SD 卡剩余",
		"逻辑单元", "触发器",   "块 RAM",  "运行时间", "旋钮计数",  "旋钮按键",
		"LED 测试（按下切换）",
	};
	uint32_t s = hal_ms() / 1000;

	strcpy(left, T(name[i]));
	switch (i) {
	case 0: strcpy(right, "VexRiscv RV32IM"); break;
	case 1: snprintf(right, UI_RIGHT, "%d MHz", RES_CLOCK_MHZ); break;
	case 2: snprintf(right, UI_RIGHT, "%d MB", RES_SDRAM_MB); break;
	case 3: snprintf(right, UI_RIGHT, "%d MB", RES_FLASH_MB); break;
	case 4: strcpy(right, sd_total); break;
	case 5: strcpy(right, sd_free); break;
	case 6: strcpy(right, RES_LUT); break;
	case 7: strcpy(right, RES_FF); break;
	case 8: strcpy(right, RES_BRAM); break;
	case 9:
		snprintf(right, UI_RIGHT, "%lu:%02lu:%02lu", (unsigned long)(s / 3600),
		         (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
		break;
	case 10: snprintf(right, UI_RIGHT, "%d", hal_encoder()); break;
	case 11: strcpy(right, hal_keys() & KEY_PUSH ? T("按下") : T("松开")); break;
	case 12: snprintf(right, UI_RIGHT, led ? T("LED %d 亮") : T("全灭"), led - 1); break;
	}
}

static void read_sd(void)
{
	FATFS  *fs;
	DWORD   clusters;

	strcpy(sd_total, T("无卡或不可读"));
	strcpy(sd_free, "-");
	ui_frame(T("硬件资源"), "");
	gfx_text(20, 100, LCD_W - 40, T("正在读取 SD 卡…"), C_TEXT, 1);
	gfx_flush();
	if (!fs_try_mount())
		return;
	snprintf(sd_total, UI_RIGHT, "%lu MB", (unsigned long)(hal_sd_sectors() / 2048));
	if (f_getfree("", &clusters, &fs) == FR_OK)
		snprintf(sd_free, UI_RIGHT, "%lu MB", (unsigned long)((uint64_t)clusters * fs->csize / 2048));
}

void app_hardware(void)
{
	int sel = 0;

	read_sd();
	led = 0;
	hal_leds(0);
	for (;;) {
		int i = ui_list(T("硬件资源"), T("转动：滚动　K0：返回"), 13, item, &sel, 200);
		if (i < 0)
			break;
		if (i == 12) {
			led = (led + 1) % 6;
			hal_leds(led ? 1 << (led - 1) : 0);
		}
	}
	hal_leds(0);
}
