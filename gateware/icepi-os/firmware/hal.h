/* 硬件接口。hal_icepi.c 是板上实现，test/hal_host.c 是电脑端实现。 */
#ifndef HAL_H
#define HAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Flash 分区，与 soc.py 一致 */
#define APP_ADDR      0x400000
#define APP_SIZE      0x200000
#define SETTINGS_ADDR 0xFF0000

#define KEY_PUSH 1
#define KEY_K0   2

uint32_t hal_ms(void);

void hal_lcd_init(void);
void hal_lcd_mode(bool rotate, bool invert);
void hal_lcd_flush(int y0, int y1); /* 发送帧缓存第 y0 到 y1-1 行 */
void hal_backlight(int percent);

int  hal_encoder(void); /* A/B 边沿累计值 */
int  hal_keys(void);    /* KEY_* 按下为 1 */
void hal_leds(int mask);

/* 地址只允许在程序区和设置区内，否则返回 false */
const uint8_t *hal_flash(uint32_t addr); /* 内存映射读 */
bool hal_flash_erase(uint32_t addr, uint32_t len);
bool hal_flash_write(uint32_t addr, const uint8_t *data, uint32_t len);

/* SD 卡，512 字节扇区 */
bool     hal_sd_init(void);
uint32_t hal_sd_sectors(void);
bool     hal_sd_read(uint8_t *buf, uint32_t sector, uint32_t count);
bool     hal_sd_write(const uint8_t *buf, uint32_t sector, uint32_t count);

/* USB 串口。直接读写硬件，不经 printf 的缓冲区（没开中断时会滞留） */
void hal_uart_init(void);
int  hal_uart_read(void); /* 没有数据返回 -1 */
void hal_uart_write(const char *s, int n);
void hal_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void hal_reboot(void); /* 拉低 PROGRAMN；1 秒后仍返回说明没有重启 */

static inline bool flash_range_ok(uint32_t addr, uint32_t len)
{
	return (addr >= APP_ADDR && len <= APP_SIZE && addr - APP_ADDR <= APP_SIZE - len) ||
	       (addr == SETTINGS_ADDR && len <= 0x10000);
}

#endif
