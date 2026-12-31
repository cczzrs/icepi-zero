"""USB 传文件：真实的电脑端程序 tools/put.py 对接在电脑上运行的固件。

运行：python3 test/test_usb.py
"""

import os
import shutil
import socket
import subprocess
import sys
import time
import unittest
import zlib

import serial

import test_fw

sys.path.insert(0, os.path.join(test_fw.ROOT, "tools"))
import put

PUT  = os.path.join(test_fw.ROOT, "tools", "put.py")
WORK = os.path.join(test_fw.OUT, "usb")
OLD  = b"old content" * 500


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class TestUSB(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        test_fw.build()
        os.makedirs(WORK)
        test_fw.make_image({"bit/old.bit": OLD, "说明.txt": b"keep"}, os.path.join(WORK, "base.img"))
        test_fw.make_image({"bit/old.bit": OLD, "说明.txt": b"keep"}, os.path.join(WORK, "exfat.img"), "--mkfs-exfat")

    base = "base.img"

    def start(self, script):
        self.img = os.path.join(WORK, "sd.img")
        shutil.copy(os.path.join(WORK, self.base), self.img)
        self.port = free_port()
        self.fw = subprocess.Popen([test_fw.EXE, self.img, os.path.join(WORK, "flash.img"), script],
                                   cwd=WORK, env={**os.environ, "FW_UART": str(self.port)},
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.url = f"socket://127.0.0.1:{self.port}"
        time.sleep(0.3)

    def finish(self):
        out = self.fw.communicate(timeout=60)[0].decode(errors="replace")
        self.assertEqual(self.fw.returncode, 0, out[-3000:])
        return dict(line.split(" ", 2)[1:] for line in out.splitlines() if line.startswith("SCREEN "))

    def card(self, path):
        """换一个新启动的固件重新挂载，用 SAME 应答确认卡上内容。"""
        shutil.copy(self.img, os.path.join(WORK, "check.img"))
        port = free_port()
        fw = subprocess.Popen([test_fw.EXE, "check.img", "f2.img", "w:1"], cwd=WORK,
                              env={**os.environ, "FW_UART": str(port)}, stdout=subprocess.DEVNULL)
        time.sleep(0.3)
        data = self.expect
        try:
            with serial.serial_for_url(f"socket://127.0.0.1:{port}", timeout=0.1) as s:
                return put.put(s, data, path) == "SAME"
        except put.Error:
            return False
        finally:
            fw.wait(timeout=30)

    def tool(self, *args):
        r = subprocess.run([sys.executable, PUT, "--port", self.url, *args], capture_output=True, text=True, timeout=60)
        return r.returncode, r.stdout + r.stderr

    def file(self, name, data):
        p = os.path.join(WORK, name)
        with open(p, "wb") as f:
            f.write(data)
        return p

    def test_put(self):
        bit, txt = os.urandom(99361), "中文内容\n".encode()*3
        self.start("w:3 n n n o s:list b " + test_fw.SD.replace("n", "n n n", 1) + "s:root o s:bit")
        code, out = self.tool(self.file("新程序.bit", bit), self.file("笔记.txt", txt), self.file("空.txt", b""))
        self.assertEqual(code, 0, out)
        s = self.finish()
        self.assertIn("新程序.bit", s["list"])
        self.assertNotIn(".part", s["list"] + s["root"])
        self.assertRegex(s["root"], r"笔记.txt\|39 B " + time.strftime("%y-%m-", time.gmtime()))  # 时间来自电脑
        self.assertRegex(s["bit"], r"old.bit\|5 KB -\|新程序.bit\|97 KB " + time.strftime("%y-%m-", time.gmtime()))
        for path, self.expect in (("/bit/新程序.bit", bit), ("/笔记.txt", txt), ("/空.txt", b""),
                                  ("/bit/old.bit", OLD), ("/说明.txt", b"keep")):
            self.assertTrue(self.card(path), path)

    def test_put_exfat(self):
        self.base = "exfat.img"
        self.test_put()

    def test_exists(self):
        new = os.urandom(5000)
        self.start("w:3")
        f = self.file("old.bit", new)
        self.assertIn("加 -f", self.tool(f)[1])
        self.assertEqual(self.tool("-f", f)[0], 0)
        self.assertIn("相同文件", self.tool(f)[1])
        self.finish()
        self.expect = new
        self.assertTrue(self.card("/bit/old.bit"))

    def test_new_dir(self):
        self.expect = b"x" * 4096  # 恰好一帧
        self.start("w:1")
        self.assertEqual(self.tool("--to", "/a/b 目录", self.file("f.bin", self.expect))[0], 0)
        self.finish()
        self.assertTrue(self.card("/a/b 目录/f.bin"))

    def test_from_app(self):
        """停在"自定义程序"列表里也能收，收完退回主菜单。"""
        self.start("n n n o s:before w:1 s:after o s:list")
        self.assertEqual(self.tool(self.file("x.bit", b"12345"))[0], 0)
        s = self.finish()
        self.assertNotIn("x.bit", s["before"])
        self.assertIn("ICEPi OS", s["after"])
        self.assertIn("x.bit", s["list"])

    def test_no_card(self):
        self.start("x w:1 X w:2")
        f = self.file("x.bit", b"12345")
        self.assertIn("SD 卡不可用", self.tool(f)[1])
        self.assertEqual(self.tool(f)[0], 0)
        self.finish()

    def raw(self, mangle):
        """正常传输，但经 mangle(第几次写, 数据) 改动发出的数据。"""
        s = serial.serial_for_url(self.url, timeout=0.1)
        write, n = s.write, [0]
        def w(d):
            n[0] += 1
            return write(mangle(n[0], d))
        s.write = w
        try:
            return put.put(s, self.expect, "/bit/old.bit", True)
        finally:
            s.close()

    def test_corrupt_and_lost(self):
        """第 2 帧错一位，第 4 帧丢 3 个字节：都应重发并最终正确。"""
        self.expect = os.urandom(20000)
        def mangle(i, d):
            if i == 3:
                return d[:100] + bytes([d[100] ^ 1]) + d[101:]
            return d[:-3] if i == 6 else d
        self.start("w:1")
        self.assertEqual(self.raw(mangle), "DONE")
        self.finish()
        self.assertTrue(self.card("/bit/old.bit"))

    def test_damaged_command(self):
        """命令行残缺：路径少一个字符。不能写到错的文件名，应重发后成功。"""
        self.expect = os.urandom(3000)
        self.start("w:1 n n n o s:list")
        self.assertEqual(self.raw(lambda i, d: d.replace(b"old.bit", b"od.bit") if i == 1 else d), "DONE")
        self.assertNotIn("od.bit", self.finish()["list"])
        self.assertTrue(self.card("/bit/old.bit"))

    def test_always_corrupt(self):
        """一直出错：报错，原文件不变，没有残留。"""
        self.expect = os.urandom(9000)
        self.start("w:1 n n n o s:list")
        with self.assertRaises(put.Error):
            self.raw(lambda i, d: d if i == 1 else b"\0" + d[1:])
        self.assertNotIn(".part", self.finish()["list"])
        self.expect = OLD
        self.assertTrue(self.card("/bit/old.bit"))

    def test_host_killed(self):
        """电脑端中途退出：板子超时后回到菜单，原文件不变。"""
        self.start("w:1 s:menu n n n o s:list")
        s = serial.serial_for_url(self.url, timeout=0.1)
        args = b"50000 00000000 1 /bit/old.bit"
        s.write(b"\nICEPI-PUT %08x %s\n" % (zlib.crc32(args), args))
        self.assertTrue(put.wait_reply(s, 5, "READY"))
        s.write(b"x" * 1000)
        s.close()
        r = self.finish()
        self.assertIn("ICEPi OS", r["menu"])
        self.assertNotIn(".part", r["list"])
        self.expect = OLD
        self.assertTrue(self.card("/bit/old.bit"))


if __name__ == "__main__":
    unittest.main()
