"""MD5（RFC 1321）：自己从内存里取数据算，不占处理器。只算整块（64 字节），开头和末尾由固件处理。"""

from math import floor, sin

from migen import *

from litex.gen import *
from litex.soc.interconnect import wishbone
from litex.soc.interconnect.csr import *

K = [floor(abs(sin(i + 1))*2**32) for i in range(64)]
R = [7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21]


class MD5(LiteXModule):
    """每块先读 16 个字，再做 64 步，每步 4 拍，约 400 拍：50 MHz 时每秒约 8 MB。"""
    def __init__(self):
        self.bus = bus = wishbone.Interface(data_width=32, adr_width=30, addressing="word", mode="r")

        self.state = [CSRStorage(32, name=f"state{i}", write_from_dev=True, description="中间结果，开始前写入，算完读出") for i in range(4)]
        for i, r in enumerate(self.state):  # 列表里的寄存器不会自动接到总线上
            setattr(self, f"state{i}", r)
        self.base   = CSRStorage(32, description="起始地址（4 字节对齐）")
        self.blocks = CSRStorage(32, description="块数；写入即开始")
        self.busy   = CSRStatus(description="正在算")

        # # #

        mem, rom = Memory(32, 16), Memory(32, 64, init=K)
        self.specials += mem, rom
        mw, mr, kr = mem.get_port(write_capable=True), mem.get_port(async_read=True), rom.get_port(async_read=True)
        self.specials += mw, mr, kr

        a, b, c, d = s = [Signal(32) for _ in range(4)]
        adr, left, i, phase = Signal(30), Signal(32), Signal(6), Signal(2)
        f, g, x, y, t, turned = Signal(32), Signal(4), Signal(32), Signal(32), Signal(32), Signal(32)
        self.comb += [
            Case(i[4:], {
                0: [f.eq((b & c) | (~b & d)), g.eq(i[:4])],
                1: [f.eq((d & b) | (~d & c)), g.eq(5*i[:4] + 1)],
                2: [f.eq(b ^ c ^ d),          g.eq(3*i[:4] + 5)],
                3: [f.eq(c ^ (b | ~d)),       g.eq(7*i[:4])],
            }),
            mr.adr.eq(g), kr.adr.eq(i),
            bus.adr.eq(adr), bus.sel.eq(0b1111),
            mw.adr.eq(i[:4]), mw.dat_w.eq(bus.dat_r), mw.we.eq(bus.stb & bus.ack),
        ]

        self.fsm = fsm = FSM(reset_state="IDLE")
        self.comb += self.busy.status.eq(~fsm.ongoing("IDLE"))
        fsm.act("IDLE",
            NextValue(adr, self.base.storage[2:]), NextValue(i, 0),
            NextValue(left, self.blocks.storage),
            If(self.blocks.re & (self.blocks.storage != 0), NextState("LOAD"))
        )
        fsm.act("LOAD",
            *[NextValue(v, r.storage) for v, r in zip(s, self.state)],
            NextState("READ")
        )
        fsm.act("READ",
            bus.stb.eq(1), bus.cyc.eq(1),
            If(bus.ack,
                NextValue(adr, adr + 1),
                NextValue(i, i + 1),
                If(i == 15, NextValue(i, 0), NextValue(phase, 0), NextState("STEP"))
            )
        )
        fsm.act("STEP",
            NextValue(phase, phase + 1),
            Case(phase, {
                0: [NextValue(x, a + f), NextValue(y, kr.dat_r), NextValue(t, mr.dat_r)],
                1: [NextValue(y, y + t)],
                2: [NextValue(t, x + y)],
                3: [
                    NextValue(a, d), NextValue(d, c), NextValue(c, b), NextValue(b, b + turned),
                    NextValue(i, i + 1),
                    If(i == 63, NextState("ADD"))
                ],
            })
        )
        self.comb += Case(Cat(i[:2], i[4:]), {k: turned.eq(Cat(t[32 - r:], t[:32 - r])) for k, r in enumerate(R)})
        fsm.act("ADD",
            *[stmt for v, r in zip(s, self.state) for stmt in (r.dat_w.eq(r.storage + v), r.we.eq(1))],
            NextValue(left, left - 1),
            If(left == 1, NextState("IDLE")).Else(NextState("NEXT"))
        )
        fsm.act("NEXT", NextState("LOAD"))
