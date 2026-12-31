"""rom-250 和它的监控板。CPU 只接监控板：选寄存器、存下快照、读数据、写数据；含义见 rom250/rommon.v。"""

import glob
import os

from migen import *

from litex.gen import *
from litex.soc.interconnect import wishbone
from litex.soc.interconnect.csr import *

DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "rom250")


class ROM250(LiteXModule):
    """rom 时钟域是系统时钟的 ratio 倍；locked：它已稳定。监控板把文字写进内存 ring 起的 ring_size 字节（2 的幂）。

    out：引脚输出，out.c0、out.c1 是时钟的前后半拍，out.d 是数据。
    """
    def __init__(self, platform, sys_clk_freq, ratio, ring, ring_size, locked=1):
        self.addr  = CSRStorage(6,  description="选监控板的寄存器")
        self.data  = CSRStatus(32,  description="所选寄存器的值")
        self.snap  = CSRStorage(1,  description="写入即把主要状态存成同一时刻的快照")
        self.wdata = CSRStorage(32, description="写入即送给监控板里 addr 选中的寄存器")
        self.bus   = bus = wishbone.Interface(data_width=32, adr_width=30, addressing="word", mode="w")
        self.out   = Record([("c0", 1), ("c1", 1), ("d", 1)])

        # # #

        assert ring_size == 1 << log2_int(ring_size) and ring % ring_size % 4 == 0
        for f in sorted(glob.glob(os.path.join(DIR, "*.v"))):
            platform.add_source(f)

        clocks = dict(i_clk=ClockSignal("sys"), i_clk_fast=ClockSignal("rom"), i_locked=locked)
        # 两块电路之间的线。对着 rom-250 的是它的状态、按钮和串行输出
        links  = dict(rst=1, stop=1, hold=1, btn_mode_n=1, btn_speed_n=1, req_v=1, req_i=10, mode=2, speed=2, sdo=1, frame=1,
                      err=1, cause=1, level=11, full_wait=1)
        down   = ("rst", "stop", "hold", "btn_mode_n", "btn_speed_n")  # 监控板 → rom-250，其余相反
        wires  = {n: Signal(w, name="rom_" + n) for n, w in links.items()}

        self.specials += Instance("rom250_core", name="rom250",
            p_RATIO=ratio, p_SEC=int(sys_clk_freq), **clocks,
            **{("i_" if n in down else "o_") + n: s for n, s in wires.items()})
        self.specials += Instance("rommon", name="rommon",
            p_SEC=int(sys_clk_freq), p_MS=int(sys_clk_freq/1000), p_QUIET=int(sys_clk_freq*0.12),
            p_RING=ring, p_LG=log2_int(ring_size), **clocks,
            i_addr=self.addr.storage, o_data=self.data.status, i_snap=self.snap.re,
            i_we=self.wdata.re, i_wdata=self.wdata.storage,
            o_bus_stb=bus.stb, o_bus_adr=bus.adr, o_bus_dat=bus.dat_w, i_bus_ack=bus.ack,
            o_pin_c0=self.out.c0, o_pin_c1=self.out.c1, o_pin_d=self.out.d,
            **{("o_rom_" if n in down else "i_") + n: s for n, s in wires.items()})
        self.comb += bus.cyc.eq(bus.stb), bus.we.eq(1), bus.sel.eq(0b1111)
