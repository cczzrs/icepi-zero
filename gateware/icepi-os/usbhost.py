"""USB 全速（12 Mb/s）主机：两个 USB-C 口共用一套收发，每次做一个传输。协议部分在 firmware/usbhost.c。"""

from migen import *
from migen.genlib.cdc import MultiReg, PulseSynchronizer

from litex.gen import *
from litex.soc.interconnect.csr import *

FRAME   = 48000  # 1 ms 一个心跳包（SOF）
GUARD   = 5000   # 离下一个心跳包不足这么多拍时，等它发完再开始；一次传输最长约 3600 拍
TIMEOUT = 400    # 等应答，100 个位时
GAP     = 12     # 两个包之间空 3 个位时


class Tx(LiteXModule):
    """每位 4 拍。start 后先发同步头，再依次取 data；next 脉冲表示已取走，last 与最后一个字节一起给出。"""
    def __init__(self):
        self.start = Signal()
        self.data  = Signal(8)
        self.last  = Signal()
        self.next  = Signal()
        self.busy  = Signal()
        self.oe    = Signal()
        self.dp    = Signal(reset=1)
        self.dn    = Signal()

        # # #

        phase, sr, n, ones, last, state = Signal(2), Signal(8), Signal(3), Signal(3), Signal(), Signal(3)
        stuff = ones == 6  # 连续 6 个 1 之后插一个 0
        flip  = [self.dp.eq(~self.dp), self.dn.eq(~self.dn)]
        self.sync += [
            self.next.eq(0),
            phase.eq(phase + 1),
            If(~self.busy,
                If(self.start,
                    self.busy.eq(1), self.oe.eq(1), self.dp.eq(1), self.dn.eq(0),
                    sr.eq(0x80), n.eq(0), ones.eq(0), last.eq(0), state.eq(0), phase.eq(0)
                )
            ).Elif(phase == 3,
                Case(state, {
                    0: If(stuff | ~sr[0],
                           *flip, ones.eq(0)
                       ).Else(
                           ones.eq(ones + 1)
                       ),
                    1: If(stuff,
                           *flip, ones.eq(0)
                       ).Else(  # 包尾：两位 SE0，一位 J
                           self.dp.eq(0), self.dn.eq(0), state.eq(2)
                       ),
                    2: state.eq(3),
                    3: [self.dp.eq(1), state.eq(4)],
                    "default": [self.oe.eq(0), self.busy.eq(0)],
                }),
                If((state == 0) & ~stuff,
                    sr.eq(sr >> 1),
                    n.eq(n + 1),
                    If(n == 7,
                        If(last,
                            state.eq(1)
                        ).Else(
                            sr.eq(self.data), last.eq(self.last), self.next.eq(1)
                        )
                    )
                )
            )
        ]


class Rx(LiteXModule):
    """每位采样 4 次，跟随跳变沿对齐。valid 时 data 是一个字节；eop 是包结束。"""
    def __init__(self, dp, dn):
        self.enable = Signal()
        self.valid  = Signal()
        self.data   = Signal(8)
        self.active = Signal()
        self.eop    = Signal()
        self.error  = Signal()  # 插位错误

        # # #

        p, m, last_p = Signal(reset=1), Signal(), Signal(reset=1)
        self.specials += MultiReg(dp, p, "sys", reset=1), MultiReg(dn, m, "sys")
        phase, level, ones, sr, n = Signal(2), Signal(reset=1), Signal(3), Signal(8, reset=0xFF), Signal(3)
        bit  = p == level
        byte = Cat(sr[1:], bit)
        self.sync += [
            self.valid.eq(0),
            self.eop.eq(0),
            last_p.eq(p),
            If(p != last_p, phase.eq(1)).Else(phase.eq(phase + 1)),
            If(~self.enable,
                self.active.eq(0), self.error.eq(0), ones.eq(0), sr.eq(0xFF), level.eq(1)
            ).Elif(phase == 2,
                If(~p & ~m,
                    self.eop.eq(self.active),
                    self.active.eq(0), ones.eq(0), sr.eq(0xFF), level.eq(1)
                ).Else(
                    level.eq(p),
                    If(~bit, ones.eq(0)).Elif(ones != 7, ones.eq(ones + 1)),
                    If(~self.active,
                        sr.eq(byte),
                        # 同步头的后半段。空闲时采样点没对齐，前几位可能多采或少采
                        If((byte[3:] == 0b10000) & ~p,
                            self.active.eq(1), n.eq(0), ones.eq(1)
                        )
                    ).Elif(ones == 6,
                        If(bit, self.error.eq(1))
                    ).Else(
                        sr.eq(byte),
                        n.eq(n + 1),
                        If(n == 7, self.valid.eq(1), self.data.eq(byte))
                    )
                )
            )
        ]


