"""监控板的仿真：rom-250 正常运行时逐项核对寄存器；在两者之间的线上制造故障，监控板必须查出来。约 10 秒。

运行：python3 test/test_rommon.py
"""

import glob
import os
import re
import shutil
import subprocess
import unittest
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
OUT  = os.path.join(ROOT, "build", "rommon")

# 名称 → 参数。SPD = 1 是暂停 1 秒（仿真中缩为 5000 个周期）
CASES = {
    "正序": dict(MODE=0, RUN=28000), "倒序": dict(MODE=1, RUN=20000), "随机": dict(MODE=2, RUN=20000), "固定": dict(MODE=3, RUN=20000),
    "暂停": dict(MODE=3, SPD=1, RUN=22000), "停止": dict(MODE=1, STOP=1, RUN=9000), "暂停时停止": dict(MODE=3, SPD=1, STOP=1, RUN=12000),
    "溢出": dict(BP=0, RUN=34000),
    "错一位": dict(FAULT=1), "丢一帧": dict(FAULT=2), "多一帧": dict(FAULT=3, MODE=3, SPD=1, RUN=24000), "少一位": dict(FAULT=4), "done 是 0": dict(FAULT=5),
    # 引脚：档 0—7 是 50 到 0.39 MHz；内存：环形区 1 KB，系统每 TAKE 个周期取走最多 256 字节
    "引脚": dict(PINS=1, RUN=100000), "引脚 12.5 MHz": dict(PINS=1, FAST=2, SLOW=2, RUN=100000), "引脚 0.39 MHz": dict(PINS=1, FAST=7, SLOW=7, RUN=30000),
    "引脚暂停": dict(PINS=1, MODE=3, SPD=1, SLOW=7, RUN=124500), "引脚溢出": dict(PINS=1, BP=0, RUN=34000),
    "内存": dict(LIMIT=30000, RUN=300000), "内存慢": dict(LIMIT=20000, TAKE=4000, RUN=400000), "内存停": dict(LIMIT=1000000, CUT=90001, RUN=6000),
    "都开": dict(PINS=1, FAST=1, LIMIT=20000, TAKE=3000, RUN=400000), "录到一半重新开始": dict(PINS=1, LIMIT=6000, AGAIN=1, RUN=70000),
}


def strings():
    """595 个入口的文字：前 128 个是单字符，其余取自对照表的注释，并核对编码。"""
    out = [chr(i) for i in range(128)]
    for i, (code, s) in enumerate(re.findall(r"30'h(\w+); // (\w+)", open(os.path.join(ROOT, "rom250", "rommon_ref.v")).read())):
        v = int(code, 16)
        assert s == "".join(chr(96 + (v >> 5*k & 31)) for k in range(5, -1, -1) if v >> 5*k & 31), (i, s)
        out.append(s)
    return out


S = strings()


class Regs:
    def __init__(self, words):
        w = [int(x, 16) for x in words]
        self.id, st = w[0], w[1]
        self.locked, self.run, self.err, self.multi, self.lost, self.resetting = (st >> i & 1 for i in range(6))
        self.mode, self.speed, self.level = st >> 8 & 3, st >> 12 & 3, st >> 16 & 2047
        self.khz, self.reqs, self.frames, self.fps, self.bad = w[2], w[3] | w[4] << 32, w[5] | w[6] << 32, w[7], w[8]
        text = lambda a, b: (a | b << 32).to_bytes(6, "little").rstrip(b"\0").decode("latin1")
        self.len, self.text = w[9], text(w[10], w[11])
        self.w = w
        self.pins, self.mem = bytearray(), bytearray()
        self.first = dict(has=w[12] >> 31, none=w[12] >> 30 & 1, want=w[12] >> 16 & 1023, bits=w[12] & 63, text=text(w[13], w[14]),
                          should=chr(w[15]) if w[12] >> 16 & 1023 < 128 else "".join(chr(96 + (w[15] >> 5*k & 31)) for k in range(5, -1, -1) if w[15] >> 5*k & 31))


def run(item):
    name, par = item
    exe = os.path.join(OUT, f"bp{par.get('BP', 1)}", "Vtb_rommon")
    out = subprocess.run([exe, *(f"+{k}={v}" for k, v in par.items())], capture_output=True, text=True, check=True).stdout.splitlines()
    regs, req, frames, snaps, pins, mem = {}, [], [], {}, bytearray(), bytearray()
    allf = []  # 全部帧，重新开始前的也在内
    for line in out:
        p = line.split()
        if p[0] == "RESTART":
            req, frames = [], []
        elif p[0] == "REQ":
            req.append(int(p[1]))
        elif p[0] == "FRAME":
            frames.append(p[2][-int(p[1]):])
            allf.append(frames[-1])
        elif p[0] == "PIN":
            pins.append(int(p[1], 16))
        elif p[0] == "MEM":
            mem.append(int(p[1], 16))
        elif p[0] in ("SHORT", "BADADR"):
            raise AssertionError(f"{name}: {line}")
        elif p[0] == "SNAP":
            snap = len(req), len(frames), list(req), list(frames)
        elif p[0] == "REGS":
            regs[p[1]], snaps[p[1]] = Regs(p[2:]), snap
    regs["pins"], regs["mem"] = bytes(pins), bytes(mem)
    regs["frames"] = [bytes(int(f[i:i + 8], 2) for i in range(0, len(f) - 1, 8)) for f in allf if len(f) < 50]
    return regs, snaps


