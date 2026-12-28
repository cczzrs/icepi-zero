/* 界面语言。源码里写简体中文原文 T("...")，译文在 tools/strings.json，
 * 改过之后运行 tools/mkfont.py 重新生成 strings.c 和 font.bin。 */
#ifndef LANG_H
#define LANG_H

#include "lang_size.h"

#define LANG_AR 7 /* 阿拉伯语：列表左右对调 */

extern const char *const lang_names[N_LANGS]; /* 各语言自己的名称 */
extern const char *const lang_keys[N_STRINGS];
extern const char *const lang_texts[N_LANGS - 1][N_STRINGS];

const char *T(const char *zh); /* 当前语言的译文；没有译文时返回原文 */

#endif
