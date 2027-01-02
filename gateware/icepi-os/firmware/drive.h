/* 经 ESP32-S3 上传到 Google Drive，命令见 esp32/src/main.cpp。一次只能传一个文件。
 * 返回 const char * 的，成功是 NULL，否则是原因 */
#ifndef DRIVE_H
#define DRIVE_H

#include <stdbool.h>
#include <stdint.h>

#define DRIVE_KEYS "/system/google-drive.json" /* TF 卡上的凭证，由用户自己填，写法见 README.md */
#define DRIVE_NAME "Google Drive"
#define DRIVE_ROOT "//" DRIVE_NAME /* 录制时“录到”的路径；别的文件操作不认它 */
#define ON_DRIVE(path) (!strcmp(path, DRIVE_ROOT))

#define DRIVE_PART  0x80000  /* 分段上传时，每段是它的整数倍，最后一段除外 */
#define DRIVE_SMALL 0x500000 /* 不超过这么大的一次发完 */

/* 两个函数遇到网络中断都会隔一会儿再试。其间反复调用 progress(已传的总字节数)，它返回 false 就不传了，*stopped 为 true */

/* 读凭证，换临时的令牌，准备传一个叫 name 的文件。ESP32-S3 要先连上 Wi-Fi，见 esp32_online */
const char *drive_open(const char *name, bool (*progress)(uint32_t done), bool *stopped);
/* 传下一段，last：最后一段。中断后从断开的地方接着传，所以 p 里的内容要一直留着。传完最后一段时核对大小和 MD5 */
const char *drive_write(const uint8_t *p, uint32_t n, bool last, bool (*progress)(uint32_t done), bool *stopped);

#endif
