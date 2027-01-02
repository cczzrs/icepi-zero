/* 接在 2 号 USB 口上的 ESP32-S3：USB 设备、芯片自带的下载程序、配套程序。
 *
 * 环境变量 FW_ESP=文件：接上设备，文件是它的 1 MB Flash（结束时写回）；
 *   Flash 里有 "icepi-agent 7 1.0.0" 这样的字样时，正常启动后运行配套程序，否则不应答。
 * FW_RELEASE=目录：@get 从这里取文件，代替 GitHub；FW_RELEASE_CUT=N 每个文件发到第 N 字节就断。
 * FW_NET=目录：局域网里的共享主机，第一级是 IP，下面是共享名；名为 denied 的共享要密码。
 *   FW_NET_RO=1：不让写；FW_NET_FULL=N：再写 N 字节就满。脚本里的 e 让下一批写进去的错一位。FW_TIME：@time 的应答。
 * FW_HTTP=端口：@serve 用真实的 esp32/src/serve.cpp 在本机开网页（见 test/arduino）。
 * FW_GOOGLE=端口：上传到 Google Drive 用真实的 esp32/src/drive.cpp，连到本机这个端口上的假服务器。
 * FW_ESP_ID=vid:pid 换成别的 USB 设备；FW_ESP_ERRORS=N 每 N 次传输出一次错。
 * FW_USB1=full 或 low：1 号口上另有一个全速或低速设备。脚本里的 U 插上或拔掉它。
 * FW_DISK=文件：1 号口上是移动硬盘，见 disk_model.c。
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>

#include "esp32.h"
#include "hal.h"
#include "usb.h"

#define SIZE (1 << 20)

extern bool disk_model_open(void);
extern void disk_model_reset(void);
extern int  disk_model_xfer(int pid, int addr, int ep, const uint8_t *out, int len, uint8_t *reply);
static bool disk;

static uint8_t flash[SIZE];
static bool    present, configured, sof, rom, agent, want_rom, toggle_in, toggle_out, corrupt;
static int     address, next_address, transfers, errors;
static unsigned vid = 0x303A, pid = 0x1001;

static uint8_t tx[6 << 20]; /* 等主机取走的串口数据 */
static int     tx_len, tx_pos;
static uint8_t ctl[256]; /* 控制传输要回的数据 */
static int     ctl_len, ctl_pos;
static bool    ctl_toggle;
static int     port; /* 主机正在用的口 */
static uint8_t last[68]; /* 上次发给主机的串口数据包 */
static int     last_len;

static void fail(const char *what)
{
	printf("ERROR ESP32 模型：%s\n", what);
	exit(1);
}

/* ---------------------------------------------------------------- 1 号口上的另一个设备，控制端点每包 8 字节 */

static int     other_line, other_address, other_next, other_len, other_pos;
static uint8_t other_data[256];
static bool    other_toggle;

void esp_model_plug_other(void) { other_line = other_line ? 0 : 1; }

static int string_descriptor(uint8_t *out, const char *text)
{
	int n = 2;
	for (; *text; text++) {
		out[n++] = *text;
		out[n++] = 0;
	}
	out[0] = n;
	out[1] = 3;
	return n;
}

static int data_packet(uint8_t *reply, bool toggle, const uint8_t *p, int n);

static int other_xfer(int pid_, int addr, const uint8_t *packet, uint8_t *reply)
{
	const uint8_t dev[18] = {18, 1, 0, 2, 0, 0, 0, 8, 0x6D, 0x04, 0x1C, 0xC3, 0, 1, 0, 1, 0, 1}, *p = packet ? packet + 1 : NULL;
	int           n;

	if (other_line != 1 || !sof || addr != other_address)
		return 0;
	reply[0] = 0xD2;
	if (pid_ == 0x2D) {
		other_len = other_pos = 0;
		other_toggle          = true;
		if (p[0] == 0x80 && p[3] == 1)
			memcpy(other_data, dev, other_len = 18);
		else if (p[0] == 0x80 && p[3] == 2) /* 一个接口，不是存储类 */
			memcpy(other_data, (uint8_t[]){9, 2, 18, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 0, 3, 0, 0, 0}, other_len = 18);
		else if (p[0] == 0x80 && p[3] == 3)
			other_len = string_descriptor(other_data, "Desk Lamp  ");
		else if (p[0] == 0 && p[1] == 5)
			other_next = p[2];
		else
			fail("对别的设备发了不该发的请求");
		if (other_len > (p[6] | p[7] << 8))
			other_len = p[6] | p[7] << 8;
	} else if (pid_ == 0x69) {
		n = other_len - other_pos < 8 ? other_len - other_pos : 8;
		n = data_packet(reply, other_toggle, other_data + other_pos, n);
		other_pos += n - 3;
		other_toggle  = !other_toggle;
		other_address = other_next;
		return n;
	}
	return 1;
}

