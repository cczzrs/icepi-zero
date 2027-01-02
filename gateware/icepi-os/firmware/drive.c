#include "drive.h"

#include <stdio.h>
#include <string.h>

#include "esp32.h"
#include "fs.h"
#include "hal.h"
#include "lang.h"
#include "usbhost.h"

#define TRIES 6     /* 连续几次一点都没传上去就放弃 */

static struct {
	char       name[2 * FF_LFN_BUF + 2], folder[256]; /* 十六进制 */
	uint32_t   pos;     /* 前面各段已传完的字节数 */
	bool       session; /* 已开始分段上传 */
	bool       sent;    /* 一次发完的内容都发出了，在等答复 */
	struct md5 md5;
} up;
static char reply[256]; /* 最后一行应答 */

/* 执行一条命令。中间的应答留在 value 里 */
static bool ask(char *value, int size)
{
	bool ok;

	while (agent_line(reply, sizeof(reply), 90000, &ok))
		if (value)
			snprintf(value, size, "%s", reply);
	return ok;
}

static const char *why(void)
{
	static char text[256];
	const char *code = reply + 4;

	if (strncmp(reply, "err ", 4)) /* 拔掉了，或者没等到 */
		return T("ESP32-S3 没有应答。");
	code += strncmp(code, "retry ", 6) ? 0 : 6;
	if (!strcmp(code, "connect") && up.sent)
		return T("没等到 Google 的答复。\n请先看 Drive 里有没有这个文件，没有再传。");
	if (!strcmp(code, "connect"))
		return T("连不上 Google，没有传完。");
	if (!strcmp(code, "invalid_grant"))
		return T("refreshToken 已失效，要重新授权。");
	if (!strcmp(code, "invalid_client"))
		return T("clientId 或 clientSecret 不对。");
	if (!strcmp(code, "notFound") && *up.folder != '-' && !up.session)
		return T("找不到 folderId 指的文件夹，或者没有授权访问它。");
	if (!strcmp(code, "storageQuotaExceeded"))
		return T("Google Drive 的空间不够。");
	snprintf(text, sizeof(text), T("Google 没有接受：\n%s"), code);
	return text;
}

/* 从 JSON 里取出 "key": "…"，没有的是空的 */
static void field(const char *json, const char *key, char *out, int size)
{
	char        name[24];
	const char *p;

	snprintf(name, sizeof(name), "\"%s\"", key);
	if ((p = strstr(json, name))) {
		p += strlen(name);
		p += strspn(p, " \t\r\n:");
		for (p += *p == '"'; *p && *p != '"' && size > 1; p++, size--) {
			if (*p == '\\' && p[1]) /* 有的工具把 / 写成 \/ */
				p++;
			*out++ = *p;
		}
	}
	*out = 0;
}

/* 命令失败以后：值得再试就等一会儿，一次比一次久，返回 true */
static bool again(int *tries, bool (*progress)(uint32_t done), bool *stopped)
{
	hal_log("[drive] at %lu: %s\n", (unsigned long)up.pos, reply); /* 应答里没有凭证 */
	if (*stopped || strncmp(reply, "err retry ", 10) || ++*tries > TRIES)
		return false;
	for (uint32_t t0 = hal_ms(); !*stopped && hal_ms() - t0 < 500u << *tries;)
		*stopped = !progress(up.pos);
	return !*stopped;
}

const char *drive_open(const char *name, bool (*progress)(uint32_t done), bool *stopped)
{
	static FIL  file;
	static char json[4096], id[256], secret[128], refresh[640], hex[3][2 * sizeof(refresh)];
	char        folder[sizeof(up.folder) / 2];
	UINT        n = 0;
	int         tries = 0;
	bool        ok;

	*stopped = false;
	if (agent_number < AGENT_DRIVE)
		return T("ESP32-S3 的配套程序没有应答或太旧。\n请在“自定义程序 → 系统镜像”里更新它。");
	if (fs_try_mount() && f_open(&file, DRIVE_KEYS, FA_READ) == FR_OK) {
		if (f_read(&file, json, sizeof(json) - 1, &n) != FR_OK)
			n = 0;
		f_close(&file);
	}
	json[n] = 0;
	field(json, "clientId", id, sizeof(id));
	field(json, "clientSecret", secret, sizeof(secret));
	field(json, "refreshToken", refresh, sizeof(refresh));
	field(json, "folderId", folder, sizeof(folder));
	memset(json, 0, sizeof(json));
	if (!*id || !*secret || !*refresh)
		return T("读不到凭证。请在 TF 卡的\n/system/google-drive.json\n里填好 clientId、clientSecret、refreshToken。");
	to_hex(id, hex[0]);
	to_hex(secret, hex[1]);
	to_hex(refresh, hex[2]);
	to_hex(folder, up.folder);
	to_hex(name, up.name);
	up.pos     = 0;
	up.session = up.sent = false;
	md5_init(&up.md5);
	do {
		reply[0] = 0;
		ok       = agent_send("auth %s %s %s", hex[0], hex[1], hex[2]) && ask(NULL, 0);
	} while (!ok && again(&tries, progress, stopped));
	memset(hex, 0, sizeof(hex));
	return ok || *stopped ? NULL : why();
}

