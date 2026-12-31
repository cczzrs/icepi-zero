// 电脑端代替 ESP32 的 WiFi 库：真实的 TCP 连接，端口由环境变量 FW_HTTP 指定；热点只打印参数
#pragma once
#include "Arduino.h"
#include <arpa/inet.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>

class WiFiClient {
	struct Fd { int n; ~Fd() { close(n); } };
	std::shared_ptr<Fd> fd;
public:
	WiFiClient() {}
	explicit WiFiClient(int n) : fd(new Fd{n}) {}
	explicit operator bool() const { return !!fd; }
	int available() { pollfd p = {fd->n, POLLIN, 0}; char c; return fd && poll(&p, 1, 0) > 0 && recv(fd->n, &c, 1, MSG_PEEK) > 0; }
	int read() { unsigned char c; return recv(fd->n, &c, 1, 0) == 1 ? c : -1; }
	bool connected()
	{
		char c;
		if (!fd) return false;
		pollfd p = {fd->n, POLLIN, 0};
		return poll(&p, 1, 0) <= 0 || recv(fd->n, &c, 1, MSG_PEEK) > 0;
	}
	int write(const uint8_t *p, size_t n) { ssize_t k = send(fd->n, p, n > 1000 ? 1000 : n, 0); return k < 0 ? 0 : k; } // 每次只收下一部分
	void print(const char *s) { while (*s) { int k = write((const uint8_t *)s, strlen(s)); if (k <= 0) return; s += k; } }
	void printf(const char *f, ...) { char b[1024]; va_list a; va_start(a, f); vsnprintf(b, sizeof(b), f, a); va_end(a); print(b); }
	void stop() { fd.reset(); }
};

class WiFiServer {
	int fd = -1;
public:
	explicit WiFiServer(int) {}
	void begin()
	{
		sockaddr_in a = {};
		int one = 1;
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		a.sin_port = htons(atoi(getenv("FW_HTTP")));
		fd = socket(AF_INET, SOCK_STREAM, 0);
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (bind(fd, (sockaddr *)&a, sizeof(a)) || listen(fd, 4)) { perror("ERROR bind"); exit(3); }
		fcntl(fd, F_SETFL, O_NONBLOCK);
	}
	void setNoDelay(bool) {}
	void end() { close(fd); fd = -1; }
	WiFiClient available()
	{
		int n = accept(fd, NULL, NULL), one = 1;
		if (n < 0) return WiFiClient();
		fcntl(n, F_SETFL, 0);
		setsockopt(n, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
		return WiFiClient(n);
	}
};

enum { WL_CONNECTED = 3, WIFI_STA, WIFI_AP_STA };
struct IP { const char *s; String toString() { return s; } };
extern "C" bool model_wifi_on(void);
struct {
	int  status() { return model_wifi_on() ? WL_CONNECTED : 0; }
	void mode(int m) { ::printf("WIFI mode %s\n", m == WIFI_STA ? "STA" : "AP+STA"); }
	bool softAP(const char *name, const char *pass, int, int, int) { ::printf("WIFI ap %s %s\n", name, pass); return true; }
	void softAPdisconnect(bool) { ::printf("WIFI ap off\n"); }
	IP   softAPIP() { return {"192.168.4.1"}; }
	IP   localIP() { return {"192.168.1.23"}; }
} static WiFi;
