/* 网页：把 ICEPi OS 送来的文字发给浏览器，一次一个。/ 是说明，/view 边收边看，/rom250.txt 下载。
 * 只有明文 HTTP，没有登录：经路由器时，同一网络里的设备都能打开；自己开热点时要有密码才连得上。 */
#ifndef SERVE_H
#define SERVE_H

#include <Arduino.h>

/* kind 是 sta（已连上的 Wi-Fi）或 ap（自己开热点 name，密码 pass）。成功返回 NULL，ip 是网页的地址；否则返回原因 */
const char *serve_start(const String &kind, const String &name, const String &pass, String &ip);
void        serve_stop(void); /* 关掉网页和热点 */
void        serve_poll(void); /* 反复调用：处理新连上来的浏览器 */
bool        serve_client(void); /* 有浏览器在等着收 */
bool        serve_send(const uint8_t *p, int n); /* 发给它；收得慢时在这里等。它关了返回 false */
void        serve_done(void); /* 发完了，结束这一次 */

#endif
