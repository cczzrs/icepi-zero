"""EC11 旋钮和按键：去抖、正交解码。"""

from migen import *
from migen.genlib.cdc import MultiReg

from litex.gen import *
from litex.soc.interconnect.csr import *


class Debouncer(LiteXModule):
    """输入同步后，连续 cycles 拍与输出不同才翻转。"""
    def __init__(self, pin, cycles):
        self.o = o = Signal(reset=1)  # 上拉输入，空闲为 1

        # # #

        i     = Signal(reset=1)
        count = Signal(max=cycles + 1)
        self.specials += MultiReg(pin, i, reset=1)
        self.sync += [
            If(i == o,
                count.eq(0)
            ).Elif(count == cycles - 1,
                o.eq(i),
                count.eq(0)
            ).Else(
                count.eq(count + 1)
            )
        ]


class Encoder(LiteXModule):
    """pads: a, b, push, k0，全部低电平有效。

    count：有符号累计值，每个 A/B 边沿加减 1（EC11 每格通常 4 个边沿）。
    keys ：bit0 = PUSH，bit1 = K0，按下为 1。
    """
    def __init__(self, pads, sys_clk_freq, ab_time=200e-6, key_time=5e-3):
        self.count = CSRStatus(32, description="A/B 边沿累计值（有符号）")
        self.keys  = CSRStatus(2,  description="bit0 PUSH，bit1 K0")

        # # #

        self.a    = a    = Debouncer(pads.a,    int(ab_time*sys_clk_freq))
        self.b    = b    = Debouncer(pads.b,    int(ab_time*sys_clk_freq))
        self.push = push = Debouncer(pads.push, int(key_time*sys_clk_freq))
        self.k0   = k0   = Debouncer(pads.k0,   int(key_time*sys_clk_freq))

        last_a = Signal(reset=1)
        last_b = Signal(reset=1)
        self.sync += [
            last_a.eq(a.o),
            last_b.eq(b.o),
            # 只有一个信号变化才计数；方向 = 新 A 异或旧 B
            If((a.o ^ last_a) ^ (b.o ^ last_b),
                If(a.o ^ last_b,
                    self.count.status.eq(self.count.status + 1)
                ).Else(
                    self.count.status.eq(self.count.status - 1)
                )
            )
        ]
        self.comb += self.keys.status.eq(Cat(~push.o, ~k0.o))
