/* 上传到 Google Drive。凭证和令牌只放在内存里，断电就没了；报错里也不带它们。
 *   一次发完（5 MB 以内）：drive_upload，发内容，drive_finish
 *   分段：drive_session，然后每段 drive_chunk，发内容，drive_finish
 * 发内容：反复 drive_buffer、填满它、drive_push，最后 drive_flush。另一个线程同时在往外发，收和发不用互相等
 * 返回 const char * 的，成功是 NULL，否则是原因：Google 给的代码，或 "status <HTTP 状态>"；前面有 "retry " 的，过一会儿再试可能就行 */
#ifndef DRIVE_H
#define DRIVE_H

#include <Arduino.h>

#define DRIVE_BLOCK 16384 /* 每个缓冲块的大小 */
#define DRIVE_SPARE 64    /* 缓冲块后面多留的，收 USB 包时可以越过末尾 */

extern uint8_t drive_block[3][DRIVE_BLOCK + DRIVE_SPARE]; /* 不在发内容时，可以借作别的用 */

struct drive_reply {
	bool     done;       /* 整个文件都收下了 */
	String   size, md5;  /* done 时：Google 算出的 */
	uint32_t next;       /* 没完时：下一段从第几字节起 */
};

/* 用 refresh_token 换临时的 access_token；快过期时后面各步会自己再换 */
const char *drive_auth(const String &client_id, const String &client_secret, const String &refresh_token);
/* folder 是 Drive 里文件夹的编号，空的放在最外层 */
const char *drive_upload(const String &name, const String &folder, uint32_t size);
const char *drive_session(const String &name, const String &folder);
/* 从第 from 字节起的 size 字节；total 是文件总长，还不知道时是 "*"。
 * size 是 0：不发内容，只问收到了哪里 */
const char *drive_chunk(uint32_t from, uint32_t size, const String &total);
uint8_t    *drive_buffer(void); /* 下一个空的缓冲块；3 个都满着就等 */
void        drive_push(uint32_t n); /* 它里面有 n 字节，交给另一个线程去发 */
const char *drive_flush(void); /* 等全部发出。出错后，后面的内容都丢掉，到这里才返回原因 */
const char *drive_finish(drive_reply &r);
void        drive_drop(void); /* 断开没做完的请求 */

#endif
