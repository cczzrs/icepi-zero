"""lcd.py 和 encoder.py 的仿真。运行：python test/test_hw.py"""

import os
import random
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

from migen import *

from encoder import Encoder
from lcd import LCD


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


if __name__ == "__main__":
    unittest.main()
