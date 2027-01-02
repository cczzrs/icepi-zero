/* 硬件接口。hal_icepi.c 是板上实现，test/hal_host.c 是电脑端实现。 */
#ifndef HAL_H
#define HAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Flash 分区，与 soc.py 一致 */
#define SYSTEM_ADDR   0        /* 系统比特流 */
#define SYSTEM_SIZE   0x400000 /* 含固件；只有 app_system.c 更新系统时才写 */
#define FIRMWARE_ADDR 0x200000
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

/* 一次只允许写一个区，不能跨区，否则返回 false */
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

/* 监控板（rom250/rommon.v）：rom-250 的一切都从它读，系统不直接碰 rom-250 */
void     hal_mon_snap(void);        /* 把全部状态存成同一时刻的快照 */
uint32_t hal_mon_read(int reg);
void     hal_mon_write(int reg, uint32_t value);
/* 监控板写文字的环形内存：大小，和第 pos 个字节所在的位置。到末尾就不连续了，要分两次取 */
uint32_t       hal_ring_size(void);
const uint8_t *hal_ring(uint32_t pos);

/* USB 主机，两个口（丝印 1、2），每次用一个，见 usbhost.py */
int  hal_usb_line(int port); /* bit0 D+，bit1 D−。D+ 为高说明接了全速设备 */
void hal_usb_ctrl(int port, bool sof, bool reset); /* sof：每 1 ms 发心跳包；reset：拉低总线 */
/* 发令牌包，n 不为 0 时再发数据包（PID、内容、CRC16，最多 67 字节），然后收应答。
 * 返回应答的字节数（从 PID 起，含 CRC16，校验已查过）；0 没有应答，-1 应答有错 */
int  hal_usb_xfer(uint32_t token, const uint8_t *packet, int n, uint8_t reply[68]);
/* 由独立电路发一段数据，不占处理器：p 要 4 字节对齐，data1：第一个包是 DATA1。发的时候不能用 hal_usb_xfer */
void hal_usb_send(uint32_t token, bool data1, const void *p, uint32_t n);
bool hal_usb_sending(uint32_t *sent, bool *data1, bool *failed); /* 还在发。sent：对方已收下的字节数；data1：下一个包是 DATA1 */
void hal_usb_send_stop(void);
/* 由独立电路算 MD5，只算整块（64 字节），s 是中间结果，p 要 4 字节对齐 */
void hal_md5_start(const uint32_t s[4], const void *p, uint32_t blocks);
void hal_md5_wait(uint32_t s[4]); /* 等它算完 */

/* 片上内存，写它比写 SDRAM 快得多。固件其他地方不用；内容不保留 */
#define HAL_FAST_SIZE 8192
uint8_t *hal_fast(void);

uint32_t hal_ram_used(void); /* 固件的程序和数据占用的 SDRAM 字节数，从 SDRAM 开头算起 */
void    *hal_spare(uint32_t *size); /* 其余的 SDRAM，不含栈和监控板的环形内存；内容不保留 */

void hal_reboot(void); /* 拉低 PROGRAMN；1 秒后仍返回说明没有重启 */

static inline bool flash_range_ok(uint32_t addr, uint32_t len)
{
	return (len <= SYSTEM_SIZE && addr <= SYSTEM_SIZE - len) ||
	       (addr >= APP_ADDR && len <= APP_SIZE && addr - APP_ADDR <= APP_SIZE - len) ||
	       (addr == SETTINGS_ADDR && len <= 0x10000);
}

#endif
