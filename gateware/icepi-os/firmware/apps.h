/* 应用登记表在 main.c。新应用：写一个 void app_xxx(void)，在表里加一行。 */
#ifndef APPS_H
#define APPS_H

void app_settings(void);
void app_files(void);
void app_hardware(void);
void app_programs(void);

/* 把 .bit 写入程序区并重启进入；失败或取消时返回 */
void run_bitstream(const char *path);

#endif
