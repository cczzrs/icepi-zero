/* 监控板的寄存器，含义见 rom250/rommon.v 开头 */
#ifndef MONITOR_H
#define MONITOR_H

#include <stdint.h>

/* 读 */
enum {
	R_STATUS = 1, R_KHZ = 2, R_REQS = 3, R_FRAMES = 5, R_FPS = 7, R_BAD = 8, R_LEN = 9, R_TEXT = 10, R_FIRST = 12,
	R_GOT = 13, R_WANT = 15, R_BYTE_RATE = 18, R_REQ_RATE = 19, R_WAIT_STOP = 20, R_WAIT_PAUSE = 21, R_WAIT_HOLD = 22,
	R_WAIT_FULL = 23, R_PINS = 24, R_PIN_BITS = 25, R_PIN_BYTES = 26, R_RING = 28, R_RING_GOT = 29, R_RING_RATE = 30,
	R_RING_BYTES = 31, R_SW = 33, /* 每条路径 3 个：速率、累计低位、高位 */ R_SW_STATE = 42
};
/* 写 */
enum { W_CTRL, W_PINS, W_LIMIT, W_TAKEN, W_RING, W_SENT, W_SW_STATE };

enum { CTRL_RUN = 1, CTRL_RESTART = 128 };
enum { RING_ACTIVE = 1, RING_DONE = 2 };  /* R_RING */
enum { RING_START = 1, RING_STOP = 2 };   /* W_RING */
enum { PATH_SD, PATH_USB, PATH_WIFI };    /* 系统经手的路径 */
enum { SW_OFF, SW_ON, SW_WAIT, SW_ERROR };

void path_state(int path, int state);     /* 告诉监控板这条路径的状态 */
void path_sent(int path, uint32_t bytes); /* 又确认送出了这么多 */

void rate_text(char *out, uint32_t bytes);  /* “5.49 MB/s”，out 是 UI_RIGHT 大小 */
void bytes_text(char *out, uint64_t bytes); /* “5.49 MB” */

void app_record(void); /* 录制：内存、TF 卡、USB 盘 */
void app_wifi_out(void); /* Wi-Fi 输出 */

#endif
