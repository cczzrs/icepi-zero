"""固件在电脑端运行：用脚本操作界面，检查屏幕文字、SD 卡和 Flash 的结果。

运行：python3 test/test_fw.py
截图存到 build/host/*.png（需要 Pillow，没有则跳过）。
"""

import os
import re
import shutil
import subprocess
import sys
import unittest

HERE  = os.path.dirname(os.path.abspath(__file__))
ROOT  = os.path.dirname(HERE)
FW    = os.path.join(ROOT, "firmware")
OUT   = os.path.join(ROOT, "build", "host")
LITEX = os.environ.get("LITEX", os.path.expanduser("~/litex"))
FATFS = os.path.join(LITEX, "litex/litex/soc/software/libfatfs")
EXE   = os.path.join(OUT, "fw")

APP = 0x400000


def make_bit(idcode=0x41111043, size=300000, tail=True):
    """与 ecppack 输出同样结构的 .bit。"""
    head = b"\xff\x00Part: LFE5U-25F-6CABGA256\x00\xff"
    body = (b"\xff\xff\xbd\xb3\xff\xff\xff\xff\x3b\0\0\0\xe2\0\0\0" + idcode.to_bytes(4, "big") +
            b"\x22\0\0\0\x40\0\0\0")
    body += bytes((i*i*7 + (i >> 8)) & 0xFF for i in range(size))
    return head + body + (b"\x5e\0\0\0\xff\xff\xff\xff" if tail else b"\x12\x34")


GOOD = make_bit()
FILES = {
    "readme.txt": ("第一行：中文文本。\nline 2\ttab\r\n" + "很长的一行" * 20 + "\n" +
                   "\n".join(f"第 {i} 行" for i in range(40))).encode(),
    "二进制.dat": bytes(range(256)),
    "空文件.txt": b"",
    "._hidden": b"x",
    "文档/子目录/深层文件名很长很长很长很长很长很长很长很长很长.txt": b"deep",
    "bit/a_good.bit": GOOD,
    "bit/b_45f.bit": make_bit(idcode=0x41112043),
    "bit/c_truncated.bit": GOOD[:200000],
    "bit/d_text.bit": b"hello" * 100,
    "bit/e_big.bit": make_bit(size=2*1024*1024),
    "bit/忽略.txt": b"x",
}


def read(path):
    with open(path, "rb") as f:
        return f.read()


def write(path, data):
    with open(path, "wb") as f:
        f.write(data)


def build():
    shutil.rmtree(OUT, ignore_errors=True)
    os.makedirs(OUT)
    for f in ("ff.c", "ff.h", "ffunicode.c", "diskio.h"):
        shutil.copy(os.path.join(FATFS, f), OUT)
    conf = read(os.path.join(FW, "ffconf.h")).decode()
    conf, n = re.subn(r"(#define FF_USE_MKFS\s+)0", r"\g<1>1", conf)  # 只为建测试镜像
    assert n == 1
    write(os.path.join(OUT, "ffconf.h"), conf.encode())
    write(os.path.join(OUT, "resources.h"), (
        '#define RES_CLOCK_MHZ 50\n#define RES_SDRAM_MB 32\n#define RES_FLASH_MB 16\n'
        '#define RES_LUT "9000 / 24288"\n#define RES_FF "3700 / 24288"\n#define RES_BRAM "50 / 56"\n').encode())
    cc = ["cc", "-g", "-O1", "-Wall", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
          "-I", OUT, "-I", FW]
    objs = []
    for src, extra in [("main.c", ["-Dmain=firmware_main"]), ("gfx.c", ["-Dgfx_text=gfx_text_real", "-Dgfx_flush=gfx_flush_real", "-Dgfx_small=gfx_small_real"]),
                       ("ui.c", []), ("fs.c", []), ("usb.c", []), ("lang.c", []), ("strings.c", []), ("app_settings.c", []), ("app_files.c", []),
                       ("app_hardware.c", []), ("app_programs.c", []), ("font.S", []),
                       (os.path.join(OUT, "ff.c"), []), (os.path.join(OUT, "ffunicode.c"), []),
                       (os.path.join(HERE, "hal_host.c"), [])]:
        obj = os.path.join(OUT, os.path.basename(src) + ".o")
        subprocess.run(cc + extra + ["-c", src, "-o", obj], cwd=FW, check=True)
        objs.append(obj)
    subprocess.run(cc + objs + ["-o", EXE], check=True)


