#include "clock.h"

#include "ff.h"
#include "hal.h"
#include "settings.h"

static uint32_t base, base_ms;

void clock_set(uint32_t unix_time)
{
	if (!unix_time)
		return;
	base    = unix_time;
	base_ms = hal_ms();
}

uint32_t clock_now(void)
{
	return base ? base + (hal_ms() - base_ms) / 1000 : 0;
}

uint32_t fat_time(uint32_t t)
{
	static const uint8_t month_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	uint32_t             day, year = 1980, month = 0, n;

	if (t < 315619200) /* 1980-01-02，再早就表示不了 */
		return 0;
	t += settings.timezone * 1800;
	day = t / 86400 - 3652; /* 1970 到 1980 的天数 */
	t %= 86400;
	for (; day >= (n = year % 4 ? 365 : 366); year++) /* 到 2099 年都对 */
		day -= n;
	for (; day >= (n = month_days[month] + (month == 1 && year % 4 == 0)); month++)
		day -= n;
	return (year - 1980) << 25 | (month + 1) << 21 | (day + 1) << 16 | t / 3600 << 11 | t / 60 % 60 << 5 | t % 60 / 2;
}

/* FatFs 建文件、写文件时调用。不知道时间就写 0，列目录时显示“-” */
DWORD get_fattime(void)
{
	return fat_time(clock_now());
}
