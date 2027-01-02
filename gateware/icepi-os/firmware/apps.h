/* 应用登记表在 main.c。新应用：写一个 void app_xxx(void)，在表里加一行。 */
#ifndef APPS_H
#define APPS_H

#include <stdbool.h>

#define OS_NAME "ICEPi OS" /* 系统的名字；"Icepi Zero" 只指开发板 */

void app_settings(void);
void app_files(void);
void app_hardware(void);
void app_programs(void);
void app_monitor(void);
void app_system(void); /* 从“自定义程序”进入 */

/* 像文件管理一样逐级选录到哪里，按 K0 退出时返回 false，什么都不改。选了 SDRAM 时 dir 为空，
 * 选了 Google Drive 时是 drive.h 里的 DRIVE_ROOT，否则是文件夹的路径，写法见 file.h，大小至少 PATH_MAX_LEN；shown 是给人看的写法，再多 64 字节 */
bool files_pick(char *dir, char *shown);
void shorten(char *s, int width); /* 太长的名称省略中间：同一批文件往往只有末尾的编号不同 */
void edit_text(const char *path, const char *name); /* 编辑文本文件，name 作标题 */

/* 把 .bit 写入程序区并重启进入；失败或取消时返回 */
void run_bitstream(const char *path);

/* 把 ESP32-S3 的 .bin 烧录进去；失败或取消时返回。
 * keep_nvs：保留它存的 Wi-Fi 密码等设置（更新配套程序时用） */
void esp32_burn(const char *path, bool keep_nvs);
bool esp32_ready(void); /* 连接配套程序，不管 Wi-Fi；没有时说明原因 */
bool esp32_online(void); /* 连接配套程序并确认 Wi-Fi 已连上；没连上时先扫描、选网络、输密码 */
void app_esp32(void); /* 从“硬件资源”进入 */

#endif
