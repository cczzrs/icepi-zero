#include "lang.h"

#include <string.h>

#include "settings.h"

const char *T(const char *zh)
{
	if (settings.language)
		for (int i = 0; i < N_STRINGS; i++)
			if (!strcmp(lang_keys[i], zh))
				return lang_texts[settings.language - 1][i];
	return zh;
}
