#include "usbhost.h"

#include <string.h>

#include "hal.h"

enum { SETUP = 0x2D, OUT = 0xE1, IN = 0x69, DATA0 = 0xC3, DATA1 = 0x4B, ACK = 0xD2, NAK = 0x5A };

#define ADDRESS 5
#define EP_DATA 1 /* ESP32-S3 的串口数据：输入输出都是端点 1 */
#define RETRIES 3 /* 连续几次没有应答或应答有错就当作断开 */

static int     port;
static uint8_t address, ep0_packet;
static bool    in_toggle, out_toggle; /* 端点 1 下一个数据包是 DATA1 */

static void delay(uint32_t ms)
{
	uint32_t t0 = hal_ms();
	while (hal_ms() - t0 < ms)
		;
}

static uint32_t token(uint8_t pid, int ep)
{
	uint32_t v = address | ep << 7, crc = 0x1F;

	for (int i = 0; i < 11; i++)
		crc = (crc ^ v >> i) & 1 ? crc >> 1 ^ 0x14 : crc >> 1;
	return pid | v << 8 | (crc ^ 0x1F) << 19;
}

static uint16_t crc16(const uint8_t *p, int n)
{
	static uint16_t table[256];
	uint16_t        crc = 0xFFFF;

	if (!table[1])
		for (int i = 0; i < 256; i++) {
			uint16_t c = i;
			for (int k = 0; k < 8; k++)
				c = c & 1 ? c >> 1 ^ 0xA001 : c >> 1;
			table[i] = c;
		}
	while (n--)
		crc = table[(crc ^ *p++) & 0xFF] ^ crc >> 8;
	return ~crc;
}

/* 发一个数据包，直到对方收下 */
static bool send(uint8_t pid, int ep, bool toggle, const uint8_t *data, int n, uint32_t timeout_ms)
{
	uint8_t  packet[68], reply[68];
	uint16_t crc = crc16(data, n);
	uint32_t t0  = hal_ms();
	int      errors = 0;

	packet[0] = toggle ? DATA1 : DATA0;
	if (n)
		memcpy(packet + 1, data, n);
	packet[n + 1] = crc;
	packet[n + 2] = crc >> 8;
	for (;;) {
		int r = hal_usb_xfer(token(pid, ep), packet, n + 3, reply);
		if (r > 0 && reply[0] == ACK)
			return true;
		if (r > 0 && reply[0] == NAK) {
			errors = 0;
			if (hal_ms() - t0 >= timeout_ms)
				return false;
		} else if (++errors == RETRIES) {
			return false;
		}
	}
}

/* 要一个数据包。返回字节数，NO_DATA 表示对方暂时没有，-1 表示出错 */
#define NO_DATA -2

static int receive(int ep, bool *toggle, uint8_t buf[64])
{
	uint8_t reply[68];

	for (int errors = 0; errors < RETRIES; errors++) {
		int r = hal_usb_xfer(token(IN, ep), NULL, 0, reply);
		if (r > 0 && reply[0] == NAK)
			return NO_DATA;
		if (r < 3 || (reply[0] != DATA0 && reply[0] != DATA1))
			continue;
		if ((reply[0] == DATA1) != *toggle)
			return NO_DATA; /* 对方没收到上次的 ACK，又发了一遍 */
		*toggle = !*toggle;
		memcpy(buf, reply + 1, r - 3);
		return r - 3;
	}
	return -1;
}

/* 控制传输。读：返回收到的字节数；写（没有数据）：返回 0；失败返回 -1 */
static int control(uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint8_t *data, int len)
{
	uint8_t  setup[8] = {type, request, value, value >> 8, index, index >> 8, len, len >> 8}, buf[64];
	uint32_t t0       = hal_ms();
	bool     toggle   = true;
	int      got = 0, n;

	if (!send(SETUP, 0, false, setup, 8, 0))
		return -1;
	for (;;) { /* 数据阶段，或者写操作的状态阶段（空包） */
		n = receive(0, &toggle, buf);
		if (n == -1 || (n == NO_DATA && hal_ms() - t0 >= 500))
			return -1;
		if (n == NO_DATA)
			continue;
		if (!len)
			return 0;
		if (n > len - got)
			return -1;
		memcpy(data + got, buf, n);
		got += n;
		if (n < ep0_packet || got == len)
			return send(OUT, 0, true, NULL, 0, 500) ? got : -1;
	}
}