void esp_model_open(void)
{
	const char *other = getenv("FW_USB1");

	FILE *f = getenv("FW_ESP") ? fopen(getenv("FW_ESP"), "rb") : NULL;

	other_line = !other ? 0 : *other == 'f' ? 1 : 2;
	if ((disk = disk_model_open()))
		other_line = 1;
	if (!f)
		return;
	present = true;
	if (fread(flash, 1, SIZE, f) != SIZE)
		fail("Flash 文件不是 1 MB");
	fclose(f);
	agent = memmem(flash, SIZE, "icepi-agent", 11);
	if (getenv("FW_ESP_ID"))
		sscanf(getenv("FW_ESP_ID"), "%x:%x", &vid, &pid);
	if (getenv("FW_ESP_ERRORS"))
		errors = atoi(getenv("FW_ESP_ERRORS"));
}

void esp_model_close(void)
{
	FILE *f;
	if (!present)
		return;
	f = fopen(getenv("FW_ESP"), "wb");
	fwrite(flash, 1, SIZE, f);
	fclose(f);
	printf("ESP %s\n", rom ? "ROM" : "APP");
}

void esp_model_corrupt(void) { corrupt = true; }
void esp_model_unplug(void) { present = configured = false; }

static void queue(const void *p, int n)
{
	if (tx_pos == tx_len)
		tx_pos = tx_len = 0;
	if (tx_len + n > (int)sizeof(tx))
		fail("串口缓冲区满");
	memcpy(tx + tx_len, p, n);
	tx_len += n;
}

/* ---------------------------------------------------------------- 下载程序 */

static uint8_t  frame[4096];
static int      frame_len;
static bool     in_frame, escaped, attached;
static uint32_t regs[64]; /* 0x60002000 起的 SPI 寄存器 */
static uint32_t wr_addr, wr_left, wr_seq;

static void slip(const uint8_t *p, int n)
{
	for (; n--; p++)
		if (*p == 0xC0)
			queue("\xDB\xDC", 2);
		else if (*p == 0xDB)
			queue("\xDB\xDD", 2);
		else
			queue(p, 1);
}

static void respond(uint8_t op, uint32_t value, const void *data, int n, int error)
{
	uint8_t head[8] = {1, op, n + 4, (n + 4) >> 8, value, value >> 8, value >> 16, value >> 24};
	uint8_t status[4] = {error != 0, error, 0, 0};

	queue("\xC0", 1);
	slip(head, 8);
	slip(data, n);
	slip(status, 4);
	queue("\xC0", 1);
}

