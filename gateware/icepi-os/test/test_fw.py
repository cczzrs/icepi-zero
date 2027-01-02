"""固件在电脑端运行：用脚本操作界面，检查屏幕文字、SD 卡和 Flash 的结果。

运行：python3 test/test_fw.py
截图存到 build/host/*.png（需要 Pillow，没有则跳过）。
"""

import hashlib
import http.server
import json
import os
import random
import re
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import unittest
import urllib.parse
import zlib

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
import mkrelease
from mkrelease import make_manifest

try:
    import PIL
except ImportError:
    PIL = None

HERE  = os.path.dirname(os.path.abspath(__file__))
ROOT  = os.path.dirname(HERE)
FW    = os.path.join(ROOT, "firmware")
OUT   = os.environ.get("FW_OUT", os.path.join(ROOT, "build", "host"))  # 不同目录可以同时运行
LITEX = os.environ.get("LITEX", os.path.expanduser("~/litex"))
FATFS = os.path.join(LITEX, "litex/litex/soc/software/libfatfs")
EXE   = os.path.join(OUT, "fw")

APP = 0x400000

SD = "n o o n n o "  # 主菜单 → 文件管理 → Icepi Zero → TF Card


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


ESP_SIZE = 1 << 20


def esp_app(size, seed):
    """ESP32-S3 的应用映像：E9 开头，芯片编号 9。"""
    return b"\xe9\x05\x02\x20" + bytes(8) + b"\x09\x00" + random.Random(seed).randbytes(size - 14)


def esp_merged(size, seed, text=b""):
    """整片映像：0x8000 处有分区表。"""
    d = bytearray(esp_app(size, seed))
    d[0x8000:0x8002] = b"\xaa\x50"
    d[0x2000:0x2000 + len(text)] = text
    d[0x20000:0x30000] = b"\xff"*0x10000  # 有一整块空白
    return bytes(d)


