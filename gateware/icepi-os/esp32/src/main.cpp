/* ESP32-S3 配套程序：经自带的 USB 串口接受 ICEPi OS 的命令，控制 Wi-Fi 和引脚。
 *
 * 命令一行一条，以 @ 开头；应答也以 @ 开头，最后一行是 @ok 或 @err <原因>。文字用十六进制传，避免空格和中文出错。
 *   @id                      @id icepi-agent 5 <发布版本>
 *   @wifi                    @wifi <已连接 0/1> <IP> <信号 dBm> <名称>
 *   @scan                    每个网络一行：@ap <信号 dBm> <要密码 0/1> <名称>
 *   @join <名称> <密码>      开始连接，立即返回；名称和密码存在 ESP32 里，上电自动重连
 *   @leave                   断开并忘掉密码
 *   @pins                    @pins <引脚>:<方式><电平> …
 *   @pin <引脚> <方式>       方式：i 输入，u 输入并上拉，0、1 输出；没设过的引脚是 n
 *   @echo <字节数>           后面的这些字节原样送回，收完才答 @ok，用来测通信
 *   @get <https 网址>        下载：@size <字节数>，接着是内容，最后 @ok 或 @err。中途收到任何字节就停下
 *   @time                    @time <Unix 时间>，还没从网上取到时是 0
 *   @hosts                   @hosts <已连接 0/1> <IP>，接着每个有文件共享（SMB）的主机一行：@host <IP> <名称>
 *                            立即返回已经找到的，并在后台接着找
 *   @ls <IP> <路径>          路径是 共享名/目录/…，空的列出共享名。每项一行：
 *                            @entry <目录 0/1> <只读 0/1> <字节数> <修改时间> <名称>
 *   @read <IP> <路径> <最多几字节>   读共享里的文件，应答格式同 @get，也能中途停下
 *   @parts                   ESP32-S3 自己的 Flash 分区，格式同上
 *   @serve sta               在已连上的 Wi-Fi 里开网页，@serve <IP>。同一网络里的设备都能打开
 *   @serve ap <名称> <密码>  自己开热点（WPA2）再开网页，应答同上；原来连着的 Wi-Fi 不断
 *   @client                  @client <0/1>：有没有浏览器在等着收
 *   @feed <字节数>           后面的这些字节（最多 4096）发给浏览器；交给网络后答 @ok，浏览器关了答 @err
 *   @done                    发完了，结束这一次；网页留着，可以再收
 *   @unserve                 关掉网页和热点
 * 不以 @ 开头的一行原样回显。
 */
#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_http_client.h>
#include <esp_ota_ops.h>
#include <hal/usb_serial_jtag_ll.h>
#include <mdns.h>

#include "serve.h"
#include "smb.h"

/* 不包含 esp_crt_bundle.h：会找到 WiFiClientSecure 里同名的另一个文件 */
extern "C" esp_err_t esp_crt_bundle_attach(void *conf);

/* 直接用芯片的 USB 收发区。Arduino 自带的 USB 串口在缓冲区满时丢数据；
 * 这样写，来不及收时硬件会让主机等 */
static class : public Print {
public:
	uint32_t timeout = 200; /* 主机这么久没有来取就放弃，毫秒 */
	int read(uint8_t buf[64])
	{
		return usb_serial_jtag_ll_rxfifo_data_available() ? usb_serial_jtag_ll_read_rxfifo(buf, 64) : 0;
	}
	size_t write(const uint8_t *p, size_t n) override
	{
		for (size_t left = n; left;) {
			uint32_t t0 = millis();
			while (!usb_serial_jtag_ll_txfifo_writable())
				if (millis() - t0 > timeout)
					return n - left;
			int k = usb_serial_jtag_ll_write_txfifo(p, min(left, (size_t)64));
			usb_serial_jtag_ll_txfifo_flush();
			p += k;
			left -= k;
		}
		return n;
	}
	size_t write(uint8_t c) override { return write(&c, 1); }
} usb;

/* 不开放：19、20 是 USB，26～37 接 Flash 和 PSRAM */
static const uint8_t PINS[] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
                               16, 17, 18, 21, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48};
static char mode[49]; /* 0 表示没设过，不去动它 */

