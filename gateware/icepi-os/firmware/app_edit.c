/* 编辑文本：一行一行地改，保存时才写盘。内容按字节保留，没改的行（包括换行方式）不动 */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "file.h"
#include "fs.h"
#include "lang.h"
#include "store.h"
#include "ui.h"

#define TEXT_MAX 65536

static char        text[TEXT_MAX + 1];
static uint32_t    starts[TEXT_MAX + 1]; /* 各行的开头 */
static int         size, lines;
static bool        changed;
static const char *file_name;

static void find_lines(void)
{
	lines     = 0;
	text[size] = 0;
	starts[lines++] = 0;
	for (int i = 0; i < size; i++)
		if (text[i] == '\n')
			starts[lines++] = i + 1;
}

static int line_end(int i) /* 不含换行符 */
{
	int end = i + 1 < lines ? (int)starts[i + 1] - 1 : size;

	return i + 1 < lines && end > (int)starts[i] && text[end - 1] == '\r' ? end - 1 : end;
}

/* 把第 from 到 to-1 个字节换成 a 加 b */
static bool replace(int from, int to, const char *a, const char *b)
{
	int na = strlen(a), nb = strlen(b);

	if (size - (to - from) + na + nb > TEXT_MAX) {
		ui_text(file_name, T("超过 64 KB 的文本不能编辑。"));
		return false;
	}
	memmove(text + from + na + nb, text + to, size - to);
	memcpy(text + from, a, na);
	memcpy(text + from + na, b, nb);
	size += na + nb - (to - from);
	changed = true;
	find_lines();
	return true;
}

static void line_item(int i, char *left, char *right)
{
	const char *s = text + starts[i], *end = text + line_end(i), *p = s;
	int         w = 0;

	while (p < end && (w += gfx_char_width(utf8_next(&p))) <= LCD_W - 22 && p - s < UI_LEFT - 4)
		memcpy(left, s, p - s);
}

static const char *load(const char *path)
{
	const char    *error = file_open(path, 0, TEXT_MAX + 1);
	const uint8_t *data;
	int            k;

	size = 0;
	if (error)
		return error;
	if (file_left() > TEXT_MAX)
		error = T("超过 64 KB 的文本不能编辑。");
	while (!error && (k = file_read(&data))) {
		memcpy(text + size, data, k);
		size += k;
	}
	if (!error && file_left())
		error = read_error(path);
	file_close();
	return error ? error : memchr(text, 0, size) ? T("这不是文本文件。") : NULL;
}

static bool keep_reading(uint32_t done, uint32_t total)
{
	return true;
}

static bool save(const char *path)
{
	const char *error;
	bool        verified;

	ui_message(file_name, T("正在保存…"));
	error = store_open(path, true);
	if (!error)
		error = store_write((const uint8_t *)text, size);
	if (!error)
		error = store_finish(true, keep_reading, &verified);
	if (error) {
		store_abort();
		ui_text(file_name, error);
		return false;
	}
	changed = false;
	return true;
}

static void more_item(int i, char *left, char *right)
{
	static const char *const name[] = {"在下面插入一行", "删除这一行", "保存"};
	strcpy(left, T(name[i]));
}

static void leave_item(int i, char *left, char *right)
{
	strcpy(left, i ? T("不保存") : T("保存"));
}

static void change_line(int i)
{
	static char line[UI_INPUT_MAX];
	int         from = starts[i], n = line_end(i) - from;

	if (n >= UI_INPUT_MAX) {
		ui_text(file_name, T("这一行太长，不能编辑。"));
		return;
	}
	memcpy(line, text + from, n);
	line[n] = 0;
	if (ui_input(file_name, line, sizeof(line)) && (strlen(line) != (size_t)n || memcmp(line, text + from, n)))
		replace(from, from + n, line, "");
}

/* 第 i 行的长按菜单。返回之后选中哪一行 */
static int line_menu(const char *path, int i)
{
	struct ui_pos pos      = {0, 0};
	char          line[UI_INPUT_MAX] = "";

	switch (ui_list(file_name, T("按下：执行　K0：返回"), 3, more_item, &pos, 0)) {
	case 0: /* 换行符与文件里已有的相同 */
		if (ui_input(file_name, line, sizeof(line)) &&
		    replace(line_end(i), line_end(i), strstr(text, "\r\n") ? "\r\n" : "\n", line))
			return i + 1;
		break;
	case 1:
		if (i + 1 < lines)
			replace(starts[i], starts[i + 1], "", "");
		else
			replace(i ? line_end(i - 1) : 0, size, "", "");
		break;
	case 2: save(path); break;
	}
	return i;
}

void edit_text(const char *path, const char *name)
{
	static char   title[FF_LFN_BUF + 3];
	struct ui_pos pos = {.hold = true};
	const char   *error;

	file_name = name;
	ui_message(name, T("正在读取…"));
	if ((error = load(path))) {
		ui_text(name, error);
		return;
	}
	changed = false;
	find_lines();
	for (;;) {
		int i;

		snprintf(title, sizeof(title), "%s%s", changed ? "* " : "", name); /* 星号：还没保存 */
		i = ui_list(title, T("按下：修改　长按：更多　K0：退出"), lines, line_item, &pos, 0);
		if (i == UI_HOLD) {
			pos.sel = line_menu(path, pos.sel);
		} else if (i >= 0) {
			change_line(i);
		} else {
			struct ui_pos p = {0, 0};
			if (!changed)
				return;
			i = ui_list(name, T("按下：执行　K0：继续编辑"), 2, leave_item, &p, 0);
			if (i == 1 || (i == 0 && save(path)))
				return;
		}
	}
}
