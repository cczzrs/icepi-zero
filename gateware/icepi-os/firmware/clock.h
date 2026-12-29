/* 日期和时间。板上没有时钟，从 ESP32-S3（网络对时）或电脑（传文件时）取得，断电就没了 */
#ifndef CLOCK_H
#define CLOCK_H

#include <stdint.h>

void     clock_set(uint32_t unix_time); /* 0 表示不知道，不改 */
uint32_t clock_now(void);               /* Unix 时间；还不知道时为 0 */

/* 按设置里的时区转成 FAT 格式：年-1980、月、日、时、分、秒/2 各占 7、4、5、5、6、5 位。0 还是 0 */
uint32_t fat_time(uint32_t unix_time);

#endif
