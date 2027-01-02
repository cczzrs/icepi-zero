/* 接口见 https://developers.google.com/identity/protocols/oauth2/web-server#offline
 * 和 https://developers.google.com/workspace/drive/api/guides/manage-uploads */
#include "drive.h"

#include <condition_variable>
#include <mutex>
#include <thread>

#include <esp_http_client.h>
#ifdef ESP_PLATFORM /* 电脑端测试时没有 */
#include <esp_pthread.h>
#include <lwip/priv/tcp_priv.h>
#include <lwip/tcpip.h>
#include <lwip/timeouts.h>
#endif

extern "C" esp_err_t esp_crt_bundle_attach(void *conf); /* 见 main.cpp */

#define TOKEN_URL  "https://oauth2.googleapis.com/token"
#define UPLOAD_URL "https://www.googleapis.com/upload/drive/v3/files?supportsAllDrives=true&fields=size,md5Checksum&uploadType="
#define JSON       "application/json; charset=UTF-8"

static String   id, secret, refresh, token;
static uint32_t expires; /* token 到这时（millis）过期 */
static String   session; /* 分段上传的地址 */

static esp_http_client_handle_t http; /* 正在发的请求 */
static bool                     idle;   /* 上一个请求已答完，连接还开着，下一段接着用 */
static bool                     reused; /* 正在发的请求用的是上一个的连接 */
static bool                     reuse;  /* 对方让接着用 */
static uint32_t                 left; /* 文件内容还差多少没发 */
static String                   tail; /* 文件内容后面还要发的 */
static String                   location, range; /* 应答里的两个头 */
static bool                     with_token, answered; /* answered：收到应答了 */

/* ---------------------------------------------------------------- JSON 和网址 */

/* 取出 "key": 后面的字符串或数字；没有，或者是别的，返回空的。应答里要用的名字不会重复 */
static String field(const String &json, const char *key)
{
	String out, name = String("\"") + key + "\"";
	int    at = json.indexOf(name.c_str());

	if (at < 0)
		return out;
	const char *p = json.c_str() + at + name.length();
	p += strspn(p, " \t\r\n:");
	bool text = *p == '"';
	for (p += text; *p && (text ? *p != '"' : isdigit((uint8_t)*p)); p++) {
		if (*p == '\\' && p[1])
			p++;
		out += *p;
	}
	return out;
}

static String quote(const String &s)
{
	String out = "\"";
	char   b[8];

	for (size_t i = 0; i < s.length(); i++) {
		if (s[i] == '"' || s[i] == '\\')
			out += '\\';
		if ((uint8_t)s[i] < ' ') {
			snprintf(b, sizeof(b), "\\u%04x", s[i]);
			out += b;
		} else {
			out += s[i];
		}
	}
	return out + "\"";
}

static String escape(const String &s)
{
	String out;
	char   b[4];

	for (size_t i = 0; i < s.length(); i++) {
		snprintf(b, sizeof(b), isalnum((uint8_t)s[i]) ? "%c" : "%%%02X", (uint8_t)s[i]);
		out += b;
	}
	return out;
}

/* ---------------------------------------------------------------- 一个请求 */

#ifdef ESP_PLATFORM
/* 网络库是编译好的，默认的设置上传很慢。下面两处在它自己的线程里改这条连接。
 * 剩余能发的量记在 snd_buf 里，默认最多发出 TCP_SND_BUF（5760 字节）就要等确认；包数另有上限 TCP_SND_QUEUELEN，加到用满它为止 */
static tcp_pcb *connection(void)
{
	tcp_pcb *p = tcp_active_pcbs;
	while (p && (p->remote_port != 443 || p->state != ESTABLISHED))
		p = p->next;
	return p;
}

/* 丢了包，网络库要等 1.5 秒以上才重发。这里每 20 毫秒看一次：120 毫秒没有新的确认，就补发最早没确认的那个包，
 * 还没有就再等两倍时间。多发一份，对方会丢掉。实测最长的停顿从 2 秒减到 0.5 秒以内 */
static bool watching;

static void watch(void *)
{
	static uint32_t ack, since, wait;
	tcp_pcb        *p = connection();

	if (!p) {
		watching = false;
		return;
	}
	if (p->lastack != ack || !p->unacked) {
		ack   = p->lastack;
		since = millis();
		wait  = 120;
	} else if (millis() - since >= wait) {
		if (tcp_rexmit(p) == ERR_OK)
			tcp_output(p);
		since = millis();
		wait *= 2;
	}
	sys_timeout(20, watch, nullptr);
}

static void tune(void *)
{
	if (tcp_pcb *p = connection())
		p->snd_buf += (TCP_SND_QUEUELEN - 1) * TCP_MSS - TCP_SND_BUF;
	if (!watching) {
		watching = true;
		watch(nullptr);
	}
}
#endif

static esp_err_t on_event(esp_http_client_event_t *e)
{
#ifdef ESP_PLATFORM
	if (e->event_id == HTTP_EVENT_ON_CONNECTED)
		tcpip_callback(tune, nullptr);
#endif
	answered |= e->event_id == HTTP_EVENT_ON_HEADER;
	if (e->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(e->header_key, "Location"))
		location = e->header_value;
	if (e->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(e->header_key, "Range"))
		range = e->header_value;
	return ESP_OK;
}

