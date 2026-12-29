/* ESP32-S3 配套程序：经自带的 USB 串口接受 icepi-os 的命令，控制 Wi-Fi 和引脚。
 *
 * 命令一行一条，以 @ 开头；应答也以 @ 开头，最后一行是 @ok 或 @err <原因>。文字用十六进制传，避免空格和中文出错。
 *   @id                      @id icepi-agent 2 <发布版本>
 *   @wifi                    @wifi <已连接 0/1> <IP> <信号 dBm> <名称>
 *   @scan                    每个网络一行：@ap <信号 dBm> <要密码 0/1> <名称>
 *   @join <名称> <密码>      开始连接，立即返回；名称和密码存在 ESP32 里，上电自动重连
 *   @leave                   断开并忘掉密码
 *   @pins                    @pins <引脚>:<方式><电平> …
 *   @pin <引脚> <方式>       方式：i 输入，u 输入并上拉，0、1 输出；没设过的引脚是 n
 *   @echo <字节数>           后面的这些字节原样送回，收完才答 @ok，用来测通信
 *   @get <https 网址>        下载：@size <字节数>，接着是内容，最后 @ok 或 @err。中途收到任何字节就停下
 * 不以 @ 开头的一行原样回显。
 */
#include <Arduino.h>
#include <WiFi.h>
#include <esp_http_client.h>
#include <hal/usb_serial_jtag_ll.h>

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

static int echo_left; /* 还要原样送回的字节数 */

static bool run(const String &line)
{
	String cmd = word(line, 0);

	if (cmd == "id") {
		usb.println("@id icepi-agent 2 " OS_VERSION);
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
	WiFi.begin(); /* 用上次存下的名称和密码 */
}

void loop()
{
	static String line;
	uint8_t       buf[64];
	int           n = usb.read(buf), i = 0;

	if (!n)
		delay(echo_left ? 0 : 1);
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
		char c = buf[i++];
		if (c == '\r')
			continue;
		if (c != '\n') {
			if (line.length() < 512)
				line += c;
			continue;
		}
		if (line[0] == '@') {
			reason  = "";
			bool ok = run(line.substring(1));
			if (!echo_left)
				usb.println(ok ? String("@ok") : "@err " + reason);
		} else if (line.length()) {
			usb.println(line);
		}
		line = "";
	}
}