static void rom_command(void)
{
	uint8_t   op = frame[1], sum = 0xEF, digest[16];
	uint32_t  a[8] = {0}, n = frame_len - 8;
	struct md5 m;
	char      text[33];

	if (frame_len < 8 || frame[0] != 0 || n != (uint32_t)(frame[2] | frame[3] << 8))
		fail("下载命令的长度不对");
	memcpy(a, frame + 8, n < 32 ? n : 32);
	if (op >= 0x02 && op != 0x08 && op != 0x09 && op != 0x0A && op != 0x0D && !attached)
		fail("还没有启用 Flash");
	switch (op) {
	case 0x08: /* SYNC：真实芯片答 8 次 */
		for (int i = 0; i < 8; i++)
			respond(op, 0x20120707, NULL, 0, 0);
		return;
	case 0x09:
		if (a[0] >= 0x60002000 && a[0] < 0x60002100) {
			regs[(a[0] - 0x60002000) / 4] = a[1];
			if (a[0] == 0x60002000 && a[1] & 1 << 18) { /* 执行 Flash 命令 */
				regs[0] = 0;
				if ((regs[8] & 0xFF) == 0x9F)
					regs[0x58 / 4] = 0x1440C8;
			}
		}
		respond(op, 0, NULL, 0, 0);
		return;
	case 0x0A:
		respond(op, a[0] == 0x40001000 ? 9 : a[0] >= 0x60002000 && a[0] < 0x60002100 ? regs[(a[0] - 0x60002000) / 4] : 0,
		        NULL, 0, 0);
		return;
	case 0x0D: attached = true; break;
	case 0x0B:
		if (a[1] != SIZE)
			fail("Flash 容量不对");
		break;
	case 0x02:
		if (n != 20 || a[2] != 1024 || a[3] % 4096 || a[3] + a[0] > SIZE || a[1] != (a[0] + 1023) / 1024)
			fail("擦除参数不对");
		memset(flash + a[3], 0xFF, (a[0] + 4095) & ~4095u);
		wr_addr = a[3];
		wr_left = a[1];
		wr_seq  = 0;
		break;
	case 0x03:
		for (uint32_t i = 16; i < n; i++)
			sum ^= frame[8 + i];
		if (n != 16 + 1024 || a[0] != 1024 || a[1] != wr_seq || !wr_left || frame[4] != sum) {
			respond(op, 0, NULL, 0, 7);
			return;
		}
		memcpy(flash + wr_addr, frame + 24, 1024);
		if (corrupt)
			flash[wr_addr] ^= 1;
		corrupt = false;
		wr_addr += 1024;
		wr_seq++;
		wr_left--;
		break;
	case 0x0E:
		respond(op, 0, flash + a[0], 64, 0);
		return;
	case 0x13:
		md5_init(&m);
		md5_add(&m, flash + a[0], a[1]);
		md5_end(&m, digest);
		for (int i = 0; i < 16; i++)
			snprintf(text + 2 * i, 3, "%02x", digest[i]);
		printf("MD5 %s\n", text);
		respond(op, 0, text, 32, 0);
		return;
	default: fail("没有实现的下载命令");
	}
	respond(op, 0, NULL, 0, 0);
}

static void rom_byte(uint8_t c)
{
	if (c == 0xC0) {
		if (in_frame && frame_len) {
			rom_command();
			in_frame = false;
		} else {
			in_frame = true;
		}
		frame_len = 0;
	} else if (in_frame) {
		if (escaped)
			c = c == 0xDC ? 0xC0 : 0xDB;
		else if (c == 0xDB) {
			escaped = true;
			return;
		}
		escaped = false;
		if (frame_len == sizeof(frame))
			fail("下载命令太长");
		frame[frame_len++] = c;
	}
}

/* ---------------------------------------------------------------- 配套程序 */

static char line[2400], wifi_name[80], pin_mode[49];
static int  line_len, echo_left;

extern const char *glue_start(const char *kind, const char *name, const char *pass, char ip[16]);
extern void        glue_stop(void), glue_poll(void), glue_done(void);
extern bool        glue_client(void), glue_send(const uint8_t *p, int n);
static uint8_t     feed[16384];
static int         feed_size, feed_left;
static char        feed_to; /* 命令的第一个字母 */
extern const char *glue_drive(char word[4][1400], char *say, int size), *glue_drive_flush(void);
extern void     glue_drive_send(const uint8_t *p, int n);
extern uint32_t model_ms(void);
static uint32_t body_left, body_time; /* @body 还差多少，上次收到的时间 */
static int      body_have;
static FILE       *writing; /* @put 正在写的文件 */

bool model_wifi_on(void) { return *wifi_name; }

static void unhex(const char *s, char *out)
{
	unsigned v;
	for (; sscanf(s, "%2x", &v) == 1; s += 2)
		*out++ = v;
	*out = 0;
}