static String hex(const String &s)
{
	String out;
	char   b[3];
	for (size_t i = 0; i < s.length(); i++) {
		snprintf(b, sizeof(b), "%02x", (uint8_t)s[i]);
		out += b;
	}
	return out.length() ? out : "-";
}

static String unhex(const String &s)
{
	String out;
	for (size_t i = 0; i + 1 < s.length(); i += 2)
		out += (char)strtol(s.substring(i, i + 2).c_str(), nullptr, 16);
	return out;
}

/* 取出第 n 个空格分隔的词 */
static String word(const String &s, int n)
{
	int from = 0;
	while (n--) {
		from = s.indexOf(' ', from) + 1;
		if (!from)
			return "";
	}
	int to = s.indexOf(' ', from);
	return s.substring(from, to < 0 ? s.length() : to);
}

static bool set_pin(int pin, char m)
{
	if (!memchr(PINS, pin, sizeof(PINS)))
		return false;
	switch (m) {
	case 'i': pinMode(pin, INPUT); break;
	case 'u': pinMode(pin, INPUT_PULLUP); break;
	case '0':
	case '1':
		digitalWrite(pin, m == '1');
		pinMode(pin, OUTPUT);
		digitalWrite(pin, m == '1');
		break;
	default: return false;
	}
	mode[pin] = m;
	return true;
}

/* 用框架自带的根证书核对服务器；GitHub 会转到另一个地址，跟着转 */
static String reason; /* 失败的原因，跟在 @err 后面，只为排查 */

static bool get(const String &url)
{
	esp_http_client_config_t config = {};
	config.url               = url.c_str();
	config.crt_bundle_attach = esp_crt_bundle_attach;
	config.timeout_ms        = 15000;
	config.buffer_size       = 4096; /* 转到的地址很长 */
	config.buffer_size_tx    = 4096;

	if (!url.startsWith("https://"))
		return false;
	esp_http_client_handle_t http = esp_http_client_init(&config);
	bool                     ok   = false;
	int64_t                  size = -1;

	for (int hop = 0; http && hop < 8; hop++) {
		esp_err_t e = esp_http_client_open(http, 0);
		if (e != ESP_OK) {
			reason = "open " + String(esp_err_to_name(e)) + " errno " + esp_http_client_get_errno(http);
			break;
		}
		size       = esp_http_client_fetch_headers(http);
		int status = esp_http_client_get_status_code(http);
		if (status == 200) {
			ok     = size > 0;
			reason = "size " + String((int)size);
			break;
		}
		reason = "status " + String(status);
		if (status >= 500) { /* GitHub 偶尔返回 503，过一会儿再试 */
			esp_http_client_close(http);
			delay(1500);
			continue;
		}
		if (status < 301 || status > 308 || esp_http_client_set_redirection(http) != ESP_OK)
			break;
		esp_http_client_close(http);
	}
	if (ok) {
		static char buf[4096];
		usb.printf("@size %d\n", (int)size);
		usb.timeout = 5000; /* 主机写 SD 卡时会停一会儿 */
		while (ok && size) {
			uint8_t stop[64]; /* 要真的去读：收完整包后，“有数据”的标志会残留 */
			int     n = esp_http_client_read(http, buf, min(size, (int64_t)sizeof(buf)));
			int     sent = n > 0 ? usb.write((uint8_t *)buf, n) : 0, got = usb.read(stop);
			ok = n > 0 && sent == n && !got;
			size -= n;
			if (!ok)
				reason = "read " + String(n) + " sent " + String(sent) + " got " + String(got);
		}
		usb.timeout = 200;
	}
	if (http)
		esp_http_client_cleanup(http);
	return ok;
}

/* ---------------------------------------------------------------- 时间、文件 */

static int64_t now(void)
{
	time_t t = time(nullptr);
	return t > 1700000000 ? t : 0; /* 没对过时的从 1970 年算起 */
}

/* 现在这个程序是什么时候换上的：第一次运行并取到时间时记下，换了程序就重记 */
static int64_t updated(void)
{
	static int64_t t;
	Preferences    p;
	char           build[17] = "";

	if (t)
		return t;
	esp_ota_get_app_elf_sha256(build, sizeof(build));
	p.begin("agent");
	if (p.getString("build") == build) {
		t = p.getLong64("time");
	} else if ((t = now())) {
		p.putLong64("time", t);
		p.putString("build", build);
	}
	p.end();
	return t;
}

