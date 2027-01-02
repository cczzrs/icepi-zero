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
static int     disk = -1;             /* 打开的 USB 盘在哪个口，没有时为 -1 */
static int     esp  = 1;              /* ESP32-S3 上次在哪个口 */

static enum { NOBODY, ESP, DISK } user; /* 现在能和哪个设备通信 */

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
	user = NOBODY;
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

	if (user == DISK)
		usb_disk_sync(); /* 盘的口要停下了 */
	for (int i = 0; i < 2; i++) {
		port = esp ^ i;
		if (hal_usb_line(port) != 1)
			continue;
		id = start(d);
		if (id == USB_ESP32S3 && control(0, 9, 1, 0, NULL, 0) == 0) {
			in_toggle = out_toggle = false;
			esp       = port;
			user      = ESP;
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
	user = NOBODY;
}

int usb_read(uint8_t buf[64])
{
	int n = user == DISK ? -1 : receive(EP_DATA, &in_toggle, buf);
	return n == NO_DATA ? 0 : n;
}

bool usb_stream(const void *data, uint32_t n, uint32_t timeout_ms, bool (*go_on)(uint32_t sent))
{
	const uint8_t *p = data;
	uint32_t       head = -(uintptr_t)p & 3, sent, last = 0, t0;
	bool           failed, busy, stop = false;

	if (user == DISK && usb_open() != USB_ESP32S3)
		return false;
	for (uint32_t k; n && (head || n <= 64); p += k, n -= k, head = 0) { /* 一个包就够的，和没对齐的开头 */
		k = n <= 64 ? n : head;
		if (!send(OUT, EP_DATA, out_toggle, p, k, timeout_ms))
			return false;
		out_toggle = !out_toggle;
	}
	if (!n)
		return true;
	hal_usb_send(token(OUT, EP_DATA), out_toggle, p, n);
	t0 = hal_ms();
	do {
		busy = hal_usb_sending(&sent, &out_toggle, &failed);
		if (sent != last)
			t0 = hal_ms();
		last = sent;
		if (!stop && (hal_ms() - t0 >= timeout_ms || (go_on && !go_on(p - (const uint8_t *)data + sent)))) {
			hal_usb_send_stop();
			stop = true;
		}
	} while (busy);
	return sent == n && !stop;
}

bool usb_write(const void *data, int n, uint32_t timeout_ms)
{
	return usb_stream(data, n, timeout_ms, NULL);
}

bool usb_lines(bool dtr, bool rts)
{
	return control(0x21, 0x22, dtr | rts << 1, 0, NULL, 0) == 0;
}

/* ---------------------------------------------------------------- USB 盘：Bulk-Only 传输，里面是 SCSI 命令 */

static struct {
	int      in, out;               /* 端点 */
	bool     in_toggle, out_toggle; /* 下一个数据包是 DATA1 */
	uint32_t tag;
} bulk;

static bool bulk_read(uint8_t *buf, uint32_t len)
{
	uint32_t t0 = hal_ms();

	while (len) {
		uint8_t packet[64];
		int     n = receive(bulk.in, &bulk.in_toggle, len < 64 ? packet : buf);

		if (n == NO_DATA && hal_ms() - t0 < 5000)
			continue;
		if (n <= 0 || n > (int)len)
			return false;
		if (len < 64)
			memcpy(buf, packet, n);
		buf += n;
		len -= n;
		t0 = hal_ms();
	}
	return true;
}

static bool bulk_write(const uint8_t *buf, uint32_t len)
{
	while (len) {
		int k = len < 64 ? len : 64;
		if (!send(OUT, bulk.out, bulk.out_toggle, buf, k, 5000)) /* 盘忙时会让主机等 */
			return false;
		bulk.out_toggle = !bulk.out_toggle;
		buf += k;
		len -= k;
	}
	return true;
}

/* 发一条命令，再收 len 字节放进 in，或者把 out 的 len 字节发出去。传输出错或命令失败都返回 false */
static bool transfer(const uint8_t *cdb, int cdb_len, uint8_t *in, const uint8_t *out, uint32_t len)
{
	uint8_t cbw[31] = {'U', 'S', 'B', 'C', [12] = out ? 0 : 0x80, [14] = cdb_len}, csw[13];

	bulk.tag++;
	memcpy(cbw + 4, &bulk.tag, 4);
	memcpy(cbw + 8, &len, 4);
	memcpy(cbw + 15, cdb, cdb_len);
	if (!send(OUT, bulk.out, bulk.out_toggle, cbw, 31, 5000))
		return false;
	bulk.out_toggle = !bulk.out_toggle;
	return (out ? bulk_write(out, len) : bulk_read(in, len)) && bulk_read(csw, 13) && !memcmp(csw, "USBS", 4) &&
	       !memcmp(csw + 4, cbw + 4, 4) && !csw[12];
}

static bool scsi(const uint8_t *cdb, int cdb_len, uint8_t *buf, uint32_t len)
{
	return transfer(cdb, cdb_len, buf, NULL, len);
}

/* 复位 port 口上的设备；是 USB 盘就启用它 */
static bool disk_start(uint8_t d[18])
{
	uint8_t  c[256];
	uint32_t id    = hal_usb_line(port) == 1 ? start(d) : 0;
	int      n;
	bool     found = false;

	if (!id || id == USB_ESP32S3 || control(0x80, 6, 0x200, 0, c, 9) != 9)
		return false;
	n = c[2] | c[3] << 8;
	n = control(0x80, 6, 0x200, 0, c, n < (int)sizeof(c) ? n : (int)sizeof(c));
	bulk.in = bulk.out = 0;
	for (int i = 0; i + 7 <= n && c[i] >= 2; i += c[i]) {
		if (c[i + 1] == 4) /* 接口：默认设置，存储类，SCSI 命令，Bulk-Only */
			found = i + 9 <= n && !c[i + 3] && c[i + 5] == 8 && c[i + 6] == 6 && c[i + 7] == 0x50;
		else if (c[i + 1] == 5 && found && (c[i + 3] & 3) == 2)
			*(c[i + 2] & 0x80 ? &bulk.in : &bulk.out) = c[i + 2] & 15;
	}
	if (!bulk.in || !bulk.out || control(0, 9, c[5], 0, NULL, 0) < 0)
		return false;
	bulk.in_toggle = bulk.out_toggle = false;
	return true;
}

/* 等盘准备好 */
static bool disk_ready(void)
{
	uint32_t t0 = hal_ms();
	uint8_t  sense[18];

	while (!scsi((uint8_t[6]){0x00}, 6, NULL, 0)) {
		if (!scsi((uint8_t[6]){0x03, 0, 0, 0, 18}, 6, sense, 18) || sense[12] == 0x3A || /* 没有介质 */
		    hal_ms() - t0 >= 5000)
			return false;
		delay(100);
	}
	return true;
}

static uint32_t disk_id, disk_size; /* 用来认出切换回来时还是同一张盘 */

/* 512 字节的扇区数，读不了返回 0 */
static uint32_t capacity(void)
{
	uint8_t  cap[8];
	uint32_t last;

	if (!scsi((uint8_t[10]){0x25}, 10, cap, 8) || cap[4] || cap[5] || cap[6] != 2 || cap[7])
		return 0;
	last = (uint32_t)cap[0] << 24 | cap[1] << 16 | cap[2] << 8 | cap[3]; /* 最后一个扇区的编号 */
	return last + (last != 0xFFFFFFFF); /* 超过 2 TB 的只用前面 */
}

bool usb_disk_open(char *name, int size, uint32_t *sectors)
{
	uint8_t d[18];

	*sectors = 0;
	disk     = -1;
	for (port = 0; port < 2; port++) {
		if (!disk_start(d)) {
			usb_close();
			continue;
		}
		get_string(d[15], name, size);
		if (disk_ready() && (*sectors = capacity())) {
			memcpy(&disk_id, d + 8, 4);
			disk_size = *sectors;
			disk      = port;
			user      = DISK;
		}
		return true;
	}
	return false;
}

/* in 和 out 只有一个不为 NULL */
static bool disk_rw(uint8_t *in, const uint8_t *out, uint32_t sector, uint32_t count)
{
	return transfer((uint8_t[10]){out ? 0x2A : 0x28, 0, sector >> 24, sector >> 16, sector >> 8, sector, 0, count >> 8, count},
	                10, in, out, count * 512);
}

static bool disk_retry(uint8_t *in, const uint8_t *out, uint32_t sector, uint32_t count)
{
	uint8_t d[18];

	if (disk < 0)
		return false;
	if (user == DISK && disk_rw(in, out, sector, count))
		return true;
	port = disk; /* 刚才在和 ESP32-S3 通信，或者出错：复位，再做一次；同样的扇区写两遍，结果一样 */
	if (!disk_start(d) || memcmp(&disk_id, d + 8, 4) || !disk_ready() || capacity() != disk_size)
		return false;
	user = DISK;
	return disk_rw(in, out, sector, count);
}

bool usb_disk_read(uint8_t *buf, uint32_t sector, uint32_t count)
{
	return disk_retry(buf, NULL, sector, count);
}

bool usb_disk_write(const uint8_t *buf, uint32_t sector, uint32_t count)
{
	return disk_retry(NULL, buf, sector, count);
}

bool usb_disk_sync(void)
{
	uint8_t sense[18];

	if (disk < 0)
		return false;
	if (user != DISK) /* 切走之前已经存下，之后没有写过 */
		return true;
	if (scsi((uint8_t[10]){0x35}, 10, NULL, 0))
		return true;
	/* 没有缓存的盘不认识这条命令（5 = 不支持），内容已经存下了 */
	return scsi((uint8_t[6]){0x03, 0, 0, 0, 18}, 6, sense, 18) && (sense[2] & 15) == 5;
}
