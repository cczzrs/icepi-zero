/* 硬件资源：先列出设备，选中后看详情。USB 口上接了别的设备会自动多出一行 */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "fs.h"
#include "hal.h"
#include "lang.h"
#include "resources.h" /* 由 tools/mkresources.py 从构建日志生成 */
#include "settings.h"
#include "ui.h"
#include "usbhost.h"

#define HINT T("按下：选择　K0：返回")

/* ---------------------------------------------------------------- Icepi Zero */

static char sd_total[UI_RIGHT], sd_free[UI_RIGHT];
static int  led;

static void board_item(int i, char *left, char *right)
{
	static const char *const name[] = {
		OS_NAME, "处理器",   "主频",   "SDRAM",  "Flash",    "SD 卡容量",            "SD 卡剩余",
		"逻辑单元", "触发器", "块 RAM", "运行时间", "LED 测试（按下切换）",
	};
	uint32_t s = hal_ms() / 1000;

	strcpy(left, T(name[i]));
	switch (i) {
	case 0: strcpy(right, RES_VERSION); break;
	case 1: strcpy(right, "VexRiscv RV32IM"); break;
	case 2: snprintf(right, UI_RIGHT, "%d MHz", RES_CLOCK_MHZ); break;
	case 3: snprintf(right, UI_RIGHT, "%d MB", RES_SDRAM_MB); break;
	case 4: snprintf(right, UI_RIGHT, "%d MB", RES_FLASH_MB); break;
	case 5: strcpy(right, sd_total); break;
	case 6: strcpy(right, sd_free); break;
	case 7: strcpy(right, RES_LUT); break;
	case 8: strcpy(right, RES_FF); break;
	case 9: strcpy(right, RES_BRAM); break;
	case 10:
		snprintf(right, UI_RIGHT, "%lu:%02lu:%02lu", (unsigned long)(s / 3600),
		         (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
		break;
	case 11: snprintf(right, UI_RIGHT, led ? T("LED %d 亮") : T("全灭"), led - 1); break;
	}
}

static void read_sd(void)
{
	FATFS  *fs;
	DWORD   clusters;

	strcpy(sd_total, T("无卡或不可读"));
	strcpy(sd_free, "-");
	ui_frame("Icepi Zero", "");
	gfx_text(20, 100, LCD_W - 40, T("正在读取 SD 卡…"), C_TEXT, 1);
	gfx_flush();
	if (!fs_try_mount())
		return;
	snprintf(sd_total, UI_RIGHT, "%lu MB", (unsigned long)(hal_sd_sectors() / 2048));
	if (f_getfree("", &clusters, &fs) == FR_OK)
		snprintf(sd_free, UI_RIGHT, "%lu MB", (unsigned long)((uint64_t)clusters * fs->csize / 2048));
}

static void board_page(void)
{
	struct ui_pos pos = {0, 0};
	int           i;

	read_sd();
	led = 0;
	hal_leds(0);
	while ((i = ui_list("Icepi Zero", T("转动：滚动　K0：返回"), 12, board_item, &pos, 200)) >= 0)
		if (i == 11) {
			led = (led + 1) % 6;
			hal_leds(led ? 1 << (led - 1) : 0);
		}
	hal_leds(0);
}

/* ---------------------------------------------------------------- 屏和旋钮 */

static void screen_item(int i, char *left, char *right)
{
	static const char *const name[] = {"分辨率", "驱动芯片", "接口", "亮度", "旋钮计数", "旋钮按键"};

	strcpy(left, T(name[i]));
	switch (i) {
	case 0: snprintf(right, UI_RIGHT, "%d x %d", LCD_W, LCD_H); break;
	case 1: strcpy(right, "ST7789"); break;
	case 2: snprintf(right, UI_RIGHT, "SPI %d MHz", RES_CLOCK_MHZ / 2); break; /* 见 lcd.py，分频为 0 */
	case 3: snprintf(right, UI_RIGHT, "%d%%", settings.brightness); break;
	case 4: snprintf(right, UI_RIGHT, "%d", hal_encoder()); break;
	case 5: strcpy(right, hal_keys() & KEY_PUSH ? T("按下") : T("松开")); break;
	}
}

static void screen_page(void)
{
	struct ui_pos pos = {0, 0};

	while (ui_list("2.4 TFT + EC11", T("转动：滚动　K0：返回"), 6, screen_item, &pos, 200) >= 0)
		;
}

/* ---------------------------------------------------------------- USB 口上的设备 */

static struct {
	int             line, tries;
	struct usb_info info;
} ports[2];
static int esp_port;    /* 接着 ESP32-S3 的口，没有时为 -1 */
static int others[2], n_others; /* 其余有设备的口 */

/* 线上的电平变了才去认设备 */
static void scan_usb(void)
{
	esp_port = -1;
	n_others = 0;
	for (int p = 0; p < 2; p++) {
		int line = hal_usb_line(p);

		if (line != ports[p].line) {
			memset(&ports[p], 0, sizeof(ports[p]));
			ports[p].line = line;
		}
		if (line == 1 && !ports[p].info.id && ports[p].tries < 3) { /* 刚插上时可能还没准备好 */
			ports[p].tries++;
			usb_identify(p, &ports[p].info);
		}
		if (esp_port < 0 && ports[p].info.id == USB_ESP32S3)
			esp_port = p;
		else if (line == 1 || line == 2)
			others[n_others++] = p;
	}
}

static int shown; /* 正在看的口 */

static const char *product(int p)
{
	return *ports[p].info.product ? ports[p].info.product : T("USB 设备");
}

static void usb_item(int i, char *left, char *right)
{
	static const char *const name[]   = {"产品", "厂商", "VID:PID", "接口", "速度"};
	const struct usb_info   *info     = &ports[shown].info;

	strcpy(left, T(name[i]));
	strcpy(right, "-");
	switch (i) {
	case 0:
	case 1:
		if (i ? *info->maker : *info->product)
			strcpy(right, i ? info->maker : info->product);
		break;
	case 2:
		if (info->id)
			snprintf(right, UI_RIGHT, "%04x:%04x", (unsigned)(info->id >> 16), (unsigned)(info->id & 0xFFFF));
		break;
	case 3: snprintf(right, UI_RIGHT, "USB %d", shown + 1); break; /* 板上丝印的编号 */
	case 4: strcpy(right, ports[shown].line == 1 ? "12 Mb/s" : "1.5 Mb/s"); break;
	}
}

static void usb_page(int p)
{
	struct ui_pos pos = {0, 0};

	shown = p;
	while (ui_list(product(p), T("转动：滚动　K0：返回"), 5, usb_item, &pos, 0) >= 0)
		;
}

/* ---------------------------------------------------------------- 设备列表 */

static void device_item(int i, char *left, char *right)
{
	switch (i) {
	case 0: strcpy(left, "Icepi Zero"); break;
	case 1: strcpy(left, T("显示屏 2.4 TFT + EC11")); break;
	case 2:
		strcpy(left, "ESP32-S3");
		strcpy(right, esp_port >= 0 ? T("已连接") : T("未连接"));
		break;
	default:
		strcpy(left, product(others[i - 3]));
		snprintf(right, UI_RIGHT, "USB %d", others[i - 3] + 1);
	}
}

void app_hardware(void)
{
	struct ui_pos pos = {0, 0, true};

	for (;;) {
		int i;

		scan_usb();
		i = ui_list(T("硬件资源"), HINT, 3 + n_others, device_item, &pos, 500);
		if (i == 0)
			board_page();
		else if (i == 1)
			screen_page();
		else if (i == 2)
			app_esp32();
		else if (i > 2)
			usb_page(others[i - 3]);
		else if (i != UI_REFRESH)
			return;
	}
}
