/* SPI 模式 SD 卡读写（SD 2.0 及以上）。
 * LiteX 的 liblitesdcard 只能读，拔卡后也不能重新初始化，所以单独实现。 */
#include <generated/csr.h>
#include <generated/soc.h>
#include <system.h>

#include "hal.h"

#define CS_LOW   ((1 << CSR_SPISDCARD_CS_MODE_OFFSET) | 1) /* 手动片选 */
#define CS_HIGH  (1 << CSR_SPISDCARD_CS_MODE_OFFSET)
#define DIV_INIT 128 /* 390 kHz */
#define DIV_RUN  4   /* 12.5 MHz */

static bool     block_addr; /* SDHC/SDXC 按扇区寻址，SDSC 按字节 */
static uint32_t sectors;

static uint8_t xfer(uint8_t out)
{
	spisdcard_mosi_write(out);
	spisdcard_control_write((8 << CSR_SPISDCARD_CONTROL_LENGTH_OFFSET) | 1);
	while (!(spisdcard_status_read() & 1))
		;
	return spisdcard_miso_read();
}

static void deselect(void)
{
	spisdcard_cs_write(CS_HIGH);
	xfer(0xFF);
}

/* 等总线变成 want；超时返回 false */
static bool wait_byte(uint8_t want, uint32_t timeout_ms)
{
	uint32_t t0 = hal_ms();
	do {
		if (xfer(0xFF) == want)
			return true;
	} while (hal_ms() - t0 < timeout_ms);
	return false;
}

/* 发命令并保持片选，返回 R1；0xFF 表示没有应答 */
static uint8_t command(uint8_t cmd, uint32_t arg)
{
	uint8_t r = 0xFF;

	deselect();
	spisdcard_cs_write(CS_LOW);
	if (cmd != 0 && !wait_byte(0xFF, 500))
		return 0xFF;
	xfer(0x40 | cmd);
	xfer(arg >> 24);
	xfer(arg >> 16);
	xfer(arg >> 8);
	xfer(arg);
	xfer(cmd == 0 ? 0x95 : cmd == 8 ? 0x87 : 0x01); /* 只有 CMD0、CMD8 校验 CRC */
	for (int i = 0; i < 10 && (r & 0x80); i++)
		r = xfer(0xFF);
	return r;
}

static bool read_data(uint8_t *buf, int n)
{
	uint32_t t0 = hal_ms();
	uint8_t  token;

	while ((token = xfer(0xFF)) == 0xFF)
		if (hal_ms() - t0 > 200)
			return false;
	if (token != 0xFE)
		return false;
	while (n--)
		*buf++ = xfer(0xFF);
	xfer(0xFF); /* CRC */
	xfer(0xFF);
	return true;
}

static bool init(void)
{
	uint8_t  b[16];
	uint32_t t0;
	int      i;

	spisdcard_clk_divider_write(DIV_INIT);
	spisdcard_cs_write(CS_HIGH);
	for (i = 0; i < 10; i++)
		xfer(0xFF);

	for (i = 0; command(0, 0) != 1; i++)
		if (i == 10)
			return false;
	if (command(8, 0x1AA) != 1)
		return false;
	for (i = 0; i < 4; i++)
		b[i] = xfer(0xFF);
	if (b[2] != 0x01 || b[3] != 0xAA)
		return false;

	t0 = hal_ms();
	do {
		if (hal_ms() - t0 > 1000)
			return false;
		command(55, 0);
	} while (command(41, 1 << 30) != 0);

	if (command(58, 0) != 0)
		return false;
	for (i = 0; i < 4; i++)
		b[i] = xfer(0xFF);
	block_addr = b[0] & 0x40;

	if (command(9, 0) != 0 || !read_data(b, 16)) /* CSD */
		return false;
	if (b[0] >> 6 == 1) {
		sectors = (((b[7] & 0x3F) << 16 | b[8] << 8 | b[9]) + 1) * 1024;
	} else {
		uint32_t c_size = (b[6] & 3) << 10 | b[7] << 2 | b[8] >> 6;
		int      mult   = (b[9] & 3) << 1 | b[10] >> 7;
		sectors = (c_size + 1) << (mult + 2 + (b[5] & 0xF) - 9);
	}
	if (command(16, 512) != 0)
		return false;

	spisdcard_clk_divider_write(DIV_RUN);
	return true;
}

bool hal_sd_init(void)
{
	bool ok = init();
	deselect();
	if (!ok)
		sectors = 0;
	return ok;
}

uint32_t hal_sd_sectors(void)
{
	return sectors;
}

bool hal_sd_read(uint8_t *buf, uint32_t sector, uint32_t count)
{
	bool ok = command(18, block_addr ? sector : sector * 512) == 0;

	for (; ok && count; count--, buf += 512)
		ok = read_data(buf, 512);

	/* CMD12 停止连续读，不能先放开片选；应答前有一个填充字节 */
	xfer(0x40 | 12);
	for (int i = 0; i < 4; i++)
		xfer(0);
	xfer(0x01);
	xfer(0xFF);
	for (int i = 0; i < 10 && (xfer(0xFF) & 0x80); i++)
		;
	if (ok)
		ok = wait_byte(0xFF, 500);
	deselect();
	return ok;
}

bool hal_sd_write(const uint8_t *buf, uint32_t sector, uint32_t count)
{
	bool ok = true;

	for (; ok && count; count--, sector++) {
		ok = command(24, block_addr ? sector : sector * 512) == 0;
		if (!ok)
			break;
		xfer(0xFF);
		xfer(0xFE);
		for (int i = 0; i < 512; i++)
			xfer(*buf++);
		xfer(0xFF); /* CRC，SPI 模式默认不校验 */
		xfer(0xFF);
		ok = (xfer(0xFF) & 0x1F) == 0x05 && wait_byte(0xFF, 500);
		/* 读 R2 状态，确认写入成功 */
		ok = ok && command(13, 0) == 0 && xfer(0xFF) == 0;
	}
	deselect();
	return ok;
}
