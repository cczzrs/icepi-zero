#include "serve.h"

#include <WiFi.h>

static WiFiServer server(80);
static WiFiClient viewer; /* 正在收的浏览器 */
static bool       serving, hotspot;
static bool       sending; /* 已开始发，还没有 serve_done */

static const char PAGE[] =
	"<!doctype html><html lang=zh><meta charset=utf-8><meta name=viewport content='width=device-width'>"
	"<title>rom-250</title><body style='font:18px sans-serif;margin:2em'>"
	"<h1>rom-250</h1><p><a href=/view>边收边看 · View</a><p><a href=/rom250.txt download>下载 · Download</a>"
	"<p>一次只能一个设备接收。 · One device at a time.";

static void respond(WiFiClient &c, const char *status, const char *type, const char *extra, const char *body)
{
	c.printf("HTTP/1.1 %s\r\nContent-Type: %s\r\nCache-Control: no-store\r\nConnection: close\r\n%s\r\n", status, type, extra);
	c.print(body);
}

void serve_stop(void)
{
	viewer.stop();
	if (serving)
		server.end();
	if (hotspot) {
		WiFi.softAPdisconnect(true);
		WiFi.mode(WIFI_STA);
	}
	serving = hotspot = sending = false;
}

const char *serve_start(const String &kind, const String &name, const String &pass, String &ip)
{
	serve_stop();
	if (kind == "ap") {
		if (pass.length() < 8) /* 不开没有密码的热点 */
			return "password";
		WiFi.mode(WIFI_AP_STA); /* 原来连着的 Wi-Fi 不断 */
		hotspot = true;
		if (!WiFi.softAP(name.c_str(), pass.c_str(), 1, 0, 4)) {
			serve_stop();
			return "ap";
		}
		ip = WiFi.softAPIP().toString();
	} else if (WiFi.status() == WL_CONNECTED) {
		ip = WiFi.localIP().toString();
	} else {
		return "wifi";
	}
	server.begin();
	server.setNoDelay(true);
	serving = true;
	return nullptr;
}

void serve_poll(void)
{
	WiFiClient c;
	String     head;
	uint32_t   t0 = millis();

	if (sending && !viewer.connected())
		return; /* 上一个关了，但 ICEPi OS 还没结束那一次：新来的先等着，免得从半截开始收 */
	if (!serving || !(c = server.available()))
		return;
	while (c.connected() && millis() - t0 < 500 && head.length() < 2048 && head.indexOf("\r\n\r\n") < 0)
		if (c.available())
			head += (char)c.read();
		else
			delay(1);
	String path = head.startsWith("GET ") ? head.substring(4, head.indexOf(' ', 4)) : String("");
	bool   file = path == "/rom250.txt";
	if (path == "/") {
		respond(c, "200 OK", "text/html; charset=utf-8", "", PAGE);
	} else if (!file && path != "/view") {
		respond(c, "404 Not Found", "text/plain", "", "not found\n");
	} else if (viewer.connected()) {
		respond(c, "503 Service Unavailable", "text/plain; charset=utf-8", "", "已有设备在接收 · busy\n");
	} else {
		respond(c, "200 OK", file ? "application/octet-stream" : "text/plain; charset=us-ascii",
		        file ? "Content-Disposition: attachment; filename=rom250.txt\r\n" : "X-Content-Type-Options: nosniff\r\n", "");
		viewer = c; /* 留着，接着发文字 */
		return;
	}
	c.stop();
}

bool serve_client(void)
{
	return serving && viewer.connected();
}

bool serve_send(const uint8_t *p, int n)
{
	uint32_t t0 = millis();

	sending = true;
	while (n) {
		int k = viewer.connected() ? viewer.write(p, n) : 0;
		if (k > 0) {
			p += k;
			n -= k;
			t0 = millis();
		} else if (!viewer.connected() || millis() - t0 > 10000) {
			viewer.stop();
			return false;
		} else {
			delay(1);
		}
	}
	return true;
}

void serve_done(void)
{
	viewer.stop();
	sending = false;
}