static void say(const char *fmt, ...)
{
	char    s[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(s, sizeof(s), fmt, ap);
	va_end(ap);
	queue(s, strlen(s));
	queue("\r\n", 2);
}

static void say_hex(const char *head, const char *name)
{
	char hex[600] = "";
	for (; *name; name++)
		snprintf(hex + strlen(hex), 3, "%02x", (uint8_t)*name);
	say("%s %s", head, hex);
}

static bool list_net(const char *path, bool hosts, bool all, int skip)
{
	struct dirent *d;
	char           text[1400], head[64];
	struct stat    st;
	int            left = 513;
	DIR           *dir = opendir(path);

	if (!dir)
		return false;
	while ((d = readdir(dir))) {
		if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, "..") || (d->d_name[0] == '.' && !all))
			continue;
		if (skip-- > 0)
			continue;
		if (!left--)
			break;
		snprintf(text, sizeof(text), "%s/%s", path, d->d_name);
		stat(text, &st);
		if (hosts)
			snprintf(head, sizeof(head), "@host %s", d->d_name);
		else
			snprintf(head, sizeof(head), "@entry %d %d %lld %lld", S_ISDIR(st.st_mode), !(st.st_mode & 0200),
			         S_ISDIR(st.st_mode) ? 0LL : (long long)st.st_size, (long long)st.st_mtime);
		say_hex(head, hosts ? "NAS-BOX" : d->d_name);
	}
	closedir(dir);
	return true;
}

/* 取出命令 s 里的 IP 和十六进制路径，换成本机路径；*s 移到后面 */
static void net_path(char **s, const char *ip, char *out)
{
	int n = snprintf(out, 1000, "%s/%s/", getenv("FW_NET") ? getenv("FW_NET") : "-", ip);

	for (unsigned v; **s != ' ' && sscanf(*s, "%2x", &v) == 1; *s += **s == '-' ? 1 : 2)
		out[n++] = v;
	while (**s && **s != ' ')
		++*s;
	*s += **s == ' ';
	out[n] = 0;
}

/* 改动共享的命令：名字 IP 路径 …。不是这类命令返回 false */
static bool net_command(void)
{
	static char    path[3000], to[3000], other[3000];
	static long    room = -1;
	static uint8_t body[1 << 20];
	char           name[16], ip[32], *s;
	const char    *error = NULL;
	int            used;
	struct stat    st;
	bool           ok;

	if (!strcmp(line, "@close") || !strcmp(line, "@drop")) {
		ok = writing;
		if (writing)
			fclose(writing);
		writing = NULL;
		say(ok || line[1] == 'd' ? "@ok" : "@err protocol");
		return true;
	}
	if (sscanf(line, "@%15s %31s %n", name, ip, &used) != 2 || !strstr(" stat free mkdir del move put crc ", name))
		return false;
	if (room < 0)
		room = getenv("FW_NET_FULL") ? atol(getenv("FW_NET_FULL")) : 1L << 40;
	s = line + used;
	net_path(&s, ip, path);
	ok = !stat(path, &st);
	if (!strstr(" stat free crc ", name) && (getenv("FW_NET_RO") || strstr(path, "denied")))
		error = "denied";
	else if (!strcmp(name, "free"))
		say("@free %ld", room);
	else if (!strcmp(name, "mkdir"))
		error = ok ? "exists" : mkdir(path, 0777) ? "missing" : NULL;
	else if (!strcmp(name, "put")) {
		if (writing)
			fail("上一个文件还没关");
		error = (writing = fopen(path, "wb")) ? NULL : "missing";
	} else if (!ok)
		error = "missing";
	else if (!strcmp(name, "stat"))
		say("@stat %d %d %lld", S_ISDIR(st.st_mode), !(st.st_mode & 0200), S_ISDIR(st.st_mode) ? 0LL : (long long)st.st_size);
	else if (!strcmp(name, "del"))
		error = !(st.st_mode & 0200) ? "denied" : remove(path) ? "protocol" : NULL;
	else if (!strcmp(name, "move")) {
		net_path(&s, ip, to);
		snprintf(other, sizeof(other), "%s", to);
		if (!stat(to, &st) && *s != '1')
			error = "exists";
		else if (rename(path, other))
			error = "protocol";
	} else { /* crc */
		FILE    *f    = fopen(path, "rb");
		uint32_t sum  = 0, done = 0;
		for (int n; (n = fread(body, 1, 65536, f)) > 0;) {
			sum = crc32(sum, body, n);
			say("@at %u", done += n);
		}
		fclose(f);
		say("@crc %u %08x", done, sum);
	}
	if (error)
		say("@err %s", error);
	else
		say("@ok");
	return true;
}

/* @data 收完的一批 */
static const char *net_data(void)
{
	static long room = -1;

	if (room < 0)
		room = getenv("FW_NET_FULL") ? atol(getenv("FW_NET_FULL")) : 1L << 40;
	if (!writing)
		return "protocol";
	if ((room -= feed_size) < 0)
		return "full";
	if (corrupt)
		feed[0] ^= 1;
	corrupt = false;
	fwrite(feed, 1, feed_size, writing);
	return NULL;
}

