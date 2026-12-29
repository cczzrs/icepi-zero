/* 自定义程序 → 系统镜像：经 ESP32-S3 从 GitHub 下载最新发布的镜像到 SD 卡，再写入对应的设备。
 * 文件格式见 tools/mkrelease.py */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "esp32.h"
#include "fs.h"
#include "hal.h"
#include "lang.h"
#include "resources.h"
#include "sha256.h"
#include "ui.h"
#include "usbhost.h"

#define TITLE      T("系统镜像")
#define DIR_SYSTEM "/system"
#define RELEASE    "https://github.com/cczzrs/icepi-zero/releases/latest/download/"
#define CHUNK      65536
#define PART       DIR_SYSTEM "/download.part"
#define PAD        256 /* 程序区开头留空，见 app_programs.c */

static FIL     file;
static uint8_t chunk[CHUNK] __attribute__((aligned(4)));

/* ---------------------------------------------------------------- 下载 */

/* 让 ESP32 停止发送，并丢掉路上的数据 */
static void abort_download(void)
{
	uint32_t t0 = hal_ms();

	usb_write("\n", 1, 200);
	while (hal_ms() - t0 < 500)
		if (agent_byte() >= 0)
			t0 = hal_ms();
}

/* 下载一个文件。out 为 NULL 时放在 chunk 里（要小于 CHUNK）。取消时返回空字符串 */
static const char *download(const char *name, FIL *out, uint32_t *size)
{
	char     line[256];
	uint32_t pos = 0, n = 0, last;
	bool     ok;
	UINT     w;

	snprintf(line, sizeof(line), T("%s（K0 取消）"), name);
	ui_progress(TITLE, line, 0, 1);
	if (!agent_send("get " RELEASE "%s", name))
		return T("ESP32-S3 没有应答。");
	*size = 0;
	/* 只读到第一行应答，后面是文件内容 */
	if (!agent_line(line, sizeof(line), 60000, &ok) || sscanf(line, "size %u", (unsigned *)size) != 1 || !*size ||
	    (!out && *size >= CHUNK))
		return T("下载失败。请检查 Wi-Fi，稍后再试。");
	snprintf(line, sizeof(line), T("%s（K0 取消）"), name);
	for (last = hal_ms(); pos + n < *size;) {
		int c = agent_byte();

		if (c < 0) { /* 暂时没有数据 */
			bool cancelled = ui_event() == EV_BACK;
			if (cancelled || hal_ms() - last > 20000) {
				abort_download();
				return cancelled ? "" : T("下载失败。请检查 Wi-Fi，稍后再试。");
			}
			continue;
		}
		chunk[n++] = c;
		if (n % 1024 == 0)
			last = hal_ms();
		if (out && (n == CHUNK || pos + n == *size)) {
			if (f_write(out, chunk, n, &w) != FR_OK || w != n) {
				abort_download();
				return T("写 SD 卡失败，可能空间不够。");
			}
			pos += n;
			n = 0;
			ui_progress(TITLE, line, pos, *size);
			last = hal_ms();
		}
	}
	return agent_do(5000) ? NULL : T("下载失败。请检查 Wi-Fi，稍后再试。");
}

static bool file_hash(const char *path, uint32_t *size, uint8_t hash[32])
{
	struct sha256 sha;
	UINT          n;
	bool          ok;

	if (f_open(&file, path, FA_READ) != FR_OK)
		return false;
	*size = f_size(&file);
	sha256_init(&sha);
	while ((ok = f_read(&file, chunk, CHUNK, &n) == FR_OK) && n)
		sha256_add(&sha, chunk, n);
	f_close(&file);
	sha256_end(&sha, hash);
	return ok;
}

static bool same_file(const char *path, uint32_t size, const uint8_t hash[32])
{
	uint32_t n;
	uint8_t  h[32];
	return file_hash(path, &n, h) && n == size && !memcmp(h, hash, 32);
}

/* 清单里的一行："文件名 字节数 SHA-256" */
static bool parse(const char *line, char name[48], uint32_t *size, uint8_t hash[32])
{
	char     hex[65];
	unsigned v;

	if (sscanf(line, "%47s %u %64s", name, (unsigned *)size, hex) != 3 || strlen(hex) != 64 ||
	    name[0] == '.' || strpbrk(name, "/\\:"))
		return false;
	for (int i = 0; i < 32; i++) {
		if (sscanf(hex + 2 * i, "%2x", &v) != 1)
			return false;
		hash[i] = v;
	}
	return true;
}

