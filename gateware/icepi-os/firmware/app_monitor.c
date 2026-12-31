/* 监控板：读 rom-250 的运行状态、进度、内容和自检，也能停、换调用方式、重新开始；还有速度、发送路径、录制三页。
 * 只和监控板打交道，寄存器的含义见 rom250/rommon.v。离开本页后 rom-250 和引脚输出照常在后台运行。 */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "hal.h"
#include "lang.h"
#include "monitor.h"
#include "ui.h"

#define DEPTH 1024 /* rom-250 的缓冲区有几项 */

enum { ST_LOCKED = 1, ST_RUN = 2, ST_ERR = 4, ST_MULTI = 8, ST_LOST = 16 };

static uint32_t reg[43]; /* 前 16 个是同一时刻的快照 */

static void take(void)
{
	hal_mon_snap();
	for (int i = 0; i < 43; i++)
		reg[i] = hal_mon_read(i);
}

/* 48 位的累计数分两次读，中间进位了就重读 */
static uint64_t total(int r)
{
	for (;;) {
		uint32_t hi = hal_mon_read(r + 1), lo = hal_mon_read(r);
		if (hal_mon_read(r + 1) == hi)
			return (uint64_t)hi << 32 | lo;
	}
}

static int mode(void) { return reg[R_STATUS] >> 8 & 3; }
static int speed(void) { return reg[R_STATUS] >> 12 & 3; }

static void control(bool run, int m, int s, bool restart)
{
	hal_mon_write(W_CTRL, (run ? CTRL_RUN : 0) | m << 1 | s << 3 | (restart ? CTRL_RESTART : 0));
}

void path_state(int path, int state)
{
	uint32_t v = hal_mon_read(R_SW_STATE);

	hal_mon_write(W_SW_STATE, (v & ~(3u << 2 * path)) | state << 2 * path);
}

void path_sent(int path, uint32_t bytes)
{
	hal_mon_write(W_SENT, (uint32_t)path << 30 | bytes);
}

/* 三位有效数字，十进制的 K、M、G */
void bytes_text(char *out, uint64_t v)
{
	static const char *const unit[] = {"B", "KB", "MB", "GB", "TB"};
	int                      u = 0;
	uint32_t                 x;

	if (v < 1000) {
		snprintf(out, UI_RIGHT, "%u B", (unsigned)v);
		return;
	}
	while (v >= 1000000)
		v /= 1000, u++;
	x = v; /* 千分之一个 unit[u + 1] */
	if (x < 10000)
		snprintf(out, UI_RIGHT, "%u.%02u %s", (unsigned)(x / 1000), (unsigned)(x % 1000 / 10), unit[u + 1]);
	else if (x < 100000)
		snprintf(out, UI_RIGHT, "%u.%u %s", (unsigned)(x / 1000), (unsigned)(x % 1000 / 100), unit[u + 1]);
	else
		snprintf(out, UI_RIGHT, "%u %s", (unsigned)(x / 1000), unit[u + 1]);
}

void rate_text(char *out, uint32_t bytes)
{
	bytes_text(out, bytes);
	strcat(out, "/s");
}

/* 文字加引号；看不见的单个字符写成 0x0A 这样 */
#define QUOTE 10 /* quote 写出的长度，含结尾的 0 */
static void quote(char out[QUOTE], const uint8_t *s, int n)
{
	char text[7] = "";

	if (n == 0)
		strcpy(out, "0x00"); /* 单字符 0x00 的帧没有字节 */
	else if (s[0] <= ' ' || s[0] > '~')
		snprintf(out, QUOTE, "0x%02X", s[0]);
	else {
		for (int i = 0; i < n && i < 6; i++)
			text[i] = s[i] >= ' ' && s[i] <= '~' ? s[i] : '?';
		snprintf(out, QUOTE, "\"%s\"", text);
	}
}

static void quote_regs(char *out, uint32_t lo, uint32_t hi, int n)
{
	uint8_t s[6];

	for (int i = 0; i < 6; i++)
		s[i] = (i < 4 ? lo >> 8 * i : hi >> (8 * i - 32)) & 0xFF;
	quote(out, s, n);
}

/* 第一次对不上：应有的文字 -> 收到的文字；"-" 表示没有对应的请求 */
static void first_wrong(char *out)
{
	char    want[QUOTE] = "-", got[QUOTE];
	uint8_t s[6];
	int     n = 0;

	if (!(reg[R_FIRST] >> 30 & 1)) {
		if ((reg[R_FIRST] >> 16 & 1023) < 128) {
			s[0] = reg[R_WANT];
			n    = s[0] != 0;
		} else {
			for (int k = 25; k >= 0 && (reg[R_WANT] >> k & 31); k -= 5)
				s[n++] = 96 + (reg[R_WANT] >> k & 31);
		}
		quote(want, s, n);
	}
	quote_regs(got, reg[R_GOT], reg[R_GOT + 1], (reg[R_FIRST] & 63) / 8);
	snprintf(out, UI_RIGHT, "%s -> %s", want, got);
}

