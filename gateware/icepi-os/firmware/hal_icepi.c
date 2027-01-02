/* 板上实现：LCD、背光、旋钮、LED、Flash、重载引脚。SD 卡见 sd.c。 */
#include <generated/csr.h>
#include <generated/mem.h>
#include <generated/soc.h>
#include <libbase/uart.h>
#include <liblitespi/spiflash.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <system.h>

#include "gfx.h"
#include "hal.h"

#if FLASH_BOOT_ADDRESS - SPIFLASH_BASE != FIRMWARE_ADDR || APP_ADDR != FLASH_APP || APP_SIZE != FLASH_APP_SIZE || SETTINGS_ADDR != FLASH_SETTINGS
#error "hal.h 的 Flash 分区与 soc.py 不一致"
#endif

uint32_t hal_ms(void)
{
	timer0_uptime_latch_write(1);
	return timer0_uptime_cycles_read() / (CONFIG_CLOCK_FREQUENCY / 1000);
}

/* ---------------------------------------------------------------- LCD */

#define RES_HIGH 1
#define CS_HIGH  2

#define MADCTL_NORMAL 0x60 /* 横屏：MX | MV */
#define MADCTL_ROTATE 0xA0 /* 转 180 度：MY | MV */

static void lcd_wait(void)
{
	while (lcd_busy_read())
		;
}

static void lcd_cmd(uint8_t cmd, const uint8_t *data, int n)
{
	lcd_ctrl_write(RES_HIGH);
	lcd_tx_write(cmd);
	lcd_wait();
	for (int i = 0; i < n; i++) {
		lcd_tx_write(0x100 | data[i]);
		lcd_wait();
	}
	lcd_ctrl_write(RES_HIGH | CS_HIGH);
}

void hal_lcd_mode(bool rotate, bool invert)
{
	uint8_t madctl = rotate ? MADCTL_ROTATE : MADCTL_NORMAL;
	lcd_cmd(0x36, &madctl, 1);
	lcd_cmd(invert ? 0x21 : 0x20, NULL, 0);
}

void hal_lcd_flush(int y0, int y1)
{
	uint8_t col[4] = {0, 0, (LCD_W - 1) >> 8, (LCD_W - 1) & 0xFF};
	uint8_t row[4] = {0, y0, 0, y1 - 1};
	lcd_cmd(0x2A, col, 4);
	lcd_cmd(0x2B, row, 4);

	lcd_ctrl_write(RES_HIGH);
	lcd_tx_write(0x2C);
	lcd_wait();
	lcd_base_write((uint32_t)fb[y0]);
	lcd_length_write((y1 - y0) * LCD_W * 2);
	lcd_wait();
	lcd_ctrl_write(RES_HIGH | CS_HIGH);
}

void hal_lcd_init(void)
{
	uint8_t rgb565 = 0x55;

	lcd_ctrl_write(CS_HIGH); /* 硬件复位 */
	busy_wait(10);
	lcd_ctrl_write(RES_HIGH | CS_HIGH);
	busy_wait(120);
	lcd_cmd(0x11, NULL, 0); /* 退出睡眠 */
	busy_wait(120);
	lcd_cmd(0x3A, &rgb565, 1);
	hal_lcd_mode(false, false);
	hal_lcd_flush(0, LCD_H); /* 先清屏再开显示 */
	lcd_cmd(0x29, NULL, 0);
}

void hal_backlight(int percent)
{
	blk_width_write(blk_period_read() / 100 * percent);
	blk_enable_write(1);
}

/* ---------------------------------------------------------------- 输入、LED */

int hal_encoder(void)
{
	return (int)encoder_count_read();
}

int hal_keys(void)
{
	return encoder_keys_read();
}

void hal_leds(int mask)
{
	leds_out_write(mask);
}

#if SRAM_SIZE != HAL_FAST_SIZE
#error "片上内存的大小与 hal.h 不一致"
#endif

uint8_t *hal_fast(void)
{
	return (uint8_t *)SRAM_BASE; /* 只有 BIOS 用它；固件的栈在 SDRAM */
}

uint32_t hal_ram_used(void)
{
	extern char _ebss[]; /* 见 linker.ld */
	return (uint32_t)_ebss - MAIN_RAM_BASE;
}

void *hal_spare(uint32_t *size)
{
	*size = ROM_RING_BASE - MAIN_RAM_BASE - hal_ram_used(); /* 环形内存在后面，再后面是栈 */
	return (void *)(MAIN_RAM_BASE + hal_ram_used());
}

/* ---------------------------------------------------------------- Flash */

const uint8_t *hal_flash(uint32_t addr)
{
	return (const uint8_t *)(SPIFLASH_BASE + addr);
}