static bool drive_command(void)
{
	static char word[4][1400], hex[4][1400];
	char        text[128];
	const char *error;
	int         n;

	memset(hex, 0, sizeof(hex));
	n = sscanf(line, "@%1399s %1399s %1399s %1399s", hex[0], hex[1], hex[2], hex[3]);
	for (int i = 0; i < 4; i++)
		if (i && i < n && (!strcmp(hex[0], "auth") || (i < 3 && (!strcmp(hex[0], "upload") || !strcmp(hex[0], "session")))))
			unhex(hex[i], word[i]);
		else
			strcpy(word[i], hex[i]);
	error = glue_drive(word, text, sizeof(text));
	if (error && !strcmp(error, "?"))
		return false;
	if (*text)
		say("%s", text);
	say(error ? "@err %s" : "@ok", error);
	return true;
}

static void agent_command(void)
{
	char name[80], pass[140], m;
	int  p;

	if (!strcmp(line, "@id")) {
		say("@id %s", (char *)memmem(flash, SIZE, "icepi-agent", 11));
	} else if (!strcmp(line, "@wifi")) {
		say("some log output");
		bool on = *wifi_name || getenv("FW_NET");
		say("@wifi %d %s %d %s", on, on ? "192.168.1.23" : "0.0.0.0", on ? -48 : 0, *wifi_name ? wifi_name : on ? "e5aeb6e9878c" : "-");
	} else if (!strcmp(line, "@scan")) {
		say("@ap -48 1 e5aeb6e9878c"); /* 家里 */
		say("@ap -71 0 47756573742031"); /* Guest 1 */
	} else if (sscanf(line, "@join %79s %139s", name, pass) >= 1) {
		if (!strcmp(name, "47756573742031") || !strcmp(pass, "61416120")) /* aAa 加空格 */
			strcpy(wifi_name, name);
	} else if (!strcmp(line, "@time")) {
		say("@time %s", getenv("FW_TIME") ? getenv("FW_TIME") : "0");
	} else if (!strcmp(line, "@hosts")) {
		say("@hosts %d %s", *wifi_name != 0 || getenv("FW_NET"), "192.168.1.23");
		if (getenv("FW_NET"))
			list_net(getenv("FW_NET"), true, false, 0);
	} else if (!strcmp(line, "@parts")) {
		say("@entry 0 0 20480 0 6e7673"); /* nvs */
		say("@entry 0 0 1310720 1798513773 61707030"); /* app0 */
	} else if (!strncmp(line, "@ls ", 4)) {
		char path[3000], ip[32], *s;
		int  used, all = 0, skip = 0;
		sscanf(line + 4, "%31s %n", ip, &used);
		s = line + 4 + used;
		net_path(&s, ip, path);
		sscanf(s, "%d %d", &all, &skip);
		if (strstr(path, "denied") || !list_net(path, false, all, skip)) {
			say(strstr(path, "denied") ? "@err denied" : "@err connect");
			return;
		}
	} else if (!strncmp(line, "@read ", 6)) { /* FW_NET_CUT=N：发到第 N 字节就断 */
		static uint8_t body[(5 << 20) + 4096];
		char           path[3000], *hex = strchr(line + 6, ' ');
		unsigned long  limit, offset = 0;
		int            n    = snprintf(path, sizeof(path), "%s/%.*s/", getenv("FW_NET"), (int)(hex - line - 6), line + 6);
		FILE          *f;
		for (unsigned v; *++hex != ' ' && sscanf(hex, "%2x", &v) == 1; hex++)
			path[n++] = v;
		path[n] = 0;
		if (!(f = fopen(path, "rb"))) {
			say("@err missing");
			return;
		}
		sscanf(hex, "%lu %lu", &limit, &offset);
		fseek(f, offset, SEEK_SET);
		n = fread(body, 1, limit < sizeof(body) - 4096 ? limit : sizeof(body) - 4096, f);
		fclose(f);
		printf("READ %d\n", n);
		say("@size %d", n);
		queue(body, getenv("FW_NET_CUT") ? atoi(getenv("FW_NET_CUT")) : n);
		if (getenv("FW_NET_CUT"))
			return;
	} else if (!strcmp(line, "@leave")) {
		wifi_name[0] = 0;
	} else if (!strcmp(line, "@pins")) {
		char s[400] = "@pins";
		for (p = 0; p < 19; p++)
			snprintf(s + strlen(s), 16, " %d:%c%d", p, pin_mode[p] ? pin_mode[p] : 'n',
			        pin_mode[p] == '1' || pin_mode[p] == 'u');
		say("%s", s);
	} else if (sscanf(line, "@pin %d %c", &p, &m) == 2 && p < 19) {
		pin_mode[p] = m;
		printf("PIN %d %c\n", p, m);
	} else if (!strncmp(line, "@serve ", 7)) {
		char        kind[8], ip[16], ssid[80], word[140];
		const char *error;
		name[0] = pass[0] = 0;
		sscanf(line, "@serve %7s %79s %139s", kind, name, pass);
		unhex(name, ssid);
		unhex(pass, word);
		if ((error = glue_start(kind, ssid, word, ip))) {
			say("@err %s", error);
			return;
		}
		say("@serve %s", ip);
	} else if (!strcmp(line, "@client")) {
		say("@client %d", glue_client());
	} else if (sscanf(line, "@feed %d", &feed_size) == 1) {
		if (feed_size < 1 || feed_size > 4096)
			fail("@feed 的长度不对");
		feed_left = feed_size;
		feed_to   = 'f';
		return; /* 收完才答 */
	} else if (sscanf(line, "@data %d", &feed_size) == 1) {
		if (feed_size < 1 || feed_size > (int)sizeof(feed))
			fail("@data 的长度不对");
		feed_left = feed_size;
		feed_to   = line[1];
		return;
	} else if (sscanf(line, "@body %u", &body_left) == 1) {
		body_time = model_ms();
		body_have = 0;
		return;
	} else if (drive_command()) {
		return;
	} else if (net_command()) {
		return;
	} else if (!strcmp(line, "@done")) {
		glue_done();
	} else if (!strcmp(line, "@unserve")) {
		glue_stop();
	} else if (sscanf(line, "@echo %d", &echo_left) == 1) {
		return; /* 收完才答 ok */
	} else if (!strncmp(line, "@get ", 5)) {
		static char body[1 << 20];
		char        path[1200];
		const char *base = "https://github.com/cczzrs/icepi-zero/releases/latest/download/", *cut = getenv("FW_RELEASE_CUT");
		FILE       *f = NULL;
		int         n;

		if (strncmp(line + 5, base, strlen(base)))
			fail("下载地址不对");
		snprintf(path, sizeof(path), "%s/%s", getenv("FW_RELEASE") ? getenv("FW_RELEASE") : "-", line + 5 + strlen(base));
		if (*wifi_name)
			f = fopen(path, "rb");
		if (!f) {
			say("@err");
			return;
		}
		printf("GET %s\n", line + 5 + strlen(base));
		n = fread(body, 1, sizeof(body), f);
		fclose(f);
		if (corrupt)
			body[n / 2] ^= 1;
		corrupt = false;
		say("@size %d", n);
		if (cut && atoi(cut) < n) {
			queue(body, atoi(cut));
			return;
		}
		queue(body, n);
	} else if (line[0] == '@') {
		say("@err");
		return;
	} else {
		if (line_len)
			say("%s", line);
		return;
	}
	say("@ok");
}

