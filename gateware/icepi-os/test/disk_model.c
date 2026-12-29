/* 接在 1 号 USB 口上的移动硬盘，内容是镜像文件，只读：收到写命令就报错。
 *
 * FW_DISK=文件；FW_DISK_ERRORS=N 每 N 次传输出一次错；FW_DISK_EMPTY=1 像没插卡的读卡器。
 * 脚本里的 U 拔掉或插上它。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hal.h"

enum { ACK = 0xD2, NAK = 0x5A, STALL = 0x1E, IN = 0x69, SETUP = 0x2D };

static FILE    *image;
static uint32_t sectors, transfers, errors;
static bool     empty, attention, configured, toggle_out, toggle_in, halted;
static int      address, next_address;
static uint8_t  ctl[64], data[65536 + 13]; /* data：等主机取走的内容，最后是 13 字节的状态 */
static uint32_t ctl_len, ctl_pos, data_len, data_pos, split; /* split：状态从哪里起，单独成包 */
static bool     ctl_toggle;
static uint8_t  sense[18];

static void fail(const char *what)
{
	printf("ERROR 移动硬盘模型：%s\n", what);
	exit(1);
}

bool disk_model_open(void)
{
	if (!getenv("FW_DISK"))
		return false;
	image = fopen(getenv("FW_DISK"), "rb");
	fseeko(image, 0, SEEK_END);
	sectors = ftello(image) / 512;
	errors  = getenv("FW_DISK_ERRORS") ? atoi(getenv("FW_DISK_ERRORS")) : 0;
	empty   = getenv("FW_DISK_EMPTY");
	return true;
}

void disk_model_reset(void)
{
	address = next_address = 0;
	configured = halted = false;
	attention           = true; /* 复位后第一条命令失败，取走原因后才正常 */
	data_len = data_pos = 0;
}

static int string(const char *text)
{
	int n = 2;
	for (; *text; text++) {
		ctl[n++] = *text;
		ctl[n++] = 0;
	}
	ctl[0] = n;
	ctl[1] = 3;
	return n;
}

static void setup(const uint8_t *p)
{
	static const uint8_t device[18] = {18, 1, 0x10, 2, 0, 0, 0, 64, 0x0C, 0x09, 0x20, 0x23, 0, 1, 1, 2, 3, 1};
	/* 第二种设置是 UASP，端点不同：固件要用第一种 */
	static const uint8_t config[] = {9, 2, 55, 0, 1, 1, 0, 0x80, 250, 9, 4, 0, 0, 2, 8, 6, 0x50, 0, 7, 5, 1, 2, 64, 0, 0,
	                                 7, 5, 0x82, 2, 64, 0, 0, 9, 4, 0, 1, 2, 8, 6, 0x62, 0, 7, 5, 3, 2, 64, 0, 0, 7, 5,
	                                 0x84, 2, 64, 0, 0};
	uint32_t             len = p[6] | p[7] << 8;

	ctl_len = ctl_pos = 0;
	ctl_toggle        = true;
	if (p[0] == 0x80 && p[1] == 6 && p[3] == 1)
		memcpy(ctl, device, ctl_len = 18);
	else if (p[0] == 0x80 && p[1] == 6 && p[3] == 2)
		memcpy(ctl, config, ctl_len = sizeof(config));
	else if (p[0] == 0x80 && p[1] == 6 && p[3] == 3)
		ctl_len = string(p[2] == 2 ? "Test SSD" : "Maker");
	else if (p[0] == 0 && p[1] == 5)
		next_address = p[2];
	else if (p[0] == 0 && p[1] == 9 && p[2] == 1)
		configured = true, toggle_out = toggle_in = false;
	else
		fail("不认识的控制请求");
	if (ctl_len > len)
		ctl_len = len;
}

static void command(const uint8_t *p, int len)
{
	uint32_t       want, sector, count;
	const uint8_t *c    = p + 15;
	bool           ok   = true;

	if (len != 31 || memcmp(p, "USBC", 4) || p[12] != 0x80 || p[13])
		fail("命令包不对");
	if (data_pos < data_len)
		fail("上一条命令的内容还没取完");
	memcpy(&want, p + 8, 4);
	data_len = data_pos = 0;
	if (attention && c[0] != 0x03) {
		ok = false;
		memset(sense, 0, sizeof(sense));
		sense[2] = 6, sense[12] = 0x29;
	} else {
		switch (c[0]) {
		case 0x00:
			ok        = !empty;
			sense[2]  = 2;
			sense[12] = 0x3A;
			break;
		case 0x03:
			memcpy(data, sense, data_len = 18);
			attention = false;
			break;
		case 0x25:
			sector = sectors - 1;
			for (int i = 0; i < 4; i++)
				data[i] = sector >> (24 - 8 * i), data[4 + i] = i == 2 ? 2 : 0;
			data_len = 8;
			break;
		case 0x28:
			sector = (uint32_t)c[2] << 24 | c[3] << 16 | c[4] << 8 | c[5];
			count  = c[7] << 8 | c[8];
			if (!count || count > 128 || sector >= sectors || count > sectors - sector)
				fail("读的范围不对");
			fseeko(image, (off_t)sector * 512, SEEK_SET);
			data_len = fread(data, 1, count * 512, image);
			break;
		default: fail("不该发的命令");
		}
	}
	if (ok && data_len != want)
		fail("要的长度不对");
	halted = !ok && want;
	split  = data_len;
	memcpy(data + data_len, "USBS", 4);
	memcpy(data + data_len + 4, p + 4, 4);
	memset(data + data_len + 8, 0, 4);
	data[data_len + 12] = !ok;
	data_len += 13;
}

static int packet(uint8_t *reply, bool toggle, const uint8_t *p, int n)
{
	reply[0] = toggle ? 0x4B : 0xC3;
	memcpy(reply + 1, p, n);
	return n + 3; /* 固件不看 CRC，硬件已查过 */
}

int disk_model_xfer(int pid, int addr, int ep, const uint8_t *out, int len, uint8_t *reply)
{
	bool drop = errors && ++transfers % errors == 0, toggle = out && out[0] == 0x4B;
	int  n;

	if (addr != address)
		return 0;
	reply[0] = ACK;
	if (pid == SETUP) {
		setup(out + 1);
		return 1;
	}
	if (ep == 0 && pid == IN) {
		n = ctl_len - ctl_pos < 64 ? ctl_len - ctl_pos : 64;
		n = packet(reply, ctl_toggle, ctl + ctl_pos, n);
		ctl_pos += n - 3;
		ctl_toggle = !ctl_toggle;
		address    = next_address;
		return n;
	}
	if (ep == 0)
		return 1;
	if (!configured || ep != (pid == IN ? 2 : 1))
		fail("端点不对");
	if (pid != IN) {
		if (toggle == toggle_out) {
			toggle_out = !toggle_out;
			command(out + 1, len);
		}
		return drop ? 0 : 1; /* 收下了，但主机没收到应答 */
	}
	if (halted) {
		reply[0] = STALL;
		return 1;
	}
	if (transfers % 5 == 4 || data_pos == data_len) {
		reply[0] = NAK;
		return 1;
	}
	if (drop)
		return -1;
	n = (data_pos < split ? split : data_len) - data_pos;
	n = packet(reply, toggle_in, data + data_pos, n < 64 ? n : 64);
	data_pos += n - 3;
	toggle_in = !toggle_in;
	return n;
}
