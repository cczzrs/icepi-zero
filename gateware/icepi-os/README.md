# icepi-os

Icepi Zero v1.3 的小系统：2.4 寸 320×240 ST7789 屏（4 线 SPI）+ EC11 旋钮 + K0 按键。
LiteX SoC（VexRiscv，50 MHz，32 MB SDRAM），C 固件，界面支持 14 种语言，默认简体中文。

<img src="../../gallery/icepi-os-ui.png" width="560" alt="icepi-os 界面截图">

旋钮转动 = 移动，按下 = 确定，K0 = 返回。

| 应用 | 功能 |
|---|---|
| 系统设置 | 语言、亮度、旋转 180°、反色、旋钮反向、恢复默认、关于；存 Flash |
| 文件管理 | 浏览 microSD 卡（FAT32）、看属性、看 UTF-8 文本（前 64 KB）、删除文件、运行 `.bit` |
| 硬件资源 | 主频、内存、SD 卡容量、FPGA 资源、运行时间、旋钮状态、LED 测试 |
| 自定义程序 | 列出 SD 卡 `/bit/` 里的 `.bit`，选中后写入 Flash 程序区并重启进入 |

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
- `make put FILES="a.bit 说明.txt"`：经 USB 把文件写进板上的 SD 卡，不用拔卡。板子要正在运行 icepi-os。
  `.bit` 放到 `/bit/`，其他放到根目录；同名但内容不同时拒绝，加 `FORCE=1` 覆盖。指定目录用 `tools/put.py --to 目录`。
  每帧和整个文件都有 CRC，先写 `.part` 临时文件，读回校验通过才改名；100 KB 约 3 秒
- `make test`：模块仿真、固件在电脑端运行、USB 传文件、整机仿真；截图在 `build/host`、`build/sim/run`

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
固件只能擦写程序区和设置区。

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
控件见 `ui.h`，画图见 `gfx.h`，读写 SD 卡见 `fs.h`。

## 许可

`firmware/font.bin` 和 `small.bin` 由 GNU Unifont 18.0.02 和 Noto Sans（含 CJK、Devanagari、Arabic）生成（都是 SIL OFL 1.1），
方法见 `tools/mkfont.py`。