def make_image(files, image):
    lines, dirs = [], set()
    for i, (name, data) in enumerate(files.items()):
        parts = name.split("/")[:-1]
        for k in range(len(parts)):
            d = "/".join(parts[:k + 1])
            if d not in dirs:
                dirs.add(d)
                lines.append(f"d {d}")
        src = os.path.join(OUT, f"src{i}")
        write(src, data)
        lines.append(f"f {name}\t{src}")
    subprocess.run([EXE, "--mkfs", image, "-"],
                   input="\n".join(lines).encode() + b"\n", check=True)


def setUpModule():
    build()
    make_image(FILES, os.path.join(OUT, "base.img"))
    make_image({"a.txt": b"hello\n", "bit/a.bit": GOOD, "bit/b.bit": FILES["bit/b_45f.bit"], "bit/c.bit": GOOD[:200000],
                "bit/d.bit": FILES["bit/d_text.bit"], "bit/e.bit": FILES["bit/e_big.bit"]}, os.path.join(OUT, "lang.img"))


class TestFirmware(unittest.TestCase):
    def setUp(self):
        self.img   = os.path.join(OUT, "sd.img")
        self.flash = os.path.join(OUT, "flash.img")
        shutil.copy(os.path.join(OUT, "base.img"), self.img)
        if os.path.exists(self.flash):
            os.remove(self.flash)

    def run_fw(self, script):
        r = subprocess.run([EXE, self.img, self.flash, script], cwd=OUT, capture_output=True, timeout=60)
        out = r.stdout.decode(errors="replace")
        self.assertEqual(r.returncode, 0, out[-2000:] + r.stderr.decode(errors="replace")[-3000:])
        self.assertIn("END", out)
        self.out = out
        return dict(re.findall(r"^SCREEN (\S+) (.*)$", out, re.M))

    def flash_data(self, addr, n):
        with open(self.flash, "rb") as f:
            f.seek(addr)
            return f.read(n)

    def test_menu(self):
        s = self.run_fw("s:menu n n n s:menu4 n s:menu1 p s:menu4b")
        for t in ("系统设置", "文件管理", "硬件资源", "自定义程序"):
            self.assertIn(t, s["menu"])

    def test_settings(self):
        s = self.run_fw("o s:set0 n o n o n o n o s:set1 b s:back")
        self.assertIn("|语言 / Language|简体中文|亮度|80%|屏幕旋转 180°|关|反色|关|旋钮反向|关", s["set0"])
        self.assertIn("|亮度|90%|屏幕旋转 180°|开|反色|开|旋钮反向|开", s["set1"])
        self.assertIn("MODE 1 1\nBACKLIGHT 90", self.out)
        # 再次开机：设置还在，旋钮反向生效（n 变成上一项）
        s = self.run_fw("n o s:p b p p o s:set")
        self.assertTrue(self.out.startswith("MODE 1 1\nBACKLIGHT 90"))
        self.assertIn("自定义程序", s["p"].split("|")[1])

    def test_settings_default(self):
        self.run_fw("o n o o b")
        self.run_fw("o n n n n n o s:x b")
        self.assertIn("BACKLIGHT 100", self.out)
        self.run_fw("s:x")
        self.assertTrue(self.out.startswith("MODE 0 0\nBACKLIGHT 80"))

    def icon_widths(self, shot):
        """首页四格各自图标的宽度，以及白底在第几格。"""
        data = read(os.path.join(OUT, shot + ".ppm"))[-320*240*3:]
        px   = lambda x, y: data[(y*320 + x)*3]
        widths, selected = [], None
        for i in range(4):
            x0, y0 = i % 2*160, 24 + i//2*96
            bg     = px(x0 + 40, y0 + 5)
            if bg > 200:
                selected = i
            cols = [x for x in range(x0 + 40, x0 + 120) if any(abs(px(x, y) - bg) > 100 for y in range(y0 + 4, y0 + 72))]
            widths.append(cols[-1] - cols[0] + 1)
        return widths, selected

    def test_about(self):
        """默认 0-0.cc：只有选中的图标放大；CONG：全部始终最大，选中底色仍跟着走。断电后还在，恢复默认会复原。"""
        about = "n n n n n n "
        s = self.run_fw(
            "s:a0 n s:a1 p o " + about + "s:set o s:cong b s:c0 n s:c1 n s:c2 n s:c3")
        self.assertTrue(s["set"].endswith("|关于|0-0.cc"), s["set"])
        self.assertTrue(s["cong"].endswith("|关于|CONG"), s["cong"])
        for n in (0, 1):
            w, sel = self.icon_widths(f"a{n}")
            self.assertEqual(sel, n)
            self.assertTrue(all((x > 45) == (i == n) for i, x in enumerate(w)), w)
        for n in range(4):
            w, sel = self.icon_widths(f"c{n}")
            self.assertEqual(sel, n)
            self.assertTrue(all(x > 45 for x in w), w)
        s = self.run_fw("s:b0 o n n n n n o s:reset b s:b1")
        self.assertTrue(all(x > 45 for x in self.icon_widths("b0")[0]))
        self.assertTrue(s["reset"].endswith("|关于|0-0.cc"))
        self.assertFalse(all(x > 45 for x in self.icon_widths("b1")[0]))

    def test_language_kept(self):
        """语言断电后还在；恢复默认不改语言；旧版 8 字节的设置能升级。"""
        self.run_fw("o o n n n n o s:x b")
        s = self.run_fw("s:menu o n n n n n o s:reset b s:menu2")
        self.assertIn("|Settings|", s["menu"])
        self.assertIn("|Language|English|", s["reset"])
        self.assertIn("|Settings|", s["menu2"])
        flash = bytearray(b"\xff"*(16 << 20))
        flash[0xFF0000:0xFF0008] = b"IOS1" + bytes([50, 0, 0, 0])
        write(self.flash, flash)
        s = self.run_fw("s:menu")
        self.assertIn("BACKLIGHT 50", self.out)
        self.assertIn("系统设置", s["menu"])

    def test_all_languages(self):
        """每种语言走遍所有页面：固定文字都不能被截断，字库不能缺字。"""
        import json
        strings = json.loads(read(os.path.join(ROOT, "tools", "strings.json")))
        codes = list(strings["亮度"])
        os.makedirs(os.path.join(OUT, "lang"))
        pages = ("s:menu o s:set b n o s:root n n o s:act n o s:info b o n n o s:del b b "
                 "n o s:hw n n n n n n n n n n n n o s:hw2 b "
                 "n o s:prog o s:run n o s:done b n o s:e1 b n o s:e2 b n o s:e3 b n o s:e4 b b "
                 "p p o s:root2 x o s:nocard b")
        for i, code in enumerate(codes, 1):
            with self.subTest(code):
                if os.path.exists(self.flash):
                    os.remove(self.flash)
                shutil.copy(os.path.join(OUT, "lang.img"), self.img)
                self.run_fw("o o s:list " + "n "*i + "o s:x b")
                s = self.run_fw(pages)
                self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
                self.assertFalse(re.search("[\u4e00-\u9fff]", s["menu"] + s["set"].split("Language")[1][20:])
                                 and code not in ("zh-Hant", "ja"), "还有中文")
                if code in ("en", "es", "pt", "fr", "ru", "de", "vi", "it", "ko"):
                    for page, key in (("menu", "文件管理"), ("set", "亮度"), ("act", "查看文本"), ("hw", "处理器"),
                                      ("e1", "芯片型号不符：本板是 LFE5U-25F。"), ("nocard", "取消")):
                        self.assertIn(re.sub(r"[ |]", "", strings[key][code]), re.sub(r"[ |]", "", s[page]), page)
                for n in s:
                    os.replace(os.path.join(OUT, n + ".ppm"), os.path.join(OUT, "lang", f"{code}_{n}.ppm"))

    def test_strings_complete(self):
        """源码里的界面文字都有译文，译文里没有多余的条目。"""
        import json
        keys, used = set(json.loads(read(os.path.join(ROOT, "tools", "strings.json")))), set()
        for f in ("main", "ui", "fs", "app_settings", "app_files", "app_hardware", "app_programs"):
            src = re.sub(r"/\*.*?\*/", "", read(os.path.join(FW, f + ".c")).decode(), flags=re.S)
            for lit in re.findall(r'"((?:[^"\\]|\\.)*)"', src):
                if re.search(r"[^\x00-\x7f]", lit):
                    used.add(lit.replace("\\n", "\n"))
        used.add("USB 传文件")
        self.assertEqual(used, keys)

    def test_browse(self):
        s = self.run_fw("n o s:root n o s:docs o s:sub b s:up b s:root2 b s:menu")
        self.assertEqual(s["root"].split("|")[1:],
                         ["/", "按下：打开　K0：上一级", "bit", "目录 >", "文档", "目录 >",
                          "readme.txt", f"{len(FILES['readme.txt'])} B", "二进制.dat", "256 B", "空文件.txt", "0 B"])
        self.assertIn("深层文件名", s["sub"])
        self.assertIn("|/文档/子目录|", s["sub"])
        self.assertIn("|/文档|", s["up"])
        self.assertIn("Icepi Zero", s["menu"])

    def test_text(self):
        s = self.run_fw("n o n n o s:act o s:text n n n s:scroll b o n o s:info b "
                        "n o o s:bin b n o o s:empty")
        self.assertNotIn("运行", s["act"])
        self.assertIn("第一行：中文文本。", s["text"])
        self.assertNotIn("第一行", s["scroll"])
        self.assertIn("路径：/readme.txt", s["info"])
        self.assertIn("不是文本文件", s["bin"])
        self.assertIn("空文件", s["empty"])

    def test_delete(self):
        # 默认选"取消"：不删除
        s = self.run_fw("n o n n o n n o s:ask o s:list")
        self.assertIn("删除后不能恢复", s["ask"])
        self.assertIn("readme.txt", s["list"])
        s = self.run_fw("n o n n o n n o n o s:list")
        self.assertNotIn("readme.txt", s["list"])
        self.assertIn("二进制.dat", s["list"])
        s = self.run_fw("n o s:list")  # 重新挂载后仍然没有
        self.assertNotIn("readme.txt", s["list"])

    def test_no_card(self):
        s = self.run_fw("x n o s:none n o s:still X n o s:ok")
        self.assertIn("没有检测到 SD 卡", s["none"])
        self.assertIn("没有检测到 SD 卡", s["still"])
        self.assertIn("readme.txt", s["ok"])
        s = self.run_fw("n o x o s:pulled b s:menu")
        self.assertIn("没有检测到 SD 卡", s["pulled"])
        self.assertIn("Icepi Zero", s["menu"])

    def test_hardware(self):
        s = self.run_fw("n n o s:hw " + "n " * 12 + "o s:hw2 b")
        self.assertIn("|SDRAM|32 MB", s["hw"])
        self.assertIn("|SD 卡容量|64 MB", s["hw"])
        self.assertIn("LED 0 亮", s["hw2"])
        self.assertIn("LEDS 1", self.out)
        s = self.run_fw("x n n o s:nosd")
        self.assertIn("无卡或不可读", s["nosd"])

    def test_run(self):
        s = self.run_fw("p o s:list o s:ask n o s:after")
        self.assertNotIn("忽略", s["list"])
        self.assertIn("写入后重启进入", s["ask"])
        self.assertIn("REBOOT", self.out)
        self.assertIn("检查飞线", s["after"])  # 电脑端不会真的重启
        body = GOOD[GOOD.index(b"\xff\xff\xbd\xb3"):]
        self.assertEqual(self.flash_data(APP, 256 + len(body)), b"\xff"*256 + body)
        # 分区之外没有动过
        self.assertEqual(set(self.flash_data(0, APP)), {0xFF})
        self.assertEqual(set(self.flash_data(APP + 0x200000, 0x1000000)), {0xFF})

    def test_run_from_files(self):
        self.run_fw("n o o o s:menu o n o")
        self.assertIn("REBOOT", self.out)

    def test_run_cancel(self):
        self.run_fw("p o o o s:x")
        self.assertNotIn("REBOOT", self.out)
        self.assertEqual(set(self.flash_data(APP, 0x200000)), {0xFF})

    def test_run_rejected(self):
        for down, msg in ((1, "芯片型号不符"), (2, "文件不完整"), (3, "不是 ECP5 比特流"), (4, "超过 2 MB")):
            s = self.run_fw("p o " + "n " * down + "o s:reject" + str(down))
            self.assertIn(msg, s["reject" + str(down)])
            self.assertNotIn("REBOOT", self.out)
            self.assertEqual(set(self.flash_data(APP, 0x200000)), {0xFF})

    def test_run_card_pulled(self):
        for sectors in (100, 700):  # 写入时、校验时拔卡
            s = self.run_fw(f"p o o n f:{sectors} o s:pulled")
            self.assertIn("没有重启", s["pulled"])
            self.assertNotIn("REBOOT", self.out)

    def test_run_corrupt(self):
        s = self.run_fw("p o o n c o s:corrupt")
        self.assertIn("校验不一致", s["corrupt"])
        self.assertNotIn("REBOOT", self.out)

    @classmethod
    def tearDownClass(cls):
        try:
            from PIL import Image
        except ImportError:
            return
        for p in [os.path.join(d, f) for d in (OUT, os.path.join(OUT, "lang")) if os.path.isdir(d) for f in os.listdir(d)]:
            if p.endswith(".ppm"):
                Image.open(p).save(p[:-4] + ".png")
                os.remove(p)


if __name__ == "__main__":
    unittest.main()
