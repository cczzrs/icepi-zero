/* ESP32-S3：经 USB 复位、烧录，以及和它上面的配套程序（esp32/）对话。没有界面。 */
#ifndef ESP32_H
#define ESP32_H

#include <stdbool.h>
#include <stdint.h>

void esp_reset(bool download); /* download：停在芯片自带的下载程序里 */

/* ---- 芯片自带的下载程序，与 ESP32-S3 里是什么程序无关。先 rom_connect，最后 rom_finish */
#define ROM_READ 64 /* rom_read 每次的字节数 */

bool rom_connect(uint32_t *flash_size); /* 容量认不出时为 0 */
bool rom_erase(uint32_t addr, uint32_t len);   /* 准备写这一段；addr 要按 4 KB 对齐 */
bool rom_write(const uint8_t *data, uint32_t len); /* 写整段，要紧跟在 rom_erase 之后 */
bool rom_read(uint32_t addr, uint8_t buf[ROM_READ]);
bool rom_md5(uint32_t addr, uint32_t len, uint8_t md5[16]);
void rom_finish(void); /* 复位，运行新程序 */

/* ---- 配套程序：一行一条命令，见 esp32/src/main.cpp */
#define AGENT_FILES 4 /* 从这一版起能对时、列文件和读文件 */
#define AGENT_SERVE 5 /* 从这一版起能开网页，把文字发给浏览器 */
#define AGENT_WRITE 6 /* 从这一版起能改动共享里的文件 */
#define AGENT_DRIVE 7 /* 从这一版起能上传到 Google Drive */
int  agent_version(uint32_t timeout_ms); /* 没有应答返回 0。顺便对时 */
extern int  agent_number; /* 上次查到的版本 */
extern char agent_release[16]; /* 它是哪个发布版的，由 agent_version 更新；1 版没有，为空 */
bool agent_send(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* 读一行应答，去掉开头的 @。命令结束（ok、err）或超时返回 false，*ok 表示是否成功；
 * 失败时 buf 是 "err 原因"，超时是空的 */
bool agent_line(char *buf, int size, uint32_t timeout_ms, bool *ok);
int  agent_byte(void); /* 不等待，没有数据返回 -1 */
/* 名称、密码和路径用十六进制传；空的写成 - */
void to_hex(const char *s, char *out);
void from_hex(const char *s, char *out, int size);
void agent_abort(void); /* 让它停止发送文件内容，并丢掉路上的数据 */
bool agent_do(uint32_t timeout_ms); /* 不关心内容，等到命令结束 */

/* ---- MD5 */
struct md5 {
	uint32_t s[4], n; /* n：已处理的字节数 */
	uint8_t  buf[64];
};
void md5_init(struct md5 *m);
void md5_add(struct md5 *m, const uint8_t *p, uint32_t n);
void md5_end(struct md5 *m, uint8_t out[16]);

#endif
