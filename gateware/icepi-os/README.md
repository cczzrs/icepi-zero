# ICEPi OS

Icepi Zero v1.3 的小系统：2.4 寸 320×240 ST7789 屏（4 线 SPI）+ EC11 旋钮 + K0 按键。
LiteX SoC（VexRiscv，50 MHz，32 MB SDRAM），C 固件，界面支持 14 种语言，默认简体中文。

<img src="../../gallery/icepi-os-ui.png" width="560" alt="ICEPi OS 界面截图">

旋钮转动 = 移动，按下 = 确定，K0 = 返回。

| 应用 | 功能 |
|---|---|
| 系统设置 | 语言、亮度、旋转 180°、反色、旋钮反向、时区、恢复默认、关于；存 Flash |
| 文件管理 | 依次选地址（Icepi Zero、ESP32-S3、USB 盘、局域网主机）、存储位置、内容，列出名称、大小、最后更新日期，见下面的“文件管理” |
| 硬件资源 | 设备列表，选中看详情：Icepi Zero（主频、内存、SD 卡、FPGA 资源、LED 测试）、显示屏和旋钮、ESP32-S3（烧录、Wi-Fi、引脚、串口）；USB 口上接了别的设备会自动多一行 |
| 自定义程序 | 列出 SD 卡 `/bit/` 里的 `.bit`，选中后写入 Flash 程序区并重启进入；“系统镜像”：从 GitHub 下载最新发布版，更新 Icepi Zero 和 ESP32-S3 |

菜单运行时，电脑可以经 USB 把文件直接写进板上的 SD 卡，见下面的 `make put`。

## 接线（断电操作，VCC 只接 3.3V）

| 屏 | 排针 | FPGA | | 屏 | 排针 | FPGA |
|---|---|---|---|---|---|---|
| VCC | 17 | 3.3V | | CS | 27 | G3 |
| SCL | 35 | E4 | | BLK | 13 | P3 |
| SDA | 33 | E3 | | A | 23 | G2 |
| RES | 31 | F3 | | B | 21 | J1 |
| DC | 29 | E1 | | PUSH | 19 | L2 |
| GND | 39 | GND | | K0 | 37 | D4 |

<img src="../../gallery/icepi-os-back.jpg" width="640" alt="背面接线">

屏板可以直接插在排针奇数侧：GND 对 39，K0 对 17。SCL、SDA、RES、DC、CS、A、B、PUSH、GND 这 9 根正好对上；
VCC、BLK、K0 分别落在 37、25（GND）、17（3.3V），不能直接用，要各飞一根线（图中红、白、黄）：

- VCC 和 BLK 的针不能插进 37、25，分别用线接到 17、13。
- K0 从按键的焊点引线到 37。屏板的 K0 针此时插在 17 上，带 3.3V，要断开它和按键之间的走线，否则按下会短路。

**切换比特流需要飞线。** v1.3 的 FPGA 没有连到自己的 PROGRAMN 引脚。在板背面照 v1.4 的电路补上：

- R48 的 2 号焊盘 → 470 Ω（100～680 Ω 都行）→ 排针 38（F1）。电阻紧挨 R48，飞线要短，远离屏的 SCL、SDA。
- 在 R48（15k）上并一个 4.7k。别的比特流会给空闲引脚加弱下拉，15k 上拉可能压不住。

实测可用的另一种接法，R48 上只需焊一根线：两个电阻都放在排针一侧，330 Ω 接到 38，
4.7k 从 38 接到排针 1（3.3V）。

PROGRAMN 对干扰很敏感。本系统运行时，38 脚一直主动输出高电平，只在切换时拉低；
实测只靠上拉时，刷屏几十次就会误重启。

不焊飞线，其他功能不受影响。

## 文件管理

| 第一级：地址 | 第二级：存储位置 | 第三级：内容 |
|---|---|---|
| Icepi Zero | Flash、SDRAM | 各分区、内存里的各部分，只能看 |
| | TF Card（microSD 卡，FAT32 或 exFAT） | 目录和文件：看图像、看文本、看属性、删除、运行 `.bit`、把 `.bin` 烧录到 ESP32-S3 |
| ESP32-S3 | Flash | 分区表里的各分区，只能看 |
| USB 盘（移动硬盘、U 盘），显示产品名称和容量，插上才有 | 没有这一级，直接列内容 | 目录和文件：看图像、看文本、看属性；不能改动 |
| 局域网主机，名字在前、IP 在后 | 共享名 | 目录和文件：看图像、看文本、看属性；不能改动 |

