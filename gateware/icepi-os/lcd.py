"""ST7789 四线 SPI 输出：CPU 发单字节，DMA 从内存发 RGB565 像素。"""

from migen import *

from litex.gen import *
from litex.soc.cores.dma import WishboneDMAReader
from litex.soc.interconnect import wishbone
from litex.soc.interconnect.csr import *


class LCD(LiteXModule):
    """pads: scl, sda, res, dc, cs。SPI 模式 0，高位在前。

    像素在内存中是小端 uint16，每个 32 位字存两个像素，低半字先发。
    SCL = 系统时钟 / 2 / (div + 1)。
    """
    def __init__(self, pads):
        self.bus = bus = wishbone.Interface(data_width=32, adr_width=30, addressing="word", mode="r")

        self.ctrl   = CSRStorage(2, reset=0b10, description="bit0 RES 电平，bit1 CS 电平")
        self.div    = CSRStorage(8, reset=0, description="SCL 分频")
        self.tx     = CSRStorage(9, description="写入即发送：bit7:0 数据，bit8 DC 电平")
        self.base   = CSRStorage(32, description="像素起始地址（4 字节对齐）")
        self.length = CSRStorage(32, description="字节数（4 的倍数）；写入即启动")
        self.busy   = CSRStatus(description="正在发送")

        # # #

        # DMA：length 写入后启动，全部像素移出后自动停止
        # 地址先存一拍再上总线：算地址的加法器和整条总线分在两拍，否则是全系统最慢的路径
        mem = wishbone.Interface(data_width=32, adr_width=30, addressing="word", mode="r")
        self.sync += [
            If(bus.stb,
                bus.stb.eq(~bus.ack)
            ).Else(
                bus.stb.eq(mem.stb & mem.cyc)
            ),
            If(~bus.stb,
                bus.adr.eq(mem.adr)
            )
        ]
        self.comb += [
            bus.cyc.eq(bus.stb),
            bus.sel.eq(0b1111),
            mem.ack.eq(bus.ack),
            mem.dat_r.eq(bus.dat_r),
        ]
        self.dma = dma = WishboneDMAReader(mem, with_byteswap=False)
        dma.add_ctrl()
        run = Signal()
        self.comb += [
            dma.base.eq(self.base.storage),
            dma.length.eq(self.length.storage),
            dma.enable.eq(run),
        ]

        # 移位器
        word  = dma.source.data
        sr    = Signal(32)
        bits  = Signal(max=33)
        phase = Signal()
        tick  = Signal(8)
        scl   = Signal()
        dc    = Signal()
        self.sync += [
            If(bits != 0,
                If(tick != self.div.storage,
                    tick.eq(tick + 1)
                ).Else(
                    tick.eq(0),
                    phase.eq(~phase),
                    scl.eq(~phase),
                    If(phase,  # SCL 下降沿：换下一位
                        sr.eq(sr << 1),
                        bits.eq(bits - 1)
                    )
                )
            ).Elif(self.tx.re,
                sr.eq(self.tx.storage[:8] << 24),
                dc.eq(self.tx.storage[8]),
                bits.eq(8)
            ).Elif(dma.source.valid,
                sr.eq(Cat(word[16:], word[:16])),
                dc.eq(1),
                bits.eq(32)
            ),
            If(self.length.re,
                run.eq(1)
            ).Elif(dma.done & ~dma.source.valid & (bits == 0),
                run.eq(0)
            )
        ]
        self.comb += [
            dma.source.ready.eq((bits == 0) & ~self.tx.re),
            self.busy.status.eq(run | (bits != 0)),
            pads.scl.eq(scl),
            pads.sda.eq(sr[31]),
            pads.dc.eq(dc),
            pads.res.eq(self.ctrl.storage[0]),
            pads.cs.eq(self.ctrl.storage[1]),
        ]
