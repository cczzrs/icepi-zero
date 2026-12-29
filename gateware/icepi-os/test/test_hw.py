"""lcd.py、encoder.py 和 usbhost.py 的仿真。运行：python test/test_hw.py"""

import os
import random
import sys
import unittest
import unittest.mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

from migen import *

from encoder import Encoder
from lcd import LCD
import usbhost
from usbhost import Rx, Tx, USBHost


class LCDPads:
    def __init__(self):
        for n in ("scl", "sda", "res", "dc", "cs"):
            setattr(self, n, Signal(name=n))


class EncPads:
    def __init__(self):
        for n in ("a", "b", "push", "k0"):
            setattr(self, n, Signal(reset=1, name=n))


def spi_monitor(pads, out, gaps):
    """像 ST7789 一样在 SCL 上升沿采样，输出 (DC, 字节)。"""
    last, sh, n, t, t0 = 0, 0, 0, 0, None
    while True:
        scl = yield pads.scl
        if scl and not last:
            if t0 is not None:
                gaps.append(t - t0)
            t0 = t
            sh = (sh << 1) | (yield pads.sda)
            n += 1
            if n == 8:
                out.append(((yield pads.dc), sh))
                sh = n = 0
        last = scl
        t += 1
        yield


def memory(bus, mem, delay):
    """随机延迟应答的 Wishbone 内存。"""
    rnd = random.Random(1)
    while True:
        yield bus.ack.eq(0)
        yield
        if (yield bus.stb) and (yield bus.cyc):
            for _ in range(rnd.randrange(delay + 1)):
                yield
            yield bus.dat_r.eq(mem[(yield bus.adr)])
            yield bus.ack.eq(1)
            yield


def write(csr, value):
    yield csr.storage.eq(value)
    yield csr.re.eq(1)
    yield
    yield csr.re.eq(0)
    yield


def wait(dut):
    yield
    n = 0
    while (yield dut.busy.status):
        n += 1
        assert n < 100000, "busy 不结束"
        yield