/* 复位 port 口上的设备并设好地址。返回 VID << 16 | PID，失败返回 0；d 是设备描述符 */
static uint32_t start(uint8_t d[18])
{
	hal_usb_ctrl(port, false, true);
	delay(20);
	hal_usb_ctrl(port, true, false);
	delay(20);

	address    = 0;
	ep0_packet = 8; /* 先只要 8 字节，里面有控制端点的包长 */
	if (control(0x80, 6, 0x100, 0, d, 8) != 8)
		return 0;
	ep0_packet = d[7];
	if (control(0, 5, ADDRESS, 0, NULL, 0) < 0)
		return 0;
	delay(5);
	address = ADDRESS;
	if (control(0x80, 6, 0x100, 0, d, 18) != 18)
		return 0;
	return (uint32_t)(d[8] | d[9] << 8) << 16 | d[10] | d[11] << 8;
}

/* 字符串描述符：UTF-16 转成 UTF-8，去掉末尾空格 */
static void get_string(int index, char *out, int size)
{
	uint8_t d[255];
	int     n = index ? control(0x80, 6, 0x300 | index, 0x409, d, sizeof(d)) : 0, len = 0;

	for (int i = 2; i + 1 < n && len + 4 <= size; i += 2) {
		uint16_t c = d[i] | d[i + 1] << 8;
		if (c < 0x20)
			break;
		if (c < 0x80) {
			out[len++] = c;
		} else if (c < 0x800) {
			out[len++] = 0xC0 | c >> 6;
			out[len++] = 0x80 | (c & 0x3F);
		} else {
			out[len++] = 0xE0 | c >> 12;
			out[len++] = 0x80 | (c >> 6 & 0x3F);
			out[len++] = 0x80 | (c & 0x3F);
		}
	}
	while (len && out[len - 1] == ' ')
		len--;
	out[len] = 0;
}

bool usb_identify(int which, struct usb_info *info)
{
	uint8_t d[18];

	port     = which;
	info->id = start(d);
	if (info->id) {
		get_string(d[14], info->maker, sizeof(info->maker));
		get_string(d[15], info->product, sizeof(info->product));
	}
	usb_close();
	return info->id;
}

uint32_t usb_open(void)
{
	uint8_t  d[18];
	uint32_t other = 0, id;

	for (port = 0; port < 2; port++) {
		if (hal_usb_line(port) != 1)
			continue;
		id = start(d);
		if (id == USB_ESP32S3 && control(0, 9, 1, 0, NULL, 0) == 0) {
			in_toggle = out_toggle = false;
			return id;
		}
		if (id && id != USB_ESP32S3)
			other = id;
		usb_close();
	}
	return other;
}

void usb_close(void)
{
	hal_usb_ctrl(port & 1, false, false);
}

int usb_read(uint8_t buf[64])
{
	int n = receive(EP_DATA, &in_toggle, buf);
	return n == NO_DATA ? 0 : n;
}

bool usb_write(const void *data, int n, uint32_t timeout_ms)
{
	const uint8_t *p = data;

	while (n) {
		int k = n < 64 ? n : 64;
		if (!send(OUT, EP_DATA, out_toggle, p, k, timeout_ms))
			return false;
		out_toggle = !out_toggle;
		p += k;
		n -= k;
	}
	return true;
}

bool usb_lines(bool dtr, bool rts)
{
	return control(0x21, 0x22, dtr | rts << 1, 0, NULL, 0) == 0;
}
