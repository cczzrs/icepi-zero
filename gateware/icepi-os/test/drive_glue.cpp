// 让 esp32_model.c（C）能调用真实的 esp32/src/drive.cpp
#include "../esp32/src/drive.h"
#include <esp_http_client.h>

extern "C" {
esp_err_t esp_crt_bundle_attach(void *) { return ESP_OK; }

/* 执行一条命令，word 是它的各个词，十六进制的已还原。*say：应答。返回值同 drive.h；不是这类命令返回 "?" */
const char *glue_drive(char word[4][1400], char *say, int size)
{
	std::string cmd = word[0];
	drive_reply r;
	const char *e;

	*say = 0;
	if (cmd == "auth")
		return drive_auth(word[1], word[2], word[3]);
	if (cmd == "upload")
		return drive_upload(word[1], word[2], strtoul(word[3], nullptr, 10));
	if (cmd == "session")
		return drive_session(word[1], word[2]);
	if (cmd == "chunk")
		return drive_chunk(strtoul(word[1], nullptr, 10), strtoul(word[2], nullptr, 10), word[3]);
	if (cmd == "cancel")
		return drive_drop(), nullptr;
	if (cmd != "finish")
		return "?";
	e = drive_finish(r);
	if (!e && r.done)
		snprintf(say, size, "@file %s %s", r.size.c_str(), r.md5.c_str());
	else if (!e)
		snprintf(say, size, "@at %u", r.next);
	return e;
}
void glue_drive_send(const uint8_t *p, int n)
{
	memcpy(drive_buffer(), p, n);
	drive_push(n);
}
const char *glue_drive_flush(void) { return drive_flush(); }
}
