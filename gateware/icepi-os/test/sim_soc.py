#!/usr/bin/env python3
"""整机仿真：同样的 CPU、外设和固件，内存换成片内 RAM，屏、SD 卡、Flash、旋钮用 sim.cpp 里的模型。

运行：python3 test/sim_soc.py（先运行 make build 和 test_fw.py）
"""

import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
OUT  = os.path.join(ROOT, "build", "sim")
sys.path.insert(0, ROOT)

from migen import *

from litex.build.generic_platform import *
from litex.build.sim import SimPlatform
from litex.gen import *
from litex.soc.cores.led import LedChaser
from litex.soc.integration.builder import Builder
from litex.soc.integration.common import get_mem_data
from litex.soc.integration.soc_core import SoCCore

from rom250 import ROM250
from soc import add_peripherals, add_rom250

_io = [
    ("sys_clk", 0, Pins(1)),
    ("sys_rst", 0, Pins(1)),
    ("lcd", 0, Subsignal("scl", Pins(1)), Subsignal("sda", Pins(1)), Subsignal("res", Pins(1)),
               Subsignal("dc",  Pins(1)), Subsignal("cs",  Pins(1))),
    ("lcd_blk", 0, Pins(1)),
    ("encoder", 0, Subsignal("a", Pins(1)), Subsignal("b", Pins(1)),
                   Subsignal("push", Pins(1)), Subsignal("k0", Pins(1))),
    ("programn", 0, Pins(1)),
    *[("usb", i, Subsignal("d_p", Pins(1)), Subsignal("d_n", Pins(1)), Subsignal("pullup", Pins(2))) for i in range(2)],
    ("spiflash", 0, Subsignal("clk", Pins(1)), Subsignal("cs_n", Pins(1)),
                    Subsignal("mosi", Pins(1)), Subsignal("miso", Pins(1))),
    ("spisdcard", 0, Subsignal("clk", Pins(1)), Subsignal("cs_n", Pins(1)),
                     Subsignal("mosi", Pins(1)), Subsignal("miso", Pins(1))),
    ("user_led", 0, Pins(5)),
    ("romout", 0, Subsignal("c0", Pins(1)), Subsignal("c1", Pins(1)), Subsignal("d", Pins(1))),
]


RAM_SIZE  = 0x800000
RING_SIZE = 0x40000  # 小一些，录制时要转很多圈
RING_BASE = 0x40000000 + RAM_SIZE - 0x100000 - RING_SIZE


class SimSoC(SoCCore):
    def __init__(self, main_ram_init=[]):
        platform = SimPlatform("SIM", _io)
        # 时钟常数取 1 MHz：毫秒级等待缩短 50 倍，其余行为不变
        SoCCore.__init__(self, platform, int(1e6), uart_name="stub",
            integrated_rom_size=0, cpu_reset_address=0x40000000,
            integrated_main_ram_size=RAM_SIZE, integrated_main_ram_init=main_ram_init)
        self.crg = CRG(platform.request("sys_clk"), platform.request("sys_rst"))
        self.cd_usb = ClockDomain()  # 没有接设备，时钟快慢无所谓
        self.comb += self.cd_usb.clk.eq(ClockSignal("sys")), self.cd_usb.rst.eq(ResetSignal("sys"))
        # rom-250 与监控板用同一个时钟；200 MHz 的情形见 test_rommon.py
        self.cd_rom = ClockDomain(reset_less=True)
        self.comb += self.cd_rom.clk.eq(ClockSignal("sys"))
        self.rom250 = ROM250(platform, self.sys_clk_freq, ratio=1, ring=RING_BASE, ring_size=RING_SIZE)
        add_rom250(self, RING_BASE, RING_SIZE)
        self.comb += platform.request("romout").eq(self.rom250.out)  # 引脚单元的双沿输出由 sim.cpp 代替
        self.leds = LedChaser(platform.request("user_led"), self.sys_clk_freq)
        add_peripherals(self)


def main():
    # 1. 生成头文件和库，编译固件
    builder = Builder(SimSoC(), output_dir=OUT, compile_gateware=False, libc_mode="full")
    builder.build()
    builder._prepare_rom_software()
    builder._generate_rom_software(compile_bios=False)
    shutil.copy(os.path.join(ROOT, "build", "build.log"), OUT)
    csr = os.path.join(ROOT, "build", "csr.json")
    subprocess.run(["make", "-s", "-C", os.path.join(ROOT, "firmware"), f"BUILD={OUT}",
                    f"RES_CSR={csr}"], check=True)

    # 2. 固件放进内存，生成 Verilog
    soc = SimSoC(get_mem_data(os.path.join(OUT, "firmware", "firmware.bin"), endianness="little"))
    soc.finalize()
    cwd = os.getcwd()
    os.chdir(OUT)
    soc.platform.get_verilog(soc, name="sim").write("sim.v")

    # 3. 编译、运行
    cpu = [s[0] for s in soc.platform.sources]
    subprocess.run(["verilator", "--cc", "--exe", "--build", "-j", "4", "-O3", "--x-assign", "fast",
                    "--noassert", "-Wno-fatal", "-Wno-lint", "-Wno-style", "-CFLAGS", "-O2",
                    "--top-module", "sim", "--Mdir", "obj", "sim.v", *cpu,
                    os.path.join(HERE, "sim.cpp")], check=True, stdout=subprocess.DEVNULL)
    os.chdir(cwd)


if __name__ == "__main__":
    main()