static void say_entry(const smb_entry &e)
{
	usb.printf("@entry %d %d %llu %lld %s\n", e.dir, e.readonly, e.size, e.mtime, hex(e.name).c_str());
}

static void parts(void)
{
	const esp_partition_t *running = esp_ota_get_running_partition();

	for (auto it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr); it;
	     it = esp_partition_next(it)) {
		const esp_partition_t *p = esp_partition_get(it);
		smb_entry              e = {};
		strlcpy(e.name, p->label, sizeof(e.name));
		e.size  = p->size;
		e.mtime = p == running ? updated() : 0;
		say_entry(e);
	}
}

/* 用 mDNS 找广播了 SMB 服务的主机。找到过的一直留着，关机的打开时会报错 */
static void hosts(void)
{
	static mdns_search_once_t *search;
	static struct {
		uint32_t ip;
		String   name;
	} found[16];
	static int     n;
	static bool    ready;
	mdns_result_t *list = nullptr;

	if (WiFi.status() != WL_CONNECTED) {
		n = 0; /* 可能换了网络 */
		usb.println("@hosts 0 0.0.0.0");
		return;
	}
	usb.printf("@hosts 1 %s\n", WiFi.localIP().toString().c_str());
	if (!ready)
		ready = mdns_init() == ESP_OK;
	if (search && mdns_query_async_get_results(search, 0, &list)) {
		for (mdns_result_t *r = list; r; r = r->next)
			for (mdns_ip_addr_t *a = r->addr; a; a = a->next) {
				uint32_t ip = a->addr.type == ESP_IPADDR_TYPE_V4 ? a->addr.u_addr.ip4.addr : 0;
				int      i  = 0;
				while (i < n && found[i].ip != ip)
					i++;
				if (ip && i < 16) {
					found[i] = {ip, r->instance_name ? r->instance_name : ""};
					n        = max(n, i + 1);
				}
			}
		mdns_query_results_free(list);
		mdns_query_async_delete(search);
		search = nullptr;
	}
	if (ready && !search)
		search = mdns_query_async_new(nullptr, "_smb", "_tcp", MDNS_TYPE_PTR, 3000, 16, nullptr);
	for (int i = 0; i < n; i++)
		usb.printf("@host %s %s\n", IPAddress(found[i].ip).toString().c_str(), hex(found[i].name).c_str());
}

static bool ls(const String &ip, const String &path)
{
	static int left;
	left              = 513; /* ICEPi OS 最多列 512 项，多一项让它知道没列完 */
	const char *error = smb_list(ip.c_str(), path.c_str(), [](const smb_entry &e) {
		say_entry(e);
		return --left > 0;
	});
	reason = error ? error : "";
	return !error;
}

static bool read_shared(const String &ip, const String &path, uint32_t limit)
{
	const char *error = smb_read(
		ip.c_str(), path.c_str(), limit,
		[](uint32_t size) {
			usb.printf("@size %u\n", (unsigned)size);
			usb.timeout = 5000; /* 主机解码图像时会停一会儿 */
			return true;
		},
		[](const uint8_t *p, uint32_t n) {
			uint8_t stop[64];
			return usb.write(p, n) == n && !usb.read(stop);
		});
	usb.timeout = 200;
	reason      = error ? error : "";
	return !error;
}

/* 正在从 USB 收、要发给浏览器的一批，见 @feed */
static uint8_t feed[4096];
static int     feed_size, feed_left;

static int echo_left; /* 还要原样送回的字节数 */