class TestLCD(unittest.TestCase):
    def run_lcd(self, div, delay):
        pads = LCDPads()
        dut  = LCD(pads)
        base = 0x40000100
        pix  = [0xF800, 0x07E0, 0x001F, 0x1234, 0xABCD, 0x8001, 0xFFFF, 0x0000]*4
        mem  = {base//4 + i: pix[2*i] | pix[2*i + 1] << 16 for i in range(len(pix)//2)}
        out, gaps = [], []

        def stim():
            self.assertEqual((yield pads.cs), 1)
            self.assertEqual((yield pads.res), 0)
            yield dut.div.storage.eq(div)
            for _ in range(2):  # 两次，确认能重复启动
                yield from write(dut.tx, 0x02C)
                yield from wait(dut)
                yield from write(dut.tx, 0x15A)
                yield from wait(dut)
                yield dut.base.storage.eq(base)
                yield from write(dut.length, 2*len(pix))
                yield from wait(dut)

        run_simulation(dut, [stim(), passive(spi_monitor)(pads, out, gaps),
                             passive(memory)(dut.bus, mem, delay)])
        exp = [(0, 0x2C), (1, 0x5A)]
        for p in pix:
            exp += [(1, p >> 8), (1, p & 0xFF)]
        self.assertEqual(out, exp*2)
        self.assertEqual(min(gaps), 2*(div + 1))

    def test_fast(self):
        self.run_lcd(div=0, delay=0)

    def test_slow_memory(self):
        self.run_lcd(div=0, delay=150)  # 内存来不及时只停钟，不丢数据

    def test_div(self):
        self.run_lcd(div=1, delay=5)


class TestEncoder(unittest.TestCase):
    F = 1e6  # 去抖 AB 20 拍，按键 50 拍

    def run_enc(self, stim):
        pads = EncPads()
        dut  = Encoder(pads, self.F, ab_time=20e-6, key_time=50e-6)
        run_simulation(dut, stim(dut, pads))

    @staticmethod
    def signed(v):
        return v - (1 << 32) if v >> 31 else v

    def turn(self, pads, steps, rnd):
        """steps 个边沿，每个边沿带 15 拍以内的随机抖动。"""
        seq = [(1, 1), (0, 1), (0, 0), (1, 0)]  # A 先降
        for _ in range(abs(steps)):
            self.pos = (self.pos + (1 if steps > 0 else -1)) % 4
            a, b = seq[self.pos]
            for _ in range(rnd.randrange(8)):
                yield pads.a.eq(rnd.randrange(2) if a != (yield pads.a) else a)
                yield
                yield pads.b.eq(b)
                yield
            yield pads.a.eq(a)
            yield pads.b.eq(b)
            for _ in range(60):
                yield

    def test_turn(self):
        def stim(dut, pads):
            self.pos = 0
            rnd = random.Random(2)
            yield from self.turn(pads, 80, rnd)
            fwd = self.signed((yield dut.count.status))
            self.assertEqual(abs(fwd), 80)
            yield from self.turn(pads, -120, rnd)
            self.assertEqual(self.signed((yield dut.count.status)), -fwd//2)
        self.run_enc(stim)

    def test_bounce_only(self):
        def stim(dut, pads):
            for _ in range(200):  # 只有短抖动，不应计数
                yield pads.a.eq(~pads.a)
                for _ in range(5):
                    yield
            yield pads.a.eq(1)
            for _ in range(60):
                yield
            self.assertEqual((yield dut.count.status), 0)
        self.run_enc(stim)

    def test_keys(self):
        def stim(dut, pads):
            for _ in range(80):
                yield
            self.assertEqual((yield dut.keys.status), 0)
            yield pads.push.eq(0)
            for _ in range(30):
                yield
            self.assertEqual((yield dut.keys.status), 0)
            for _ in range(40):
                yield
            self.assertEqual((yield dut.keys.status), 1)
            yield pads.push.eq(1)
            yield pads.k0.eq(0)
            for _ in range(80):
                yield
            self.assertEqual((yield dut.keys.status), 2)
        self.run_enc(stim)


def crc16(data):
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = crc >> 1 ^ (0xA001 if crc & 1 else 0)
    return bytes([~crc & 0xFF, ~crc >> 8 & 0xFF])


class USBBench(Module):
    """主机的 0 号口空着，1 号口接一个设备；设备时钟比主机慢 0.5%。"""
    def __init__(self):
        self.submodules.host = host = USBHost()
        dp, dn = Signal(reset=1), Signal()  # 1 号口线上的电平
        self.submodules.tx = tx = ClockDomainsRenamer("dev")(Tx())
        self.submodules.rx = rx = ClockDomainsRenamer("dev")(Rx(dp, dn))
        self.comb += [
            dp.eq(Mux(host.dp[1].oe, host.dp[1].o, Mux(tx.oe, tx.dp, 1))),
            dn.eq(Mux(host.dn[1].oe, host.dn[1].o, Mux(tx.oe, tx.dn, 0))),
            host.dp[1].i.eq(dp),
            host.dn[1].i.eq(dn),
            rx.enable.eq(~tx.oe),
        ]


class TestUSBHost(unittest.TestCase):
    IN, OUT = b"\x69\x05\x08", b"\xe1\x05\x08"

    def run_usb(self, stim, answers):
        """answers：设备对每个令牌包（及其数据包）的应答，None 表示不答。返回设备收到的包。"""
        dut, seen, answers = USBBench(), [], list(answers)
        self.assertGreater(len(answers), 0)

        def device():
            pkt, last = b"", None
            while True:
                yield
                if (yield dut.rx.valid):
                    pkt += bytes([(yield dut.rx.data)])
                if not (yield dut.rx.eop):
                    continue
                self.assertFalse((yield dut.rx.error))
                seen.append(pkt)
                last, pkt, before = pkt, b"", last
                if last[0] != 0x69 and last[0] & 3 != 3:
                    continue
                reply = answers.pop(0)
                if reply is None:
                    continue
                for _ in range(20):
                    yield
                for k, b in enumerate(reply):
                    yield dut.tx.data.eq(b)
                    yield dut.tx.last.eq(k == len(reply) - 1)
                    yield dut.tx.start.eq(k == 0)
                    yield
                    yield dut.tx.start.eq(0)
                    while not (yield dut.tx.next):
                        yield

        run_simulation(dut, {"sys": [stim(dut.host)], "dev": [passive(device)()], "usb": []},
                       clocks={"sys": 200, "usb": 208, "dev": 209})
        return seen

    def xfer(self, host, token, data=b""):
        for k in range(0, len(data), 4):
            yield from write(host.tx, int.from_bytes(data[k:k + 4], "little"))
        yield from write(host.start, len(data) | int.from_bytes(token, "little") << 8)
        n = 0
        while (yield host.status.status) & 1:
            n += 1
            assert n < 100000, "传输不结束"
            yield
        status, out = (yield host.status.status), b""
        size = status >> 2
        while len(out) < size:
            out += (yield host.rx.status).to_bytes(4, "little")
            yield host.rx.we.eq(1)
            yield
            yield host.rx.we.eq(0)
            yield
        return status >> 1 & 1, out[:size]

    def test_transfers(self):
        rnd   = random.Random(3)
        big   = b"\x4b" + b"\xff"*20 + rnd.randbytes(44)  # 一串 1，要插位
        big  += crc16(big[1:])
        small = b"\xc3" + crc16(b"")
        bad   = big[:30] + bytes([big[30] ^ 4]) + big[31:]
        got   = []

        def stim(host):
            yield host.ctrl.storage.eq(1)
            for _ in range(50):
                yield
            self.assertEqual((yield host.line.status), 0b0100)
            for token, data in 3*((self.IN, b""), (self.OUT, big), (self.IN, b""), (self.IN, b""), (self.IN, b""),
                                (self.OUT, small)):
                got.append((yield from self.xfer(host, token, data)))

        seen = self.run_usb(stim, 3*[big, b"\xd2", b"\x5a", None, bad, b"\x1e"])
        self.assertEqual(got, 3*[(0, big), (0, b"\xd2"), (0, b"\x5a"), (0, b""), (1, bad), (0, b"\x1e")])
        # 只有校验正确的数据包才回 ACK
        self.assertEqual(seen, 3*[self.IN, b"\xd2", self.OUT, big, self.IN, self.IN, self.IN, self.OUT, small])

    def test_sof(self):
        """开着心跳包连续传输：两者不相撞。帧缩短到 9000 拍，多遇到几次边界。"""
        data = b"\xc3" + bytes(range(64))
        data += crc16(data[1:])
        n = 8

        def stim(host):
            yield host.ctrl.storage.eq(3)
            for _ in range(n):
                self.assertEqual((yield from self.xfer(host, self.IN)), (0, data))

        with unittest.mock.patch.object(usbhost, "FRAME", 9000):
            seen = self.run_usb(stim, [data]*n)
        self.assertEqual([p for p in seen if p != b"\xa5\x00\x10"], [self.IN, b"\xd2"]*n)
        self.assertGreaterEqual(seen.count(b"\xa5\x00\x10"), 3)

    def test_reset(self):
        def stim(host):
            yield host.ctrl.storage.eq(5)
            for _ in range(20):
                yield
            self.assertEqual((yield host.line.status), 0)  # D+、D− 都拉低
            yield host.ctrl.storage.eq(1)
            for _ in range(20):
                yield
            self.assertEqual((yield host.line.status), 0b0100)
        self.run_usb(stim, [None])


if __name__ == "__main__":
    unittest.main()