static struct {
	uint32_t from;
	bool     (*progress)(uint32_t done);
	bool     *stopped;
} now; /* 正在发的这一段 */

static bool going(uint32_t sent)
{
	return !(*now.stopped = !now.progress(now.from + sent));
}

/* 发 p 开始的 n 字节，是文件里从 from 开始的内容，再等结果 */
static bool send(const uint8_t *p, uint32_t from, uint32_t n, bool (*progress)(uint32_t done), bool *stopped, char *value, int size)
{
	now.from     = from;
	now.progress = progress;
	now.stopped  = stopped;
	if (n && (!agent_send("body %u", (unsigned)n) || !usb_stream(p, n, 90000, going) || !ask(NULL, 0))) {
		if (*stopped)
			ask(NULL, 0); /* 它半秒没收到内容，就知道不传了 */
		return false;
	}
	up.sent = !up.session;
	return agent_send("finish") && ask(value, size);
}

/* 这一段的 MD5 由独立电路边传边算，传完后再补上不满一块的末尾。各段都是整块，只有最后一段不是 */
static void md5_start(const uint8_t *p, uint32_t n)
{
	if (n >= 64)
		hal_md5_start(up.md5.s, p, n / 64);
}

static void md5_finish(const uint8_t *p, uint32_t n)
{
	if (n >= 64)
		hal_md5_wait(up.md5.s);
	up.md5.n += n & ~63u;
	md5_add(&up.md5, p + (n & ~63u), n & 63);
}

/* 传完了：大小和 MD5 要与发出的相同 */
static const char *check(const char *value, uint32_t total)
{
	uint8_t sum[16];
	char    want[64];
	int     n = snprintf(want, sizeof(want), "file %u ", (unsigned)total);

	md5_end(&up.md5, sum);
	for (int i = 0; i < 16; i++)
		n += snprintf(want + n, sizeof(want) - n, "%02x", sum[i]);
	return strcmp(value, want) ? T("Google 收到的内容和原来的不一致，请删掉它重新上传。") : NULL;
}

const char *drive_write(const uint8_t *p, uint32_t n, bool last, bool (*progress)(uint32_t done), bool *stopped)
{
	const uint32_t total = up.pos + n;
	char           value[80] = "", length[12] = "*";
	uint32_t       at = 0, next; /* 这一段已收下的 */
	bool           ask_next = false; /* 断开过，先问收到了哪里 */
	int            tries = 0;

	*stopped = false;
	reply[0] = 0;
	md5_start(p, n);
	if (!up.session && last && n <= DRIVE_SMALL) {
		do {
			if (agent_send("upload %s %s %u", up.name, up.folder, (unsigned)n) && ask(NULL, 0) &&
			    send(p, 0, n, progress, stopped, value, sizeof(value)))
				return md5_finish(p, n), check(value, total);
		} while (!up.sent && again(&tries, progress, stopped)); /* 全发出以后再传一遍，可能会多出一份 */
		goto failed;
	}
	while (!up.session) {
		up.session = agent_send("session %s %s", up.name, up.folder) && ask(NULL, 0);
		if (!up.session && !again(&tries, progress, stopped))
			goto failed;
	}
	tries = 0;
	if (last)
		snprintf(length, sizeof(length), "%u", (unsigned)total);
	while (last || at < n) {
		uint32_t size = ask_next ? 0 : n - at;

		value[0] = reply[0] = 0;
		if (agent_send("chunk %u %u %s", (unsigned)(up.pos + at), (unsigned)size, length) && ask(NULL, 0) &&
		    send(p + at, up.pos + at, size, progress, stopped, value, sizeof(value))) {
			if (last && !strncmp(value, "file ", 5))
				return md5_finish(p, n), check(value, total);
			if (sscanf(value, "at %u", (unsigned *)&next) != 1 || next < up.pos + at || next > total)
				return T("Google 收到的内容和原来的不一致，请删掉它重新上传。");
			if (next > up.pos + at)
				tries = 0;
			at       = next - up.pos;
			ask_next = at == n; /* 最后一段都收下了却还没完：再问一次 */
			if (tries++ < TRIES)
				continue;
		}
		if (!again(&tries, progress, stopped))
			goto failed;
		ask_next = true;
	}
	up.pos = total;
	md5_finish(p, n);
	return NULL;
failed:
	if (*stopped) {
		if (agent_send("cancel"))
			ask(NULL, 0);
		return NULL;
	}
	return why();
}
