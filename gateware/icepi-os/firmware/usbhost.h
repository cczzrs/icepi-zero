/* USB 主机协议：认出全速设备的身份；通信只支持 ESP32-S3 自带的 USB 串口（303a:1001）和 USB 盘。
 * 两个口共用一套收发电路，每次只和一个设备通信。USB 盘和 ESP32-S3 都打开过以后，
 * 读写哪一个就自动切过去；切换要复位总线，约 0.1 秒，所以每次多传一些 */
#ifndef USBHOST_H
#define USBHOST_H

#include <stdbool.h>
#include <stdint.h>

#define USB_ESP32S3 0x303A1001u

struct usb_info {
	uint32_t id;                   /* VID << 16 | PID */
	char     product[64], maker[64]; /* 设备没有提供时为空 */
};

/* 复位一个口并读出设备的身份，然后让它挂起。设备不应答返回 false */
bool usb_identify(int port, struct usb_info *info);

/* 在两个口上找 ESP32-S3，复位总线并启用它，返回 USB_ESP32S3。
 * 没找到时返回别的设备的 VID << 16 | PID；没有设备或不应答返回 0 */
uint32_t usb_open(void);
void     usb_close(void); /* 停发心跳包，设备进入挂起 */

int  usb_read(uint8_t buf[64]); /* 返回字节数，暂时没有数据返回 0，设备断开返回 -1 */
bool usb_write(const void *data, int n, uint32_t timeout_ms); /* timeout_ms：这么久没有进展就放弃 */
/* 同上，长的由独立电路发，其间反复调用 go_on(对方已收下的字节数)，它返回 false 就停下。go_on 可以是 NULL */
bool usb_stream(const void *data, uint32_t n, uint32_t timeout_ms, bool (*go_on)(uint32_t sent));
bool usb_lines(bool dtr, bool rts); /* 串口的 DTR、RTS：ESP32-S3 用它们复位和进入下载模式 */

/* 在两个口上找 USB 盘，复位并启用它。没有返回 false；name 是产品名称，可能为空；
 * sectors 是 512 字节的扇区数，盘读不了（没有介质等）时为 0 */
bool usb_disk_open(char *name, int size, uint32_t *sectors);
bool usb_disk_read(uint8_t *buf, uint32_t sector, uint32_t count);
bool usb_disk_write(const uint8_t *buf, uint32_t sector, uint32_t count);
bool usb_disk_sync(void); /* 让盘把缓存里的内容真正存下 */

#endif