/* 半秒没收到内容，就当作不传了 */
static void body_idle(void)
{
	if (body_left && model_ms() - body_time > 500) {
		body_left = 0;
		glue_drive_flush();
		say("@err stopped");
	}
}

static void model_byte(uint8_t c)
{
	if (body_left) {
		body_time         = model_ms();
		feed[body_have++] = c;
		body_left--;
		if (body_have == sizeof(feed) || !body_left) {
			glue_drive_send(feed, body_have);
			body_have = 0;
		}
		if (!body_left) {
			const char *error = glue_drive_flush();
			say(error ? "@err %s" : "@ok", error);
		}
	} else if (feed_left) {
		feed[feed_size - feed_left] = c;
		if (!--feed_left) {
			const char *error = feed_to == 'd' ? net_data() : glue_send(feed, feed_size) ? NULL : "closed";
			say(error ? "@err %s" : "@ok", error);
		}
	} else if (echo_left) {
		if (corrupt)
			c ^= 1;
		corrupt = false;
		queue(&c, 1);
		if (!--echo_left)
			say("@ok");
	} else if (c != '\n') {
		if (line_len < (int)sizeof(line) - 1)
			line[line_len++] = c;
	} else {
		line[line_len] = 0;
		agent_command();
		line_len = 0;
	}
}