void drive_drop(void)
{
	if (http)
		esp_http_client_cleanup(http);
	http = nullptr;
	idle = false;
}

/* 连上并发出请求头，后面要发 size 字节 */
static const char *start(esp_http_client_method_t method, const String &url, const char *type, const char *content_range, uint32_t size)
{
	esp_http_client_config_t config = {};
	String                   bearer = "Bearer " + token;

	config.url               = url.c_str();
	config.method            = method;
	config.crt_bundle_attach = esp_crt_bundle_attach; /* 核对服务器的证书 */
	config.timeout_ms        = 30000;
	config.event_handler     = on_event;
	config.buffer_size       = 4096;
	config.buffer_size_tx    = 4096; /* token 可能有 2 KB */
	reused = idle && reuse && content_range; /* 开始上传和各段都是同一台服务器 */
	if (!reused)
		drive_drop();
	idle = answered = false;
	location = range = tail = "";
	left       = 0;
	with_token = url != TOKEN_URL;
	if (!reused && !(http = esp_http_client_init(&config)))
		return "retry memory";
	if (reused) {
		esp_http_client_set_url(http, url.c_str());
		esp_http_client_set_method(http, method);
		esp_http_client_delete_header(http, "Content-Type");
	}
	if (with_token)
		esp_http_client_set_header(http, "Authorization", bearer.c_str());
	if (type)
		esp_http_client_set_header(http, "Content-Type", type);
	if (content_range)
		esp_http_client_set_header(http, "Content-Range", content_range);
	if (esp_http_client_open(http, size) == ESP_OK)
		return nullptr;
	drive_drop();
	return reused ? start(method, url, type, content_range, size) : "retry connect"; /* 旧连接已断开，换新的 */
}

/* 收应答，结束这个请求。分段上传中途的 308 也算成功 */
static const char *answer(String &body)
{
	static String reason;
	char          buf[513];

	int64_t length = esp_http_client_fetch_headers(http);
	int     status = answered ? esp_http_client_get_status_code(http) : 0; /* 没收到时，里面是上一段的 */
	for (int n; status != 308 && body.length() < 4096 && (n = esp_http_client_read(http, buf, sizeof(buf) - 1)) > 0;) {
		buf[n] = 0;
		body += buf;
	}
	if ((status == 308 || location.length()) && !length) /* 没有内容要收，连接能接着用 */
		idle = true;
	else
		drive_drop();
	if (status / 100 == 2 || status == 308)
		return nullptr;
	if (status < 100) {
		reuse &= !reused; /* 可能对方每次都断开，就不再接着用 */
		return "retry connect";
	}
	reason = field(body, with_token ? "reason" : "error");
	if (!reason.length()) {
		snprintf(buf, sizeof(buf), "status %d", status);
		reason = buf;
	}
	if (status == 401 && with_token)
		token = ""; /* 下次先换新的 */
	if ((status == 401 && with_token) || status == 429 || status >= 500 || strstr(reason.c_str(), "ateLimitExceeded"))
		reason = "retry " + reason;
	return reason.c_str();
}

static const char *send(const uint8_t *p, uint32_t n)
{
	while (n) {
		int k = esp_http_client_write(http, (const char *)p, n);
		if (k <= 0) { /* 对方可能没收完就拒绝了：看它说了什么 */
			String      body;
			const char *error = answer(body);
			drive_drop(); /* 请求没发完，连接不能再用 */
			return error ? error : "retry connect";
		}
		p += k;
		n -= k;
	}
	return nullptr;
}

static const char *send(const String &s)
{
	return send((const uint8_t *)s.c_str(), s.length());
}

/* ---------------------------------------------------------------- 第一步：换 access_token */

static const char *renew(void)
{
	if (token.length() && (int32_t)(expires - millis()) > 60000)
		return nullptr;
	String body = "grant_type=refresh_token&client_id=" + escape(id) + "&client_secret=" + escape(secret) +
	              "&refresh_token=" + escape(refresh);
	String      reply;
	const char *error = start(HTTP_METHOD_POST, TOKEN_URL, "application/x-www-form-urlencoded", nullptr, body.length());
	if (!error)
		error = send(body);
	if (!error)
		error = answer(reply);
	if (error)
		return error;
	token   = field(reply, "access_token");
	expires = millis() + 1000 * strtoul(field(reply, "expires_in").c_str(), nullptr, 10);
	return token.length() ? nullptr : "no access_token";
}

const char *drive_auth(const String &client_id, const String &client_secret, const String &refresh_token)
{
	id      = client_id;
	secret  = client_secret;
	refresh = refresh_token;
	token   = "";
	return renew();
}

/* ---------------------------------------------------------------- 第二步：上传 */

