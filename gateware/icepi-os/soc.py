#!/usr/bin/env python3
"""icepi-os 的 SoC：LiteX Icepi Zero 基础 SoC + Flash + SD 卡 + 屏 + 旋钮 + USB 主机 + 重载引脚 + rom-250 和监控板。"""

import os

from migen import *

from litex.build.generic_platform import *
from litex.build.io import DDROutput
from litex.soc.cores.clock import ECP5PLL
from litex.soc.cores.gpio import GPIOOut
from litex.soc.cores.pwm import PWM
from litex.soc.integration.builder import Builder
from litex.soc.integration.soc import *

from litespi.modules import W25Q128JV
from litespi.opcodes import SpiNorFlashOpCodes as Codes

from litex_boards.platforms import icepi_zero
from litex_boards.targets.icepi_zero import BaseSoC

from encoder import Encoder
from lcd import LCD
from md5 import MD5
from rom250 import ROM250
from usbhost import USBHost

# Flash 分区；firmware/hal.h 有同样的数值，不一致时固件编译报错
FLASH_FIRMWARE = 0x200000
FLASH_APP      = 0x400000
FLASH_APP_SIZE = 0x200000
FLASH_SETTINGS = 0xFF0000

# SDRAM 末尾 128 KB 是栈，前面 1 MB 对齐处留 8 MB 给监控板写文字
RING_SIZE = 0x800000
RING_BASE = 0x40000000 + 0x2000000 - 0x100000 - RING_SIZE

# 注释里是 40 脚排针号
_io = [
    ("lcd", 0,
        Subsignal("scl", Pins("E4")),  # 35
        Subsignal("sda", Pins("E3")),  # 33
        Subsignal("res", Pins("F3")),  # 31
        Subsignal("dc",  Pins("E1")),  # 29
        Subsignal("cs",  Pins("G3")),  # 27
        IOStandard("LVCMOS33"),
    ),
    ("lcd_blk", 0, Pins("P3"), IOStandard("LVCMOS33")),  # 13
    ("encoder", 0,
        Subsignal("a",    Pins("G2")),  # 23
        Subsignal("b",    Pins("J1")),  # 21
        Subsignal("push", Pins("L2")),  # 19
        Subsignal("k0",   Pins("D4")),  # 37
        IOStandard("LVCMOS33"), Misc("PULLMODE=UP"),
    ),
    # 监控板的两线输出。10 夹在中间，固定低电平，隔开时钟和数据
    ("romout", 0,
        Subsignal("clk", Pins("P1")),  # 8
        Subsignal("gnd", Pins("N1")),  # 10
        Subsignal("d",   Pins("N4")),  # 12
        IOStandard("LVCMOS33"), Misc("DRIVE=8"), Misc("SLEWRATE=SLOW"),
    ),
    # 38，飞线经串联电阻接 PROGRAMN
    ("programn", 0, Pins("F1"), IOStandard("LVCMOS33"), Misc("PULLMODE=UP")),
]


def add_peripherals(soc):
    """系统需要的全部外设；test/sim_soc.py 也用它。"""
    soc.timer0.add_uptime()

    # 1 线模式：不依赖 Flash 的 QE 位
    soc.add_spi_flash(mode="1x", module=W25Q128JV(Codes.READ_1_1_1))
    soc.add_spi_sdcard()

    soc.lcd = LCD(soc.platform.request("lcd"))
    soc.bus.add_master(name="lcd", master=soc.lcd.bus)
    soc.blk = PWM(soc.platform.request("lcd_blk"), default_period=int(soc.sys_clk_freq/1000))
    soc.encoder  = Encoder(soc.platform.request("encoder"), soc.sys_clk_freq)
    # 平时主动输出高电平：只靠上拉时，刷屏的干扰会经飞线误触发重启（2026-12-27 实测）
    soc.programn = GPIOOut(soc.platform.request("programn"), reset=1)

    soc.usbhost = USBHost()
    soc.bus.add_master(name="usbsend", master=soc.usbhost.sender.bus)
    for i in range(2):
        soc.usbhost.connect(i, soc.platform.request("usb", i))

    soc.md5 = MD5()
    soc.bus.add_master(name="md5", master=soc.md5.bus)

    flash = soc.bus.regions["spiflash"].origin
    soc.add_constant("FLASH_BOOT_ADDRESS", flash + FLASH_FIRMWARE)
    soc.add_constant("FLASH_APP",          FLASH_APP)
    soc.add_constant("FLASH_APP_SIZE",     FLASH_APP_SIZE)
    soc.add_constant("FLASH_SETTINGS",     FLASH_SETTINGS)


def add_rom250(soc, ring, ring_size):
    """监控板写内存的总线口，和固件要用的常数；test/sim_soc.py 也用它。"""
    soc.bus.add_master(name="rom250", master=soc.rom250.bus)
    soc.add_constant("ROM_RING_BASE", ring)
    soc.add_constant("ROM_RING_SIZE", ring_size)


class OSSoC(BaseSoC):
    def __init__(self, **kwargs):
        BaseSoC.__init__(self, **kwargs)
        self.platform.add_extension(_io)
        self.cd_usb  = ClockDomain()
        self.usb_pll = ECP5PLL()
        self.usb_pll.register_clkin(self.crg.pll.clkin, 50e6)
        self.usb_pll.create_clkout(self.cd_usb, 48e6, margin=0)
        # rom-250 的 200 MHz 取自系统 PLL 的空余输出：两个 PLL 都已用上。VCO 是 800 MHz，不影响系统时钟
        self.cd_rom = ClockDomain(reset_less=True)
        self.crg.pll.create_clkout(self.cd_rom, 200e6, margin=0, with_reset=False)
        self.rom250 = ROM250(self.platform, self.sys_clk_freq, ratio=4, ring=RING_BASE, ring_size=RING_SIZE,
                             locked=self.crg.pll.locked)
        add_rom250(self, RING_BASE, RING_SIZE)
        # 时钟和数据都由引脚单元送出，同时到引脚
        pads = self.platform.request("romout")
        self.specials += DDROutput(self.rom250.out.c0, self.rom250.out.c1, pads.clk)
        self.specials += DDROutput(self.rom250.out.d, self.rom250.out.d, pads.d)
        self.comb += pads.gnd.eq(0)
        add_peripherals(self)


def main():
    from litex.build.parser import LiteXArgumentParser
    parser = LiteXArgumentParser(platform=icepi_zero.Platform, description="icepi-os SoC")
    # bootaddr：比特流内的"下次启动地址"，拉低 PROGRAMN 后从程序区启动
    # 动态波特率：BIOS 用 115200（再快会丢字节），固件启动后切到 1 Mbaud
    # yosys_nowidelut：时序余量更大（实测约 48 → 56 MHz）；timingstrict：不达标就构建失败
    # libc_mode：固件要用 snprintf 等，默认的精简版 C 库没有
    parser.set_defaults(ecppack_bootaddr=hex(FLASH_APP), ecppack_compress=True,
                        libc_mode="full", uart_with_dynamic_baudrate=True,
                        yosys_nowidelut=True, nextpnr_timingstrict=True,
                        output_dir=os.path.join(os.path.dirname(os.path.abspath(__file__)), "build"))
    args = parser.parse_args()

    soc     = OSSoC(**parser.soc_argdict)
    builder = Builder(soc, **parser.builder_argdict)
    if args.build:
        builder.build(**parser.toolchain_argdict)


if __name__ == "__main__":
    main()