/* ---------------------------------------------------------------- 速度 */

static const char *const gears[8] = {"50 MHz", "25 MHz", "12.5 MHz", "6.25 MHz", "3.13 MHz", "1.56 MHz", "0.78 MHz", "0.39 MHz"};

static bool pins_on(void) { return reg[R_PINS] & 1; }
static int  fastest(void) { return reg[R_PINS] >> 8 & 7; } /* 档的编号，0 最快 */
static int  slowest(void) { return reg[R_PINS] >> 12 & 7; }

static void set_pins(bool on, int fast, int slow)
{
	hal_mon_write(W_PINS, on | fast << 4 | slow << 8);
}

/* 上一秒内部主要在等什么 */
static const char *waiting(void)
{
	uint32_t hold = reg[R_WAIT_HOLD], full = reg[R_WAIT_FULL];

	if (!(reg[R_STATUS] & ST_RUN))
		return T("已停止");
	if (speed())
		return T("按设定暂停");
	if (hold / 5 > (hold + full) / 100) /* 按住过超过 5%：出口被发送路径拖慢了 */
		return T("发送路径跟不上");
	return full ? T("缓冲区快满") : "-";
}

static void speed_item(int i, char *left, char *right)
{
	static const char *const name[] = {"内部写入", "内部等待", "等待原因", "缓冲区出口", "引脚时钟", "引脚平均频率", "引脚最高频率", "引脚最低频率"};
	uint32_t                 req = reg[R_REQ_RATE], khz = reg[R_KHZ], bits = reg[R_PIN_BITS], idle;

	strcpy(left, T(name[i]));
	switch (i) {
	case 0: /* 字节数按这一秒的平均长度折算 */
		snprintf(right, UI_RIGHT, "%lu/s  ", (unsigned long)req);
		rate_text(right + strlen(right), reg[R_FPS] ? (uint64_t)req * reg[R_BYTE_RATE] / reg[R_FPS] : 0);
		break;
	case 1: /* 快时钟的每个周期都能写一次，没写就是在等 */
		idle = khz ? ((uint64_t)req * 10 + khz / 2) / khz : 0; /* 写了的占万分之几 */
		idle = idle < 10000 ? 10000 - idle : 0;
		snprintf(right, UI_RIGHT, "%lu.%02lu%%", (unsigned long)idle / 100, (unsigned long)idle % 100);
		break;
	case 2: strcpy(right, waiting()); break;
	case 3: rate_text(right, reg[R_BYTE_RATE]); break;
	case 4: strcpy(right, !pins_on() ? T("关") : bits ? gears[reg[R_PINS] >> 4 & 7] : T("停")); break;
	case 5:
		if (bits >= 1000000)
			snprintf(right, UI_RIGHT, "%lu.%02lu MHz", (unsigned long)bits / 1000000, (unsigned long)bits / 10000 % 100);
		else
			snprintf(right, UI_RIGHT, "%lu.%02lu kHz", (unsigned long)bits / 1000, (unsigned long)bits / 10 % 100);
		break;
	case 6: strcpy(right, gears[fastest()]); break;
	case 7: strcpy(right, gears[slowest()]); break;
	}
}

static void speed_page(void)
{
	struct ui_pos pos = {0, 0, true};
	int           i;

	for (;;) {
		take();
		i = ui_list(T("速度"), T("按下：更改　K0：返回"), 8, speed_item, &pos, 500);
		if (i == -1)
			return;
		if (i == 6)
			set_pins(pins_on(), fastest() < slowest() ? fastest() + 1 : 0, slowest());
		else if (i == 7)
			set_pins(pins_on(), fastest(), slowest() < 7 ? slowest() + 1 : fastest());
	}
}

/* ---------------------------------------------------------------- 发送路径 */

