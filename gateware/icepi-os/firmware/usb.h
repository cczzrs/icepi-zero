/* 经 USB 串口把电脑上的文件写入 SD 卡，电脑端是 tools/put.py */
#ifndef USB_H
#define USB_H

#include <stdbool.h>
#include <stdint.h>

/* 等待操作时反复调用。没有请求时立即返回 false；
 * 有请求时完成整个传输（或失败）后返回 true */
bool usb_poll(void);

uint32_t crc32(uint32_t crc, const uint8_t *p, uint32_t n); /* 从 0 开始，可以分几次算 */
bool     make_dirs(char *path); /* 建好路径中的各级目录；最后一段是文件名，不建 */

#endif