def crc16_byte(crc, data):
    """USB 数据包的 CRC16，低位在前。"""
    for i in range(8):
        crc = Cat(crc[1:], Constant(0, 1)) ^ Mux(crc[0] ^ data[i], 0xA001, 0)
        crc = crc[:16]
    return crc


class USBHost(LiteXModule):
    """ports 个口；用 connect() 接引脚。需要 48 MHz 的 usb 时钟域。

    一次传输：令牌包 →（发数据包）→ 收应答；收到的是数据包且校验正确时回 ACK。
    结果里的内容从 PID 开始，含 CRC16；长度 0 表示没有应答或应答有错。
    """
    def __init__(self, ports=2):
        self.dp = [TSTriple() for _ in range(ports)]
        self.dn = [TSTriple() for _ in range(ports)]

        self.ctrl   = CSRStorage(3, description="bit0 口，bit1 发心跳包，bit2 总线复位")
        self.line   = CSRStatus(2*ports, description="每口两位：D+、D−")
        self.tx     = CSRStorage(32, description="要发的数据包（PID、内容、CRC16），每次写 4 字节，低字节先发")
        self.start  = CSRStorage(32, description="bit7:0 数据包字节数（0 = 不发），bit31:8 令牌包三个字节；写入即开始")
        self.status = CSRStatus(10, description="bit0 忙，bit1 应答有错，bit9:2 应答字节数")
        self.rx     = CSRStatus(32, description="应答内容，每次读 4 字节")

        # # #

        # 不能设为 self 的属性：LiteX 会给它们自动加总线端口
        tx_mem, rx_mem = Memory(32, 32), Memory(32, 32)
        self.specials += tx_mem, rx_mem

        # 系统时钟侧
        busy, wp, rp = Signal(), Signal(5), Signal(5)
        self.go   = go   = PulseSynchronizer("sys", "usb")
        self.done = done = PulseSynchronizer("usb", "sys")
        tw = tx_mem.get_port(write_capable=True)
        rr = rx_mem.get_port(async_read=True)
        self.specials += tw, rr
        error, count = Signal(), Signal(8)
        self.comb += [
            tw.adr.eq(wp), tw.dat_w.eq(self.tx.storage), tw.we.eq(self.tx.re),
            rr.adr.eq(rp), self.rx.status.eq(rr.dat_r),
            go.i.eq(self.start.re),
            self.status.status.eq(Cat(busy, error, count)),
        ]
        self.sync += [
            If(self.tx.re, wp.eq(wp + 1)),
            If(self.rx.we, rp.eq(rp + 1)),
            If(done.o, busy.eq(0)),
            If(self.start.re, busy.eq(1), wp.eq(0), rp.eq(0)),
        ]

        # 引脚
        port, sof, reset = Signal(), Signal(), Signal()
        self.specials += [MultiReg(self.ctrl.storage[i], s, "usb") for i, s in enumerate((port, sof, reset))]
        self.tx_phy = tx = ClockDomainsRenamer("usb")(Tx())
        for i, (dp, dn) in enumerate(zip(self.dp, self.dn)):
            self.comb += [
                dp.o.eq(tx.dp & ~reset),
                dn.o.eq(tx.dn & ~reset),
                dp.oe.eq((port == i) & (tx.oe | reset)),
                dn.oe.eq(dp.oe),
            ]
            self.specials += MultiReg(Cat(dp.i, dn.i), self.line.status[2*i:2*i + 2])
        self.rx_phy = rx = ClockDomainsRenamer("usb")(
            Rx(Array(t.i for t in self.dp)[port], Array(t.i for t in self.dn)[port]))

        # 传输过程
        tr = tx_mem.get_port(async_read=True)
        rw = rx_mem.get_port(write_capable=True, clock_domain="usb")
        self.specials += tr, rw
        token, length = self.start.storage[8:], self.start.storage[:8]  # 传输期间不变
        pending, frame, timer = Signal(), Signal(max=FRAME), Signal(max=TIMEOUT + 1)
        i, crc, seq, word = Signal(8), Signal(16), Signal(2), Signal(32)
        SOF, TOKEN, DATA, ACK = range(4)
        self.comb += [
            tr.adr.eq(i[2:]),
            rw.adr.eq(count[2:]), rw.we.eq(rx.valid & (count < 128)),
            # 每来一个字节就写一次整字，其余字节用已收到的
            rw.dat_w.eq(Cat(*(Mux(count[:2] == k, rx.data, word[8*k:8*k + 8]) for k in range(4)))),
            Case(seq, {
                # 帧号固定为 0：只有等时传输的设备才用它
                SOF:   [tx.data.eq(Array([0xA5, 0x00, 0x10, 0])[i[:2]]), tx.last.eq(i == 2)],
                TOKEN: [tx.data.eq(Array([token[:8], token[8:16], token[16:], 0])[i[:2]]), tx.last.eq(i == 2)],
                DATA:  [tx.data.eq(Array([tr.dat_r[8*k:8*k + 8] for k in range(4)])[i[:2]]), tx.last.eq(i == length - 1)],
                ACK:   [tx.data.eq(0xD2), tx.last.eq(1)],
            }),
        ]
        self.sync.usb += [
            If(frame == FRAME - 1, frame.eq(0)).Else(frame.eq(frame + 1)),
            If(go.o, pending.eq(1)),
            If(rx.valid, word.eq(rw.dat_w)),
        ]
        self.fsm = fsm = ClockDomainsRenamer("usb")(FSM(reset_state="IDLE"))
        send = lambda s: [NextValue(seq, s), NextValue(i, 0), NextState("SEND")]
        fsm.act("IDLE",
            If(sof & (frame == 0),
                *send(SOF)
            ).Elif(pending & (~sof | ((frame != 0) & (frame < FRAME - GUARD))),
                NextValue(pending, 0), NextValue(error, 0), NextValue(count, 0), NextValue(crc, 0xFFFF),
                *send(TOKEN)
            )
        )
        fsm.act("SEND",
            tx.start.eq(1),
            NextState("SENDING")
        )
        fsm.act("SENDING",
            NextValue(timer, 0),
            If(tx.next, NextValue(i, i + 1)),
            If(~tx.busy, NextState("GAP"))
        )
        fsm.act("GAP",
            NextValue(timer, timer + 1),
            If((seq == TOKEN) & (length == 0) | (seq == DATA),
                NextValue(timer, 0),
                NextState("WAIT")
            ).Elif(timer == GAP,
                If(seq == TOKEN,
                    *send(DATA)
                ).Else(
                    done.i.eq(seq == ACK),
                    NextState("IDLE")
                )
            )
        )
        fsm.act("WAIT",
            rx.enable.eq(1),
            NextValue(timer, timer + 1),
            If(rx.active,
                NextState("RECEIVE")
            ).Elif(timer == TIMEOUT,
                done.i.eq(1),
                NextState("IDLE")
            )
        )
        is_data = Signal()
        fsm.act("RECEIVE",
            rx.enable.eq(1),
            NextValue(timer, 0),
            If(rx.valid,
                If(count == 0,
                    NextValue(is_data, rx.data[:2] == 3)
                ).Else(
                    NextValue(crc, crc16_byte(crc, rx.data))
                ),
                If(count != 255, NextValue(count, count + 1))
            ),
            If(rx.eop,
                NextValue(error, rx.error | Mux(is_data, (count > 67) | (crc != 0xB001), count != 1)),
                NextState("TURN")
            )
        )
        fsm.act("TURN",
            NextValue(timer, timer + 1),
            If(timer == GAP,
                If(is_data & ~error,
                    *send(ACK)
                ).Else(
                    done.i.eq(1),
                    NextState("IDLE")
                )
            )
        )

    def connect(self, i, pads):
        self.specials += self.dp[i].get_tristate(pads.d_p), self.dn[i].get_tristate(pads.d_n)
        self.comb += pads.pullup.eq(0)  # 经二极管和 15k 电阻下拉：主机端
