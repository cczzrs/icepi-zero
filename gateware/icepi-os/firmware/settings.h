#ifndef SETTINGS_H
#define SETTINGS_H

#include <stdint.h>

struct settings {
	uint32_t magic;
	uint8_t  brightness; /* 10-100 */
	uint8_t  rotate;
	uint8_t  invert;
	uint8_t  knob_reverse;
};

extern struct settings settings;

void settings_load(void); /* 从 Flash 读取并应用；内容无效时用默认值 */
void app_settings(void);

#endif