bool hal_flash_erase(uint32_t addr, uint32_t len)
{
	if (!flash_range_ok(addr, len))
		return false;
	spiflash_erase_range(addr, len);
	return true;
}

bool hal_flash_write(uint32_t addr, const uint8_t *data, uint32_t len)
{
	/* spiflash_write_stream 每页写后回读比对，出错返回 -1 */
	return flash_range_ok(addr, len) &&
	       spiflash_write_stream(addr, (uint8_t *)data, len) == (int)len;
}

/* ---------------------------------------------------------------- USB 串口 */

#define BAUD 1000000 /* tools/load.py、tools/put.py 用同样的值 */

void hal_uart_init(void)
{
#ifdef CSR_UART_PHY_TUNING_WORD_ADDR /* 整机仿真没有真实串口 */
	busy_wait(5); /* 等 BIOS 的最后几个字符发完 */
	uart_phy_tuning_word_write(((uint64_t)BAUD << 32) / CONFIG_CLOCK_FREQUENCY);
#endif
}

int hal_uart_read(void)
{
	int c;

	if (uart_rxempty_read())
		return -1;
	c = uart_rxtx_read();
	uart_ev_pending_write(UART_EV_RX); /* 取出下一字节 */
	return c;
}

void hal_uart_write(const char *s, int n)
{
	while (n--) {
		while (uart_txfull_read())
			;
		uart_rxtx_write(*s++);
	}
}

void hal_log(const char *fmt, ...)
{
	char    buf[600];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	hal_uart_write(buf, strlen(buf));
}

/* ---------------------------------------------------------------- 监控板 */

void hal_mon_snap(void)
{
	rom250_snap_write(1);
}

uint32_t hal_mon_read(int reg)
{
	rom250_addr_write(reg);
	(void)rom250_addr_read(); /* 等两拍，数据才跟上 */
	return rom250_data_read();
}

void hal_mon_write(int reg, uint32_t value)
{
	rom250_addr_write(reg);
	rom250_wdata_write(value);
}

uint32_t hal_ring_size(void)
{
	return ROM_RING_SIZE;
}

const uint8_t *hal_ring(uint32_t pos)
{
	flush_cpu_dcache(); /* 内容是监控板写的，处理器的缓存不知道 */
	return (const uint8_t *)ROM_RING_BASE + pos % ROM_RING_SIZE;
}

/* ---------------------------------------------------------------- USB 主机 */

int hal_usb_line(int port)
{
	return usbhost_line_read() >> (2 * port) & 3;
}

void hal_usb_ctrl(int port, bool sof, bool reset)
{
	usbhost_ctrl_write(port | sof << 1 | reset << 2);
}

int hal_usb_xfer(uint32_t token, const uint8_t *packet, int n, uint8_t reply[68])
{
	uint32_t status, word;

	for (int i = 0; i < n; i += 4) {
		memcpy(&word, packet + i, 4);
		usbhost_tx_write(word);
	}
	usbhost_start_write(n | token << 8);
	while ((status = usbhost_status_read()) & 1)
		;
	if (status & 2)
		return -1;
	n = status >> 2;
	for (int i = 0; i < n; i += 4) {
		word = usbhost_rx_read();
		memcpy(reply + i, &word, 4);
	}
	return n;
}

void hal_usb_send(uint32_t token, bool data1, const void *p, uint32_t n)
{
	usbhost_sender_base_write((uint32_t)p);
	usbhost_sender_token_write(token | data1 << 24);
	usbhost_sender_length_write(n);
}

bool hal_usb_sending(uint32_t *sent, bool *data1, bool *failed)
{
	uint32_t status = usbhost_sender_status_read(); /* 先看状态：停下以后 sent 不再变 */

	*sent   = usbhost_sender_sent_read();
	*failed = status & 2;
	*data1  = status & 4;
	return status & 1;
}

void hal_usb_send_stop(void)
{
	usbhost_sender_stop_write(1);
}

/* ---------------------------------------------------------------- MD5 */

void hal_md5_start(const uint32_t s[4], const void *p, uint32_t blocks)
{
	while (md5_busy_read()) /* 上一次的结果没人要了 */
		;
	md5_state0_write(s[0]);
	md5_state1_write(s[1]);
	md5_state2_write(s[2]);
	md5_state3_write(s[3]);
	md5_base_write((uint32_t)p);
	md5_blocks_write(blocks);
}

void hal_md5_wait(uint32_t s[4])
{
	while (md5_busy_read())
		;
	s[0] = md5_state0_read();
	s[1] = md5_state1_read();
	s[2] = md5_state2_read();
	s[3] = md5_state3_read();
}

/* ---------------------------------------------------------------- 重启 */

void hal_reboot(void)
{
	programn_out_write(0);
	busy_wait(1000);
	programn_out_write(1);
}