static void path_item(int i, char *left, char *right)
{
	static const char *const name[] = {"引脚 8、12", "SDRAM", "TF Card", "USB 盘", "Wi-Fi"};
	int                      state;
	uint32_t                 rate;
	uint64_t                 sum;

	strcpy(left, T(name[i]));
	if (i == 0) {
		state = !pins_on() ? SW_OFF : reg[R_PINS] & 2 ? SW_ON : SW_WAIT;
		rate  = reg[R_PIN_BITS] / 8;
		sum   = total(R_PIN_BYTES);
	} else if (i == 1) {
		state = reg[R_RING] & RING_ACTIVE ? SW_ON : SW_OFF;
		rate  = reg[R_RING_RATE];
		sum   = total(R_RING_BYTES);
	} else {
		state = reg[R_SW_STATE] >> 2 * (i - 2) & 3;
		rate  = reg[R_SW + 3 * (i - 2)];
		sum   = total(R_SW + 3 * (i - 2) + 1);
	}
	if (state == SW_ON)
		rate_text(right, rate);
	else
		strcpy(right, state == SW_OFF ? T("关") : state == SW_WAIT ? T("等待") : T("出错"));
	strcat(right, "  ");
	bytes_text(right + strlen(right), sum);
}

static void path_page(void)
{
	struct ui_pos pos = {0, 0, true};
	int           i;

	for (;;) {
		take();
		i = ui_list(T("发送路径"), T("按下：打开或关闭　K0：返回"), 5, path_item, &pos, 500);
		if (i == -1)
			return;
		if (i == 0)
			set_pins(!pins_on(), fastest(), slowest());
		else if (i == 4)
			app_wifi_out();
		else if (i > 0)
			app_record();
	}
}

/* ---------------------------------------------------------------- 首页 */

static void item(int i, char *left, char *right)
{
	static const char *const name[] = {
		"状态",     "调用方式", "每帧后暂停", "重新开始", "速度",     "发送路径", "录制", "内部频率",
		"已发请求", "已收帧",   "每秒帧数",   "缓冲区",   "最近内容", "自检",     "第一次不对",
	};
	static const char *const modes[] = {"正序", "倒序", "随机", "固定文字"};
	static const int         secs[]  = {0, 1, 5, 10};
	uint32_t                 st = reg[R_STATUS];

	strcpy(left, T(name[i]));
	switch (i) {
	case 0:
		strcpy(right, !(st & ST_LOCKED) ? T("时钟未稳定")
		              : st & ST_ERR     ? st & ST_MULTI ? T("多根线同时触发") : T("缓冲区溢出")
		              : st & ST_RUN     ? T("运行中")
		                                : T("已停止"));
		break;
	case 1: strcpy(right, T(modes[mode()])); break;
	case 2: snprintf(right, UI_RIGHT, T("%d 秒"), secs[speed()]); break;
	case 4:
	case 5:
	case 6: strcpy(right, ">"); break;
	case 7: snprintf(right, UI_RIGHT, "%d.%03d MHz", (int)(reg[R_KHZ] / 1000), (int)(reg[R_KHZ] % 1000)); break;
	case 8: snprintf(right, UI_RIGHT, "%llu", (unsigned long long)reg[R_REQS + 1] << 32 | reg[R_REQS]); break;
	case 9: snprintf(right, UI_RIGHT, "%llu", (unsigned long long)reg[R_FRAMES + 1] << 32 | reg[R_FRAMES]); break;
	case 10: snprintf(right, UI_RIGHT, "%lu", (unsigned long)reg[R_FPS]); break;
	case 11: snprintf(right, UI_RIGHT, "%d / %d", (int)(st >> 16 & 2047), DEPTH); break;
	case 12:
		if (reg[R_FRAMES] | reg[R_FRAMES + 1])
			quote_regs(right, reg[R_TEXT], reg[R_TEXT + 1], reg[R_LEN]);
		else
			strcpy(right, "-");
		break;
	case 13:
		if (reg[R_BAD])
			snprintf(right, UI_RIGHT, T("%lu 帧不对"), (unsigned long)reg[R_BAD]);
		else
			strcpy(right, st & ST_LOST ? T("不可信") : reg[R_FRAMES] | reg[R_FRAMES + 1] ? T("全部正确") : "-");
		break;
	case 14: first_wrong(right); break;
	}
}

void app_monitor(void)
{
	struct ui_pos pos = {0, 0, true};

	for (;;) {
		bool run;
		int  i;

		take();
		i   = ui_list(T("监控板"), T("按下：更改　K0：返回"), reg[R_FIRST] >> 31 ? 15 : 14, item, &pos, 500);
		run = reg[R_STATUS] & ST_RUN;
		if (i == -1)
			return;
		if (i == 0) /* 报错后只能重新开始 */
			control(reg[R_STATUS] & ST_ERR ? true : !run, mode(), speed(), reg[R_STATUS] & ST_ERR);
		else if (i == 1)
			control(run, (mode() + 1) & 3, speed(), false);
		else if (i == 2)
			control(run, mode(), (speed() + 1) & 3, false);
		else if (i == 3)
			control(true, mode(), speed(), true);
		else if (i == 4)
			speed_page();
		else if (i == 5)
			path_page();
		else if (i == 6)
			app_record();
	}
}
