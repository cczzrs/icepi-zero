"""整机仿真测试：真实 SoC 逻辑 + 真实固件。约 1 分钟。

运行：python3 test/test_sim.py（需要先 make build）
截图存到 build/sim/run/*.png（需要 Pillow）。
"""

import os
import re
import shutil
import subprocess
import unittest
from concurrent.futures import ThreadPoolExecutor

import sim_soc
import test_fw

RUN  = os.path.join(sim_soc.OUT, "run")
BIT  = test_fw.make_bit(size=9000)
FILES = {"readme.txt": "你好，SD 卡。".encode(), "删除我.txt": b"x" * 5000, "bit/small.bit": BIT,
         "bit/z.png": test_fw.make_png(400, 90, color=6)[0]}

SCRIPTS = {
    "menu":     "s:menu n s:menu1 p p s:menu3",
    "settings": "o n o n n o b s:after",
    "files":    test_fw.SD + "s:root n o o s:text b n o n n o n o s:deleted",
    "hold":     test_fw.SD + "h s:menu b s:back o s:in",  # 长按弹出菜单；之后短按照旧
    "hardware": "n n o s:hw b p o o n o s:sdram",
    "image":    test_fw.SD + "o n o o i i s:image b s:back",
    "run":      "n n n o n o n o s:end",
    "monitor":  "p o !s:mon0 " + "!n "*13 + "!i !i !i !s:mon1 " + "!p "*13 + "!i !i !i !o s:stop !b s:back",
    # 打开引脚输出，再边录边存到 TF 卡，中途停下
    "record":   "p o " + "!n "*5 + "!i !i !o !o !i !i !b " + "!n !i !i !o o o n o o n n n o " + "!i "*6 + "!b s:saved",
}


def run(name):
    d = os.path.join(RUN, name)
    os.makedirs(d)
    shutil.copy(os.path.join(RUN, "base.img"), os.path.join(d, "sd.img"))
    for f in os.listdir(sim_soc.OUT):
        if f.endswith(".init"):  # 仿真从当前目录读内存初值
            os.symlink(os.path.join(sim_soc.OUT, f), os.path.join(d, f))
    r = subprocess.run([os.path.join(sim_soc.OUT, "obj", "Vsim"), "sd.img", "flash.img", SCRIPTS[name]],
                       cwd=d, capture_output=True, text=True, timeout=600)
    return r.returncode, r.stdout + r.stderr


def ppm(name, shot):
    with open(os.path.join(RUN, name, shot + ".ppm"), "rb") as f:
        return f.read()


def host_ppm(script, shot):
    """同一操作在电脑端固件上的画面，用来逐像素对比。"""
    d = os.path.join(RUN, "host")
    os.makedirs(d, exist_ok=True)
    shutil.copy(os.path.join(RUN, "base.img"), os.path.join(d, "sd.img"))
    if os.path.exists(os.path.join(d, "flash.img")):
        os.remove(os.path.join(d, "flash.img"))
    subprocess.run([test_fw.EXE, "sd.img", "flash.img", script], cwd=d, check=True, capture_output=True)
    with open(os.path.join(d, shot + ".ppm"), "rb") as f:
        return f.read()