static bool run(const String &line)
{
	String cmd = word(line, 0);

	if (cmd == "id") {
		usb.println("@id icepi-agent 5 " OS_VERSION);
	} else if (cmd == "wifi") {
		bool on = WiFi.status() == WL_CONNECTED;
		usb.printf("@wifi %d %s %d %s\n", on, WiFi.localIP().toString().c_str(), on ? WiFi.RSSI() : 0,
		              hex(on ? WiFi.SSID() : String()).c_str());
	} else if (cmd == "scan") {
		int n = WiFi.scanNetworks();
		if (n < 0)
			return false;
		for (int i = 0; i < n; i++) /* 已按信号从强到弱排好 */
			if (WiFi.SSID(i).length())
				usb.printf("@ap %d %d %s\n", (int)WiFi.RSSI(i), WiFi.encryptionType(i) != WIFI_AUTH_OPEN,
				              hex(WiFi.SSID(i)).c_str());
		WiFi.scanDelete();
	} else if (cmd == "join") {
		String pass = unhex(word(line, 2));
		WiFi.disconnect();
		WiFi.begin(unhex(word(line, 1)).c_str(), pass.length() ? pass.c_str() : nullptr);
	} else if (cmd == "leave") {
		WiFi.disconnect(false, true);
	} else if (cmd == "pins") {
		usb.print("@pins");
		for (int p : PINS)
			usb.printf(" %d:%c%d", p, mode[p] ? mode[p] : 'n', digitalRead(p));
		usb.println();
	} else if (cmd == "pin") {
		String m = word(line, 2);
		return word(line, 1).length() && m.length() == 1 && set_pin(word(line, 1).toInt(), m[0]);
	} else if (cmd == "get") {
		return get(word(line, 1));
	} else if (cmd == "time") {
		usb.printf("@time %lld\n", now());
	} else if (cmd == "hosts") {
		hosts();
	} else if (cmd == "ls") {
		return ls(word(line, 1), unhex(word(line, 2)));
	} else if (cmd == "read") {
		return read_shared(word(line, 1), unhex(word(line, 2)), word(line, 3).toInt());
	} else if (cmd == "parts") {
		parts();
	} else if (cmd == "serve") {
		String      ip;
		const char *error = serve_start(word(line, 1), unhex(word(line, 2)), unhex(word(line, 3)), ip);
		reason            = error ? error : "";
		if (error)
			return false;
		usb.printf("@serve %s\n", ip.c_str());
	} else if (cmd == "client") {
		usb.printf("@client %d\n", serve_client());
	} else if (cmd == "feed") {
		feed_size = word(line, 1).toInt();
		if (feed_size < 1 || feed_size > (int)sizeof(feed)) {
			reason = "size";
			return false;
		}
		feed_left = feed_size;
	} else if (cmd == "done") {
		serve_done();
	} else if (cmd == "unserve") {
		serve_stop();
	} else if (cmd == "echo") {
		echo_left = word(line, 1).toInt();
	} else {
		return false;
	}
	return true;
}

void setup()
{
	WiFi.mode(WIFI_STA);
	WiFi.setAutoReconnect(true);
	WiFi.setSleep(false); /* 省电模式下每次往返要一两百毫秒，读共享文件慢十几倍 */
	WiFi.begin(); /* 用上次存下的名称和密码 */
	configTime(0, 0, "pool.ntp.org", "ntp.aliyun.com");
}

void loop()
{
	static String line;
	uint8_t       buf[64];
	int           n = usb.read(buf), i = 0;

	if (!n)
		delay(echo_left || feed_left ? 0 : 1);
	serve_poll();
	if (now())
		updated();
	while (i < n) {
		if (echo_left) {
			int k = min(echo_left, n - i);
			usb.write(buf + i, k);
			i += k;
			echo_left -= k;
			if (!echo_left)
				usb.println("@ok");
			continue;
		}
		if (feed_left) {
			int k = min(feed_left, n - i);
			memcpy(feed + feed_size - feed_left, buf + i, k);
			i += k;
			feed_left -= k;
			if (!feed_left) {
				usb.println(serve_send(feed, feed_size) ? "@ok" : "@err closed");
			}
			continue;
		}
		char c = buf[i++];
		if (c == '\r')
			continue;
		if (c != '\n') {
			if (line.length() < 1200)
				line += c;
			continue;
		}
		if (line[0] == '@') {
			reason  = "";
			bool ok = run(line.substring(1));
			if (!echo_left && !feed_left)
				usb.println(ok ? String("@ok") : "@err " + reason);
		} else if (line.length()) {
			usb.println(line);
		}
		line = "";
	}
}