/* ---------------------------------------------------------------- USB */

static uint16_t crc16(const uint8_t *p, int n)
{
	uint16_t crc = 0xFFFF;
	while (n--) {
		crc ^= *p++;
		for (int i = 0; i < 8; i++)
			crc = crc & 1 ? crc >> 1 ^ 0xA001 : crc >> 1;
	}
	return ~crc;
}

static int data_packet(uint8_t *reply, bool toggle, const uint8_t *p, int n)
{
	uint16_t crc = crc16(p, n);
	reply[0]     = toggle ? 0x4B : 0xC3;
	memcpy(reply + 1, p, n);
	reply[n + 1] = crc;
	reply[n + 2] = crc >> 8;
	return n + 3;
}

static void set_lines(int v)
{
	static int last;
	if (v == 1)
		want_rom = true;
	if (v == 2 && last != 2) { /* 复位 */
		rom      = want_rom;
		attached = in_frame = false;
		agent    = memmem(flash, SIZE, "icepi-agent", 11);
		line_len = tx_len = tx_pos = echo_left = feed_left = body_left = 0;
		wifi_name[0]              = 0;
		memset(pin_mode, 0, sizeof(pin_mode));
		printf("ESP reset %s\n", rom ? "ROM" : "APP");
		say(rom ? "waiting for download" : "ESP-ROM:esp32s3-20210327");
	}
	if (v == 0)
		want_rom = false;
	last = v;
}

static bool setup(const uint8_t *p)
{
	int value = p[2] | p[3] << 8, len = p[6] | p[7] << 8;
	const uint8_t dev[18] = {18, 1, 0, 2, 0xEF, 2, 1, 64, vid, vid >> 8, pid, pid >> 8, 1, 1, 1, 2, 3, 1};

	ctl_len = ctl_pos = 0;
	ctl_toggle        = true;
	if (p[0] == 0x80 && p[1] == 6 && value == 0x100) {
		ctl_len = len < 18 ? len : 18;
		memcpy(ctl, dev, 18);
	} else if (p[0] == 0x80 && p[1] == 6 && value >> 8 == 3) {
		ctl_len = string_descriptor(ctl, value == 0x301 ? "Espressif" : "USB JTAG/serial debug unit");
	} else if (p[0] == 0 && p[1] == 5) {
		next_address = value;
	} else if (p[0] == 0 && p[1] == 9 && value == 1) {
		configured = true;
		toggle_in = toggle_out = false;
		last_len               = 0;
	} else if (p[0] == 0x21 && p[1] == 0x22 && configured) {
		set_lines(value);
	} else {
		return false;
	}
	return true;
}

int hal_usb_line(int which) { return which ? present : other_line; }

void hal_usb_ctrl(int which, bool s, bool reset)
{
	port = which;
	sof  = s;
	if (reset && port == 0) {
		other_address = other_next = 0;
		disk_model_reset();
	}
	if (reset && port == 1) {
		address = next_address = 0;
		configured             = false;
	}
}

extern void hal_host_busy(void);

static struct {
	uint32_t       token, left, sent;
	const uint8_t *p;
	bool           data1, on, stop, failed;
	int            errors;
} sender; /* 独立的发送电路 */
static bool sender_xfer;