ESP32-S3 和局域网主机要接着 ESP32-S3，它的配套程序要 4 版以上（1.2.0 起的发布版）。

- **局域网主机**自动出现，不用输入地址：主机要开着文件共享（SMB），并在网上广播自己（mDNS；Linux 上是 Samba 加 Avahi）。
  刚进来时要等几秒。只能打开不用密码的共享。
- 每行右边是大小和更新日期（年-月-日），按下看属性，里面有完整路径和时分。没有记录的显示“-”。Flash 分区的大小是整个分区的大小。
- **USB 盘**接在标 1 或 2 的 USB-C 口，两个口都行；插上约一秒后自动出现。速度是全速 12 Mb/s，实测约 0.5 MB/s。
  只读：固件里没有写盘的命令。只打开第一个 FAT32 或 exFAT 分区，认 MBR 和 GPT 分区表，2 TB 以内；NTFS、APFS、ext4 打不开。
  盘由板子供电，电流来自接电脑的那个口；耗电大的机械硬盘可能带不动。
- **图像**支持 PNG 和 JPEG，按内容认格式，不看扩展名。缩小到放得下整屏，不放大；边读边显示，按 K0 可以中途退出。
  - PNG：各种颜色类型、位深和隔行都行，最宽 16384 点；透明部分是黑底。
  - JPEG（`.jpg`、`.jpeg`）：基线式和渐进式，灰度和彩色，按 EXIF 里的拍摄方向转正；不支持 CMYK。
    渐进式的大图要先读完才显示；内存放不下时只用低精度部分，画面会小一些。
  - 从 TF 卡打开的实测时间：

    | 图像 | 时间 |
    |---|---|
    | PNG，1280×800 灰度，640 KB | 约 5 秒 |
    | PNG，1563×1073 彩色，1.3 MB | 约 9 秒 |
    | PNG，2754×2046 带透明度，4.6 MB | 约 30 秒 |
    | JPEG，1280×960，230 KB | 约 3 秒 |
    | JPEG，4000×3000（1200 万像素），1.8 MB | 约 10 秒 |
    | JPEG 渐进式，1920×1440，540 KB | 约 10 秒 |

    从网络打开更慢，主要看 Wi-Fi 快慢；上面的灰度 PNG 约 10 秒。
    从 USB 盘打开：JPEG 5 MB 约 24 秒；上面 2754×2046 的 PNG 约 31 秒。大幅的彩色 PNG 最慢，时间主要花在解压上。
- **文本**按 UTF-8 显示前 64 KB，不限扩展名；`.md` 显示原文，不排版。
- 隐藏的和以 . 开头的不列；一个目录最多列 512 项。

板上没有时钟。时间来自 ESP32-S3（联网后向 `pool.ntp.org`、`ntp.aliyun.com` 对时），或者 `make put` 时来自电脑，断电就没了；
不知道时间时写的文件，日期显示“-”。Flash 分区的更新时间由系统在写入时记下，用 `make install` 写入的没有记录。
**先在“系统设置”里设好时区**，默认是 UTC+0:00；夏令时要自己改。SD 卡上的日期是写入时的当地时间，改时区后不变。

## ESP32-S3

用数据线把 ESP32-S3 自带的 USB 口（不是经 CH340 等芯片的串口）接到本板标 1 或 2 的 USB-C 口，两个口都行。
菜单在“硬件资源”里的 ESP32-S3：

| 项目 | 功能 | 要配套程序 |
|---|---|---|
| 配套程序 | 显示有没有、第几版 | |
| Wi-Fi | 扫描、用旋钮输密码、连接，显示 IP 和信号；断开并忘记密码 | 是 |
| 引脚控制 | 31 个引脚逐个设为输入、输入（上拉）、输出 0、输出 1，并显示电平 | 是 |
| 串口终端 | 显示它的 USB 串口输出，也能发一行文字 | |
| 通信测试 | 发 256 KB 再收回，逐字节核对，给出速度 | 是 |
| 烧录程序 | 列出 SD 卡 `/esp32/` 里的 `.bin`，写入并用 MD5 校验 | |
| 备份程序 | 把整片 Flash 存到 `/esp32/backup-N.bin` 并校验；要恢复就用“烧录程序”选它 | |
| 重启 ESP32-S3 | 复位 | |

