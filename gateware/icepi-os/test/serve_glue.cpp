// 让 esp32_model.c（C）能调用真实的 esp32/src/serve.cpp
#include "../esp32/src/serve.h"

extern "C" {
const char *glue_start(const char *kind, const char *name, const char *pass, char ip[16])
{
	String      s;
	const char *e = serve_start(kind, name, pass, s);
	snprintf(ip, 16, "%s", s.c_str());
	return e;
}
void glue_stop(void) { serve_stop(); }
void glue_poll(void) { serve_poll(); }
bool glue_client(void) { return serve_client(); }
bool glue_send(const uint8_t *p, int n) { return serve_send(p, n); }
void glue_done(void) { serve_done(); }
}