int hal_usb_xfer(uint32_t token, const uint8_t *packet, int n, uint8_t reply[68])
{
	if (sender.on && !sender_xfer)
		fail("发送电路正在用 USB");
	body_idle();
	hal_host_busy();
	if (getenv("FW_HTTP"))
		glue_poll();
	uint32_t v = token >> 8 & 0x7FF, crc = 0x1F;
	int      ep = v >> 7, pid_ = token & 0xFF, len = n - 3;
	bool     drop = errors && ++transfers % errors == 0, toggle;

	for (int i = 0; i < 11; i++)
		crc = (crc ^ v >> i) & 1 ? crc >> 1 ^ 0x14 : crc >> 1;
	if ((crc ^ 0x1F) != token >> 19)
		fail("令牌包 CRC 不对");
	if (n && (n > 67 || len < 0 || crc16(packet + 1, len) != (packet[n - 2] | packet[n - 1] << 8)))
		fail("数据包不对");
	if (port == 0 && disk)
		return other_line && sof ? disk_model_xfer(pid_, v & 0x7F, ep, packet, len, reply) : 0;
	if (port == 0)
		return other_xfer(pid_, v & 0x7F, packet, reply);
	if (!present || !sof || (int)(v & 0x7F) != address)
		return 0;
	toggle = n && packet[0] == 0x4B;

	if (pid_ == 0x2D) {
		if (drop)
			return 0;
		if (len != 8 || toggle || !setup(packet + 1))
			fail("控制请求不对");
		reply[0] = 0xD2;
		return 1;
	}
	if (ep == 0 && pid_ == 0x69) {
		int k = ctl_len - ctl_pos < 64 ? ctl_len - ctl_pos : 64;
		if (drop)
			return -1;
		k = data_packet(reply, ctl_toggle, ctl + ctl_pos, k);
		ctl_pos += k - 3;
		ctl_toggle = !ctl_toggle;
		address    = next_address; /* 状态阶段之后才换地址 */
		return k;
	}
	if (ep == 0) {
		reply[0] = 0xD2;
		return 1;
	}
	if (ep != 1 || !configured)
		return 0;
	if (pid_ == 0x69) {
		static int count;
		int        k = tx_len - tx_pos < 64 ? tx_len - tx_pos : 64;

		if (errors && last_len && ++count % (errors + 2) == 0) { /* 主机的 ACK 丢了：同样的包再发一遍 */
			memcpy(reply, last, last_len);
			return last_len;
		}
		if (!k || ++count % 3 == 0) {
			reply[0] = 0x5A;
			return 1;
		}
		if (drop)
			return -1;
		k = data_packet(reply, toggle_in, tx + tx_pos, k);
		tx_pos += k - 3;
		toggle_in = !toggle_in;
		last_len  = k;
		memcpy(last, reply, k);
		return k;
	}
	if (tx_len - tx_pos > 4096) { /* 像真实设备一样，来不及就让主机等 */
		reply[0] = 0x5A;
		return 1;
	}
	if (toggle == toggle_out) { /* 重发的包只应答，不再处理 */
		toggle_out = !toggle_out;
		for (int i = 0; i < len; i++)
			if (rom)
				rom_byte(packet[1 + i]);
			else if (agent)
				model_byte(packet[1 + i]);
	}
	if (drop)
		return 0; /* 数据已收下，但主机没收到 ACK */
	reply[0] = 0xD2;
	return 1;
}

void hal_usb_send(uint32_t token, bool data1, const void *p, uint32_t n)
{
	if (sender.on || ((uintptr_t)p & 3) || !n)
		fail("发送电路用得不对");
	sender.token = token, sender.data1 = data1, sender.p = p, sender.left = n;
	sender.sent = sender.errors = 0;
	sender.on                   = true;
	sender.stop = sender.failed = false;
}

/* 每看一次，它已经又发了一些 */
bool hal_usb_sending(uint32_t *sent, bool *data1, bool *failed)
{
	uint8_t packet[68], reply[68];

	sender_xfer = true;
	for (int i = 0; i < 256 && sender.on; i++) {
		int n = sender.left < 64 ? sender.left : 64, r;
		if (!n || sender.stop) {
			sender.on = false;
			break;
		}
		data_packet(packet, sender.data1, sender.p, n);
		r = hal_usb_xfer(sender.token, packet, n + 3, reply);
		if (r == 1 && reply[0] == 0xD2) {
			sender.p += n, sender.left -= n, sender.sent += n;
			sender.data1  = !sender.data1;
			sender.errors = 0;
		} else if (r == 1 && reply[0] == 0x5A) {
			sender.errors = 0;
		} else if (++sender.errors == 3) {
			sender.failed = true;
			sender.on     = false;
		}
	}
	sender_xfer = false;
	*sent       = sender.sent;
	*data1      = sender.data1;
	*failed     = sender.failed;
	return sender.on;
}

void hal_usb_send_stop(void) { sender.stop = true; }