烧录和备份用的是芯片自带的下载程序，它里面原来是什么程序都行，不用按 BOOT 键。
实测（XIAO ESP32S3）：烧录 730 KB 约 18 秒，备份 8 MB 约 2 分半，通信测试每个方向 156 KB/s。
`.bin` 里有分区表的（合并过的整片文件、备份）从 0 写起，只有应用的写到 0x10000。

配套程序的源码在 `esp32/`。先 `make agent`（需要 PlatformIO），再 `make put FILES=build/icepi-agent.bin`，
然后在“烧录程序”里选它。**它会覆盖 ESP32-S3 现有的程序，要保留就先备份。**
列网络共享的代码是 `esp32/src/smb.cpp`，只做匿名登录、列目录和读文件，不写任何东西。
Wi-Fi 的名称和密码存在 ESP32-S3 里，上电自动重连；备份文件里也会带着它们。

引脚控制不开放 19、20（USB）和 26～37（Flash、PSRAM）。没设置过的引脚保持原样，重启后全部恢复原样。

FPGA 里的 USB 主机（`usbhost.py`）只做全速 12 Mb/s 的收发，协议在 `firmware/usbhost.c`，通信只支持 ESP32-S3 的 `303a:1001` 和 USB 盘（Bulk-Only 传输）。
别的设备只显示产品名、厂商、VID:PID 和速度，不能使用；低速设备（一些键盘、鼠标）只能看出接了东西。
排针上接的东西没有统一的识别办法，不会自动出现。
三个 USB-C 口的 5V 是连通的，不要让 ESP32-S3 另外再接一路电源。

## 系统镜像（OTA 更新）

“自定义程序”的第一行。镜像放在 SD 卡 `/system/`：

