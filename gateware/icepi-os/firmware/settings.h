#ifndef SETTINGS_H
#define SETTINGS_H

#include <stdint.h>

enum { AREA_SYSTEM, AREA_APP, AREA_SETTINGS, N_AREAS }; /* Flash 里会更新的区 */

struct settings {
	uint32_t magic;
	uint8_t  brightness; /* 10-100 */
	uint8_t  rotate;
	uint8_t  invert;
	uint8_t  knob_reverse;
	uint8_t  language; /* lang_names 的下标，0 是简体中文 */
	uint8_t  about;    /* 0："0-0.cc"；1："CONG"，首页图标始终最大，没有放大效果 */
	int8_t   timezone; /* 比 UTC 早几个半小时 */
	uint8_t  reserved;
	uint32_t updated[N_AREAS]; /* 各区最后写入的 Unix 时间，0 表示不知道 */
};

extern struct settings settings;

void settings_load(void); /* 从 Flash 读取并应用；内容无效时用默认值 */
void settings_updated(int areas); /* 刚写过这些区（1 << AREA_*）：记下时间 */
void app_settings(void);

#endif
