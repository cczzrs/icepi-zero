/* USB 主机协议：认出全速设备的身份；通信只支持 ESP32-S3 自带的 USB 串口（303a:1001）。 */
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
bool usb_write(const void *data, int n, uint32_t timeout_ms);
bool usb_lines(bool dtr, bool rts); /* 串口的 DTR、RTS：ESP32-S3 用它们复位和进入下载模式 */

#endif