class TestRomMon(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        shutil.rmtree(OUT, ignore_errors=True)
        for bp in (0, 1):
            d = os.path.join(OUT, f"bp{bp}")
            os.makedirs(d)
            subprocess.run(["verilator", "--binary", "--timing", "-O3", "-j", "8", "--x-assign", "fast", "-Wno-fatal", "-Wno-lint",
                            "-Wno-style", "-Wno-INITIALDLY", f"-GBP={bp}", "--top-module", "tb_rommon", "--Mdir", d,
                            os.path.join(HERE, "tb_rommon.v"), *sorted(glob.glob(os.path.join(ROOT, "rom250", "*.v")))],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        with ThreadPoolExecutor(os.cpu_count()) as ex:
            cls.result = dict(zip(CASES, ex.map(run, CASES.items())))

    def good(self, name, shot="run", mode=0, speed=0):
        """没有故障：寄存器和线上实际发生的一致，自检全对。"""
        regs, snaps = self.result[name]
        r, (nreq, nfrm, req, frames) = regs[shot], snaps[shot]
        self.assertEqual((r.id, r.locked, r.err, r.lost, r.resetting, r.bad, r.first["has"]), (0x4D4F4E31, 1, 0, 0, 0, 0, 0))
        self.assertEqual((r.mode, r.speed, r.khz), (mode, speed, 2000))
        self.assertLessEqual(abs(r.reqs - nreq), 40)       # 同步要几拍，最快每拍 4 个
        self.assertLessEqual(abs(r.frames - nfrm), 1)
        want = ["".join(f"{b:08b}" for b in S[i].encode() if b) + "1" for i in req]
        self.assertEqual(frames, want[:len(frames)])       # rom-250 本身也没发错
        self.assertIn(r.text, [S[i].rstrip("\0") for i in req[max(r.frames - 2, 0):r.frames + 1]])
        self.assertEqual(r.len, len(r.text))
        return r

    def test_modes(self):
        for mode, name in enumerate(("正序", "倒序", "随机", "固定")):
            with self.subTest(name):
                r = self.good(name, mode=mode)
                self.assertGreater(r.frames, 700)
                self.assertGreater(r.level, 900)           # 输出比请求慢，缓冲区接近停发的界限
                self.assertGreater(r.fps, 120)
        self.assertGreater(self.good("正序").frames, 1100)  # 一整遍 595 个入口都比对过
        self.assertEqual(set(self.result["正序"][1]["run"][2][:595]), set(range(595)))

    def test_pause(self):
        r = self.good("暂停", mode=3, speed=1)
        self.assertIn(r.frames, (4, 5))                    # 一秒一个，换档之前没有多发
        self.assertLessEqual(r.level, 1)

    def test_stop(self):
        regs, _ = self.result["停止"]
        r = self.good("停止", "stop", mode=1)
        self.assertEqual((r.run, r.level, r.reqs), (0, 0, r.frames))   # 停下后全部收齐
        self.assertEqual(r.fps, 0)
        self.assertGreater(self.good("停止", "again", mode=1).frames, r.frames)
        r = self.good("停止", "restart", mode=1)
        self.assertEqual(r.run, 1)
        self.assertLess(r.frames, 200)                     # 计数从头开始
        regs, _ = self.result["暂停时停止"]
        r = self.good("暂停时停止", "stop", mode=3, speed=1)
        self.assertEqual((r.run, r.level, r.reqs), (0, 0, r.frames))
        self.assertGreater(regs["again"].reqs, r.reqs)

    def test_overflow(self):
        r = self.result["溢出"][0]["run"]
        self.assertEqual((r.err, r.multi, r.bad, r.lost), (1, 0, 0, 1))
        self.assertGreater(r.frames, 1000)

    def test_faults(self):
        n = {k: self.result[k][0]["run"] for k in ("错一位", "丢一帧", "多一帧", "少一位", "done 是 0")}
        req = lambda k: self.result[k][1]["run"][2]
        for k in ("错一位", "少一位", "done 是 0"):
            with self.subTest(k):
                self.assertEqual((n[k].bad, n[k].first["has"], n[k].first["none"]), (1, 1, 0))
                self.assertEqual(n[k].first["want"], req(k)[300])
                self.assertEqual(n[k].first["should"], S[req(k)[300]])
        self.assertNotEqual(n["错一位"].first["text"], S[req("错一位")[300]])
        r = n["丢一帧"]                                     # 从丢的那一帧起，后面都对不上
        self.assertEqual(r.first["want"], req("丢一帧")[300])
        self.assertGreater(r.bad, 100)
        r = n["多一帧"]
        self.assertGreaterEqual(r.bad, 1)
        self.assertEqual((r.first["has"], r.first["text"]), (1, "a"))


    def stream(self, name, got):
        """got 是若干个连续的完整字符串首尾相接；返回从第几帧开始、到第几帧结束。"""
        f, text = self.result[name][0]["frames"], b""
        ends = [0]
        for x in f:
            text += x
            ends.append(len(text))
        for i, e in enumerate(ends):
            if text[e:e + len(got)] == got and (i == 0 or f[i - 1]):
                return i, next((k for k, v in enumerate(ends) if v == e + len(got)), None)
        self.fail(f"{name}: 和 rom-250 发出的对不上")

    def test_pins(self):
        for name, par in CASES.items():
            if not par.get("PINS"):
                continue
            with self.subTest(name):
                regs = self.result[name][0]
                r, got = regs["run"], regs["pins"]
                w = r.w
                self.assertEqual((r.bad, r.lost), (0, int(name == "引脚溢出")))
                if name == "引脚溢出":
                    self.assertEqual(got[-2:], b"\xff\x80")      # 最后是报错字节
                    got = got[:-2]
                    self.assertEqual(w[26], len(got) + 2)
                self.stream(name, got)                             # 从完整的字符串开始，一个字节不多不少
                self.assertGreater(len(got), 20)
                self.assertEqual(w[24] & 3, 3)
                self.assertTrue(par.get("FAST", 0) <= (w[24] >> 4 & 7) <= par.get("SLOW", 3))
        w = self.result["引脚"][0]["run"].w
        self.assertGreater(len(self.result["引脚"][0]["pins"]), 9000)
        self.assertEqual(w[22], 0)                                 # 跟得上，没有按住过
        self.assertTrue(4000 < w[25] < 5000, w[25])                # 平均约 44 Mbit/s，1 秒缩为 5000 个周期
        self.assertLessEqual(abs(w[18] * 8 - w[25]), 200)
        w = self.result["引脚 12.5 MHz"][0]["run"].w
        self.assertEqual(w[25], 1250)                              # 一直发，正好四分之一
        self.assertGreater(w[22], 2000)                            # 跟不上：被按住
        self.assertLessEqual(abs(w[18] - 1250 / 8), 8)             # rom-250 降到同样的速度
        self.assertEqual(self.result["引脚 0.39 MHz"][0]["run"].w[25], round(5000 / 128))
        w = self.result["引脚暂停"][0]["run"].w
        self.assertEqual((w[25], w[24] >> 16), (w[18] * 8, 0))     # 一秒一帧，发完就停
        self.assertLess(w[25], 100)

    def test_memory(self):
        for name, par in CASES.items():
            if not par.get("LIMIT"):
                continue
            with self.subTest(name):
                regs = self.result[name][0]
                r, got = regs["run"], regs["mem"]
                w = r.w
                self.assertEqual((r.bad, w[28], w[29]), (0, 2, len(got)))  # 写完，数目一致
                if name == "录到一半重新开始":
                    f = regs["frames"]
                    self.assertGreater(len(got), 5900)
                    self.assertTrue(got.startswith(tuple(b"".join(f[i:i + 60]) for i in range(40))))
                else:
                    self.assertEqual(w[31], len(got))
                    first, last = self.stream(name, got)
                    self.assertIsNotNone(last)                     # 停在完整的字符串后面
                if not par.get("CUT"):
                    self.assertTrue(par["LIMIT"] - 6 < len(got) <= par["LIMIT"])
        self.assertTrue(8000 < len(self.result["内存停"][0]["mem"]) < 11000)

    def test_waits(self):
        """等待的统计：最高速度时几乎都在等缓冲区；停下、暂停、跟不上时归到各自的一类。"""
        w = self.result["正序"][0]["run"].w
        self.assertGreater(w[23], 4900)
        self.assertLessEqual(abs(w[19] - w[7]), 40)                # 写进去的和发出去的一样快
        r = self.result["正序"][0]["run"]
        done = [sum(map(len, self.result["正序"][0]["frames"][:r.frames + k])) for k in range(3)]
        self.assertIn(w[16], done)                                 # 读到这个数时可能又收了一两帧
        self.assertGreater(self.result["停止"][0]["stop"].w[20], 4990)
        self.assertGreater(self.result["暂停"][0]["run"].w[21], 4990)


if __name__ == "__main__":
    unittest.main()