static const char *type_of(const String &name)
{
	const char *dot = strrchr(name.c_str(), '.');

	return !dot                                                   ? "application/octet-stream"
	       : !strcasecmp(dot, ".txt")                             ? "text/plain"
	       : !strcasecmp(dot, ".png")                             ? "image/png"
	       : !strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg") ? "image/jpeg"
	                                                              : "application/octet-stream";
}

static String metadata(const String &name, const String &folder)
{
	return "{\"name\":" + quote(name) + ",\"mimeType\":\"" + type_of(name) + "\"" +
	       (folder.length() ? ",\"parents\":[" + quote(folder) + "]}" : String("}"));
}

const char *drive_upload(const String &name, const String &folder, uint32_t size)
{
	const char *error = renew();
	char        mark[40]; /* 分隔各部分，不能在文件里出现，所以用随机数 */

	if (error)
		return error;
	snprintf(mark, sizeof(mark), "icepi%08x%08x%08x", (unsigned)esp_random(), (unsigned)esp_random(), (unsigned)esp_random());
	String head = String("--") + mark + "\r\nContent-Type: " JSON "\r\n\r\n" + metadata(name, folder) + "\r\n--" + mark +
	              "\r\nContent-Type: " + type_of(name) + "\r\n\r\n";
	String end  = String("\r\n--") + mark + "--\r\n";
	String type = String("multipart/related; boundary=") + mark;
	if ((error = start(HTTP_METHOD_POST, UPLOAD_URL "multipart", type.c_str(), nullptr, head.length() + size + end.length())))
		return error;
	tail = end;
	left = size;
	return send(head);
}

const char *drive_session(const String &name, const String &folder)
{
	String      body = metadata(name, folder), reply;
	const char *error = renew();

	if (!error)
		error = start(HTTP_METHOD_POST, UPLOAD_URL "resumable", JSON, nullptr, body.length());
	if (!error)
		error = send(body);
	if (!error)
		error = answer(reply);
	session = location;
	reuse   = true; /* 连接断开过才改成 false */
	return error ? error : session.length() ? nullptr : "no session";
}

const char *drive_chunk(uint32_t from, uint32_t size, const String &total)
{
	const char *error = session.length() ? renew() : "no session";
	char        bytes[64];

	if (error)
		return error;
	if (size)
		snprintf(bytes, sizeof(bytes), "bytes %u-%u/%s", (unsigned)from, (unsigned)(from + size - 1), total.c_str());
	else
		snprintf(bytes, sizeof(bytes), "bytes */%s", total.c_str());
	if ((error = start(HTTP_METHOD_PUT, session, nullptr, bytes, size)))
		return error;
	left = size;
	return nullptr;
}

/* ---------------------------------------------------------------- 3 个缓冲块，轮流用 */

uint8_t drive_block[3][DRIVE_BLOCK + DRIVE_SPARE];

static std::mutex              lock;
static std::condition_variable changed;
static uint32_t                sizes[3];
static int                     in, out, filled; /* 下一个要填的，下一个要发的，填好还没发完的个数 */
static const char             *failed;

static const char *write_body(const uint8_t *p, uint32_t n)
{
	if (!http || idle || n > left)
		return "protocol";
	left -= n;
	return send(p, n);
}

static void sender(void)
{
	std::unique_lock<std::mutex> l(lock);

	for (;;) {
		changed.wait(l, [] { return filled > 0; });
		if (!failed) {
			l.unlock();
			const char *error = write_body(drive_block[out], sizes[out]);
			l.lock();
			failed = error;
		}
		out = (out + 1) % 3;
		filled--;
		changed.notify_all();
	}
}

uint8_t *drive_buffer(void)
{
	static bool                  started;
	std::unique_lock<std::mutex> l(lock);

	if (!started) {
#ifdef ESP_PLATFORM /* 收 USB 的在 1 号核，发 Wi-Fi 的放到 0 号核 */
		esp_pthread_cfg_t config = esp_pthread_get_default_config();
		config.stack_size        = 8192;
		config.prio              = 5;
		config.pin_to_core       = 0;
		esp_pthread_set_cfg(&config);
#endif
		std::thread(sender).detach();
		started = true;
	}
	changed.wait(l, [] { return filled < 3; });
	return drive_block[in];
}

void drive_push(uint32_t n)
{
	std::lock_guard<std::mutex> l(lock);

	sizes[in] = n;
	in        = (in + 1) % 3;
	filled++;
	changed.notify_all();
}

const char *drive_flush(void)
{
	std::unique_lock<std::mutex> l(lock);

	changed.wait(l, [] { return !filled; });
	const char *error = failed;
	failed            = nullptr;
	return error;
}

const char *drive_finish(drive_reply &r)
{
	String      body;
	const char *error = http && !idle && !left ? send(tail) : "protocol";

	if (!error)
		error = answer(body);
	else
		drive_drop();
	r.size = field(body, "size");
	r.md5  = field(body, "md5Checksum");
	r.done = r.size.length();
	/* Range: bytes=0-42 表示收到了前 43 字节；没有这个头，表示一个字节也没收到 */
	const char *dash = strchr(range.c_str(), '-');
	r.next = dash ? strtoul(dash + 1, nullptr, 10) + 1 : 0;
	return error;
}
