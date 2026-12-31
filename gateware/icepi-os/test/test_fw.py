"""固件在电脑端运行：用脚本操作界面，检查屏幕文字、SD 卡和 Flash 的结果。

运行：python3 test/test_fw.py
截图存到 build/host/*.png（需要 Pillow，没有则跳过）。
"""

import hashlib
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


AGENT = esp_merged(300000, 1, b"icepi-agent 5 1.0.0\0")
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
                       ("ui.c", []), ("fs.c", []), ("clock.c", []), ("image.c", []), ("png.c", []), ("jpeg.c", []), ("usb.c", []), ("lang.c", []), ("strings.c", []), ("app_settings.c", []), ("app_files.c", []),
                       ("app_hardware.c", []), ("app_programs.c", []), ("app_monitor.c", []), ("app_record.c", []), ("store.c", []), ("app_system.c", []), ("sha256.c", []),
                       ("app_esp32.c", []), ("esp32.c", []), ("usbhost.c", []), ("font.S", []),
                       (os.path.join(OUT, "ff.c"), []), (os.path.join(OUT, "ffunicode.c"), []),
                       (os.path.join(HERE, "hal_host.c"), []), (os.path.join(HERE, "esp32_model.c"), []), (os.path.join(HERE, "disk_model.c"), [])]:
        obj = os.path.join(OUT, os.path.basename(src) + ".o")
        subprocess.run(cc + extra + ["-c", src, "-o", obj], cwd=FW, check=True)
        objs.append(obj)
    for src in ("test/serve_glue.cpp", "esp32/src/serve.cpp"):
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
        for f in ("main", "ui", "fs", "app_settings", "app_files", "app_hardware", "app_programs", "app_esp32", "app_system", "app_monitor", "app_record", "store"):
            src = re.sub(r"/\*.*?\*/", "", read(os.path.join(FW, f + ".c")).decode(), flags=re.S)
            for lit in re.findall(r'"((?:[^"\\]|\\.)*)"', src):
                if re.search(r"[^\x00-\x7f]", lit):
                    used.add(lit.replace("\\n", "\n"))
        used.add("USB 传文件")
        self.assertEqual(used, keys)

    def test_browse(self):
        s = self.run_fw(SD + "s:root n o s:docs o s:sub b s:up b s:root2 b b b s:menu")
        self.assertEqual(s["root"].split("|")[1:],
                         ["TF Card", "按下：打开　K0：上一级", "bit", "目录 >", "文档", "目录 >",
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
        password = "o " + "n "*26 + "o " + "p "*26 + "o " + "n "*62 + "o s:typed " + "n "*34 + "s:end o "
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
        for target, image in (("o ", self.img), ("o o ", self.disk)):
            for no in (1, 2):
                with self.subTest(target=target, no=no):
                    s = self.run_fw(self.ENTER + target + "n o o o " + "n n o t:已保存 s:done", FW_DISK=self.disk, FW_RING="131072")
                    want = self.text(1000000)
                    self.assertIn(f"rom250-000{no}.txt|{len(want)} 字节", s["done"])
                    self.assertIn("已保存并校验", s["done"])
                    self.assertEqual(self.cat(image, f"/rom250/rom250-000{no}.txt"), want)
        self.assertEqual(self.ls(self.disk, "/rom250"), ["rom250-0001.txt", "rom250-0002.txt"])
        self.check_kept()

    def test_big(self):
        """100 MB 存到 USB 盘，比环形内存大得多；放不下的先说清楚，不动盘。"""
        s = self.run_fw(self.ENTER + "o o n o n n o t:已保存 s:done", FW_DISK=self.disk)
        self.assertEqual(self.cat(self.disk, "/rom250/rom250-0001.txt"), self.text(100000000))
        self.check_kept()
        before = read(self.disk)
        s = self.run_fw(self.ENTER + "o o n o o n n o s:no", FW_DISK=self.disk)
        self.assertRegex(s["no"].replace("|", ""), "空间不够：要 544 MB，只剩 2[0-9] MB")
        self.assertEqual(read(self.disk), before)
        s = self.run_fw(self.ENTER + "o n o n n o s:no")
        self.assertIn("空间不够：要 100 MB", s["no"])

    def test_stop(self):
        """中途按 K0：已录的照样存下；校验中途按 K0：留下文件，说明没有校验；关掉校验。"""
        s = self.run_fw(self.ENTER + "o n n n o " + "s:x "*40 + "b t:已保存 s:done", FW_SLOW="1")
        got = self.cat(self.img, "/rom250/rom250-0001.txt")
        self.assertTrue(1000 < len(got) < 7000000)
        self.assertEqual(got, self.text(len(got)))
        self.assertIn(f"{len(got)} 字节", s["done"])
        self.assertIn("K0：停下并保存", s["x"])
        s = self.run_fw(self.ENTER + "o n n n o t:读回 b t:没有校验 s:done")
        self.assertEqual(self.cat(self.img, "/rom250/rom250-0002.txt"), self.text(8000000))
        s = self.run_fw(self.ENTER + "o n n o n o t:已保存 s:done")
        self.assertIn("已保存，没有校验", s["done"])
        s = self.run_fw(self.ENTER + "n n n o " + "s:x "*20 + "b t:MB s:done", FW_SLOW="1")  # 录进内存也能提前停
        self.assertRegex(s["done"], r"内存里的内容\|[0-9.]+ [KM]B")
        s = self.run_fw(self.ENTER + "n n n o t:7.99 n o n o b t:查看 s:back")      # 存内存里的内容时按 K0 是取消
        self.assertEqual(self.ls(self.img, "/rom250"), ["rom250-0001.txt", "rom250-0002.txt", "rom250-0003.txt"])

    def test_failures(self):
        """写保护、写到一半写不进去、拔卡：说明原因，不留下 .part，原来的文件不变。"""
        start = self.ENTER + "o o n n n o "
        for env, why in (({"FW_DISK_RO": "1"}, "写 USB 盘失败"), ({"FW_DISK_FAIL": "3000"}, "写 USB 盘失败")):
            with self.subTest(env):
                shutil.copy(os.path.join(OUT, "keep_exfat.img"), self.disk)
                s = self.run_fw(start + "t:失败 s:why b s:page", FW_DISK=self.disk, **env)
                self.assertIn(why, s["why"].replace("|", ""))
                self.assertIn("开始录制", s["page"])
                for name, data in self.KEEP.items():
                    self.assertEqual(self.cat(self.disk, "/" + name), data)
        s = self.run_fw(start + "s:why")                                              # 没有接盘
        self.assertIn("请检查 USB 盘", s["why"])
        s = self.run_fw(self.ENTER + "o n n n o " + "s:x "*30 + "x t:失败 s:why b s:page", FW_SLOW="1")
        self.assertIn("写 SD 卡失败", s["why"])

    def test_usb_retries(self):
        """USB 偶尔丢包，写的内容仍然正确；没有缓存的盘不认识同步命令，也能用；FAT32 的盘。"""
        for env in ({"FW_DISK_ERRORS": "50"}, {"FW_DISK_ERRORS": "7"}, {"FW_DISK_NOSYNC": "1"}, {"fat": "1"}):
            with self.subTest(env):
                shutil.copy(os.path.join(OUT, "keep_fat.img" if env.pop("fat", 0) else "keep_exfat.img"), self.disk)
                s = self.run_fw(self.ENTER + "o o n o o o n n o t:已保存 s:done", FW_DISK=self.disk, **env)
                self.assertIn("已保存并校验", s["done"])
                self.assertEqual(self.cat(self.disk, "/rom250/rom250-0001.txt"), self.text(1000000))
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
                s.update(self.run_fw(self.ENTER + "o n n n o " + "s:rc "*60 + "b " + "s:rd "*300, FW_SLOW="1"))
                clip()
                s.update(self.run_fw(self.ENTER + "o o n n n o " + "s:re "*400, FW_DISK=self.disk, FW_DISK_RO="1"))
                clip()
                shutil.copy(os.path.join(OUT, "keep_exfat.img"), self.disk)
                s.update(self.run_fw("n o n o n o s:rf n n n o s:rg b o n n n o s:rh", FW_DISK=self.disk))
                clip()
                t, _ = self.run_wifi(self.WIFI + "o " + "s:ri "*30 + "b s:rj p p o p o s:rk o p o s:rl b " + "o "*7 + "p o n n o " + "s:rm "*20 + "b s:rn")
                s.update(t)
                clip()
                for n in s:
                    if i > 2:
                        self.assertFalse(re.search("[\u4e00-\u9fff]", re.sub("我的视频|说明|家里", "", s[n])), (n, s[n]))
                    os.replace(os.path.join(OUT, n + ".ppm"), os.path.join(OUT, "lang", f"rec{i}_{n}.ppm"))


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
