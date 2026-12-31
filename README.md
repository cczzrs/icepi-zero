# ICEPi OS：Icepi Zero 上的旋钮小系统

给 [Icepi Zero](https://github.com/cheyao/icepi-zero) FPGA 开发板做的一个带屏幕和旋钮的小系统：上电就进菜单（14 种界面语言，默认简体中文），能管理 SD 卡文件、查看硬件状态，还能**从菜单里选一个 FPGA 比特流，写入后自动重启进入**。断电再上电，又回到菜单。

*ICEPi OS, a tiny menu system for the Icepi Zero FPGA board: ST7789 screen, EC11 knob, SD card files, and an on-device bitstream launcher. Docs are in Chinese; the original board README follows below.*

**源码和完整文档：[gateware/icepi-os](gateware/icepi-os/README.md)**

## 成品

<img src="gallery/icepi-os-front.jpg" width="720" alt="ICEPi OS 运行中：中间的屏幕显示主菜单，左边是旋钮和 K0 按键，右边是 Icepi Zero 开发板">

正面。左半部分是 2.4 寸 320×240 的 ST7789 屏，屏板上带一个 EC11 旋钮和一个 K0 按键；右半部分是 Icepi Zero。屏幕上是主菜单，四个应用是系统设置、文件管理、硬件资源、自定义程序，当前选中系统设置：整格白底，图标放大。界面其实只有黑白灰，照片里的蓝紫色和条纹是拍屏幕时产生的。

照片里打开了“屏幕旋转 180°”，所以旋钮在左手边；不打开时画面倒过来，旋钮在右手边。

- 旋钮：转动选择，按下确定。K0：返回。
- 右下角插着 microSD 卡，存放文件和比特流。
- 标着 Flash 的 USB-C 口（右边插着线的那个）接电脑：供电、烧录、往 SD 卡传文件，都用这一根线。

## 界面

<img src="gallery/icepi-os-ui.png" width="640" alt="界面截图：主菜单、语言选择和确认弹窗">

只用黑白灰：黑底，用细线分隔，线条只在靠近交叉处和屏幕边缘时变细、消失。选中的格子或行是同样画法的白底黑字，首页选中的图标还会像放大镜一样放大；把系统设置里的“关于”改成 CONG，就关闭这个效果，图标始终最大。图标是矢量线条图标。上排是主菜单的两种选中状态，下排是语言列表和运行比特流前的确认。

## 功能

| 应用 | 能做什么 |
|---|---|
| 系统设置 | 界面语言（14 种）、亮度、屏幕旋转 180°、反色、旋钮方向、时区、首页图标是否放大，断电不丢 |
| 文件管理 | 先选地址（Icepi Zero、ESP32-S3、USB 移动硬盘、局域网里的共享主机），再选存储位置（Flash、SDRAM、TF Card），列出名称、大小、最后更新日期；能打开 PNG、JPEG 图像和文本（`.txt`、`.md` 等），SD 卡和 USB 盘上的文件还能删除、互相复制 |
| 硬件资源 | 设备列表，选中看详情：Icepi Zero、显示屏和旋钮、ESP32-S3（烧录、备份、Wi-Fi、引脚、串口）；USB 口上接了别的设备自动多一行 |
| 监控板 | 看和菜单同时运行的 rom-250（ASCII 与拼音查表电路，来自 [JK 项目](https://github.com/cczzrs/JK)）的状态、内容和自检；把它的文字送到引脚、内存、TF 卡、USB 盘，或用 Wi-Fi 发给浏览器 |
| 自定义程序 | 列出 SD 卡 `/bit/` 里的比特流，检查、写入、校验后重启进入；“系统镜像”里可以联网下载最新版，更新 Icepi Zero 和 ESP32-S3 |

不用拔卡也能传文件：菜单运行时，电脑上一条命令就把文件经 USB 写进板上的 SD 卡，100 KB 约 3 秒。

```bash
make -C gateware/icepi-os put FILES="my_design.bit"
```

## 接线

<img src="gallery/icepi-os-back.jpg" width="720" alt="背面接线：屏板直接插在排针上，另有红、黄、白三根飞线">

背面。左边蓝色的是屏板，右边绿色的是 Icepi Zero。屏板的 12 根针**直接插在排针的奇数侧（39～17 脚）**，不用转接板。其中 9 根正好对上可用的脚；剩下 3 根落在不能用的脚上，各飞一根线：

| 飞线 | 信号 | 直插时落在 | 改接到 |
|---|---|---|---|
| 红 | VCC | 37（普通 IO，不能供电） | 17（3.3V） |
| 白 | BLK 背光 | 25（GND） | 13 |
| 黄 | K0 按键 | 17（3.3V） | 37 |

绿色板子上、透明胶固定着的细蓝线，是切换比特流用的：v1.3 的 FPGA 没有连到自己的重载引脚 PROGRAMN，这根线把它引到排针 38。不焊这根线，其他功能照常能用。

完整引脚表、飞线的电阻取值和注意事项见[接线说明](gateware/icepi-os/README.md#接线断电操作vcc-只接-33v)。

## 用到的板子

<img src="gallery/icepi-tilted-transparent.png" width="560" alt="Icepi Zero v1.3 开发板正面">

Icepi Zero v1.3，树莓派 Zero 大小的开源 FPGA 开发板，由 [cheyao](https://github.com/cheyao) 设计。小系统用到了板上的这些部件：

| 部件 | 在小系统里的用途 |
|---|---|
| Lattice ECP5 LFE5U-25F（中间最大的方形芯片） | 运行 VexRiscv 处理器（50 MHz）和屏幕、旋钮等外设 |
| Winbond W9825G6KH，32 MB SDRAM（右上长方形芯片） | 固件和屏幕画面 |
| Winbond W25Q128，16 MB Flash（FPGA 左侧） | 存系统、设置和当前选中的比特流 |
| microSD 卡槽（左侧） | 文件和比特流 |
| 标着 Flash 的 USB-C 口和旁边的 FTDI 芯片 | 供电、烧录、传文件 |
| 标着 1、2 的 USB-C 口 | 接 ESP32-S3 和 USB 移动硬盘，直通 FPGA |
| 40 脚排针孔 | 接屏幕、旋钮和按键 |

## 怎么实现的

- **硬件逻辑**：[LiteX](https://github.com/enjoy-digital/litex) 搭的 SoC，自己写了屏幕输出、旋钮解码和 USB 主机三个模块。
- **固件**：C 语言，含界面、SD 卡驱动和 USB 传文件，字库来自 GNU Unifont 和 Noto。
- **切换比特流**：系统自己占 Flash 开头，选中的比特流写到单独的程序区，互不覆盖，切换失败也能断电返回。
- **测试**：118 项，包括在电脑上直接运行固件，以及用真实 SoC 逻辑加屏、SD 卡、Flash 模型的整机仿真。

构建、烧录、加应用的方法都在 [gateware/icepi-os/README.md](gateware/icepi-os/README.md)。

---

以下是原项目 [cheyao/icepi-zero](https://github.com/cheyao/icepi-zero) 的 README，内容未改动。

# Icepi Zero - The portable FPGA development board

![](gallery/icepi-in-hand.png)

| Get your own at: | [**Crowd Supply**](https://www.crowdsupply.com/icy-electronics/icepi-zero) | [**Elecrow**](https://www.elecrow.com/icepi-zero.html) | [**Mouser Electronics**](https://mou.sr/4zL1cLA) |
| ---------------- | ------------------------ | ------------------ | --------- |

If you are a student/educational institute, send me an email at `cyao _at_ duck.com` and I'll give an educational discount of $65!

We also got a [Discord server](https://discord.gg/vzrqfhcvWr)! Feel free to ask any questions here.

## What is the Icepi Zero?

The Icepi Zero is an FPGA development board in the popular Raspberry Pi Zero form factor. It carries a Lattice ECP5 25F, enabling powerful designs while keeping a small portable size. It also has a GPDI mini (General Purpose Display Interface, same as the one on the Pi Zero) port allowing easy digital video output.

![](gallery/icepi-and-rpi.png)

## Why Icepi Zero?

Currently most powerful FPGA boards on the market are expensive and bulky.

I've always wanted a low-cost portable FPGA with video output to make my own CPU, but there isn't any on the market.

The Icepi Zero aims to fix this. Carrying a powerful ECP5 FPGA on a small Raspberry Pi Zero form factor, it is the ultimate portable solution for FPGA development. Additionally packing a GPDI mini port and 3 USB-C ports, it allows interfacing with multiple external I/O devices.

Icepi Zero is for everyone: Students can use it to learn about the internals of modern processors. Gamers can use it to emulate old hardware. Programmers can use it to test their code on multiple architectures.

![](gallery/oberon-on-icepi.jpg)
<sub>Oberon running on Icepi Zero</sub>

Icepi Zero also has an on-board USB to JTAG converter, so no external programmers are needed.

Moreover Icepi Zero is fully open-source, no strings attached. Learn from the design! ([OSHWA cerified FR000026](https://certification.oshwa.org/fr000026.html)).

![](gallery/icepi-front-transparent.png)

## Features

- Raspberry Pi Zero form factor
- Lattice ECP5U FPGA:
    - 24k LUT
    - 112 KiB of RAM
- One MiniGPDI connector (it's HDM- but I don't have the money to buy a license...)
- Three USB-C Ports
- 256Mbit 166MHz SDRAM
- MicroSD card slot
- On-board USB to JTAG and UART converter
- 50MHz external oscillator
- 128 Mbit of flash
- 4 user LEDs
- 2 user buttons

This powerful configuration allows the PCB to be used in numerous ways, including real time video processing, hardware AI acceleration and prototyping of ASICs. 

## Emulation

Over the course of multiple weeks, multiple emulation cores have been ported over, such as the [Oberon](https://github.com/cheyao/oberon), [Apple I](https://github.com/cheyao/apple-one) and the [Acorn Atom](https://github.com/cheyao/acorn_atom)! The Icepi Zero allows you to take cycle accurate replicas of your favourite systems in your pocket.

![](gallery/apple-one-on-icepi.jpg)
<sub>Apple I running on the Icepi</sub>

![](gallery/acorn-on-icepi.jpg)
<sub>Acorn Atom running on the Icepi</sub>

## Learning

It is also supported by icestudio (custom fork: https://github.com/cheyao/icestudio), allowing easy access for beginners.

![](gallery/icestudio-editor-ui.png)

## Usage

Check out the `gateware` folder for example code and compilation instructions!

The demos build for the newest board revision by default. Pin assignments (clock, LEDs, GPIOs) changed between revisions, so if you have an older board, select yours before building:

- `make v1.0` ... `make v1.4` point the demo's `icepi-zero.lpf` at that revision's constraint file
- `make latest` resets it to the default symlink (newest revision)
- a plain `make` uses whatever revision is currently selected (creating the symlink automatically if it doesn't exist yet); `make v1.0 debug` switches and builds in one go

For example, on a v1.0 board you need `make v1.0` in `gateware/blinky` to get the LEDs blinking - with the default (newest revision) constraints the design doesn't even receive a clock, since the oscillator moved from pin M2 to M1 in the v1.3 spin.

If you want to order this board, it uses a 1.2mm/1.6mm PCB with JLC04121H-7628 Stackup. Gerbers are in the `production` folder in the `hardware` directory.

For the PCB, the smallest component size is 0201 for 27 Ohm resistors on the USB-C datalines. But if you want only 0402 components, just delete those 0201 resistors and you will be fine.

NOTE: If you fabbed v1.1 before 01/06, the pins of the USB pullups and LED0 is different - check your gerbers.

![](gallery/icepi-tilted-transparent.png)

[View PCB online](https://kicanvas.org/?github=https%3A%2F%2Fgithub.com%2Fcheyao%2Ficepi-zero%2Ftree%2Fmain%2Fhardware%2Fv1.2)

## Acknowledgments

This project was inspired by the [ulx3s](https://github.com/emard/ulx3s), huge props to the ulx3s team for making such a good board!

## Contact

If there is any questions DM `cyao.` or join the [discord server](https://discord.gg/vzrqfhcvWr)! Feel free to ask any questions here. Mail is also accepted at `cyao _at_ duck.com`. :) 
