// 电脑端代替 ESP-IDF 的 HTTP 客户端，只有 drive.cpp 用到的部分：不管网址是什么，都用明文连到本机的 FW_GOOGLE 端口
#pragma once
#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

typedef int esp_err_t;
enum { ESP_OK, ESP_FAIL = -1 };
enum esp_http_client_method_t { HTTP_METHOD_POST, HTTP_METHOD_PUT };
enum { HTTP_EVENT_ON_CONNECTED, HTTP_EVENT_ON_HEADER };
struct esp_http_client_event_t { int event_id; char *header_key, *header_value; };
struct esp_http_client_config_t {
	const char              *url;
	esp_http_client_method_t method;
	esp_err_t (*crt_bundle_attach)(void *);
	int timeout_ms, buffer_size, buffer_size_tx;
	esp_err_t (*event_handler)(esp_http_client_event_t *);
};
struct Http { esp_http_client_config_t c; std::string url; std::map<std::string, std::string> headers; int fd = -1, status = 0; int64_t left = 0; FILE *in = nullptr; };
typedef Http *esp_http_client_handle_t;

inline Http *esp_http_client_init(const esp_http_client_config_t *c)
{
	if (!c->crt_bundle_attach || strncmp(c->url, "https://", 8)) { printf("ERROR 没有核对证书\n"); exit(1); }
	Http *h = new Http;
	h->c    = *c;
	h->url  = c->url;
	return h;
}
inline esp_err_t esp_http_client_set_header(Http *h, const char *key, const char *value)
{
	h->headers[key] = value;
	return ESP_OK;
}
inline esp_err_t esp_http_client_delete_header(Http *h, const char *key) { return h->headers.erase(key), ESP_OK; }
inline esp_err_t esp_http_client_set_method(Http *h, esp_http_client_method_t m) { return h->c.method = m, ESP_OK; }
inline esp_err_t esp_http_client_set_url(Http *h, const char *url) { return h->url = url, ESP_OK; }
inline int esp_http_client_write(Http *h, const char *p, int n) { return send(h->fd, p, n, 0); }
inline esp_err_t esp_http_client_open(Http *h, int size)
{
	sockaddr_in a   = {};
	int         one = 1;
	size_t      at  = h->url.find('/', 8);
	a.sin_family      = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port        = htons(atoi(getenv("FW_GOOGLE")));
	if (h->fd < 0) { /* 已连上的接着用 */
	h->fd             = socket(AF_INET, SOCK_STREAM, 0);
	setsockopt(h->fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
	if (connect(h->fd, (sockaddr *)&a, sizeof(a)))
		return ESP_FAIL;
	h->in         = fdopen(dup(h->fd), "rb");
	}
	std::string s = std::string(h->c.method == HTTP_METHOD_PUT ? "PUT " : "POST ") + h->url.substr(at) + " HTTP/1.1\r\nHost: " +
	                h->url.substr(8, at - 8) + "\r\nContent-Length: " + std::to_string(size) + "\r\n";
	for (auto &x : h->headers)
		s += x.first + ": " + x.second + "\r\n";
	s += "\r\n";
	return esp_http_client_write(h, s.c_str(), s.size()) == (int)s.size() ? ESP_OK : ESP_FAIL;
}
inline int64_t esp_http_client_fetch_headers(Http *h)
{
	char    line[4096];
	int64_t length = 0;
	if (!fgets(line, sizeof(line), h->in))
		return -1;
	sscanf(line, "HTTP/1.%*d %d", &h->status);
	while (fgets(line, sizeof(line), h->in) && *line != '\r') {
		char *value = strstr(line, ": ");
		line[strcspn(line, "\r\n")] = 0;
		*value = 0;
		esp_http_client_event_t e = {HTTP_EVENT_ON_HEADER, line, value + 2};
		h->c.event_handler(&e);
		if (!strcasecmp(line, "Content-Length")) length = atoll(value + 2);
	}
	return h->left = length;
}
inline int  esp_http_client_get_status_code(Http *h) { return h->status; }
inline int  esp_http_client_read(Http *h, char *p, int n) { n = fread(p, 1, n < h->left ? n : h->left, h->in); h->left -= n; return n; }
inline void esp_http_client_cleanup(Http *h)
{
	if (h->in) fclose(h->in);
	if (h->fd >= 0) close(h->fd);
	delete h;
}