- **从 GitHub 下载最新版**：经 ESP32-S3 的 Wi-Fi 下载[最新发布版](https://github.com/cczzrs/icepi-zero/releases/latest)。
  没连 Wi-Fi 时先让你选网络。只下载卡上没有或内容不同的文件，旧版本留着，可以退回去。
- **选中 `icepi-zero-版本.img`**：更新 ICEPi OS（比特流和固件），约半分钟，写完自动重启进新系统。
- **选中 `esp32-s3-版本.bin`**：更新 ESP32-S3 的配套程序，Wi-Fi 密码保留。

正在运行的版本右边标着“当前版本”。不联网也能更新：在电脑上 `make put FILES=xxx.img`，它会放到 `/system/`。

**更新 ICEPi OS 时不能断电。** 断电会让板子无法启动，要接电脑用 `make install` 重新写入。
没焊飞线的板子写完后不会自动重启，断电再上电即可。

怎样保证文件是对的：
- 下载只走 HTTPS，ESP32-S3 用根证书核对服务器；清单里有每个文件的 SHA-256，写到卡上后重读核对，对了才改成正式文件名。
- 写 Icepi Zero 前核对镜像自带的 SHA-256，写完再对 Flash 算一遍。
- 镜像没有签名：能往这个 GitHub 仓库发布的人，就能决定板子装什么。

发布新版：改 `VERSION`，运行 `make release`，把 `build/release/` 里的三个文件放进一个 GitHub 发布版（不能是草稿或预发布）。
下载地址写在 `firmware/app_system.c` 的 `RELEASE`。
清单开头的 `icepi-os`、镜像文件名和下载地址不要改：已装机的板子靠它们更新。

## 环境

- [OSS CAD Suite](https://github.com/YosysHQ/oss-cad-suite-build/releases)，放在 `~/oss-cad-suite`
- `brew install riscv64-elf-gcc`
- LiteX 2026.08，放在 `~/litex`（其他位置用 `make LITEX=路径`）：

```bash
mkdir -p ~/litex && cd ~/litex && python3 -m venv venv && . venv/bin/activate
curl -fLO https://raw.githubusercontent.com/enjoy-digital/litex/2026.08/litex_setup.py
python litex_setup.py --init --install --config standard --tag 2026.08
pip install meson ninja pyserial
```

## 使用

- `make build`：构建比特流和固件
- `make debug`：载入 SRAM，再经串口载入固件；断电后恢复原样
- `make install`：写入 Flash，上电自动运行。**会覆盖 0 地址现有的比特流**
- `make put FILES="a.bit 说明.txt"`：经 USB 把文件写进板上的 SD 卡，不用拔卡。板子要正在运行 ICEPi OS。
  `.bit` 放到 `/bit/`，`.bin` 放到 `/esp32/`，`.img` 放到 `/system/`，其他放到根目录；同名但内容不同时拒绝，加 `FORCE=1` 覆盖。指定目录用 `tools/put.py --to 目录`。
  每帧和整个文件都有 CRC，先写 `.part` 临时文件，读回校验通过才改名；100 KB 约 3 秒
- `make agent`：编译 ESP32-S3 的配套程序，得到 `build/icepi-agent.bin`
- `make release`：打包发布用的系统镜像，放在 `build/release/`
- `make test`：模块仿真、固件在电脑端运行、USB 传文件、列网络共享、整机仿真；截图在 `build/host`、`build/sim/run`。没装 Pillow 时不存截图，也不测 JPEG

试切换用的小程序在 `examples/`：`alternate`（单双号灯交替）、`breathe`（一起渐亮渐暗）。
进目录运行 `make v1.3 build`，把 `bitstream.bit` 改名后用 `make put` 传到卡上。

## Flash 分区

| 地址 | 内容 |
|---|---|
| 0x000000 | 系统比特流，内含"下次启动地址 = 0x400000" |
| 0x200000 | 固件（长度 + CRC32 + 内容），BIOS 载入 SDRAM |
| 0x400000 | 程序区，2 MB；开头 256 字节留空（0xFF），否则芯片会读坏前导码、退回系统 |
| 0xFF0000 | 设置 |

拉低 PROGRAMN 后芯片从 0x400000 启动；断电再上电从 0 启动，回到本系统，
启动时的约 2 秒流水灯来自 LiteX BIOS。
固件平时只擦写程序区和设置区，只有更新系统时才写前两个区；那时程序区也会换成新系统的比特流，这样重启后直接进新系统。

运行前会检查前导码、芯片 ID（LFE5U-25F）和文件结尾，写入后重读文件与 Flash 比对，有一项不过就不重启。
检查不出比特流是不是为别的板子编译的。比特流如果把排针 38 驱动为低，会反复重启，断电即可返回。

"关于"有两个值：`0-0.cc`（默认）和 `CONG`。设为 `CONG` 时关闭首页的放大镜效果，图标始终最大。

## 多语言

在"系统设置"的第一项"语言 / Language"里选：简体中文、繁體中文、日本語、한국어、English、Español、हिन्दी、العربية、
Português、Français、Русский、Deutsch、Tiếng Việt、Italiano。选错了也能找回来：这一项总带着英文 Language。
译文由 AI 翻译，没有经过母语者校对。

- 源码里直接写简体中文原文 `T("...")`，译文在 `tools/strings.json`。
- 改了译文或加了文字，要用 `tools/mkfont.py` 重新生成 `strings.c`、`font.bin` 和 `small.bin`（底栏小字），用法见文件开头。
  生成时检查有没有漏译、格式符是否一致、字库是否缺字；`make test` 会用每种语言走一遍所有页面，文字被截断就报错。
- 印地文和阿拉伯文的字形随上下文变化，由生成工具在电脑上按词排好形，板子只负责画。
  所以这两种文字的文件名和文本文件内容显示不了，只有界面文字能显示；其他语言都能显示。

## 加应用

写一个 `firmware/app_xxx.c`，在 `apps.h` 声明 `void app_xxx(void);`，在 `main.c` 的 `apps[]` 加一行，
在 `firmware/Makefile` 的 `OBJECTS` 加 `app_xxx.o`。
图标是 `tools/icons/` 里的 SVG 线条图：新图标画好后加进 `tools/mkicons.py` 的 `ICONS` 和 `gfx.h` 的 `ICON_*`，再运行 `mkicons.py`。
控件见 `ui.h`，画图见 `gfx.h`，显示图像见 `image.h`，读写 SD 卡和 USB 盘见 `fs.h`。

## 许可

`firmware/font.bin` 和 `small.bin` 由 GNU Unifont 18.0.02 和 Noto Sans（含 CJK、Devanagari、Arabic）生成（都是 SIL OFL 1.1），
方法见 `tools/mkfont.py`。