/* 下载清单和卡上没有的文件。成功返回 NULL，version 是最新版本，*count 是新下载的文件数 */
static const char *sync(char version[16], int *count)
{
	static char manifest[1024];
	const char *error, *line;
	uint32_t    size, got;

	*count = 0;
	if ((error = download("manifest.txt", NULL, &size)))
		return error;
	if (size >= sizeof(manifest))
		return T("校验不一致。");
	memcpy(manifest, chunk, size);
	manifest[size] = 0;
	/* 清单格式不随显示的名字改：已发布的版本靠它更新 */
	if (sscanf(manifest, "icepi-os %15s", version) != 1)
		return T("校验不一致。");

	for (line = manifest; (line = strchr(line, '\n')) && *++line;) {
		char    name[48], path[80];
		uint8_t hash[32];

		if (!parse(line, name, &size, hash))
			return T("校验不一致。");
		snprintf(path, sizeof(path), DIR_SYSTEM "/%s", name);
		if (same_file(path, size, hash))
			continue;
		if (f_open(&file, PART, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
			return T("写 SD 卡失败，可能空间不够。");
		error = download(name, &file, &got);
		if (f_close(&file) != FR_OK && !error)
			error = T("写 SD 卡失败，可能空间不够。");
		if (!error && !same_file(PART, size, hash)) /* 从卡上重读，下载和写卡的错误都能查出 */
			error = T("校验不一致。");
		if (!error) {
			f_unlink(path);
			if (f_rename(PART, path) != FR_OK)
				error = T("写 SD 卡失败，可能空间不够。");
		}
		if (error) {
			f_unlink(PART);
			return error;
		}
		++*count;
	}
	return NULL;
}

static void sync_page(void)
{
	char        version[16], text[128];
	const char *error;
	int         count;

	if (!esp32_online())
		return;
	error = sync(version, &count);
	hal_log("[ota] sync: %s, %d new\n", error ? error : version, count);
	if (error && !*error)
		return; /* 用户取消 */
	snprintf(text, sizeof(text), count ? T("已下载 %s 版。\n选中镜像即可更新对应的设备。") : T("已是最新：%s 版。"), version);
	ui_text(TITLE, error ? error : text);
}

/* ---------------------------------------------------------------- 更新 ICEPi OS */

struct image {
	char     magic[8];
	uint32_t bit_len, fw_len;
	char     version[16];
	uint8_t  hash[32]; /* 比特流加固件 */
};

static bool check_image(struct image *im)
{
	struct sha256 sha;
	uint8_t       hash[32];
	uint32_t      size;
	UINT          n;

	ui_message(T("更新 ICEPi OS"), T("正在校验…"));
	size = f_size(&file);
	if (f_read(&file, im, sizeof(*im), &n) != FR_OK || n != sizeof(*im) || memcmp(im->magic, "ICEPIIMG", 8) ||
	    im->bit_len > APP_SIZE - PAD || im->fw_len > SYSTEM_SIZE - FIRMWARE_ADDR ||
	    size != sizeof(*im) + im->bit_len + im->fw_len)
		return false;
	im->version[15] = 0;
	sha256_init(&sha);
	do {
		if (f_read(&file, chunk, CHUNK, &n) != FR_OK)
			return false;
		sha256_add(&sha, chunk, n);
	} while (n);
	sha256_end(&sha, hash);
	return !memcmp(hash, im->hash, 32);
}

/* 把文件里从 pos 起的 len 字节写到 addr，前面留 pad 字节空白。内容没变的块不动 */
static bool write_flash(uint32_t addr, uint32_t pad, uint32_t pos, uint32_t len, uint32_t *done, uint32_t total)
{
	for (uint32_t off = 0; off < pad + len; off += CHUNK) {
		uint32_t skip = off ? 0 : pad, n = pad + len - off < CHUNK ? pad + len - off : CHUNK;
		UINT     got;

		ui_progress(T("更新 ICEPi OS"), T("1/2 写入"), *done, total);
		memset(chunk, 0xFF, skip);
		if (f_lseek(&file, pos + off + skip - pad) != FR_OK || f_read(&file, chunk + skip, n - skip, &got) != FR_OK ||
		    got != n - skip)
			return false;
		if (memcmp(hal_flash(addr + off), chunk, n) &&
		    (!hal_flash_erase(addr + off, n) || !hal_flash_write(addr + off, chunk, n) ||
		     memcmp(hal_flash(addr + off), chunk, n)))
			return false;
		*done += n;
	}
	return true;
}

static bool install(const struct image *im)
{
	uint32_t      bit = sizeof(*im), fw = bit + im->bit_len, done = 0, total = 2 * im->bit_len + PAD + im->fw_len;
	struct sha256 sha;
	uint8_t       hash[32];

	/* 重启时芯片从程序区启动（见 README 的 Flash 分区），所以那里也写一份新的比特流 */
	if (!write_flash(APP_ADDR, PAD, bit, im->bit_len, &done, total) ||
	    !write_flash(FIRMWARE_ADDR, 0, fw, im->fw_len, &done, total) ||
	    !write_flash(SYSTEM_ADDR, 0, bit, im->bit_len, &done, total))
		return false;
	ui_progress(T("更新 ICEPi OS"), T("2/2 校验"), total, total);
	sha256_init(&sha);
	sha256_add(&sha, hal_flash(SYSTEM_ADDR), im->bit_len);
	sha256_add(&sha, hal_flash(FIRMWARE_ADDR), im->fw_len);
	sha256_end(&sha, hash);
	return !memcmp(hash, im->hash, 32);
}

static void update_board(const char *path)
{
	static char  text[PATH_MAX_LEN + 256];
	struct image im;
	bool         ok;

	if (f_open(&file, path, FA_READ) != FR_OK) {
		ui_text(TITLE, T("打不开文件。请检查 SD 卡。"));
		return;
	}
	if (!check_image(&im)) {
		f_close(&file);
		ui_text(TITLE, T("不是 ICEPi OS 的系统镜像，或文件已损坏。"));
		return;
	}
	snprintf(text, sizeof(text), T("把系统从 %s 版换成 %s 版。\n写入时不能断电，否则会无法启动，要用电脑重新写入。"), RES_VERSION, im.version);
	if (!ui_confirm(T("更新 ICEPi OS"), text)) {
		f_close(&file);
		return;
	}
	ok = install(&im);
	f_close(&file);
	hal_log("[ota] board %s -> %s: %s\n", RES_VERSION, im.version, ok ? "ok" : "failed");
	if (!ok) {
		ui_text(T("更新 ICEPi OS"), T("更新没有完成，先不要断电。\n请检查 SD 卡，再更新一次。"));
		return;
	}
	ui_message(T("更新 ICEPi OS"), T("正在重启…"));
	hal_reboot();
	ui_text(T("更新 ICEPi OS"), T("新系统已写好，但没有重启。\n请断电再上电。"));
}

/* ---------------------------------------------------------------- 列表 */

static char esp_version[16];

static void item(int i, char *left, char *right)
{
	char current[2][48];

	if (i == 0) {
		strcpy(left, T("从 GitHub 下载最新版"));
		return;
	}
	i--;
	snprintf(current[0], 48, "icepi-zero-%s.img", RES_VERSION);
	snprintf(current[1], 48, "esp32-s3-%s.bin", esp_version);
	strcpy(left, dir_list[i]->name);
	if (!strcmp(left, current[0]) || !strcmp(left, current[1]))
		strcpy(right, T("当前版本"));
	else
		snprintf(right, UI_RIGHT, "%lu KB", (unsigned long)(dir_list[i]->size / 1024));
}

void app_system(void)
{
	static char   path[PATH_MAX_LEN];
	struct ui_pos pos = {0, 0};

	if (!fs_mount())
		return;
	f_mkdir(DIR_SYSTEM);
	for (;;) {
		bool truncated;
		int  n, i;

		ui_message(TITLE, T("正在连接…"));
		strcpy(esp_version, usb_open() == USB_ESP32S3 && agent_version(300) ? agent_release : "");
		usb_close();
		n = dir_read(DIR_SYSTEM, IMAGES, &truncated);
		if (n < 0)
			return;
		i = ui_list(TITLE, T("按下：选择　K0：返回"), n + 1, item, &pos, 0);
		if (i < 0)
			return;
		if (i == 0) {
			sync_page();
			usb_close();
			continue;
		}
		strcpy(path, DIR_SYSTEM);
		path_join(path, dir_list[i - 1]->name);
		if (has_ext(path, ".img"))
			update_board(path);
		else
			esp32_burn(path, true);
	}
}