class TestSim(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        sim_soc.main()
        test_fw.build()
        shutil.rmtree(RUN, ignore_errors=True)
        os.makedirs(RUN)
        test_fw.make_image(FILES, os.path.join(RUN, "base.img"))
        with ThreadPoolExecutor(len(SCRIPTS)) as ex:
            cls.result = dict(zip(SCRIPTS, ex.map(run, SCRIPTS)))
        for name, (_, out) in cls.result.items():
            print(f"--- {name}\n{out}")

    def check(self, name):
        code, out = self.result[name]
        self.assertEqual(code, 0, out)
        self.assertIn("END", out)
        return out

    def flash(self, name, addr, n):
        with open(os.path.join(RUN, name, "flash.img"), "rb") as f:
            f.seek(addr)
            return f.read(n)

    def test_menu(self):
        out = self.check("menu")
        self.assertIn("on=1 awake=1 inv=0 madctl=60", out)
        for shot in ("menu", "menu1", "menu3"):
            self.assertEqual(ppm("menu", shot), host_ppm(SCRIPTS["menu"], shot), shot)

    def test_settings(self):
        out = self.check("settings")
        self.assertIn("inv=1", out)
        self.assertEqual(self.flash("settings", 0xFF0000, 12), b"IOS1" + bytes([90, 0, 1, 0, 0, 0, 0, 0]))

    def test_files(self):
        self.check("files")
        for shot in ("root", "text", "deleted"):
            self.assertEqual(ppm("files", shot), host_ppm(SCRIPTS["files"], shot), shot)
        with open(os.path.join(RUN, "files", "sd.img"), "rb") as a, \
             open(os.path.join(RUN, "host", "sd.img"), "rb") as b:
            self.assertEqual(a.read(), b.read())  # 删除后整张卡一致

    def test_hold(self):
        self.check("hold")
        for shot in ("menu", "back", "in"):
            self.assertEqual(ppm("hold", shot), host_ppm(SCRIPTS["hold"], shot), shot)

    def test_image(self):
        self.check("image")
        for shot in ("image", "back"):
            self.assertEqual(ppm("image", shot), host_ppm(SCRIPTS["image"], shot), shot)

    def test_hardware(self):
        self.check("hardware")

    def test_monitor(self):
        """固件经监控板读到真实运行的 rom-250：在运行、自检全对；停下后已发和已收相同。数字每次不同，只比固定的行。"""
        self.check("monitor")
        # 电脑端的监控板是模型，"正常"时这几行的文字和真实的一样
        host = "p o s:mon0 " + "n "*13 + "s:mon1 " + "p "*13 + "o s:stop b s:back"
        head = len(b"P6 320 240 255\n")
        row  = lambda data, i: data[head + (24 + 24*i)*960:head + (24 + 24*i + 23)*960]
        for shot, rows in (("mon0", (0, 1, 2, 3)), ("mon1", (7,)), ("stop", (0, 1, 2, 3))):
            for i in rows:
                self.assertEqual(row(ppm("monitor", shot), i), row(host_ppm(host, shot), i), (shot, i))
        self.assertEqual(ppm("monitor", "back"), host_ppm(host, "back"))

    def test_record(self):
        """真实的 rom-250 → 监控板 → 内存 → 固件 → TF 卡，和同时从引脚发出的，都是那 595 个入口的文字首尾相接。"""
        self.check("record")
        names = [chr(i) for i in range(1, 128)] + re.findall(r"30'h\w+; // (\w+)", test_fw.read(os.path.join(test_fw.ROOT, "rom250", "rommon_ref.v")).decode())
        once  = "".join(names).encode()
        self.assertEqual(len(once), 1618)
        r = subprocess.run([test_fw.EXE, "--cat", os.path.join(RUN, "record", "sd.img"), "/rom250-0001.txt"], capture_output=True, check=True)
        for what, got in (("TF 卡", r.stdout), ("引脚", test_fw.read(os.path.join(RUN, "record", "pins.bin")))):
            with self.subTest(what):
                self.assertGreater(len(got), 20000)
                at = (once*2).find(got[:100])
                self.assertGreaterEqual(at, 0)
                self.assertEqual(got, (once*(len(got)//1618 + 2))[at:at + len(got)])

    def test_run(self):
        out = self.check("run")
        self.assertEqual(out.count("REBOOT"), 1)
        body = BIT[BIT.index(b"\xff\xff\xbd\xb3"):]
        self.assertEqual(self.flash("run", 0x400000, 256 + len(body)), b"\xff"*256 + body)
        self.assertEqual(set(self.flash("run", 0, 0x400000)), {0xFF})

    @classmethod
    def tearDownClass(cls):
        try:
            from PIL import Image
        except ImportError:
            return
        for d, _, files in os.walk(RUN):
            for f in files:
                if f.endswith(".ppm"):
                    Image.open(os.path.join(d, f)).save(os.path.join(d, f[:-4] + ".png"))


if __name__ == "__main__":
    unittest.main()