AGENT = esp_merged(300000, 1, b"icepi-agent 7 1.0.0\0")
ESP_FILES = {
    "esp32/a-agent.bin": AGENT,
    "esp32/b-app.bin": esp_app(100001, 2),
    "esp32/c-esp32.bin": b"\xe9" + bytes(20000),
    "esp32/d-big.bin": esp_app(0xF1000, 3),
    "esp32/e.txt": b"x",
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
    conf, n = re.subn(r"(#define FF_MIN_GPT\s+)\w+", r"\g<1>0x30000", conf)  # 96 MB 起用 GPT 分区表
    assert n == 1
    write(os.path.join(OUT, "ffconf.h"), conf.encode())
    write(os.path.join(OUT, "resources.h"), (
        '#define RES_VERSION "1.0.0"\n#define RES_CLOCK_MHZ 50\n#define RES_SDRAM_MB 32\n#define RES_FLASH_MB 16\n'
        '#define RES_LUT "9000 / 24288"\n#define RES_FF "3700 / 24288"\n#define RES_BRAM "50 / 56"\n').encode())
    cc = ["cc", "-g", "-O1", "-Wall", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
          "-I", OUT, "-I", FW]
    objs = []
    for src, extra in [("main.c", ["-Dmain=firmware_main"]), ("gfx.c", ["-Dgfx_text=gfx_text_real", "-Dgfx_flush=gfx_flush_real", "-Dgfx_small=gfx_small_real"]),
                       ("ui.c", []), ("fs.c", []), ("file.c", []), ("drive.c", []), ("clock.c", []), ("image.c", []), ("png.c", []), ("jpeg.c", []), ("usb.c", []), ("lang.c", []), ("strings.c", []), ("app_settings.c", []), ("app_files.c", []), ("app_edit.c", []),
                       ("app_hardware.c", []), ("app_programs.c", []), ("app_monitor.c", []), ("app_record.c", []), ("store.c", []), ("app_system.c", []), ("sha256.c", []),
                       ("app_esp32.c", []), ("esp32.c", []), ("usbhost.c", []), ("font.S", []),
                       (os.path.join(OUT, "ff.c"), []), (os.path.join(OUT, "ffunicode.c"), []),
                       (os.path.join(HERE, "hal_host.c"), []), (os.path.join(HERE, "esp32_model.c"), []), (os.path.join(HERE, "disk_model.c"), [])]:
        obj = os.path.join(OUT, os.path.basename(src) + ".o")
        subprocess.run(cc + extra + ["-c", src, "-o", obj], cwd=FW, check=True)
        objs.append(obj)
    for src in ("test/serve_glue.cpp", "esp32/src/serve.cpp", "test/drive_glue.cpp", "esp32/src/drive.cpp"):
        obj = os.path.join(OUT, os.path.basename(src) + ".o")
        subprocess.run(["c++", "-std=c++17", "-g", "-O1", "-Wall", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", os.path.join(HERE, "arduino"), "-c", os.path.join(ROOT, src), "-o", obj], check=True)
        objs.append(obj)
    subprocess.run(["c++", *cc[1:6], *objs, "-o", EXE], check=True)


def make_image(files, image, mkfs="--mkfs"):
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
    subprocess.run([EXE, mkfs, image, "-"],
                   input="\n".join(lines).encode() + b"\n", check=True)


def setUpModule():
    build()
    make_image(FILES, os.path.join(OUT, "base.img"))
    make_image({"a.txt": b"hello\n", "bit/a.bit": GOOD, "bit/b.bit": FILES["bit/b_45f.bit"], "bit/c.bit": GOOD[:200000],
                "bit/d.bit": FILES["bit/d_text.bit"], "bit/e.bit": FILES["bit/e_big.bit"]}, os.path.join(OUT, "lang.img"))
    make_image(ESP_FILES, os.path.join(OUT, "esp_sd.img"))
    os.makedirs(os.path.join(OUT, "lang"))


PASSES = [(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2)]
CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}


def make_png(w, h, color=2, depth=8, interlace=False, level=6, strategy=0, seed=1, noise=True):
    """返回 PNG 和它在黑底上应有的颜色 [(r, g, b)]。每行轮流用五种预测。没有噪点的压缩后多是长片段。"""
    rnd, top, n = random.Random(seed), (1 << depth) - 1, CHANNELS[color]
    palette = [tuple(rnd.randrange(256) for _ in range(4)) for _ in range(top + 1 if color == 3 else 0)]
    wave = lambda x, y, c: (x*(c + 1)*top//w + y*top//h + (rnd.randrange(max(top//16, 2)) if noise else 0)) % (top + 1)
    px   = [[[wave(x, y, c) for c in range(n)] for x in range(w)] for y in range(h)]
    want = []
    for row in px:
        for p in row:
            v = palette[p[0]] if color == 3 else [c >> 8 if depth == 16 else c*255//top for c in p]
            a = v[-1] if color in (3, 4, 6) else 255
            want.append(tuple(c*a//255 for c in (v[:3] if color & 2 else v[:1]*3)))
    raw, bpp = b"", max(1, n*depth//8)
    for x0, y0, dx, dy in PASSES if interlace else [(0, 0, 1, 1)]:
        cols, above = range(x0, w, dx), None
        for k, y in enumerate(range(y0, h, dy) if cols else ()):
            samples = [c for x in cols for c in px[y][x]]
            line = (b"".join(c.to_bytes(2, "big") for c in samples) if depth == 16 else
                    int("".join(f"{c:0{depth}b}" for c in samples).ljust((len(samples)*depth + 7)//8*8, "0"), 2)
                    .to_bytes((len(samples)*depth + 7)//8, "big"))
            above = above or bytes(len(line))
            out   = bytearray([k % 5])
            for i, v in enumerate(line):
                a, b, c = line[i - bpp] if i >= bpp else 0, above[i], above[i - bpp] if i >= bpp else 0
                out.append(v - (0, a, b, (a + b)//2, min((a, b, c), key=lambda q: abs(a + b - c - q)))[k % 5] & 255)
            raw, above = raw + out, line
    z    = zlib.compressobj(level, zlib.DEFLATED, 15, 8, strategy)
    data = z.compress(raw) + z.flush()
    part = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    png  = b"\x89PNG\r\n\x1a\n" + part(b"IHDR", struct.pack(">2I5B", w, h, depth, color, 0, 0, interlace)) + part(b"tEXt", b"a\0b")
    if color == 3:
        png += part(b"PLTE", b"".join(bytes(p[:3]) for p in palette)) + part(b"tRNS", bytes(p[3] for p in palette))
    for i in range(0, len(data), 700):  # 分成多块，中间夹一个空块
        png += part(b"IDAT", data[i:i + 700]) + (part(b"IDAT", b"") if i == 0 else b"")
    return png + part(b"IEND", b""), want


def make_jpeg(w, h, mode="RGB", exif=1, **options):
    """返回 JPEG 和 Pillow 解出的颜色（已按拍摄方向转正，带上转正后的宽高）。"""
    import io
    from PIL import Image, ImageOps
    a, b = Image.linear_gradient("L").resize((w, h)), Image.radial_gradient("L").resize((w, h))
    im   = Image.merge("RGB", (a, b, a.transpose(Image.Transpose.ROTATE_180))).convert(mode)
    im.paste((200, 40, 90) if mode == "RGB" else 200, (0, 0, w//3 + 1, h//4 + 1))  # 看得出方向
    tags       = Image.Exif()
    tags[0x112] = exif
    out = io.BytesIO()
    im.save(out, "JPEG", exif=tags, **options)
    im = ImageOps.exif_transpose(Image.open(out)).convert("RGB")
    raw = im.tobytes()
    return out.getvalue(), (*im.size, list(zip(raw[::3], raw[1::3], raw[2::3])))


def on_screen(w, h, want):
    """缩小到整屏后每点的 RGB565，其余是黑色。"""
    ow, oh = (320, max(h*320//w, 1)) if w*240 > h*320 and w > 320 else (max(w*240//h, 1), 240) if h > 240 else (w, h)
    total  = {}
    for i, p in enumerate(want):
        t = total.setdefault((i//w*oh//h, i % w*ow//w), [0, 0, 0, 0])
        for c in range(3):
            t[c] += p[c]
        t[3] += 1
    out = [(0, 0, 0)]*(320*240)
    for (y, x), t in total.items():
        r, g, b = (c//t[3] for c in t[:3])
        out[((240 - oh)//2 + y)*320 + (320 - ow)//2 + x] = ((r >> 3)*255//31, (g >> 2)*255//63, (b >> 3)*255//31)
    return b"".join(map(bytes, out))


class FirmwareCase(unittest.TestCase):
    def setUp(self):
        self.img   = os.path.join(OUT, "sd.img")
        self.flash = os.path.join(OUT, "flash.img")
        shutil.copy(os.path.join(OUT, "base.img"), self.img)
        if os.path.exists(self.flash):
            os.remove(self.flash)

    def run_fw(self, script, **env):
        r = subprocess.run([EXE, self.img, self.flash, script], cwd=OUT, env={**os.environ, **env}, capture_output=True, timeout=60)
        out = r.stdout.decode(errors="replace")
        self.assertEqual(r.returncode, 0, out[-2000:] + r.stderr.decode(errors="replace")[-3000:])
        self.assertIn("END", out)
        self.out = out
        return dict(re.findall(r"^SCREEN (\S+) (.*)$", out, re.M))

    def flash_data(self, addr, n):
        with open(self.flash, "rb") as f:
            f.seek(addr)
            return f.read(n)

    def selected_row(self, shot):
        """选中行（白底）在屏上是第几行。"""
        data = read(os.path.join(OUT, shot + ".ppm"))[-320*240*3:]
        rows = [r for r in range(8) if data[((24 + r*24 + 2)*320 + 160)*3] > 200]
        self.assertEqual(len(rows), 1)
        return rows[0]


class TestFirmware(FirmwareCase):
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
        self.assertIn("监控板", s["p"].split("|")[1])

    def test_settings_default(self):
        self.run_fw("o n o o b")
        self.run_fw("o n n n n n n o s:x b")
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
        about = "n n n n n n n "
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
        s = self.run_fw("s:b0 o n n n n n n o s:reset b s:b1")
        self.assertTrue(all(x > 45 for x in self.icon_widths("b0")[0]))
        self.assertTrue(s["reset"].endswith("|关于|0-0.cc"))
        self.assertFalse(all(x > 45 for x in self.icon_widths("b1")[0]))

    def test_language_kept(self):
        """语言断电后还在；恢复默认不改语言；旧版 8 字节的设置能升级。"""
        self.run_fw("o o n n n n o s:x b")
        s = self.run_fw("s:menu o n n n n n n o s:reset b s:menu2")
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
        pages = ("s:menu o s:set n n n n n o s:zone b b n o s:addr o s:store o s:flash o s:part b b n o s:sdram b "
                 "n o s:root n n o s:act n o s:info b o n n o s:del b b b b "
                 "n o s:dev o s:hw n n n n n n n n n n n o s:hw2 b n o s:screen b b "
                 "n o s:prog n o s:run n o s:done b n o s:e1 b n o s:e2 b n o s:e3 b n o s:e4 b b "
                 "p p o o n n o s:root2 x o s:nocard b")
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
                    for page, key in (("menu", "文件管理"), ("set", "亮度"), ("act", "查看文本"), ("hw", "处理器"), ("screen", "驱动芯片"),
                                      ("e1", "芯片型号不符：本板是 LFE5U-25F。"), ("nocard", "取消")):
                        self.assertIn(re.sub(r"[ |]", "", strings[key][code]), re.sub(r"[ |]", "", s[page]), page)
                for n in s:
                    os.replace(os.path.join(OUT, n + ".ppm"), os.path.join(OUT, "lang", f"{code}_{n}.ppm"))

    def test_strings_complete(self):
        """源码里的界面文字都有译文，译文里没有多余的条目。"""
        import json
        keys, used = set(json.loads(read(os.path.join(ROOT, "tools", "strings.json")))), set()
        for f in ("main", "ui", "fs", "file", "drive", "app_settings", "app_files", "app_edit", "app_hardware", "app_programs", "app_esp32", "app_system", "app_monitor", "app_record", "store"):
            src = re.sub(r"/\*.*?\*/", "", read(os.path.join(FW, f + ".c")).decode(), flags=re.S)
            for lit in re.findall(r'"((?:[^"\\]|\\.)*)"', src):
                if re.search(r"[^\x00-\x7f]", lit):
                    used.add(lit.replace("\\n", "\n"))
        used.add("USB 传文件")
        self.assertEqual(used, keys)

    def test_browse(self):
        s = self.run_fw(SD + "s:root n o s:docs o s:sub b s:up b s:root2 b b b s:menu")
        self.assertEqual(s["root"].split("|")[1:],
                         ["TF Card", "按下：打开　长按：操作　K0：上一级", "bit", "目录 >", "文档", "目录 >",
                          "readme.txt", f"{len(FILES['readme.txt'])} B -", "二进制.dat", "256 B -", "空文件.txt", "0 B -"])
        self.assertIn("深层文件名", s["sub"])
        self.assertIn("|TF Card/文档/子目录|", s["sub"])
        self.assertIn("|TF Card/文档|", s["up"])
        self.assertIn("ICEPi OS", s["menu"])

    def test_text(self):
        s = self.run_fw(SD + "n n o s:act o s:text n n n s:scroll b o n o s:info b "
                        "n o o s:bin b n o o s:empty")
        self.assertNotIn("运行", s["act"])
        self.assertIn("第一行：中文文本。", s["text"])
        self.assertNotIn("第一行", s["scroll"])
        self.assertIn("路径：TF Card/readme.txt", s["info"])
        self.assertIn("不是文本文件", s["bin"])
        self.assertIn("空文件", s["empty"])

    def test_delete(self):
        # 默认选"取消"：不删除
        s = self.run_fw(SD + "n n o n n o s:ask o s:list")
        self.assertIn("删除后不能恢复", s["ask"])
        self.assertIn("readme.txt", s["list"])
        s = self.run_fw(SD + "n n o n n o n o s:list")
        self.assertNotIn("readme.txt", s["list"])
        self.assertIn("二进制.dat", s["list"])
        s = self.run_fw(SD + "s:list")  # 重新挂载后仍然没有
        self.assertNotIn("readme.txt", s["list"])

    def test_no_card(self):
        s = self.run_fw("x n o o s:pulled0 n n o s:none n o s:still X n o s:ok")
        self.assertIn("|TF Card|无卡或不可读", s["pulled0"])
        self.assertIn("没有检测到 SD 卡", s["none"])
        self.assertIn("没有检测到 SD 卡", s["still"])
        self.assertIn("readme.txt", s["ok"])
        s = self.run_fw(SD + "x o s:pulled b b b s:menu")
        self.assertIn("没有检测到 SD 卡", s["pulled"])
        self.assertIn("ICEPi OS", s["menu"])

    def test_hardware(self):
        s = self.run_fw("n n o s:list o s:hw " + "n "*11 + "o s:hw2 b n o s:screen b")
        self.assertEqual(s["list"].split("|")[1:], ["硬件资源", "按下：选择　K0：返回", "Icepi Zero", "",
                                                    "显示屏 2.4 TFT + EC11", "", "ESP32-S3", "未连接"])
        self.assertIn("|分辨率|320 x 240|驱动芯片|ST7789|接口|SPI 25 MHz|亮度|80%|旋钮计数|", s["screen"])
        self.assertIn("|Icepi Zero|转动：滚动　K0：返回|ICEPi OS|1.0.0|", s["hw"])
        self.assertIn("|SDRAM|32 MB", s["hw"])
        self.assertIn("|SD 卡容量|64 MB", s["hw"])
        self.assertIn("LED 0 亮", s["hw2"])
        self.assertIn("LEDS 1", self.out)
        s = self.run_fw("x n n o o s:nosd")
        self.assertIn("无卡或不可读", s["nosd"])

    def test_monitor(self):
        """监控板：各行的内容，停、换档、重新开始都发到监控板。"""
        s = self.run_fw("p o s:run o s:stop o n o s:rev n o s:one n o s:again b s:menu")
        rows = dict(zip(*[iter(s["run"].split("|")[3:])]*2))
        self.assertEqual(rows, {"状态": "运行中", "调用方式": "正序", "每帧后暂停": "0 秒", "重新开始": "", "速度": ">", "发送路径": ">",
                                "录制": ">", "内部频率": "200.000 MHz"})
        self.assertIn("|状态|已停止|", s["stop"])
        self.assertIn("|状态|运行中|调用方式|倒序|", s["rev"])
        self.assertIn("|每帧后暂停|1 秒|", s["one"])
        self.assertEqual(re.findall(r"^MON (\w+)", self.out, re.M), ["00", "01", "03", "0b", "8b"])
        self.assertIn("监控板", s["menu"])
        end = "n "*13
        s = self.run_fw("p o " + end + "s:good m:4 t:帧不对 n s:bad m:5 t:0x0A s:char m:6 t:0x00 s:none m:7 t:不可信 s:lost")
        self.assertIn('|已发请求|8589935552|已收帧|8589934592|每秒帧数|2019865|缓冲区|960 / 1024|最近内容|"zhong"|自检|全部正确|', s["good"] + "|")
        self.assertTrue(s["bad"].endswith('|自检|3 帧不对|第一次不对|"zhong" -> "zhonf"'), s["bad"])
        self.assertTrue(s["char"].endswith('|第一次不对|0x0A -> "A"'), s["char"])
        self.assertTrue(s["none"].endswith('|第一次不对|- -> 0x00'), s["none"])
        self.assertIn("|自检|不可信", s["lost"])
        s = self.run_fw("p o m:1 t:溢出 s:over o s:restart m:2 t:多根线 s:multi m:3 t:时钟 s:clock")
        for shot, text in (("over", "缓冲区溢出"), ("restart", "运行中"), ("multi", "多根线同时触发"), ("clock", "时钟未稳定")):
            self.assertIn(f"|状态|{text}|", s[shot])
        self.assertEqual(re.findall(r"^MON (\w+)", self.out, re.M), ["81"])  # 报错后按“状态”就是重新开始

    def test_monitor_languages(self):
        for i in range(1, 14):
            with self.subTest(i):
                if os.path.exists(self.flash):
                    os.remove(self.flash)
                self.run_fw("o o " + "n "*i + "o b")
                s = self.run_fw("p s:mon0 o s:mon1 m:1 i s:mon2 m:2 i s:mon3 m:3 i s:mon4 m:0 i o s:mon5 n o s:mon6 o s:mon7 o n o o o s:mon8 "
                                "m:4 i " + "n "*14 + "s:mon9 m:7 i s:mona")
                self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
                self.assertEqual(len({s[f"mon{k}"] for k in "12345"}), 5)  # 五种状态各不相同
                self.assertIn("->", s["mon9"])
                for n in s:
                    self.assertFalse(re.search("[\u4e00-\u9fff]", s[n]) and i > 2, "还有中文")
                    os.replace(os.path.join(OUT, n + ".ppm"), os.path.join(OUT, "lang", f"{i}_{n}.ppm"))

    def test_position_kept(self):
        """按下之后、从下一级返回之后，选中行仍在屏上原来的位置。"""
        # 硬件页滚到底，再往回两行：选中行在屏幕中间
        self.run_fw("n n o o " + "n "*11 + "p p s:a0 o s:a1 n n o s:a2")
        self.assertEqual([self.selected_row(x) for x in ("a0", "a1", "a2")], [5, 5, 7])
        # 文件：进入目录再返回，看属性再返回，删除最后一个
        make_image({f"d{i:02}/{k:02}.txt": b"x" for i in range(12) for k in range(12)}, self.img)
        s = self.run_fw(SD + "n "*11 + "p "*4 + "s:b0 o " + "n "*11 + "p "*3 + "s:c0 o n o s:info b s:c1 "
                        "n n n s:c2 o n n o n o s:c3 b s:b1")
        self.assertIn("路径：TF Card/d07/08.txt", s["info"])
        self.assertEqual([self.selected_row(x) for x in ("b0", "c0", "c1", "c2", "c3", "b1")], [3, 4, 4, 7, 7, 3])
        self.assertNotIn("11.txt", s["c3"])
        self.assertIn("|10.txt|", s["c3"])

    def test_usb_devices(self):
        """USB 口上接了别的设备自动多一行，拔掉就消失。"""
        wait = "s:x "*250
        s = self.run_fw("n n o s:none U " + wait + "s:one n n n s:sel o s:page b U " + wait + "s:gone")
        self.assertNotIn("USB", s["none"])
        self.assertIn("|Desk Lamp|USB 1", s["one"])
        self.assertIn("|Desk Lamp|按", s["page"].replace("转动：滚动", "按"))
        self.assertIn("|VID:PID|046d:c31c|接口|USB 1|速度|12 Mb/s", s["page"])
        self.assertNotIn("Desk", s["gone"])
        s = self.run_fw("n n o s:low n n n o s:page", FW_USB1="low")
        self.assertIn("|USB 设备|USB 1", s["low"])
        self.assertIn("|速度|1.5 Mb/s", s["page"])

    def test_run(self):
        s = self.run_fw("n n n o s:list n o s:ask n o s:after")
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
        self.run_fw(SD + "o o s:menu o n o")
        self.assertIn("REBOOT", self.out)

    def test_run_cancel(self):
        self.run_fw("n n n o n o o s:x")
        self.assertNotIn("REBOOT", self.out)
        self.assertEqual(set(self.flash_data(APP, 0x200000)), {0xFF})

    def test_run_rejected(self):
        for down, msg in ((1, "芯片型号不符"), (2, "文件不完整"), (3, "不是 ECP5 比特流"), (4, "超过 2 MB")):
            s = self.run_fw("n n n o n " + "n " * down + "o s:reject" + str(down))
            self.assertIn(msg, s["reject" + str(down)])
            self.assertNotIn("REBOOT", self.out)
            self.assertEqual(set(self.flash_data(APP, 0x200000)), {0xFF})

    def test_run_card_pulled(self):
        for sectors in (100, 700):  # 写入时、校验时拔卡
            s = self.run_fw(f"n n n o n o n f:{sectors} o s:pulled")
            self.assertIn("没有重启", s["pulled"])
            self.assertNotIn("REBOOT", self.out)

    def test_run_corrupt(self):
        s = self.run_fw("n n n o n o n c o s:corrupt")
        self.assertIn("校验不一致", s["corrupt"])
        self.assertNotIn("REBOOT", self.out)


class TestESP32(FirmwareCase):
    """ESP32-S3 是 esp32_model.c 里的模型。"""
    ENTER = "n n o n n o "

    def setUp(self):
        super().setUp()
        self.esp = os.path.join(OUT, "esp.img")
        shutil.copy(os.path.join(OUT, "esp_sd.img"), self.img)
        self.set_esp(AGENT)

    def set_esp(self, data):
        write(self.esp, data.ljust(ESP_SIZE, b"\xff"))

    def run_esp(self, script, **env):
        return self.run_fw(self.ENTER + script, FW_ESP=self.esp, **env)

    def test_absent(self):
        s = self.run_fw("n n o n n s:hw o s:none b s:back")
        self.assertIn("|ESP32-S3|未连接", s["hw"])
        self.assertIn("没有检测到 ESP32-S3", s["none"])
        self.assertIn("|ESP32-S3|未连接", s["back"])
        # 别的设备接在 1 号口时，仍能找到 2 号口上的 ESP32-S3
        s = self.run_fw("n n o s:both n n o s:esp", FW_ESP=self.esp, FW_USB1="full")
        self.assertIn("|ESP32-S3|已连接|Desk Lamp|USB 1", s["both"])
        self.assertIn("|配套程序|1.0.0|", s["esp"])
        s = self.run_esp("s:other", FW_ESP_ID="1a86:7523")
        self.assertIn("1a86:7523", s["other"])

    def test_no_agent(self):
        """没有配套程序：Wi-Fi 等页面说明原因，烧录后可用。"""
        self.set_esp(b"")
        s = self.run_esp("s:menu n o s:wifi b n n n n o o n o s:done b s:after")
        self.assertIn("|配套程序|没有|", s["menu"])
        self.assertIn("icepi-agent.bin", s["wifi"])
        self.assertIn("已写入并校验", s["done"])
        self.assertIn("|配套程序|1.0.0|", s["after"])
        self.assertEqual(read(self.esp), AGENT.ljust(ESP_SIZE, b"\xff"))
        self.assertIn("ESP APP", self.out)
        self.assertIn("MD5 " + hashlib.md5(AGENT).hexdigest(), self.out)

    def test_burn_app(self):
        """只有应用的 .bin 写到 0x10000，其他内容不动；从文件管理里也能烧。"""
        app  = ESP_FILES["esp32/b-app.bin"]
        want = bytearray(read(self.esp))
        want[0x10000:0x10000 + 0x19000] = app.ljust(0x19000, b"\xff")
        s = self.run_esp("n n n n n o s:list n o s:ask n o s:done")
        self.assertNotIn("e.txt", s["list"])
        self.assertIn("0x10000", s["ask"])
        self.assertIn("已写入并校验", s["done"])
        self.assertEqual(read(self.esp), want)
        self.set_esp(AGENT)
        s = self.run_fw(SD + "o n o s:act o n o s:done b b b b s:addr", FW_ESP=self.esp)
        self.assertIn("烧录到 ESP32-S3", s["act"])
        self.assertIn("|ESP32-S3|Wi-Fi 未连接", s["addr"])  # 复位后重新连上
        self.assertIn("已写入并校验", s["done"])
        self.assertEqual(read(self.esp), want)

    def test_burn_rejected(self):
        before = read(self.esp)
        s = self.run_esp("n n n n n o n n o s:chip b o n n n o n o s:big b o o o s:cancel")
        self.assertIn("不是 ESP32-S3 的程序", s["chip"])
        self.assertIn("文件比 ESP32-S3 的 Flash 大", s["big"])
        self.assertEqual(read(self.esp), before)

    def test_burn_failures(self):
        s = self.run_esp("n n n n n o o n e o s:bad")
        self.assertIn("校验不一致", s["bad"])
        self.assertIn("ESP APP", self.out)  # 失败后也离开下载模式
        s = self.run_esp("n n n n n o o n f:200 o s:card")
        self.assertIn("读取失败", s["card"])
        s = self.run_esp("n n n n n o o n u o s:gone b s:menu")
        self.assertIn("进不了下载模式", s["gone"])
        self.assertIn("没有检测到 ESP32-S3", s["menu"])

    def test_backup(self):
        """备份后写入别的程序，再用备份恢复。"""
        s = self.run_esp("n n n n n n o s:saved b s:after")
        self.assertIn("/esp32/backup-1.bin，1 MB", s["saved"])
        self.assertIn("|配套程序|1.0.0|", s["after"])
        self.run_esp("n n n n n o n o n o")
        self.assertNotEqual(read(self.esp), AGENT.ljust(ESP_SIZE, b"\xff"))
        s = self.run_esp("n n n n n o s:list n n o s:ask n o s:done")
        self.assertIn("|backup-1.bin|1024 KB", s["list"])
        self.assertIn("backup-1.bin\n从 0x0 写起".split("\n")[0], s["ask"])
        self.assertIn("已写入并校验", s["done"])
        self.assertEqual(read(self.esp), AGENT.ljust(ESP_SIZE, b"\xff"))

    def test_wifi(self):
        password = "o " + "n "*26 + "o " + "p "*26 + "o " + "n "*62 + "o s:typed " + "n "*36 + "s:end o "
        s = self.run_esp("n o s:off o s:scan o s:ask " + password + "s:on b s:menu")
        self.assertIn("|网络|未连接|", s["off"])
        self.assertIn("|家里|  -48 dBm|Guest 1|开放  -71 dBm", s["scan"])
        self.assertIn("|aAa |", s["typed"])
        self.assertIn("|网络|家里|IP 地址|192.168.1.23|信号|-48 dBm|", s["on"])
        self.assertIn("|Wi-Fi|家里|", s["menu"])
        s = self.run_esp("n o o o o p o s:wrong b n s:list n o n o o s:open")  # 密码只有一个 a；再连开放的
        self.assertIn("没有连上", s["wrong"])
        s = self.run_esp("n o o n o s:open n o n o s:left")
        self.assertIn("|网络|Guest 1|", s["open"])
        self.assertIn("|网络|未连接|", s["left"])

    def test_pins(self):
        s = self.run_esp("n n o s:pins n n o s:mode p p o s:high o s:again o s:low o n n n o s:up")
        self.assertIn("|GPIO 0|未设置|GPIO 1|未设置|", s["pins"])
        self.assertIn("|GPIO 2|按下", s["mode"])
        self.assertIn("|GPIO 2|输出  1|", s["high"])
        self.assertIn("|GPIO 2|输出  0|", s["low"])
        self.assertIn("|GPIO 2|输入（上拉）  1|", s["up"])
        self.assertEqual(re.findall(r"^PIN.*", self.out, re.M), ["PIN 2 1", "PIN 2 0", "PIN 2 u"])

    def test_terminal(self):
        s = self.run_esp("n n n o s:empty o o o p o " + "s:later "*60 + "b s:menu")
        self.assertIn("|> aa|aa", s["later"])
        self.assertIn("|配套程序|1.0.0|", s["menu"])

    def test_link(self):
        s = self.run_esp("n n n n o s:ok b e o s:bad")
        self.assertIn("往返 256 KB，错 0 字节", s["ok"].replace("|", ""))
        self.assertIn("错 1 字节", s["bad"].replace("|", ""))

    def test_restart(self):
        s = self.run_esp("n n n n n n n o s:x")
        self.assertIn("ESP reset APP", self.out)
        self.assertIn("|配套程序|1.0.0|", s["x"])

    def test_errors(self):
        """USB 时常丢包、出错、重发：结果仍然正确。"""
        for every in ("7", "10"):
            self.set_esp(AGENT)
            self.run_esp("n n n n o s:link b n n o s:saved b p o n o n o s:done", FW_ESP_ERRORS=every)
            s = dict(re.findall(r"^SCREEN (\S+) (.*)$", self.out, re.M))
            self.assertIn("错 0 字节", s["link"].replace("|", ""))
            self.assertIn("backup-", s["saved"])
            self.assertIn("已写入并校验", s["done"])

    def test_all_languages(self):
        """每种语言走遍 ESP32-S3 的页面：文字不能被截断，字库不能缺字。"""
        pages = ("s:esp o s:run b n o s:wifi o s:ap o s:key o p o s:wrong b b n o s:pins o s:mode b b "
                 "n o s:term o s:send b b n o s:link b n o s:burn o s:ask n o s:done b "
                 "o n n o s:chip b o n n n o n o s:big b n o s:saved b u n o s:none b s:hw")
        for i in range(1, 14):
            with self.subTest(i):
                if os.path.exists(self.flash):
                    os.remove(self.flash)
                shutil.copy(os.path.join(OUT, "esp_sd.img"), self.img)
                self.set_esp(AGENT)
                self.run_fw("o o " + "n "*i + "o b")
                s = self.run_esp(pages)
                self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
                for page, text in (("wifi", "IP"), ("ap", "Guest 1"), ("key", "|a|b|c|"), ("pins", "|GPIO 0|"),
                                   ("mode", "GPIO 0|"), ("send", "|a|b|c|"), ("link", "256"), ("burn", "a-agent.bin"),
                                   ("ask", "0x0"), ("saved", "backup-1.bin")):
                    self.assertIn(text, s[page], page)
                for n in s:
                    os.replace(os.path.join(OUT, n + ".ppm"), os.path.join(OUT, "lang", f"esp{i}_{n}.ppm"))


class TestFiles(FirmwareCase):
    """文件管理的前两级，以及 Flash、SDRAM、ESP32-S3、网络主机的内容。"""
    TIME = 1798513773  # 2026-12-29 03:09:33 UTC
    WAIT = "s:x "*250

    def setUp(self):
        super().setUp()
        self.esp = os.path.join(OUT, "esp.img")
        self.net = os.path.join(OUT, "net")
        write(self.esp, AGENT.ljust(ESP_SIZE, b"\xff"))
        shutil.rmtree(self.net, ignore_errors=True)
        pictures = os.path.join(self.net, "192.168.1.50", "files", "图片")
        os.makedirs(pictures)
        os.makedirs(os.path.join(self.net, "192.168.1.50", "denied"))
        write(os.path.join(pictures, "a b.png"), b"x"*3000)
        os.utime(os.path.join(pictures, "a b.png"), (0, self.TIME))

    def run_net(self, script, **env):
        return self.run_fw(script, **{"FW_ESP": self.esp, "FW_NET": self.net, "FW_TIME": str(self.TIME), **env})

    def rows(self, screen):
        cells = screen.split("|")[3:]
        return dict(zip(cells[::2], cells[1::2]))

    def test_board(self):
        """没接 ESP32-S3：只有本机；不知道时间时显示 -。"""
        s = self.run_fw("n o s:addr o s:store o s:flash o s:info b b n o s:sdram b b b s:menu")
        self.assertEqual(s["addr"].split("|")[1:], ["文件管理", "按下：打开　K0：返回", "Icepi Zero", ""])
        self.assertEqual(self.rows(s["store"]), {"Flash": "16 MB", "SDRAM": "32 MB", "TF Card": "64 MB"})
        self.assertEqual(self.rows(s["flash"]), {"系统比特流": "2 MB -", "系统固件": "2 MB -", "程序区": "2 MB -",
                                                 "系统设置": "64 KB -"})
        self.assertIn("路径：Icepi Zero/Flash/系统比特流|大小：2097152 字节|更新：-|只读：是", s["info"])
        self.assertEqual(self.rows(s["sdram"]), {"系统固件": "2 MB -", "屏幕画面": "150 KB -", "录制用的内存": "8 MB -", "空闲": "21 MB -"})
        self.assertIn("ICEPi OS", s["menu"])

    def test_network(self):
        s = self.run_net("n o s:addr n o s:esp o s:parts b b n o s:shares n o s:uno o s:pic o s:act n o s:info b b s:up b b s:addr2")
        self.assertEqual(self.rows(s["addr"]), {"Icepi Zero": "", "ESP32-S3": "192.168.1.23", "NAS-BOX": "192.168.1.50"})
        self.assertEqual(self.rows(s["esp"]), {"Flash": ""})
        self.assertEqual(self.rows(s["parts"]), {"nvs": "20 KB -", "app0": "1 MB 26-12-29"})
        self.assertIn("|NAS-BOX|", s["shares"])
        self.assertEqual(list(self.rows(s["shares"])), ["denied", "files"])
        self.assertIn("|NAS-BOX/files/图片|", s["pic"])
        self.assertEqual(self.rows(s["pic"]), {"a b.png": "2 KB 26-12-29"})
        self.assertEqual(list(self.rows(s["act"])), ["查看图像", "属性"])  # 网络上的文件只能看
        self.assertIn("NAS-BOX/files/图片/a b.png", s["info"].replace("|路径：", ""))
        self.assertIn("更新：2026-12-29 03:09", s["info"])
        self.assertIn("|NAS-BOX/files|", s["up"])
        self.assertEqual(self.rows(s["addr2"]), self.rows(s["addr"]))

    def test_long_names(self):
        """只有末尾不同的长名称要分得清，不超出宽度。"""
        d = os.path.join(self.net, "192.168.1.50", "files", "图片")
        for name in ("ov9281-20261228-190933-3503.png", "ov9281-20261228-190935-3630.png", "一二三四五六七八九十甲乙丙丁.txt"):
            write(os.path.join(d, name), b"")
        s = self.run_net("n o n n o n o o s:pic")
        self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
        names = list(self.rows(s["pic"]))
        self.assertIn("一二三四五六…乙丙丁.txt", names)
        self.assertTrue(any(n.endswith("-3503.png") for n in names) and any(n.endswith("-3630.png") for n in names), names)

    def screen(self, shot):
        return read(os.path.join(OUT, shot + ".ppm"))[-320*240*3:]

    def test_images(self):
        """各种 PNG 都与 Python 算出的画面逐像素一致；看完选中行不动。"""
        kinds = [(50, 40, dict(color=c, depth=d, interlace=i)) for c, depths in
                 {0: (1, 2, 4, 8, 16), 2: (8, 16), 3: (1, 2, 4, 8), 4: (8, 16), 6: (8, 16)}.items() for d in depths for i in (0, 1)]
        kinds += [(700, 300, dict(color=0)), (300, 700, dict(interlace=1)), (321, 240, {}), (1, 500, {}), (3, 2, dict(interlace=1)),
                  # 一行分成多段；最宽的；解压后超过 1 MB
                  (2600, 8, {}), (2600, 8, dict(color=6)), (2600, 8, dict(color=6, depth=16)), (16384, 2, dict(color=6, depth=16)),
                  (1500, 200, dict(color=6)), *((400, 200, dict(color=c, noise=False)) for c in (0, 2, 4, 6)),
                  (100, 90, dict(level=0)), (100, 90, dict(strategy=zlib.Z_FIXED)), (100, 90, dict(strategy=zlib.Z_HUFFMAN_ONLY))]
        files, want = {}, []
        for i, (w, h, k) in enumerate(kinds):
            files[f"{i:02}.png"], pixels = make_png(w, h, **k)
            want.append(on_screen(w, h, pixels))
        make_image(files, self.img)
        self.run_fw(SD + "".join(f"o o i s:i{i} b n " for i in range(len(kinds))) + "s:list")
        for i, k in enumerate(kinds):
            self.assertEqual(self.screen(f"i{i}"), want[i], k)
        self.assertEqual(self.selected_row("list"), 7)

    def assertClose(self, shot, want, limit=5, msg=None):
        """画面与 want 每个分量平均相差不到 limit：JPEG 各家解出的值允许差一点。"""
        got = self.screen(shot)
        self.assertLess(sum(abs(a - b) for a, b in zip(got, want))/len(want), limit, msg)

    @unittest.skipUnless(PIL, "需要 Pillow")
    def test_jpeg(self):
        """基线式和渐进式、各种采样、大小和拍摄方向，与 Pillow 的结果对比。"""
        kinds = [(300, 200, dict(progressive=p, subsampling=c)) for p in (False, True) for c in (0, 1, 2)]
        kinds += [(w, h, dict(progressive=p, mode=m)) for w, h in ((1, 1), (17, 300), (700, 500), (1400, 900), (2700, 1700))
                  for p, m in ((False, "RGB"), (True, "RGB"), (True, "L"))]
        kinds += [(500, 300, dict(exif=o, progressive=o % 2 == 0)) for o in range(1, 9)]
        kinds += [(300, 200, dict(restart_marker_blocks=7)), (300, 200, dict(quality=100, optimize=True)), (300, 200, dict(quality=5))]
        files, want = {}, []
        for i, (w, h, k) in enumerate(kinds):
            files[f"{i:02}.{'jpg' if i % 2 else 'JPEG'}"], pixels = make_jpeg(w, h, **k)
            want.append(on_screen(*pixels))
        make_image(files, self.img)
        self.run_fw(SD + "".join(f"o o i s:j{i} b n " for i in range(len(kinds))))
        for i, k in enumerate(kinds):
            self.assertClose(f"j{i}", want[i], msg=k)

    def test_network_view(self):
        """网络上的图像和文本；中断、取消之后还能继续用。"""
        d = os.path.join(self.net, "192.168.1.50", "files", "图片")
        png, pixels = make_png(640, 400, color=0)
        write(os.path.join(d, "a b.png"), png)
        write(os.path.join(d, "b.md"), "# 标题\n正文".encode())
        write(os.path.join(d, "c.txt"), b"0123456789\n"*10000)
        write(os.path.join(d, "d.png"), png[:5000])
        enter = "n o n n o n o o "
        s = self.run_net(enter + "o o i s:png b n o o s:md b n o o s:long " + "n "*30 + "s:scroll b n o o i s:bad b s:list")
        self.assertEqual(self.screen("png"), on_screen(640, 400, pixels))
        self.assertIn("|b.md|", s["md"])
        self.assertIn("|# 标题|正文", s["md"])
        self.assertIn("|0123456789|", s["long"])
        self.assertIn("READ 65536", self.out)
        self.assertIn("文件已损坏", s["bad"].replace("|", ""))
        self.assertEqual(list(self.rows(s["list"])), ["a b.png", "b.md", "c.txt", "d.png"])
        s = self.run_net(enter + "o o t:请检查 s:cut b s:list", FW_NET_CUT="3000")
        self.assertIn("请检查网络", s["cut"])
        self.assertIn("|b.md|", s["list"])

    def test_view_card(self):
        """卡上的 PNG：先列“查看图像”，仍可删除；看到一半拔卡说明原因。"""
        png, _ = make_png(640, 400, seed=2)
        make_image({"a.PNG": png, "b.png": b"hello"}, self.img)
        s = self.run_fw(SD + "o s:act b n o o i s:bad b p o f:200 o i s:pulled")
        self.assertEqual(list(self.rows(s["act"])), ["查看图像", "属性", "删除", "复制到 USB 盘"])
        self.assertIn("格式不支持", s["bad"])
        self.assertIn("请检查 SD 卡", s["pulled"])

    def test_damaged_images(self):
        """改坏的图像：不能越界或卡住（由 ASan 和超时发现）。"""
        exe = os.path.join(OUT, "image_fuzz")
        subprocess.run(["cc", "-g", "-O1", "-Wall", "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-I", FW,
                        os.path.join(HERE, "image_fuzz.c"), *(os.path.join(FW, f) for f in ("image.c", "png.c", "jpeg.c")), "-o", exe], check=True)
        good = [make_png(60, 50, **k)[0] for k in (dict(color=0), dict(color=3, depth=4, interlace=1), dict(color=6, depth=16),
                                                   dict(strategy=zlib.Z_FIXED))] + [make_png(1200, 6, color=6)[0]]
        if PIL:
            good += [make_jpeg(100, 70, **k)[0] for k in (dict(), dict(progressive=True), dict(progressive=True, subsampling=0, exif=6),
                                                          dict(restart_marker_blocks=3))]
        for i, data in enumerate(good):
            path = os.path.join(OUT, "fuzz.img")
            write(path, data)
            r = subprocess.run([exe, path, "1500", str(i)], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stderr[-3000:])
            self.assertRegex(r.stdout, r"原样 0")

    def test_network_errors(self):
        """要密码的说明原因并留在原来的列表；主机关机则回到地址列表；拔掉 ESP32-S3 后它们都消失。"""
        s = self.run_net("n o n n o o s:denied b s:shares b s:addr u " + self.WAIT + "s:gone")
        self.assertIn("要用户名和密码", s["denied"])
        self.assertEqual(list(self.rows(s["shares"])), ["denied", "files"])
        self.assertEqual(list(self.rows(s["gone"])), ["Icepi Zero"])
        s = self.run_net("n o n n o s:x u o s:off b s:addr")
        self.assertIn("请检查网络", s["off"])
        self.assertEqual(list(self.rows(s["addr"])), ["Icepi Zero"])

    def test_old_agent(self):
        write(self.esp, esp_merged(300000, 1, b"icepi-agent 3 1.0.0\0").ljust(ESP_SIZE, b"\xff"))
        s = self.run_net("n o s:addr n o s:why")
        self.assertEqual(self.rows(s["addr"]), {"Icepi Zero": "", "ESP32-S3": "要更新配套程序"})
        self.assertIn("系统镜像", s["why"])

    def test_dates(self):
        """Unix 时间换成日期，与 Python 的结果对比；时区可以设置。"""
        import calendar
        import datetime
        share = os.path.join(self.net, "192.168.1.50", "files")
        shutil.rmtree(share)
        os.makedirs(share)
        dates = [(1981, 1, 1), (1984, 2, 29), (1999, 12, 31), (2000, 2, 29), (2000, 3, 1), (2026, 12, 31), (2028, 12, 31), (2099, 12, 31)]
        for d in dates:
            path = os.path.join(share, "%d-%d-%d" % d)
            write(path, b"")
            t = calendar.timegm((*d, 23, 59, 0))
            os.utime(path, (t, t))
        s = self.run_net("n o n n o n o s:list")
        self.assertEqual(self.rows(s["list"]), {"%d-%d-%d" % d: "0 B " + datetime.date(*d).strftime("%y-%m-%d") for d in dates})
        # UTC+0:30 时都到了第二天；断电后还在
        s = self.run_net("o n n n n n o s:zones n o s:zone b n o n n o n o s:list")
        self.assertIn("|UTC+0:00|", s["zones"])
        self.assertIn("|时区|UTC+0:30|", s["zone"])
        want = {"%d-%d-%d" % d: "0 B " + (datetime.date(*d) + datetime.timedelta(1)).strftime("%y-%m-%d") for d in dates}
        self.assertEqual(self.rows(s["list"]), want)
        s = self.run_net("n o n n o n o s:list")
        self.assertEqual(self.rows(s["list"]), want)
        s = self.run_net("o n n n n n o " + "p "*60 + "o s:zone b")
        self.assertIn("|时区|UTC-12:00|", s["zone"])

    def test_updated(self):
        """写过的区和文件带上时间。"""
        shutil.copy(os.path.join(OUT, "esp_sd.img"), self.img)
        s = self.run_net("n n o n n o n n n n n n o s:x b b b p o o n n o o s:esp32")
        self.assertIn("|backup-1.bin|1 MB 26-12-29", s["esp32"])
        shutil.copy(os.path.join(OUT, "base.img"), self.img)
        self.run_net("n n n o n o n o s:x")
        s = self.run_net("n o o o s:flash")
        self.assertEqual(self.rows(s["flash"]), {"系统比特流": "2 MB -", "系统固件": "2 MB -", "程序区": "2 MB 26-12-29",
                                                 "系统设置": "64 KB 26-12-29"})
        self.run_fw("o n n n n n n o n o b")  # 恢复默认不改这些记录
        s = self.run_net("n o o o s:flash")
        self.assertEqual(self.rows(s["flash"])["程序区"], "2 MB 26-12-29")

    def test_all_languages(self):
        for i in range(1, 14):
            with self.subTest(i):
                if os.path.exists(self.flash):
                    os.remove(self.flash)
                self.run_fw("o o " + "n "*i + "o b")
                s = self.run_net("n o s:naddr n n o s:nshares o s:ndenied b n o s:nuno o s:npic o s:nact o i s:nbad b o n o s:ninfo")
                self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
                self.assertIn("|NAS-BOX|192.168.1.50", s["naddr"])
                s.update(self.run_net("n o n n o s:x u o s:noff"))
                self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
                write(self.esp, esp_merged(300000, 1, b"icepi-agent 3 1.0.0\0").ljust(ESP_SIZE, b"\xff"))
                s.update(self.run_net("n o s:nold n o s:nwhy"))
                self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
                write(self.esp, AGENT.ljust(ESP_SIZE, b"\xff"))
                s.update(self.run_fw("n o s:nowifi", FW_ESP=self.esp))
                self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
                for n in s:
                    os.replace(os.path.join(OUT, n + ".ppm"), os.path.join(OUT, "lang", f"esp{i}_{n}.ppm"))


class TestDisk(FirmwareCase):
    """1 号口上的 USB 盘：exFAT、GPT 分区表；以及 exFAT 的 SD 卡。写的部分见 TestRecord。"""
    ENTER = "n o n o "  # 主菜单 → 文件管理 → USB 盘
    WAIT  = "s:x "*250

    @classmethod
    def setUpClass(cls):
        cls.png, cls.pixels = make_png(640, 400, seed=3)
        cls.files = {"照片/很长的目录名 2026/a.png": cls.png, "照片/b.txt": "第一行\n第二行".encode(), "大.txt": b"0123456789\n"*30000,
                     "run.bit": GOOD, "esp.bin": AGENT, **{f"many/{i:03}.txt": b"%d" % i for i in range(150)}}
        cls.disk = os.path.join(OUT, "disk.img")
        make_image(cls.files, cls.disk, "--mkfs-exfat")

    def run_disk(self, script, **env):
        before = read(self.disk)
        s = self.run_fw(script, **{"FW_DISK": self.disk, **env})
        self.assertEqual(read(self.disk), before)
        return s

    rows = TestFiles.rows

    def check_browse(self, **env):
        s = self.run_disk("n o s:addr n o s:root o " + "n "*149 + "s:many o o s:text b b n o o s:dir2 b b s:up "
                          "n o s:bin b n o s:bit n o s:info b n o o s:big", **env)
        self.assertEqual(self.rows(s["addr"]), {"Icepi Zero": "", "USB Test SSD": "128 MB"})
        self.assertEqual(list(self.rows(s["root"])), ["many", "照片", "esp.bin", "run.bit", "大.txt"])
        self.assertIn("|149.txt|3 B", s["many"])
        self.assertIn("|149", s["text"])
        self.assertIn("|a.png|", s["dir2"])
        self.assertEqual(s["up"], s["root"])
        self.assertEqual(list(self.rows(s["bit"])), ["查看文本", "属性", "删除", "复制到 TF 卡"])  # 不能运行和烧录
        self.assertEqual(list(self.rows(s["bin"])), ["查看文本", "属性", "删除", "复制到 TF 卡"])
        self.assertIn("路径：USB Test SSD/run.bit", s["info"])
        self.assertIn("|0123456789|", s["big"])
        s = self.run_disk(self.ENTER + "n o o s:deep o o i s:png b s:back", **env)
        self.assertIn("|a.png|", s["deep"])
        self.assertEqual(read(os.path.join(OUT, "png.ppm"))[-320*240*3:], on_screen(640, 400, self.pixels))
        self.assertEqual(s["back"], s["deep"])

    def test_browse(self):
        self.check_browse()

    def test_errors(self):
        """USB 偶尔丢包、应答丢失：重发后结果不变。"""
        for n in ("7", "50"):
            self.check_browse(FW_DISK_ERRORS=n)

    def test_plug(self):
        """插上自动多一行，拔掉就消失；浏览时拔掉说明原因，回到上一级。"""
        s = self.run_disk("U n o s:none U " + self.WAIT + "s:one n o s:root U n o s:pulled b s:back")
        self.assertNotIn("SSD", s["none"])  # 开头的 U 先拔掉
        self.assertIn("|USB Test SSD|128 MB", s["one"])
        self.assertIn("|照片|", s["root"])
        self.assertIn("请检查 USB 盘", s["pulled"])
        self.assertEqual(list(self.rows(s["back"])), ["Icepi Zero"])

    def test_unusable(self):
        """没有认识的分区、没有介质；不是盘的设备不列。"""
        blank = os.path.join(OUT, "blank.img")
        write(blank, bytes(1 << 20))
        s = self.run_fw(self.ENTER + "s:why b s:list", FW_DISK=blank)
        self.assertIn("没有 FAT32 或 exFAT 分区", s["why"].replace("|", ""))
        self.assertIn("|USB Test SSD|1 MB", s["list"])
        s = self.run_disk(self.ENTER + "s:why b s:list", FW_DISK_EMPTY="1")
        self.assertIn("请检查 USB 盘", s["why"])
        self.assertIn("|USB Test SSD|无卡或不可读", s["list"])
        s = self.run_fw("n o s:list", FW_USB1="full")
        self.assertEqual(list(self.rows(s["list"])), ["Icepi Zero"])

    def test_with_esp(self):
        """看过 USB 盘之后，ESP32-S3 和网络主机仍能用；插拔 SD 卡不影响。"""
        esp, net = os.path.join(OUT, "esp.img"), os.path.join(OUT, "net")
        write(esp, AGENT.ljust(ESP_SIZE, b"\xff"))
        os.makedirs(os.path.join(net, "192.168.1.50", "files"), exist_ok=True)
        s = self.run_disk("n o s:addr n n o s:root b s:addr2 p o o s:parts b b n n o s:shares b p p p o n n o s:sd",
                          FW_ESP=esp, FW_NET=net)
        self.assertEqual(list(self.rows(s["addr"])), ["Icepi Zero", "ESP32-S3", "USB Test SSD", "NAS-BOX"])
        self.assertEqual(s["addr2"], s["addr"])
        self.assertIn("|照片|", s["root"])
        self.assertIn("|nvs|", s["parts"])
        self.assertIn("|files|", s["shares"])
        self.assertIn("|readme.txt|", s["sd"])
        s = self.run_disk("U n o s:out U " + self.WAIT + "s:in U " + self.WAIT + "s:out2", FW_ESP=esp, FW_NET=net)  # 热插拔
        self.assertEqual(list(self.rows(s["in"])), ["Icepi Zero", "ESP32-S3", "USB Test SSD", "NAS-BOX"])
        self.assertEqual(list(self.rows(s["out"])), ["Icepi Zero", "ESP32-S3", "NAS-BOX"])
        self.assertEqual(s["out2"], s["out"])

    def test_hardware(self):
        s = self.run_disk("n n o s:list n n n o s:page")
        self.assertIn("|Test SSD|USB 1", s["list"])
        self.assertIn("090c:2320", s["page"])

    def test_exfat_card(self):
        """exFAT 的 SD 卡：看、删除、运行比特流。"""
        shutil.copy(self.disk, self.img)
        s = self.run_fw(SD + "n n n n o s:act n n o n o s:deleted o s:bit o n o b s:x")
        self.assertEqual(list(self.rows(s["act"])), ["查看文本", "属性", "删除", "复制到 USB 盘"])
        self.assertEqual(list(self.rows(s["deleted"])), ["many", "照片", "esp.bin", "run.bit"])
        self.assertIn("REBOOT", self.out)
        self.assertEqual(self.flash_data(APP + 256, 1000), (b"\xff" + GOOD[GOOD.index(b"\xff\xff\xbd\xb3"):])[1:1001])

    def test_all_languages(self):
        blank = os.path.join(OUT, "blank.img")
        write(blank, bytes(1 << 20))
        for i in range(1, 14):
            with self.subTest(i):
                if os.path.exists(self.flash):
                    os.remove(self.flash)
                self.run_fw("o o " + "n "*i + "o b")
                s = self.run_fw(self.ENTER + "s:dnofs", FW_DISK=blank)
                self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
                s.update(self.run_disk(self.ENTER + "s:droot U n o s:dpulled b s:dlist"))
                self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
                shutil.copy(blank, self.img)
                s.update(self.run_fw(SD + "s:dcard"))
                self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
                shutil.copy(os.path.join(OUT, "base.img"), self.img)
                for n in s:
                    os.replace(os.path.join(OUT, n + ".ppm"), os.path.join(OUT, "lang", f"disk{i}_{n}.ppm"))


class TestRecord(FirmwareCase):
    """监控板的速度、发送路径、录制三页，存 TF 卡和 USB 盘，两者互相复制，Wi-Fi 输出。监控板的模型在 hal_host.c。"""
    ENTER = "p o " + "n "*6 + "o "  # 主菜单 → 监控板 → 录制：录到、最多、读回校验、开始、内存里的内容
    TO_SD  = "o o n o o "  # 录到 → Icepi Zero → TF Card → 录到这里（根目录）
    TO_USB = "o n o o "    # 录到 → USB 盘 → 录到这里
    WIFI  = "p o " + "n "*5 + "o n n n n o "  # → 发送路径 → Wi-Fi：连接方式、热点密码、最多、开始（光标在这里）
    KEEP  = {"我的视频/a.mp4": random.Random(3).randbytes(3000000), "说明.txt": b"keep me\n"}

    @classmethod
    def setUpClass(cls):
        for mkfs, name in (("--mkfs-exfat", "keep_exfat.img"), ("--mkfs", "keep_fat.img")):
            make_image(cls.KEEP, os.path.join(OUT, name), mkfs)

    def setUp(self):
        super().setUp()
        self.disk = os.path.join(OUT, "wdisk.img")
        shutil.copy(os.path.join(OUT, "keep_exfat.img"), self.disk)

    @staticmethod
    def text(limit):
        n = limit - limit % 6
        return (b"ni hao" * (n//6 + 1))[:n]

    @staticmethod
    def cat(image, path):
        r = subprocess.run([EXE, "--cat", image, path], capture_output=True, env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
        return r.stdout if r.returncode == 0 else None

    @staticmethod
    def ls(image, path):
        r = subprocess.run([EXE, "--ls", image, path], capture_output=True)
        return r.stdout.decode().split("\n")[:-1] if r.returncode == 0 else []

    def check_kept(self):
        """盘上原来的文件一个字节都没变，也没有留下 .part。"""
        for name, data in self.KEEP.items():
            self.assertEqual(self.cat(self.disk, "/" + name), data, name)
        self.assertFalse([n for n in self.ls(self.disk, "/") + self.ls(self.disk, "/rom250") if n.endswith(".part")])

    def test_speed_and_paths(self):
        s = self.run_fw("p o n n n n o s:speed n n n n n n o s:max o o o s:max2 n o s:min b n o o s:on b p o i s:speed2 m:8 i s:slow b p p p p o n n n n o s:stop")
        rows = dict(zip(*[iter(s["speed"].split("|")[3:])]*2))
        self.assertEqual(rows, {"内部写入": "2019865/s  5.49 MB/s", "内部等待": "98.99%", "等待原因": "缓冲区快满", "缓冲区出口": "5.49 MB/s",
                                "引脚时钟": "关", "引脚平均频率": "0.00 kHz", "引脚最高频率": "50 MHz", "引脚最低频率": "6.25 MHz"})
        self.assertIn("|引脚最高频率|25 MHz|引脚最低频率|6.25 MHz", s["max"])
        self.assertIn("|引脚最高频率|50 MHz|", s["max2"])                # 不会比最低还慢，转一圈回到最快
        self.assertIn("|引脚最低频率|3.13 MHz", s["min"])
        self.assertEqual(re.findall(r"^PINS (\w+)", self.out, re.M), ["310", "320", "330", "300", "400", "401"])
        self.assertIn("|引脚时钟|50 MHz|引脚平均频率|43.94 MHz|", s["speed2"])
        self.assertIn("|等待原因|发送路径跟不上|", s["slow"])
        rows = dict(zip(*[iter(s["on"].split("|")[3:])]*2))
        self.assertEqual(rows, {"引脚 8、12": "5.49 MB/s  6.44 GB", "SDRAM": "关  0 B", "TF Card": "关  0 B", "USB 盘": "关  0 B", "Wi-Fi": "关  0 B"})
        self.assertIn("|等待原因|已停止|", s["stop"])

    def test_memory(self):
        """录进内存，看一眼，再存到 TF 卡和 USB 盘。"""
        s = self.run_fw(self.ENTER + "s:page n n n o t:7.99 s:kept n o s:menu o s:view b n o t:已保存 s:sd b n o t:已保存 s:usb b b b p o s:paths",
                        FW_DISK=self.disk)
        self.assertIn("|录到|SDRAM|最多|8 MB|读回校验|-|开始录制||内存里的内容|-", s["page"])
        self.assertIn("|内存里的内容|7.99 MB", s["kept"])
        self.assertIn("ni haoni hao", s["view"])
        want = self.text(8000000)
        self.assertIn(f"已保存并校验：|/rom250/rom250-0001.txt|{len(want)} 字节", s["sd"])
        self.assertEqual(self.cat(self.img, "/rom250/rom250-0001.txt"), want)
        self.assertEqual(self.cat(self.disk, "/rom250/rom250-0001.txt"), want)
        self.assertIn("|SDRAM|关  7.99 MB|TF Card|关  7.99 MB|USB 盘|关  7.99 MB|", s["paths"])
        self.check_kept()

    def test_live(self):
        """边录边存，环形内存很小，要转很多圈；每次都是新文件。"""
        for target, image in ((self.TO_SD, self.img), (self.TO_USB, self.disk)):
            for no in (1, 2):
                with self.subTest(target=target, no=no):
                    s = self.run_fw(self.ENTER + target + "n o o o " + "n n o t:已保存 s:done", FW_DISK=self.disk, FW_RING="131072")
                    want = self.text(1000000)
                    self.assertIn(f"rom250-000{no}.txt|{len(want)} 字节", s["done"])
                    self.assertIn("已保存并校验", s["done"])
                    self.assertEqual(self.cat(image, f"/rom250-000{no}.txt"), want)
        self.assertEqual([n for n in self.ls(self.disk, "/") if n.startswith("rom250")], ["rom250-0001.txt", "rom250-0002.txt"])
        self.check_kept()

    def test_big(self):
        """100 MB 存到 USB 盘，比环形内存大得多；放不下的先说清楚，不动盘。"""
        s = self.run_fw(self.ENTER + self.TO_USB + "n o n n o t:已保存 s:done", FW_DISK=self.disk)
        self.assertEqual(self.cat(self.disk, "/rom250-0001.txt"), self.text(100000000))
        self.check_kept()
        before = read(self.disk)
        s = self.run_fw(self.ENTER + self.TO_USB + "n o o n n o s:no", FW_DISK=self.disk)
        self.assertRegex(s["no"].replace("|", ""), "空间不够：要 544 MB，只剩 2[0-9] MB")
        self.assertEqual(read(self.disk), before)
        s = self.run_fw(self.ENTER + self.TO_SD + "n o n n o s:no")
        self.assertIn("空间不够：要 100 MB", s["no"])

    def test_stop(self):
        """中途按 K0：已录的照样存下；校验中途按 K0：留下文件，说明没有校验；关掉校验。"""
        s = self.run_fw(self.ENTER + self.TO_SD + "n n n o " + "s:x "*40 + "b t:已保存 s:done", FW_SLOW="1")
        got = self.cat(self.img, "/rom250-0001.txt")
        self.assertTrue(1000 < len(got) < 7000000)
        self.assertEqual(got, self.text(len(got)))
        self.assertIn(f"{len(got)} 字节", s["done"])
        self.assertIn("K0：停下并保存", s["x"])
        s = self.run_fw(self.ENTER + self.TO_SD + "n n n o t:读回 b t:没有校验 s:done")
        self.assertEqual(self.cat(self.img, "/rom250-0002.txt"), self.text(8000000))
        s = self.run_fw(self.ENTER + self.TO_SD + "n n o n o t:已保存 s:done")
        self.assertIn("已保存，没有校验", s["done"])
        s = self.run_fw(self.ENTER + "n n n o " + "s:x "*20 + "b t:MB s:done", FW_SLOW="1")  # 录进内存也能提前停
        self.assertRegex(s["done"], r"内存里的内容\|[0-9.]+ [KM]B")
        s = self.run_fw(self.ENTER + "n n n o t:7.99 n o n o b t:查看 s:back")      # 存内存里的内容时按 K0 是取消
        self.assertEqual([n for n in self.ls(self.img, "/") if n.startswith("rom250-")], ["rom250-0001.txt", "rom250-0002.txt", "rom250-0003.txt"])
        self.assertEqual(self.ls(self.img, "/rom250"), [])

    def test_failures(self):
        """写保护、写到一半写不进去、拔卡：说明原因，不留下 .part，原来的文件不变。"""
        start = self.ENTER + self.TO_USB + "n n n o "
        for env, why in (({"FW_DISK_RO": "1"}, "写 USB 盘失败"), ({"FW_DISK_FAIL": "3000"}, "写 USB 盘失败")):
            with self.subTest(env):
                shutil.copy(os.path.join(OUT, "keep_exfat.img"), self.disk)
                s = self.run_fw(start + "t:失败 s:why b s:page", FW_DISK=self.disk, **env)
                self.assertIn(why, s["why"].replace("|", ""))
                self.assertIn("开始录制", s["page"])
                for name, data in self.KEEP.items():
                    self.assertEqual(self.cat(self.disk, "/" + name), data)
        s = self.run_fw(self.ENTER + self.TO_USB + "U n n n o s:why", FW_DISK=self.disk)  # 选好之后拔掉了盘
        self.assertIn("请检查 USB 盘", s["why"])
        s = self.run_fw(self.ENTER + self.TO_SD + "n n n o " + "s:x "*30 + "x t:失败 s:why b s:page", FW_SLOW="1")
        self.assertIn("写 SD 卡失败", s["why"])

    def test_usb_retries(self):
        """USB 偶尔丢包，写的内容仍然正确；没有缓存的盘不认识同步命令，也能用；FAT32 的盘。"""
        for env in ({"FW_DISK_ERRORS": "50"}, {"FW_DISK_ERRORS": "7"}, {"FW_DISK_NOSYNC": "1"}, {"fat": "1"}):
            with self.subTest(env):
                shutil.copy(os.path.join(OUT, "keep_fat.img" if env.pop("fat", 0) else "keep_exfat.img"), self.disk)
                s = self.run_fw(self.ENTER + self.TO_USB + "n o o o n n o t:已保存 s:done", FW_DISK=self.disk, **env)
                self.assertIn("已保存并校验", s["done"])
                self.assertEqual(self.cat(self.disk, "/rom250-0001.txt"), self.text(1000000))
                self.check_kept()

    def test_copy_delete(self):
        """TF 卡和 USB 盘互相复制，同名的不覆盖；删除 USB 盘上的文件要确认。"""
        make_image({"b.bin": random.Random(4).randbytes(700000), "说明.txt": b"from card"}, self.img)
        env = {"FW_DISK": self.disk}
        s = self.run_fw(SD + "o n n n n o t:已复制 s:ok b n o n n n o t:同名 s:same", **env)
        self.assertIn("USB 盘的根目录", s["ok"].replace("|", ""))
        self.assertEqual(self.cat(self.disk, "/b.bin"), self.cat(self.img, "/b.bin"))
        self.assertIn("没有覆盖", s["same"].replace("|", ""))
        self.check_kept()
        s = self.run_fw("n o n o o o n n n o t:已复制 s:ok", **env)               # USB 盘 → 我的视频/a.mp4 → 复制到 TF 卡
        self.assertIn("TF 卡的根目录", s["ok"].replace("|", ""))
        self.assertEqual(self.cat(self.img, "/a.mp4"), self.KEEP["我的视频/a.mp4"])
        self.check_kept()
        s = self.run_fw("n o n o n o n n o s:ask o s:kept", **env)                  # 默认是取消
        self.assertIn("删除后不能恢复", s["ask"])
        self.assertIn("|b.bin|", s["kept"])
        s = self.run_fw("n o n o n o n n o n o s:gone", **env)
        self.assertNotIn("|b.bin|", s["gone"])
        self.assertIsNone(self.cat(self.disk, "/b.bin"))
        self.check_kept()

    # ---- Wi-Fi

    def browser(self, port, path, out, limit=0, wait=30, rival=False):
        """一个浏览器：连上本机的网页（ESP32 上的真实代码），收完或收 limit 字节后关掉。rival：收到内容后，另一个也来收。"""
        end = time.time() + wait
        while time.time() < end:
            try:
                c = socket.create_connection(("127.0.0.1", port), 1)
                break
            except OSError:
                time.sleep(0.01)
        else:
            return
        with c:
            c.settimeout(wait)
            c.sendall(f"GET {path} HTTP/1.1\r\nHost: x\r\n\r\n".encode())
            data = b""
            while not limit or len(data) < limit:
                try:
                    k = c.recv(65536)
                except OSError:
                    break
                if not k:
                    break
                data += k
                if rival and len(data) > 5000:
                    rival = False
                    self.browser(port, path, out)
        out.insert(0, data)

    def run_wifi(self, script, *visits, **env):
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            port = s.getsockname()[1]
        esp = os.path.join(OUT, "esp.img")
        write(esp, AGENT.ljust(ESP_SIZE, b"\xff"))
        got = []
        def go():
            for v in visits:
                out = []
                self.browser(port, *v[:1], out, *v[1:])
                got.extend(out or [None])
        t = threading.Thread(target=go)
        t.start()
        s = self.run_fw(script, FW_ESP=esp, FW_HTTP=str(port), **env)
        t.join()
        return s, got

    def test_wifi_router(self):
        """经路由器：先看说明页和错的地址，再下载 1 MB；收完可以接着再收。"""
        s, got = self.run_wifi(self.WIFI + "s:page p o o o n o n o t:等待 s:wait t:上次送出 s:sent b s:back b s:paths",
                               ("/",), ("/nothing",), ("/rom250.txt",), FW_RING="65536")
        self.assertIn("|连接方式|经路由器|热点密码|未设置|最多|8 MB|开始|", s["page"])
        self.assertIn("|http://192.168.1.23/|等待浏览器连接…", s["wait"])
        head, body = got[2].split(b"\r\n\r\n", 1)
        self.assertIn(b"200 OK", head)
        self.assertIn(b"attachment; filename=rom250.txt", head)
        self.assertEqual(body, self.text(1000000))
        self.assertIn("href=/rom250.txt".encode(), got[0])
        self.assertIn(b"404", got[1])
        self.assertIn("|上次送出 999 KB", s["sent"])
        self.assertIn("|Wi-Fi|关  999 KB", s["paths"])
        self.assertEqual(re.findall(r"^PATHS (\w+)", self.out, re.M), ["20", "10", "20", "00"])

    def test_wifi_hotspot(self):
        """热点：没有密码不开；密码太短要重输；浏览器中途关掉后还能再收；用内存里的内容。"""
        eight = "o "*8 + "p p s:typed o o "                                          # aaaaaaaa，再往回两格是“完成”
        s, got = self.run_wifi(self.ENTER + "n n n o t:7.99 n o n n n o s:page p p p o n n n o o p o t:至少 s:short b " +
                               "o "*7 + "p o t:等待 s:wait t:上次送出 s:sent t:上次送出_7.99 s:sent2 b s:back",
                               ("/view", 300000), ("/view",))
        self.assertIn("|最多|7.99 MB|", s["page"])
        self.assertIn("至少要 8 个字符", s["short"])
        self.assertIn("|http://192.168.4.1/|Wi-Fi  ICEPi-rom250|aaaaaaaa|", s["wait"])
        self.assertIn("WIFI ap ICEPi-rom250 aaaaaaaa", self.out)
        self.assertIn("WIFI ap off", self.out)
        self.assertIn(b"text/plain", got[0][:200])
        self.assertTrue(got[0].split(b"\r\n\r\n", 1)[1].startswith(b"ni haoni hao"))
        self.assertEqual(got[1].split(b"\r\n\r\n", 1)[1], self.text(8000000))

    def test_wifi_busy(self):
        """第二个设备要收时说明正忙；按 K0 停止，浏览器收到的仍是完整的开头。"""
        s, got = self.run_wifi(self.WIFI + "o n o t:正在发送 " + "s:x "*3000 + "b s:back", ("/view", 0, 30, True), FW_SLOW="1")
        self.assertIn(b"503", got[1][:20])
        body = got[0].split(b"\r\n\r\n", 1)[1]
        self.assertGreater(len(body), 10000)
        self.assertEqual(body, (b"ni hao" * (len(body)//6 + 1))[:len(body)])
        self.assertIn("|开始|", s["back"])

    def test_wifi_old_agent(self):
        esp = os.path.join(OUT, "esp.img")
        write(esp, esp_merged(300000, 1, b"icepi-agent 4 1.3.1\0").ljust(ESP_SIZE, b"\xff"))
        s = self.run_fw(self.WIFI + "p p p o n o " + "o "*8 + "p o n n o s:old", FW_ESP=esp)
        self.assertIn("配套程序太旧，不能输出", s["old"].replace("|", ""))
        s = self.run_fw(self.WIFI + "o s:none")
        self.assertIn("没有检测到 ESP32-S3", s["none"])

    def test_all_languages(self):
        for i in range(1, 14):
            with self.subTest(i):
                if os.path.exists(self.flash):
                    os.remove(self.flash)
                shutil.copy(os.path.join(OUT, "base.img"), self.img)
                shutil.copy(os.path.join(OUT, "keep_exfat.img"), self.disk)
                self.run_fw("o o " + "n "*i + "o b")
                clip = lambda: self.assertEqual(re.findall(r"^(?:CLIP|ERROR).*", self.out, re.M), [])
                s = self.run_fw("p o n n n n o s:r0 b n o o s:r1 b p o s:r2 m:8 i s:r3 b p p o p p p o n n o o s:r4", )
                clip()
                s.update(self.run_fw(self.ENTER + "s:r5 n n n o t:7.99 s:r6 n o s:r7 n o t:0001 s:r8 b n o t:0001 s:r9 b n o s:ra b b p p o p o n o n n o s:rb",
                                     FW_DISK=self.disk))
                clip()
                s.update(self.run_fw(self.ENTER + "o s:ro o s:rp n o s:rq o s:rr " + "n n n o " + "s:rc "*60 + "b " + "s:rd "*300, FW_SLOW="1"))
                clip()
                s.update(self.run_fw(self.ENTER + self.TO_USB + "s:rs n n n o " + "s:re "*400, FW_DISK=self.disk, FW_DISK_RO="1"))
                clip()
                shutil.copy(os.path.join(OUT, "keep_exfat.img"), self.disk)
                s.update(self.run_fw("n o n o n o s:rf n n n o s:rg b o n n n o s:rh", FW_DISK=self.disk))
                clip()
                t, _ = self.run_wifi(self.WIFI + "o " + "s:ri "*30 + "b s:rj p p o p o s:rk o p o s:rl b " + "o "*7 + "p o n n o " + "s:rm "*20 + "b s:rn")
                s.update(t)
                clip()
                for n in s:
                    if i > 2:
                        self.assertFalse(re.search("[\u4e00-\u9fff]", re.sub("我的视频|说明|家里|文档", "", s[n])), (n, s[n]))
                    os.replace(os.path.join(OUT, n + ".ppm"), os.path.join(OUT, "lang", f"rec{i}_{n}.ppm"))


class TestManage(FirmwareCase):
    """长按菜单：复制、移动、粘贴、重命名、删除、新建、编辑文本；录到哪里的选择。"""
    KEYS  = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 !\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~"
    FILES = {"a.txt": "one\r\n第二行 two\r\n\r\nend".encode(), "docs/x.txt": b"x"*10, "docs/sub/y.bin": random.Random(5).randbytes(100000),
             "docs/.hid": b"hidden", "z/q.txt": b"q", "中文.txt": b"cn"}  # 根目录：docs、z、a.txt、中文.txt
    DISK  = "n o n o "  # 主菜单 → 文件管理 → USB 盘
    DONE  = "t:上一级 "  # 做完了，回到列表
    cat, ls, text = (staticmethod(f) for f in (TestRecord.cat, TestRecord.ls, TestRecord.text))
    rows  = TestFiles.rows

    @classmethod
    def setUpClass(cls):
        make_image(cls.FILES, os.path.join(OUT, "manage.img"))
        make_image({"u/v.txt": b"v"*5000, "w.txt": b"w"}, os.path.join(OUT, "manage_usb.img"), "--mkfs-exfat")

    def setUp(self):
        super().setUp()
        self.disk = os.path.join(OUT, "mdisk.img")
        shutil.copy(os.path.join(OUT, "manage.img"), self.img)
        shutil.copy(os.path.join(OUT, "manage_usb.img"), self.disk)

    def type(self, *items):
        """在输入页依次按键：字符串逐字输入，数字 -4 到 -1 是 ←、→、删除、完成。"""
        out, at, n = "", 0, len(self.KEYS) + 4
        for item in items:
            for k in ([item % n] if isinstance(item, int) else map(self.KEYS.index, item)):
                d   = (k - at) % n
                out += "n "*d if d <= n - d else "p "*(n - d)
                out += "o "
                at  = k
        return out

    def tree(self, image, path):
        """一个文件夹里全部文件的路径和内容。"""
        out = {}
        for name in self.ls(image, path or "/"):
            data = self.cat(image, f"{path}/{name}")
            out.update({f"{path}/{name}": data} if data is not None else {f"{path}/{name}/": None, **self.tree(image, f"{path}/{name}")})
        return out

    DOCS = {"/x.txt": FILES["docs/x.txt"], "/sub/": None, "/sub/y.bin": FILES["docs/sub/y.bin"], "/.hid": b"hidden"}

    def check_docs(self, image, path):
        self.assertEqual(self.tree(image, path), {path + k: v for k, v in self.DOCS.items()})

    def test_menus(self):
        """短按照旧；长按的内容随选中的是什么而变。"""
        s = self.run_fw(SD + "s:root h s:dir b n n h s:file b o s:short b n n h n o s:noted b h s:paste")
        self.assertEqual(s["root"].split("|")[1:3], ["TF Card", "按下：打开　长按：操作　K0：上一级"])
        self.assertEqual(list(self.rows(s["dir"])), ["复制", "移动", "重命名", "删除", "新建文件", "新建文件夹"])
        self.assertEqual(list(self.rows(s["file"])), ["编辑文本", "复制", "移动", "重命名", "删除", "新建文件", "新建文件夹", "上传到 Google Drive"])
        self.assertEqual(list(self.rows(s["short"])), ["查看文本", "属性", "删除", "复制到 USB 盘"])
        self.assertIn("选“粘贴”", s["noted"].replace("|", ""))
        self.assertEqual(self.rows(s["paste"])["粘贴"], "中文.txt")
        make_image({"._x": b""}, self.img)
        s = self.run_fw(SD + "s:empty h s:menu")
        self.assertIn("空目录　长按：操作", s["empty"])
        self.assertEqual(list(self.rows(s["menu"])), ["新建文件", "新建文件夹"])

    def test_copy(self):
        """同一张卡：复制整个文件夹（含隐藏的文件）；粘贴在原处的自动编号；不能放进自己里面。"""
        s = self.run_fw(SD + "h o b n o h n n n o " + self.DONE + "s:z b "  # docs → z/
                        "h n n o " + self.DONE + "s:root")                             # 再粘贴到根目录，那里已有 docs
        self.assertIn("|docs|", s["z"])
        self.check_docs(self.img, "/z/docs")
        self.check_docs(self.img, "/docs (2)")
        self.check_docs(self.img, "/docs")
        self.assertIn("|docs (2)|", s["root"])
        s = self.run_fw(SD + "h o b o h n n o s:self b o h n n n o s:sub")
        for shot in ("self", "sub"):
            self.assertIn("不能放进它自己里面", s[shot])
        self.check_docs(self.img, "/docs")
        s = self.run_fw(SD + "n n n h n o b h n n n o " + self.DONE + "s:f")      # a.txt 还在 docs (2) 之后
        self.assertIn("|a (2).txt|", s["f"])
        self.assertEqual(self.cat(self.img, "/a (2).txt"), self.FILES["a.txt"])

    def test_move(self):
        s = self.run_fw(SD + "h n o b h n n o s:here b n o h n n n o " + self.DONE + "s:z b s:root")
        self.assertIn("它已经在这里了", s["here"])
        self.check_docs(self.img, "/z/docs")
        self.assertNotIn("|docs|", s["root"])
        # 到 USB 盘：校验过才删原来的。根目录：z、a.txt、中文.txt
        s = self.run_fw(SD + "o h n o b b b b n o h n n o " + self.DONE + "s:usb h s:gone", FW_DISK=self.disk)
        self.assertIn("|docs|", s["usb"])
        self.assertNotIn("粘贴", s["gone"])  # 移动过就不能再粘贴
        self.check_docs(self.disk, "/docs")
        self.assertEqual(self.tree(self.img, "/z"), {"/z/q.txt": b"q"})
        self.assertEqual(self.cat(self.disk, "/u/v.txt"), b"v"*5000)
        # 从 USB 盘移回来
        s = self.run_fw(self.DISK + "h n o b b p o n n o h n n o " + self.DONE + "s:back", FW_DISK=self.disk)
        self.check_docs(self.img, "/docs")
        self.assertEqual(self.tree(self.disk, ""), {"/u/": None, "/u/v.txt": b"v"*5000, "/w.txt": b"w"})

    def test_rename_new(self):
        s = self.run_fw(SD + "n n h n n n o s:name " + self.type(-2, "b1", -1) + "s:renamed "      # a.txt：光标在 .txt 前
                        "h n n n n n o s:new " + self.type("n.w", -1) + "s:file "
                        "h n n n n n n o " + self.type(-1) + "s:empty b " + self.type("a/b", -1) + "s:slash b " + self.type(-2, -2, -2, "d ir", -1) + "s:dir")
        self.assertIn("|a.txt|", s["name"])
        self.assertIn("|b1.txt|", s["renamed"])
        self.assertEqual(self.cat(self.img, "/b1.txt"), self.FILES["a.txt"])
        self.assertIsNone(self.cat(self.img, "/a.txt"))
        self.assertIn("|.txt|", s["new"])
        self.assertEqual(self.cat(self.img, "/n.w.txt"), b"")
        self.assertEqual(self.selected_row("file"), 3)
        for shot in ("empty", "slash"):
            self.assertIn("名称不能为空", s[shot])
        self.assertIn("d ir", self.ls(self.img, "/"))
        self.assertEqual(self.selected_row("dir"), 0)
        # 已有同名的都不动
        s = self.run_fw(SD + "n n n h n n n o " + self.type(-2, -2, "n.w", -1) + "s:same b "
                        "h n n n n n o " + self.type("n.w", -1) + "s:same2")
        for shot in ("same", "same2"):
            self.assertIn("没有覆盖", s[shot].replace("|", ""))

    def test_rename_case(self):
        s = self.run_fw(SD + "n h n n o " + self.type(-2, "Z9", -1) + "s:dir h n n o " + self.type(-2, -1) + "s:case")
        self.assertIn("|Z9|", s["dir"])
        self.assertEqual(self.cat(self.img, "/Z/q.txt"), b"q")
        s = self.run_fw(SD + "n n n h n n n o " + self.type(-4, -3, -2, -2, "q", -1) + "s:cn")         # 汉字一次删一个
        self.assertEqual(self.cat(self.img, "/q.txt"), b"cn")
        self.assertIn("|q.txt|", s["cn"])

    def test_delete_folder(self):
        s = self.run_fw(SD + "h n n n o s:ask o s:kept h n n n o n o " + self.DONE + "s:gone")
        self.assertIn("里面的全部内容都会删除", s["ask"].replace("|", ""))
        self.assertIn("|docs|", s["kept"])
        self.assertNotIn("|docs|", s["gone"])
        self.assertEqual(self.ls(self.img, "/"), [n for n in self.ls(os.path.join(OUT, "manage.img"), "/") if n != "docs"])
        # 删到一半按 K0：停下并说明停在哪里
        make_image({f"many/{i:03}": b"x" for i in range(300)}, self.img)
        s = self.run_fw(SD + "h n n n o n o " + "s:x "*20 + "b t:停在 s:stop")
        self.assertIn("/many/", s["stop"])
        self.assertTrue(0 < len(self.ls(self.img, "/many")) < 300)
        shutil.copy(os.path.join(OUT, "manage.img"), self.img)
        # 复制过的已删除，就不能再粘贴
        s = self.run_fw(SD + "h o b h n n n n o n o " + self.DONE + "h s:menu", FW_DISK=self.disk)
        self.assertNotIn("粘贴", s["menu"])

    def test_deep(self):
        """超过 512 项的文件夹、很多层的文件夹都能复制和删除。"""
        files = {f"many/{i:04}.t": b"%d" % i for i in range(700)} | {"/".join(["d"]*30) + "/e.txt": b"deep"}
        make_image(files, self.img)
        s = self.run_fw(SD + "n h o b b b n o h n n o " + self.DONE, FW_DISK=self.disk)
        self.assertEqual(len(self.ls(self.disk, "/many")), 700)
        self.assertEqual(self.cat(self.disk, "/many/0699.t"), b"699")
        s = self.run_fw(SD + "h o b h n n o " + self.DONE + "p h n n n n o n o " + self.DONE, FW_DISK=self.disk)
        self.assertEqual(self.cat(self.img, "/" + "/".join(["d (2)"] + ["d"]*29) + "/e.txt"), b"deep")
        self.assertNotIn("d", self.ls(self.img, "/"))

    def test_failures(self):
        """写不进去、按 K0、拔掉盘：说明原因，目的地不留半份，原来的不动。"""
        big = {"docs/a.bin": random.Random(6).randbytes(400000), "docs/b.bin": random.Random(7).randbytes(3000000)}
        make_image(big, self.img)
        go = lambda op: SD + f"h {op}b b b n o h n n o "
        for op in ("o ", "n o "):  # 复制、移动
            for env, keys, why in (({"FW_DISK_RO": "1"}, "t:失败 ", "写 USB 盘失败"), ({"FW_DISK_FAIL": "2000"}, "t:失败 ", "写 USB 盘失败"),
                                   ({}, "t:b.bin b t:已停止 ", "没有留下不完整的内容"), ({}, "t:读回 b t:已停止 ", "没有留下不完整的内容")):
                with self.subTest(op=op, env=env, keys=keys):
                    shutil.copy(os.path.join(OUT, "manage_usb.img"), self.disk)
                    s = self.run_fw(go(op) + keys + "s:why", FW_DISK=self.disk, **env)
                    self.assertIn(why, s["why"].replace("|", ""))
                    self.assertEqual({f"{k}": self.cat(self.img, "/" + k) for k in big}, big)
                    self.assertEqual(self.cat(self.disk, "/u/v.txt"), b"v"*5000)
                    if not env:
                        self.assertNotIn("docs", self.ls(self.disk, "/"))
        s = self.run_fw(SD + "h o b b b n o h U n n o t:失败 s:why", FW_DISK=self.disk)
        self.assertIn("USB 盘", s["why"])

    EDIT = SD + "n n h o "  # a.txt → 编辑文本

    def test_edit(self):
        """改一行、插入、删除、保存；没改的行和换行方式不变；不保存就不写盘。"""
        before = read(self.img)
        s = self.run_fw(self.EDIT + "s:open o s:line " + self.type(" 1", -1) + "s:changed b s:ask b s:more b n o s:list")
        self.assertEqual(s["open"].split("|")[1:3], ["a.txt", "按下：修改　长按：更多　K0：退出"])
        self.assertIn("|one|", s["line"])
        self.assertEqual(s["changed"].split("|")[1], "* a.txt")
        self.assertIn("|one 1|", s["changed"])
        self.assertEqual(list(self.rows(s["ask"])), ["保存", "不保存"])
        self.assertEqual(s["more"], s["changed"])
        self.assertEqual(read(self.img), before)
        s = self.run_fw(self.EDIT + "o " + self.type(" 1", -1) + "n o " + self.type(*[-4]*4, -2, "+", -1) +     # 第二行 two：删“行”，改成 +
                        "h s:menu o " + self.type("new", -1) + "s:new n h n o h n n o s:saved b s:back")
        self.assertEqual(list(self.rows(s["menu"])), ["在下面插入一行", "删除这一行", "保存"])
        self.assertEqual(self.selected_row("new"), 2)
        self.assertEqual(s["saved"].split("|")[1], "a.txt")
        self.assertIn("长按：操作", s["back"])
        self.assertEqual(self.cat(self.img, "/a.txt").decode(), "one 1\r\n第二+ two\r\nnew\r\nend")
        self.assertFalse([n for n in self.ls(self.img, "/") if n.endswith(".part")])

    def test_edit_random(self):
        """随机改很多次，与 Python 里同样的改法逐字节比对。"""
        for seed in range(6):
            rnd   = random.Random(seed)
            nl    = rnd.choice(["\n", "\r\n"])
            lines = [rnd.choice(["", "abc", "中文 x", "é"]) for _ in range(rnd.randrange(1, 12))]
            make_image({"r.txt": nl.join(lines).encode()}, self.img)
            crlf, script, at = nl == "\r\n" and len(lines) > 1, SD + "h o ", 0
            for _ in range(40):
                to     = rnd.randrange(len(lines))
                script += ("n " if to > at else "p ")*abs(to - at)
                at, op, text = to, rnd.randrange(4), "".join(rnd.choices("abZ9 ~", k=rnd.randrange(1, 4)))
                crlf = crlf if len(lines) > 1 else False
                if op < 2:
                    cut    = min(rnd.randrange(3), len(lines[at]))
                    script += "o " + self.type(*[-2]*cut, text, -1)
                    lines[at] = lines[at][:len(lines[at]) - cut] + text
                elif op == 2:
                    script += "h o " + self.type(text, -1)
                    if len(lines) == 1:
                        nl = "\n"
                    lines.insert(at + 1, text)
                    at += 1
                else:
                    script += "h n o "
                    del lines[at]
                    lines = lines or [""]
                    at = min(at, len(lines) - 1)
            self.run_fw(script + "h n n o")
            self.assertEqual(self.cat(self.img, "/r.txt"), nl.join(lines).encode(), seed)

    def test_edit_limits(self):
        """太大、不是文本、行太长的说明原因；空文件能写；64 KB 满了不能再加；写不进去时原来的还在。"""
        full = (b"x"*99 + b"\n")*655 + b"y"*36
        make_image({"1.txt": b"", "2.txt": b"a\0b", "3.txt": b"z"*65537, "4.txt": full, "5.txt": b"k"*1024, "6.txt": b"k"*1023}, self.img)
        s = self.run_fw(SD + "h o o " + self.type("hi", -1) + "b o n h o s:bin b n h o s:big b n h o s:full o " + self.type("+", -1) +
                        "s:more b b n h o o s:long b b n h o o " + self.type("+", -2, "j", -1) + "b o")
        self.assertEqual(self.cat(self.img, "/1.txt"), b"hi")
        self.assertIn("不是文本文件", s["bin"])
        for shot in ("big", "more"):
            self.assertIn("超过 64 KB", s[shot])
        self.assertEqual(self.cat(self.img, "/4.txt"), full)
        self.assertIn("这一行太长", s["long"])
        self.assertEqual(self.cat(self.img, "/6.txt"), b"k"*1022 + b"j")
        s = self.run_fw(self.DISK + "n h o o " + self.type("+", -1) + "b o s:why b s:still", FW_DISK=self.disk, FW_DISK_RO="1")
        self.assertIn("写 USB 盘失败", s["why"])
        self.assertEqual(s["still"].split("|")[1], "* w.txt")
        self.assertEqual(self.cat(self.disk, "/w.txt"), b"w")

    def test_pick(self):
        """录到哪里：和文件管理一样逐级选，只列能写的地方和文件夹；K0 退出时不变；里面也能新建文件夹。"""
        rec = TestRecord.ENTER
        s = self.run_fw(rec + "o s:addr o s:store n o s:root n o s:docs n o o s:picked o b s:kept n o o o n n o t:已保存 s:done", FW_DISK=self.disk)
        self.assertEqual(s["addr"].split("|")[1], "录到")
        self.assertEqual(list(self.rows(s["addr"])), ["Icepi Zero", "USB Test SSD"])
        self.assertEqual(self.rows(s["store"]), {"SDRAM": "32 MB", "TF Card": "64 MB"})
        self.assertEqual(list(self.rows(s["root"])), ["录到这里", "docs", "z"])  # 没有文件
        self.assertIn("|TF Card/docs|", s["docs"])
        for shot in ("picked", "kept"):
            self.assertIn("|录到|TF Card/docs/sub|", s[shot])
        self.assertEqual(self.cat(self.img, "/docs/sub/rom250-0001.txt"), self.text(1000000))
        # USB 盘上新建一个文件夹，录到里面；再选回 SDRAM
        s = self.run_fw(rec + "o n o h n o " + self.type("rec", -1) + "s:new o o s:picked n o o o n n o t:已保存 b p p p o o o s:ram", FW_DISK=self.disk)
        self.assertEqual(self.selected_row("new"), 1)
        self.assertIn("|录到|USB Test SSD/rec|", s["picked"])
        self.assertEqual(self.cat(self.disk, "/rec/rom250-0001.txt"), self.text(1000000))
        self.assertIn("|录到|SDRAM|", s["ram"])

    def test_all_languages(self):
        for i in range(1, 14):
            with self.subTest(i):
                if os.path.exists(self.flash):
                    os.remove(self.flash)
                s = {}
                def go(script, files={"d/e/f.bin": b"1"*200000, "t.txt": b"one\ntwo", "u.txt": b"0"*70000, "v.txt": b"0"*2000}, **env):
                    make_image(files, self.img)
                    shutil.copy(os.path.join(OUT, "manage_usb.img"), self.disk)
                    s.update(self.run_fw(script, **{"FW_DISK": self.disk, **env}))
                    self.assertEqual(re.findall(r"^(?:CLIP|ERROR).*", self.out, re.M), [])
                go("o o " + "n "*i + "o b")
                go(SD + "s:ma h s:mb o s:mc b o h n n o s:md b b h n o b h n n o s:me b h n n n o " + self.type(-2, -1) + "s:mf b b "
                   "h n n n n o s:mg n o s:mh")
                go(SD + "n h s:mi o s:mj h s:mk o " + self.type("x", -1) + "s:ml b s:mm b h n n o b n h o s:mn b n h o o s:mo")
                go(SD + "s:mp", files={"._x": b""})
                go(SD + "s:mq", files={f"{k}": b"" for k in range(520)})
                go(SD + "h o b b b n o h n n o t:f.bin s:mv b " + "s:mr "*30)
                go(SD + "h n o b b b n o h n n o " + "s:ms "*30, FW_DISK_RO="1")
                go(SD + "h n n n n o " + self.type("a", -1) + "h n n n n n o " + self.type("a", -1) + "s:mu")
                for n in s:
                    if i > 2:
                        self.assertFalse(re.search("[\u4e00-\u9fff]", s[n]), (n, s[n]))
                    os.replace(os.path.join(OUT, n + ".ppm"), os.path.join(OUT, "lang", f"man{i}_{n}.ppm"))

class TestShare(TestManage):
    """局域网主机上的文件夹：长按的全部操作、编辑、和 TF 卡及 USB 盘互相复制、录到那里。
    主机是本机目录，配套程序是 esp32_model.c 里的模型；真实的 SMB 代码见 test_smb.py。"""
    NET   = "n o n n o n o "    # 主菜单 → 文件管理 → 主机（没接 USB 盘时）→ files；共享有 denied、files
    NET_D = "n o n n n o n o "  # 接着 USB 盘时
    test_menus = test_copy = test_move = test_rename_new = test_rename_case = test_delete_folder = test_deep = None
    test_failures = test_edit = test_edit_random = test_edit_limits = test_pick = None

    def setUp(self):
        super().setUp()
        self.esp, self.net = os.path.join(OUT, "esp.img"), os.path.join(OUT, "net")
        write(self.esp, AGENT.ljust(ESP_SIZE, b"\xff"))
        self.fill(self.FILES)

    def fill(self, files):
        shutil.rmtree(self.net, ignore_errors=True)
        self.share = os.path.join(self.net, "192.168.1.50", "files")
        os.makedirs(os.path.join(self.net, "192.168.1.50", "denied"))
        os.makedirs(self.share)
        for name, data in files.items():
            os.makedirs(os.path.dirname(os.path.join(self.share, name)), exist_ok=True)
            write(os.path.join(self.share, name), data)

    def files(self):
        """共享里的全部文件。"""
        return {os.path.relpath(os.path.join(d, f), self.share): read(os.path.join(d, f)) for d, _, fs in os.walk(self.share) for f in fs}

    def go(self, script, disk=False, **env):
        return self.run_fw(script, FW_ESP=self.esp, FW_NET=self.net, **({"FW_DISK": self.disk} if disk else {}), **env)

    def docs(self, at):
        return {at + k[4:]: v for k, v in self.FILES.items() if k.startswith("docs/")}

    def test_share_menus(self):
        s = self.go("n o n n o h s:shares b n o s:root h s:dir b n n h s:file b o s:short")
        self.assertEqual(list(self.rows(s["shares"])), ["复制"])       # 共享本身不能改
        self.assertEqual(list(self.rows(s["root"])), ["docs", "z", "a.txt", "中文.txt"])
        self.assertEqual(list(self.rows(s["dir"])), ["复制", "移动", "重命名", "删除", "新建文件", "新建文件夹"])
        self.assertEqual(list(self.rows(s["file"])), ["编辑文本", "复制", "移动", "重命名", "删除", "新建文件", "新建文件夹", "上传到 Google Drive"])
        self.assertEqual(list(self.rows(s["short"])), ["查看文本", "属性"])

    def test_share_inside(self):
        """在共享里复制、移动、改名、新建、删除。"""
        want = dict(self.FILES)
        s = self.go(self.NET + "h o b n o h n n n o " + self.DONE + "b h n n o " + self.DONE + "s:root")      # docs → z/，再放到根目录
        want |= self.docs("z/docs") | self.docs("docs (2)")
        self.assertEqual(self.files(), want)
        self.assertEqual(self.selected_row("root"), 1)
        s = self.go(self.NET + "h o b o h n n o s:self b b h n o b h n n o s:here b n n o h n n o " + self.DONE + "s:in")  # docs 移到 z/，那里已有 docs
        self.assertIn("不能放进它自己里面", s["self"])
        self.assertIn("它已经在这里了", s["here"])
        want = {k: v for k, v in want.items() if not k.startswith("docs/")} | self.docs("z/docs (2)")
        self.assertEqual(self.files(), want)
        s = self.go(self.NET + "h n n o " + self.type(" x", -1) + self.DONE + "s:name "                        # docs (2) 改名
                    "h n n n n o " + self.type("new", -1) + self.DONE + "h n n n n n n o " + self.type("dd", -1) + self.DONE + "s:dd "
                    "h n n n o s:ask n o " + self.DONE + "n n n n h n n n n o n o " + self.DONE + "s:end")     # 删 dd，再删最后的 中文.txt
        self.assertIn("|docs (2) x|", s["name"])
        self.assertIn("|dd|", s["dd"])
        self.assertIn("里面的全部内容都会删除", s["ask"].replace("|", ""))
        want = {k.replace("docs (2)/", "docs (2) x/") if not k.startswith("z/") else k: v for k, v in want.items() if k != "中文.txt"} | {"new.txt": b""}
        self.assertEqual(self.files(), want)
        self.assertFalse(os.path.exists(os.path.join(self.share, "dd")))
        s = self.go(self.NET + "h n n o " + self.type(*[-2]*10, "z", -1) + "s:same")
        self.assertIn("没有覆盖", s["same"].replace("|", ""))
        s = self.go(self.NET + "h n n n o n o " + self.DONE + "s:x")                                          # 整个文件夹
        self.assertEqual(self.files(), {k: v for k, v in want.items() if not k.startswith("docs")})

    def test_share_edit(self):
        s = self.go(self.NET + "n n h o s:open o " + self.type(" 1", -1) + "h o " + self.type("new", -1) + "h n n o s:saved b s:back")
        self.assertIn("|第二行 two|", s["open"])
        self.assertEqual(s["saved"].split("|")[1], "a.txt")
        want = self.FILES | {"a.txt": "one 1\r\nnew\r\n第二行 two\r\n\r\nend".encode()}
        self.assertEqual(self.files(), want)
        s = self.go(self.NET + "n n h o o " + self.type("?", -1) + "h n n o s:why", FW_NET_RO="1")
        self.assertIn("没有写入权限", s["why"])
        self.assertEqual(self.files(), want)

    def test_share_card(self):
        """和 TF 卡互相复制、移动；一个文件夹里有很多项。"""
        self.go(SD + "h n o b b b n n o n o h n n o " + self.DONE + "s:x")             # 卡上的 docs 移到共享：已有 docs，编号
        self.assertEqual(self.files(), self.FILES | self.docs("docs (2)"))
        self.assertNotIn("docs", self.ls(self.img, "/"))
        self.go(self.NET + "h n o b b b p p o n n o h n n o " + self.DONE + "s:x")     # 共享里的 docs 移到卡上
        self.check_docs(self.img, "/docs")
        self.assertEqual(self.files(), {k: v for k, v in self.FILES.items() if k[:5] != "docs/"} | self.docs("docs (2)"))
        many = {f"many/{i:04}.t": b"%d" % i for i in range(1100)} | {"many/s/.h": b"h", "big.bin": random.Random(9).randbytes(5000000)}
        self.fill(many)
        self.go(self.NET + "h o b b b p p o n n o h n n o " + self.DONE + "s:x")
        self.assertEqual(self.tree(self.img, "/many"), {"/" + k: v for k, v in many.items() if k[:4] == "many"} | {"/many/s/": None})
        self.go(self.NET + "h n n n o n o " + self.DONE + "s:x")                         # 删除 1101 项
        self.assertEqual(list(self.files()), ["big.bin"])
        self.go(self.NET + "h n n o b b b p p o n n o h n n o " + self.DONE + "s:x")   # 5 MB，分两次读；读完删掉原来的
        self.assertEqual(self.cat(self.img, "/big.bin"), many["big.bin"])
        self.assertEqual(self.files(), {})

    def test_share_disk(self):
        """和 USB 盘互相复制：两个设备轮流用 USB。"""
        big = random.Random(10).randbytes(9000000)
        self.fill(self.FILES | {"z/big.bin": big})
        for env in ({}, {"FW_DISK_ERRORS": "50", "FW_ESP_ERRORS": "50"}):
            with self.subTest(env):
                shutil.copy(os.path.join(OUT, "manage_usb.img"), self.disk)
                self.go(self.NET_D + "n h o b b b p o h n n o " + self.DONE + "s:x", True, **env)
                self.assertEqual(self.tree(self.disk, "/z"), {"/z/q.txt": b"q", "/z/big.bin": big})
                self.assertEqual(self.cat(self.disk, "/u/v.txt"), b"v"*5000)
        os.remove(os.path.join(self.share, "z", "big.bin"))
        self.go(self.DISK.replace("n o n o", "n o n n o") + "n h n o b b n o n o n h n n o " + self.DONE + "s:x", True)  # z 移回共享
        self.assertEqual(self.files(), self.FILES | {"z (2)/q.txt": b"q", "z (2)/big.bin": big})
        self.assertEqual(self.ls(self.disk, "/"), ["u", "w.txt"])

    def test_share_failures(self):
        """不让写、空间不够、内容写错、按 K0、拔掉 ESP32-S3：说明原因，不留半份，原来的都在。"""
        make_image({"d/a.bin": random.Random(6).randbytes(40000), "d/b.bin": random.Random(7).randbytes(3000000)}, self.img)
        go = SD + "h n o b b b n n o n o h n n o "
        for env, keys, why in (({"FW_NET_RO": "1"}, "", "没有写入权限"), ({"FW_NET_FULL": "1000000"}, "t:空间 ", "网络主机的空间不够"),
                               ({}, "t:b.bin e t:不一致 ", "读回的内容和写入的不一致"), ({}, "t:b.bin b t:已停止 ", "没有留下不完整的内容"),
                               ({}, "t:读回 b t:已停止 ", "没有留下不完整的内容"), ({}, "t:b.bin u t:失败 ", "写入失败")):
            with self.subTest(env=env, keys=keys):
                self.fill(self.FILES)
                s = self.go(go + keys + "s:why", **env)
                self.assertIn(why, s["why"].replace("|", ""))
                self.assertEqual(len(self.tree(self.img, "/d")), 2)
                if " u " not in " " + keys:  # 断开以后没法收拾
                    self.assertEqual(self.files(), self.FILES)
                    self.assertFalse(os.path.exists(os.path.join(self.share, "d")))
        self.fill(self.FILES)
        for op, why in (("h n n n o n o ", "停在"), ("h n n o " + self.type("x", -1), "没有写入权限"), ("h n n n n n o " + self.type("x", -1), "没有写入权限")):
            s = self.go(self.NET + op + "s:why", FW_NET_RO="1")
            self.assertIn(why, s["why"].replace("|", ""))
            self.assertIn("没有写入权限", s["why"].replace("|", ""))
        write(self.esp, esp_merged(300000, 1, b"icepi-agent 5 2.0.0\0").ljust(ESP_SIZE, b"\xff"))
        for op in ("h o b n h n n o ", "n n h o o " + self.type("x", -1) + "h n n o ", "h n n n n o " + self.type("x", -1)):
            s = self.go(self.NET + op + "s:old")
            self.assertIn("配套程序太旧", s["old"])
        self.assertEqual(self.files(), self.FILES)

    REC = TestRecord.ENTER + "o n n o "  # 录制 → 录到 → 主机（前面是 Google Drive）

    def test_share_record(self):
        """录到共享里的文件夹：名字不重复、校验、按 K0 提前停；不让写、空间不够、断开时说明原因。"""
        s = self.go(TestRecord.ENTER + "o s:addr n n o s:shares n o s:root n o o s:picked n o o o n n o t:已保存 s:done b s:page")
        self.assertEqual(list(self.rows(s["addr"])), ["Icepi Zero", "Google Drive", "NAS-BOX"])
        self.assertEqual(list(self.rows(s["shares"])), ["denied", "files"])              # 不能录到共享外面
        self.assertEqual(list(self.rows(s["root"])), ["录到这里", "docs", "z"])
        self.assertIn("|录到|NAS-BOX/files/docs|", s["picked"])
        self.assertIn("已保存并校验：//192.168.1.50/files/docs/rom250-0001.txt", s["done"].replace("|", ""))
        want = self.FILES | {"docs/rom250-0001.txt": self.text(1000000)}
        self.assertEqual(self.files(), want)
        self.assertEqual(re.findall(r"^PATHS (\w+)", self.out, re.M), ["10", "00"])
        here = self.REC + "n o n o o n n n o "
        s = self.go(here + "s:x "*60 + "b t:已保存 s:done", FW_SLOW="1", FW_RING="65536")
        got = self.files()["docs/rom250-0002.txt"]
        self.assertTrue(1000 < len(got) < 7000000)
        self.assertEqual(got, self.text(len(got)))
        s = self.go(here + "t:读回 b t:没有校验 s:done")
        self.assertEqual(self.files()["docs/rom250-0003.txt"], self.text(8000000))
        before = self.files()
        for env, keys, why in (({"FW_NET_RO": "1"}, "t:权限 ", "没有写入权限"), ({"FW_NET_FULL": "5000000"}, "", "空间不够：要 8 MB，只剩 5 MB"),
                               ({"FW_SLOW": "1"}, "s:x "*60 + "u t:失败 ", "写入失败")):
            s = self.go(here + keys + "s:why", **env)
            self.assertIn(why, s["why"].replace("|", ""))
            self.assertEqual({k: v for k, v in self.files().items() if k[-5:] != ".part"}, before)

    def test_all_languages(self):
        for i in range(1, 14):
            with self.subTest(i):
                if os.path.exists(self.flash):
                    os.remove(self.flash)
                self.fill({"d/f.bin": b"1"*3000, "t.txt": b"one"})
                make_image({"d/f.bin": b"1"*200000}, self.img)
                self.go("o o " + "n "*i + "o b")
                s, steps = {}, [
                    (self.NET + "h s:na b n h o o " + self.type("x", -1) + "h n n o s:nb", {"FW_NET_RO": "1"}),
                    (SD + "h o b b b n n o n o h n n o " + "s:nc "*40, {"FW_NET_FULL": "1000"}),
                    (SD + "h o b b b n n o n o h n n o t:f.bin u " + "s:nd "*1500, {}),
                    (TestRecord.ENTER + "o s:ne n n o s:nf n o s:ng o s:nh n n n o " + "s:ni "*400, {}),
                    (self.NET + "h n n n o n o s:nj", {"FW_NET_RO": "1"})]
                for script, env in steps:
                    s.update(self.go(script, **env))
                    self.assertEqual(re.findall(r"^(?:CLIP|ERROR).*", self.out, re.M), [])
                write(self.esp, esp_merged(300000, 1, b"icepi-agent 5 2.0.0\0").ljust(ESP_SIZE, b"\xff"))
                s.update(self.go(self.NET + "h n n n n o " + self.type("a", -1) + "s:nk"))
                self.assertEqual(re.findall(r"^(?:CLIP|ERROR).*", self.out, re.M), [])
                write(self.esp, AGENT.ljust(ESP_SIZE, b"\xff"))
                for n in s:
                    if i > 2:
                        self.assertFalse(re.search("[\u4e00-\u9fff]", s[n]), (n, s[n]))
                    os.replace(os.path.join(OUT, n + ".ppm"), os.path.join(OUT, "lang", f"net{i}_{n}.ppm"))


class Google(http.server.ThreadingHTTPServer):
    """假的 Google：换令牌和上传两个接口，按文档的规定严格检查请求。凭证都是假的。
    faults：{第几个上传请求（从 1 起）: (怎么出错, 参数)}：cut 收到这么多字节就断开；keep 只留下这么多字节；status 直接答这个状态；
    lost 都收下了，但应答没送到；expire 令牌提前失效。token_cuts：前几次换令牌时断开；hang_up：每段答完就断开。"""
    KEYS = {"clientId": "123-abc.apps.googleusercontent.com", "clientSecret": "GO+CS&PX/=1", "refreshToken": "1//0test-_Refresh"}
    PART = 262144  # Google 的规定：除了最后一段，都要是它的整数倍
    daemon_threads = True

    def __init__(self, faults={}, folders=("folder-1",), quota=1 << 40, life=3599, token_error=None, corrupt=False, token_cuts=0, hang_up=False):
        super().__init__(("127.0.0.1", 0), self.Handler)
        self.faults, self.folders, self.quota, self.life, self.token_error, self.corrupt = faults, folders, quota, life, token_error, corrupt
        self.token_cuts, self.hang_up, self.links = token_cuts, hang_up, 0
        self.files, self.sessions, self.log, self.bad, self.tokens, self.valid, self.count = [], {}, [], [], 0, None, 0
        threading.Thread(target=self.serve_forever, daemon=True).start()

    def handle_error(self, request, address):
        self.bad.append(repr(sys.exc_info()[1]))

    def process_request(self, request, address):
        self.links += 1
        super().process_request(request, address)

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *a):
            pass

        def reply(self, status, body=None, **headers):
            data = json.dumps(body, indent=1).encode() if body else b""
            self.send_response(status)
            for k, v in headers.items():
                self.send_header(k, v)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            self.close_connection = (status != 308 and "Location" not in headers) or self.server.hang_up  # 开始上传和各段可以共用一条连接

        def refuse(self, status, reason):
            self.reply(status, {"error": {"code": status, "message": "no", "errors": [{"message": "no", "domain": "global", "reason": reason}]}})

        def stored(self, meta, data):
            g = self.server
            if g.corrupt:
                data = bytes([data[0] ^ 1]) + data[1:]
            g.files.append((meta["name"], meta.get("parents"), meta["mimeType"], data))
            self.reply(200, {"size": str(len(data)), "md5Checksum": hashlib.md5(data).hexdigest()})

        def do_POST(self):
            g, size, url = self.server, int(self.headers["Content-Length"]), urllib.parse.urlsplit(self.path)
            if url.path == "/token":
                q = dict(urllib.parse.parse_qsl(self.rfile.read(size).decode(), strict_parsing=True))
                assert self.headers["Host"] == "oauth2.googleapis.com" and "Authorization" not in self.headers
                assert self.headers["Content-Type"] == "application/x-www-form-urlencoded"
                assert q == {"grant_type": "refresh_token", "client_id": g.KEYS["clientId"], "client_secret": g.KEYS["clientSecret"],
                             "refresh_token": g.KEYS["refreshToken"]}, q
                if g.token_cuts:
                    g.token_cuts -= 1
                    self.close_connection = True
                    return self.connection.close()
                if g.token_error:
                    return self.reply(*g.token_error)
                g.tokens += 1
                g.valid = f"ya29.{g.tokens}-" + "x"*1500
                return self.reply(200, {"access_token": g.valid, "expires_in": g.life, "scope": "x", "token_type": "Bearer"})
            self.upload(url, size)

        def do_PUT(self):
            self.upload(urllib.parse.urlsplit(self.path), int(self.headers["Content-Length"]))

        def upload(self, url, size):
            g, q = self.server, dict(urllib.parse.parse_qsl(url.query))
            g.count += 1
            fault, arg = g.faults.get(g.count, ("", 0))
            g.log.append((q["uploadType"], self.command, size, self.headers["Content-Range"]))
            assert url.path == "/upload/drive/v3/files" and self.headers["Host"] == "www.googleapis.com"
            if fault == "expire":
                g.valid = None
            if fault == "cut":
                body = self.rfile.read(arg)
                if "upload_id" in q and self.headers["Content-Range"][6] != "*":
                    g.sessions[q["upload_id"]][1].extend(body[:len(body) // g.PART * g.PART])
                self.close_connection = True
                return self.connection.close()
            body = self.rfile.read(size)
            if len(body) < size:  # 按 K0 停下，或者拔掉了
                self.close_connection = True
                return
            if fault == "status":
                return self.reply(arg)
            if self.headers["Authorization"] != f"Bearer {g.valid}":
                return self.refuse(401, "authError")
            if q["uploadType"] == "multipart":
                kind, mark = self.headers["Content-Type"].split("; boundary=")
                assert kind == "multipart/related"
                head, rest = body.split(b"\r\n\r\n", 1)
                assert head == f"--{mark}\r\nContent-Type: application/json; charset=UTF-8".encode(), head
                meta, rest = rest.split(f"\r\n--{mark}\r\nContent-Type: ".encode(), 1)
                kind, rest = rest.split(b"\r\n\r\n", 1)
                meta, end = json.loads(meta), f"\r\n--{mark}--\r\n".encode()
                assert rest.endswith(end) and meta["mimeType"] == kind.decode()
                data = rest[:-len(end)]
                assert len(data) <= 5 << 20
            elif self.command == "POST":
                assert self.headers["Content-Type"] == "application/json; charset=UTF-8"
                meta, data = json.loads(body), b""
            if "upload_id" not in q:
                if any(f not in g.folders for f in meta.get("parents", [])):
                    return self.refuse(404, "notFound")
                if len(data) > g.quota:
                    return self.refuse(403, "storageQuotaExceeded")
                if q["uploadType"] == "multipart":
                    if fault == "lost":
                        g.files.append((meta["name"], None, "", data))
                        self.close_connection = True
                        return self.connection.close()
                    return self.stored(meta, data)
                name = f"s{len(g.sessions)}"
                g.sessions[name] = (meta, bytearray())
                return self.reply(200, Location=f"https://www.googleapis.com/upload/drive/v3/files?uploadType=resumable&upload_id={name}")
            meta, have = g.sessions[q["upload_id"]]
            what, total = self.headers["Content-Range"].removeprefix("bytes ").split("/")
            if what != "*":
                a, b = map(int, what.split("-"))
                assert a == len(have) and b - a + 1 == size, (what, len(have))
                assert total != "*" and b + 1 == int(total) or size % g.PART == 0, (what, total)
                have.extend(body[:arg] if fault == "keep" else body)
            else:
                assert size == 0
            if len(have) > g.quota:
                return self.refuse(403, "storageQuotaExceeded")
            if fault == "lost":
                self.close_connection = True
                return self.connection.close()
            if total != "*" and len(have) == int(total):
                return self.stored(meta, bytes(have))
            return self.reply(308, **({"Range": f"bytes=0-{len(have) - 1}"} if have else {}))


class TestDrive(TestShare):
    """上传到 Google Drive：长按上传，边录边传。固件、真实的 esp32/src/drive.cpp、假的 Google（上面）连在一起跑。"""
    KEYS_FILE = "system/google-drive.json"
    PART = 524288  # 录制时每段这么大，见 drive.h
    UP = "h n n n n n n n o "  # 长按文件 → 上传到 Google Drive
    test_share_menus = test_share_inside = test_share_edit = test_share_card = test_share_disk = test_share_failures = test_share_record = None

    def up(self, script, files, keys=None, google={}, **env):
        """files 放在卡上。返回 (截图, 服务器)。"""
        keys = Google.KEYS if keys is None else keys
        make_image(files | ({self.KEYS_FILE: keys if isinstance(keys, bytes) else json.dumps(keys).encode()} if keys else {}), self.img)
        g = Google(**google)
        try:
            s = self.go(script, FW_GOOGLE=str(g.server_address[1]), **env)
        finally:
            g.shutdown()
            g.server_close()
        self.assertEqual(g.bad, [])
        for secret in (*Google.KEYS.values(), "ya29"):  # 凭证不能出现在屏幕和记录里
            self.assertNotIn(secret, self.out)
        return s, g

    def test_small(self):
        """5 MB 以内一次发完：名字里有特殊字符，空文件，正好 5 MB，最外层和指定的文件夹。"""
        for name, data, folder in (("中文 'a&b.txt", b"hello\r\n--x--\r\n", None), ("空.bin", b"", "folder-1"), ("图.JPG", random.Random(1).randbytes(5 << 20), "folder-1")):
            with self.subTest(name):
                s, g = self.up(SD + "n " + self.UP + "t:已上传 s:done b s:back", {name: data}, Google.KEYS | ({"folderId": folder} if folder else {}))
                kind = {"txt": "text/plain", "bin": "application/octet-stream", "JPG": "image/jpeg"}[name[-3:]]
                self.assertEqual(g.files, [(name, [folder] if folder else None, kind, data)])
                self.assertEqual([x[:2] for x in g.log], [("multipart", "POST")])
                self.assertIn(f"{name}{len(data)} 字节", s["done"].replace("|", ""))
                self.assertIn(f"|{name}|", s["back"])

    def test_big(self):
        """大于 5 MB 分段：各种中断都从断开的地方接着传，内容一字节不差，只留下一个文件。"""
        data = random.Random(2).randbytes((11 << 20) + 12345)
        go   = SD + "n " + self.UP + "t:已上传 s:done"
        for faults, extra in (({}, 0), ({2: ("cut", 3000000)}, 2), ({2: ("cut", 1000)}, 2), ({2: ("keep", 1 << 20)}, 1), ({3: ("status", 503)}, 2),
                              ({3: ("expire", 0)}, 2), ({2: ("lost", 0)}, 1), ({4: ("lost", 0)}, 1),
                              ({2: ("cut", 300000), 3: ("status", 500), 4: ("cut", 0), 5: ("keep", 0), 6: ("status", 429)}, None)):
            with self.subTest(faults):
                s, g = self.up(go, {"a.bin": data}, google={"faults": faults})
                self.assertEqual(len(g.files), 1)
                self.assertEqual(g.files[0][3], data)
                if extra is not None and not (extra == 1 and faults.get(4)):
                    self.assertLessEqual(len(g.log), 4 + extra)
        self.up(go, {"a.bin": data}, google={"life": 30})  # 令牌总是快过期：每步都换新的

    def test_retry(self):
        """网络不稳：换令牌、开始上传、发小文件时断开，都会再试；没等到答复的不重发，免得多出一份。"""
        small, big = {"a.txt": b"abc"*1000000}, {"a.txt": b"1"*6000000}  # 要比网络缓冲大得多，否则断开前已全部发出
        go = SD + "n " + self.UP + "t:已上传 s:done"
        for files, google in ((small, {"token_cuts": 4}), (small, {"faults": {1: ("cut", 20000), 2: ("cut", 0), 3: ("cut", 700000)}}),
                              (big, {"token_cuts": 2, "faults": {1: ("cut", 0), 2: ("status", 503)}})):
            s, g = self.up(go, files, google=google)
            self.assertEqual([f[3] for f in g.files], [files["a.txt"]])
        s, g = self.up(SD + "n " + self.UP + "t:答复 s:why", small, google={"faults": {1: ("lost", 0)}})
        self.assertIn("请先看 Drive", s["why"].replace("|", ""))
        self.assertEqual(len(g.files), 1)
        for cuts in ({"token_cuts": 99}, {"faults": {k: ("cut", 0) for k in range(1, 99)}}):  # 等着再试时按 K0
            s, g = self.up(SD + "n " + self.UP + "s:x "*300 + "b t:已停止 s:why", small, google=cuts)
            self.assertEqual(g.files, [])
        s, g = self.up(self.REC + "n n n o " + "s:x "*300 + "b t:开始录制 s:page", {"x": b""}, google={"token_cuts": 99})
        self.assertIn("|录到|Google Drive|", s["page"])
        s, g = self.up(self.REC + "n n n o t:已上传 s:done", {"x": b""}, google={"token_cuts": 3, "faults": {1: ("cut", 0), 2: ("cut", 0)}})
        self.assertEqual([f[3] for f in g.files], [self.text(8000000)])

    def test_sources(self):
        """局域网里的和 USB 盘上的文件；USB 传输出错时重发。"""
        data = random.Random(3).randbytes(6000000)
        self.fill({"n.bin": data})
        s, g = self.up(self.NET + self.UP + "t:已上传 s:done", {"x": b""})
        self.assertEqual(g.files[0][3], data)
        make_image({"u.bin": data}, self.disk)
        for env in ({}, {"FW_DISK_ERRORS": "50", "FW_ESP_ERRORS": "50"}):
            s, g = self.up("n o n n o " + self.UP + "t:已上传 s:done b s:back", {"x": b""}, FW_DISK=self.disk, **env)
            self.assertEqual(g.files[0][3], data)
            self.assertIn("|u.bin|", s["back"])

    def test_refused(self):
        """说明原因，不留下文件。"""
        bad = lambda status, error: {"token_error": (status, {"error": error, "error_description": "secret detail"})}
        big = {"a.txt": b"1"*6000000}
        for files, keys, google, why in (
                ({}, {}, {}, "读不到凭证"), ({}, {"clientId": "a", "clientSecret": "b"}, {}, "读不到凭证"), ({}, b"{ not json", {}, "读不到凭证"),
                ({}, None, bad(400, "invalid_grant"), "refreshToken 已失效"), ({}, None, bad(401, "invalid_client"), "clientId 或 clientSecret 不对"),
                ({}, None, bad(400, "unsupported"), "没有接受：unsupported"),
                ({}, Google.KEYS | {"folderId": "other"}, {}, "找不到 folderId"), (big, Google.KEYS | {"folderId": "other"}, {}, "找不到 folderId"),
                ({}, None, {"quota": 1}, "空间不够"), (big, None, {"quota": 5500000}, "空间不够"),
                ({}, None, {"faults": {1: ("status", 500)}}, "没有接受：status 500"), ({"a.txt": b"1"*3000000}, None, {"faults": {k: ("cut", 10) for k in range(1, 99)}}, "连不上 Google"), ({}, None, {"token_cuts": 99}, "连不上 Google"),
                (big, None, {"faults": {k: ("status", 404) for k in range(2, 9)}}, "没有接受：status 404"),
                (big, None, {"faults": {k: ("cut", 0) for k in range(2, 99)}}, "连不上 Google")):
            with self.subTest(why=why, google=google):
                row = "" if keys == {} else "n "
                s, g = self.up(SD + row + self.UP + "t:K0：返回 s:x " + "s:why "*3, {"a.txt": b"abc"} | files, keys, google)
                self.assertIn(why.replace(" ", ""), s["why"].replace("|", "").replace(" ", ""))
                self.assertNotIn("secret detail", self.out)
                self.assertEqual(g.files, [])
        s, g = self.up(SD + "n " + self.UP + "t:不一致 s:why", {"a.txt": b"abc"}, google={"corrupt": True})
        self.assertIn("删掉它重新上传", s["why"].replace("|", ""))
        write(self.esp, esp_merged(300000, 1, b"icepi-agent 6 2.0.0\0").ljust(ESP_SIZE, b"\xff"))
        s, g = self.up(SD + "n " + self.UP + "s:old", {"a.txt": b"abc"})
        self.assertIn("没有应答或太旧", s["old"].replace("|", ""))
        s, g = self.up(TestRecord.ENTER + "o s:addr n o s:old", {"a.txt": b"abc"})
        self.assertIn("要更新配套程序", s["addr"])
        self.assertIn("没有应答或太旧", s["old"].replace("|", ""))

    def test_stop(self):
        """按 K0：停下，Drive 里什么都没有；拔掉 ESP32-S3：说明原因。"""
        big = {"a.bin": b"1"*12000000}
        for faults in ({}, {2: ("cut", 0), 3: ("cut", 0), 4: ("cut", 0)}):
            s, g = self.up(SD + "n " + self.UP + "s:x "*300 + "b t:已停止 s:why", big, google={"faults": faults})
            self.assertEqual(g.files, [])
        s, g = self.up(SD + "n " + self.UP + "s:x "*300 + "u t:没有应答 s:why", big)
        self.assertEqual(g.files, [])

    REC = TestRecord.ENTER + "o n o "  # 录制 → 录到 → Google Drive

    def test_record(self):
        """边录边传：总长事先不知道，按 K0 提前停也完整。"""
        s, g = self.up(self.REC + "s:page n o o o n o s:same n o t:已上传 s:done b s:end", {"x": b""}, Google.KEYS | {"folderId": "folder-1"})
        self.assertIn("|录到|Google Drive|", s["page"])
        self.assertIn("|读回校验|MD5|", s["same"])
        self.assertEqual(g.files, [("rom250-0001.txt", ["folder-1"], "text/plain", self.text(1000000))])
        self.assertIn("Google Drive/rom250-0001.txt999996 字节", s["done"].replace("|", ""))
        self.assertEqual(re.findall(r"^PATHS (\w+)", self.out, re.M)[-1], "00")
        for env, google in (({}, {}), ({"FW_RING": "1048576"}, {"faults": {3: ("cut", 200000), 9: ("lost", 0)}})):
            s, g = self.up(self.REC + "n n n o t:已上传 s:done", {"x": b""}, google=google, **env)
            self.assertEqual([f[3] for f in g.files], [self.text(8000000)])
        s, g = self.up(self.REC + "n n n o " + "s:x "*60 + "b t:已上传 s:done", {"x": b""}, FW_SLOW="1", FW_RING="1048576")
        got = g.files[0][3]
        self.assertTrue(1000 < len(got) < 7000000, len(got))
        self.assertEqual(got, self.text(len(got)))
        s, g = self.up(self.REC + "n n n o t:已上传 s:done", {"x": b""})
        self.assertEqual((len(g.log), g.links), (2 + 8000000 // self.PART, 2))                   # 换令牌一条连接；开始上传和 16 段共用一条
        for google in ({"hang_up": True}, {"faults": {5: ("lost", 0), 9: ("status", 500), 12: ("expire", 0)}}):
            s, g = self.up(self.REC + "n n n o t:已上传 s:done", {"x": b""}, google=google)
            self.assertEqual([f[3] for f in g.files], [self.text(8000000)])
        s, g = self.up(self.REC + "n n n o t:连不上 s:why b s:end", {"x": b""}, google={"faults": {k: ("cut", 0) for k in range(1, 99)}})
        self.assertEqual(g.files, [])

    def test_record_stop(self):
        """按 K0 很快停下：之后再传的不超过一段多一点，屏幕上说明正在保存。"""
        s, g = self.up(self.REC + "n n n o t:2. s:before b t:已上传 s:done", {"x": b""})
        got = g.files[0][3]
        self.assertEqual(got, self.text(len(got)))
        self.assertLess(len(got), 3100000 + 2*self.PART)
        self.assertIn(f"{len(got)} 字节", s["done"])
        s, g = self.up(self.REC + "n n n o t:524 b t:正在保存 s:saving t:已上传 s:done", {"x": b""}, google={"faults": {k: ("cut", 0) for k in range(3, 7)}})
        got = g.files[0][3]
        self.assertEqual(got, self.text(len(got)))
        self.assertLessEqual(len(got), 2*self.PART + 4096)  # 断着网时按的：只有正在传的和提前录的
        self.assertNotIn("K0", s["saving"])

    def test_all_languages(self):
        for i in range(1, 14):
            with self.subTest(i):
                if os.path.exists(self.flash):
                    os.remove(self.flash)
                self.go("o o " + "n "*i + "o b")
                s, one = {}, {"a.txt": b"abc"}
                def go(script, files=one, keys=None, **google):
                    s.update(self.up(script, files, keys, google)[0])
                    self.assertEqual(re.findall(r"^(?:CLIP|ERROR).*", self.out, re.M), [])
                go(SD + "n h s:ga n n n n n n n o " + "s:gb "*400)
                go(SD + self.UP + "s:gx "*200 + "s:gc", keys={})
                for k, error in (("gd", "invalid_grant"), ("ge", "invalid_client"), ("gf", "other")):
                    go(SD + "n " + self.UP + f"s:{k} "*300, token_error=(400, {"error": error}))
                go(SD + "n " + self.UP + "s:gg "*400, keys=Google.KEYS | {"folderId": "x"})
                go(SD + "n " + self.UP + "s:gh "*400, quota=1)
                go(SD + "n " + self.UP + "s:gi "*1500, faults={k: ("cut", 0) for k in range(1, 99)})
                go(SD + "n " + self.UP + "s:gn "*400, faults={1: ("lost", 0)})
                go(SD + "n " + self.UP + "s:gj "*400, corrupt=True)
                go(TestRecord.ENTER + "o s:gk n o s:gl n n n o " + "s:gm "*40)
                for n in s:
                    if i > 2:
                        self.assertFalse(re.search("[\u4e00-\u9fff]", s[n]), (n, s[n]))
                    os.replace(os.path.join(OUT, n + ".ppm"), os.path.join(OUT, "lang", f"drive{i}_{n}.ppm"))


class TestOTA(FirmwareCase):
    """系统镜像：从（模拟的）GitHub 下载，更新 Icepi Zero 和 ESP32-S3。"""
    ENTER = "n n n o o "
    JOIN  = "o n o "  # 没连 Wi-Fi：扫描后选不要密码的 Guest 1

    def setUp(self):
        super().setUp()
        self.esp     = os.path.join(OUT, "esp.img")
        self.release = os.path.join(OUT, "release")
        shutil.copy(os.path.join(OUT, "esp_sd.img"), self.img)
        write(self.esp, AGENT.ljust(ESP_SIZE, b"\xff"))
        bit, fw = make_bit(size=100000), random.Random(5).randbytes(150000)
        self.bit = b"\xff" + bit[bit.index(b"\xff\xff\xbd\xb3"):]
        self.fw  = fw
        self.files = {"icepi-zero-1.1.0.img": mkrelease.make_image("1.1.0", bit, fw),
                      "esp32-s3-1.1.0.bin": esp_merged(280000, 9, b"icepi-agent 4 1.1.0\0")}
        self.publish()

    def publish(self, version="1.1.0"):
        shutil.rmtree(self.release, ignore_errors=True)
        os.makedirs(self.release)
        for name, data in {**self.files, "manifest.txt": make_manifest(version, self.files)}.items():
            write(os.path.join(self.release, name), data)

    def run_ota(self, script, **env):
        return self.run_fw(self.ENTER + script, FW_ESP=self.esp, FW_RELEASE=self.release, **env)

    def test_download(self):
        """只下载卡上没有的；再查一次说已是最新；卡上的坏文件会重新下载。"""
        s = self.run_ota("s:empty " + self.JOIN + "t:已下载 s:done b s:list o t:已是最新 s:again")
        self.assertEqual(s["empty"].split("|")[1:], ["系统镜像", "按下：选择　K0：返回", "从 GitHub 下载最新版", ""])
        self.assertIn("已下载 1.1.0 版", s["done"])
        self.assertIn("|esp32-s3-1.1.0.bin|273 KB|icepi-zero-1.1.0.img|244 KB", s["list"])
        self.assertIn("已是最新：1.1.0 版", s["again"])
        self.assertEqual(re.findall("^GET (.*)", self.out, re.M),
                         ["manifest.txt", "icepi-zero-1.1.0.img", "esp32-s3-1.1.0.bin", "manifest.txt"])
        self.files["esp32-s3-1.1.0.bin"] = esp_merged(280000, 10, b"icepi-agent 4 1.1.0\0")
        self.publish()
        self.run_ota(self.JOIN + "t:已下载 s:x")
        self.assertEqual(re.findall("^GET (.*)", self.out, re.M), ["manifest.txt", "esp32-s3-1.1.0.bin"])

    def test_download_failures(self):
        """出错时说明原因，不留下坏文件。"""
        s = self.run_ota(self.JOIN + "t:下载失败 s:cut b s:list", FW_RELEASE_CUT="90000")
        self.assertIn("下载失败", s["cut"])
        self.assertNotIn("1.1.0", s["list"])
        write(os.path.join(self.release, "esp32-s3-1.1.0.bin"), b"\xe9" * 280000)  # 与清单不符
        s = self.run_ota(self.JOIN + "t:校验不一致 s:bad b s:list")
        self.assertIn("校验不一致", s["bad"])
        self.assertIn("icepi-zero-1.1.0.img", s["list"])
        self.assertNotIn("esp32-s3", s["list"])
        shutil.rmtree(self.release)
        s = self.run_ota(self.JOIN + "t:下载失败 s:none")
        self.assertIn("下载失败", s["none"])
        s = self.run_fw(self.ENTER + "o s:noesp")
        self.assertIn("没有检测到 ESP32-S3", s["noesp"])
        write(self.esp, esp_merged(300000, 1, b"icepi-agent 1\0").ljust(ESP_SIZE, b"\xff"))
        s = self.run_ota("o s:old")
        self.assertIn("配套程序太旧", s["old"])

    def test_cancel(self):
        s = self.run_ota(self.JOIN + "t:icepi-zero-1.1.0.img b t:GitHub s:list o t:已下载 s:done")
        self.assertNotIn("1.1.0", s["list"])
        self.assertIn("已下载 1.1.0 版", s["done"])

    def test_manifest_names(self):
        """清单里的文件名不能指到别的目录。"""
        write(os.path.join(self.release, "manifest.txt"), b"icepi-os 1.1.0\n../bit/x.bit 5 " + b"0"*64 + b"\n")
        s = self.run_ota(self.JOIN + "t:校验不一致 s:bad")
        self.assertIn("校验不一致", s["bad"])

    def put_system(self):
        files = {"system/" + n: d for n, d in self.files.items()}
        files["system/icepi-zero-1.0.0.img"] = mkrelease.make_image("1.0.0", make_bit(size=1000), b"old")
        files["system/bad.img"] = self.files["icepi-zero-1.1.0.img"][:-1] + b"?"
        make_image(files, self.img)

    def test_update_board(self):
        self.put_system()
        s = self.run_ota("s:list n n n n o s:ask n o s:after")
        self.assertIn("|icepi-zero-1.0.0.img|当前版本|", s["list"])
        self.assertIn("把系统从 1.0.0 版换成 1.1.0 版", s["ask"])
        self.assertIn("REBOOT", self.out)
        self.assertIn("请断电再上电", s["after"])  # 电脑端不会真的重启
        self.assertEqual(self.flash_data(0, len(self.bit)), self.bit)
        self.assertEqual(self.flash_data(0x200000, len(self.fw)), self.fw)
        self.assertEqual(self.flash_data(APP, 256 + len(self.bit)), b"\xff"*256 + self.bit)
        self.assertEqual(self.flash_data(0xFF0000, 0x10000), b"\xff"*0x10000)

    def test_update_board_refused(self):
        self.put_system()
        s = self.run_ota("n o s:bad b n n n o o s:cancel")
        self.assertIn("文件已损坏", s["bad"].replace("|", ""))
        self.assertNotIn("REBOOT", self.out)
        self.assertEqual(set(self.flash_data(0, 16 << 20)), {0xFF})

    def test_update_board_failures(self):
        self.put_system()
        for script in ("n n n n o n c o s:x", "n n n n o n f:300 o s:x"):  # 写错一位；中途拔卡
            s = self.run_ota(script)
            self.assertIn("更新没有完成", s["x"])
            self.assertNotIn("REBOOT", self.out)

    def test_update_esp(self):
        """更新配套程序，保留 Wi-Fi 设置所在的分区。"""
        self.put_system()
        before = read(self.esp)
        s = self.run_ota("n n o s:ask n o s:done b s:list")
        self.assertIn("esp32-s3-1.1.0.bin", s["ask"])
        self.assertIn("已写入并校验", s["done"])
        self.assertIn("|esp32-s3-1.1.0.bin|当前版本|", s["list"])
        want = bytearray(before)
        new  = self.files["esp32-s3-1.1.0.bin"]
        end  = (len(new) + 4095)//4096*4096
        want[:end] = new.ljust(end, b"\xff")
        want[0x9000:0xE000] = before[0x9000:0xE000]
        self.assertEqual(read(self.esp), want)

    def test_all_languages(self):
        for i in range(1, 14):
            with self.subTest(i):
                if os.path.exists(self.flash):
                    os.remove(self.flash)
                self.put_system()
                write(self.esp, AGENT.ljust(ESP_SIZE, b"\xff"))
                self.run_fw("o o " + "n "*i + "o b")
                s = self.run_ota("s:ota n o s:otabad b n n n o s:otaask n o s:otadone b n b s:otaprog")
                self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
                self.assertIn("1.1.0", s["otaask"])
                s.update(self.run_ota(self.JOIN + "t:1.1.0 s:otasame"))
                self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
                shutil.copy(os.path.join(OUT, "esp_sd.img"), self.img)
                s.update(self.run_ota(self.JOIN + "t:.img s:otaget"))
                self.assertEqual(re.findall(r"^CLIP.*", self.out, re.M), [])
                for n in s:
                    os.replace(os.path.join(OUT, n + ".ppm"), os.path.join(OUT, "lang", f"esp{i}_{n}.ppm"))


def tearDownModule():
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
