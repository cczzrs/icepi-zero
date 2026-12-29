"""固件在电脑端运行：用脚本操作界面，检查屏幕文字、SD 卡和 Flash 的结果。

运行：python3 test/test_fw.py
截图存到 build/host/*.png（需要 Pillow，没有则跳过）。
"""

import hashlib
import os
import random
import re
import shutil
import subprocess
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
import mkrelease
from mkrelease import make_manifest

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


AGENT = esp_merged(300000, 1, b"icepi-agent 2 1.0.0\0")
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
    write(os.path.join(OUT, "ffconf.h"), conf.encode())
    write(os.path.join(OUT, "resources.h"), (
        '#define RES_VERSION "1.0.0"\n#define RES_CLOCK_MHZ 50\n#define RES_SDRAM_MB 32\n#define RES_FLASH_MB 16\n'
        '#define RES_LUT "9000 / 24288"\n#define RES_FF "3700 / 24288"\n#define RES_BRAM "50 / 56"\n').encode())
    cc = ["cc", "-g", "-O1", "-Wall", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
          "-I", OUT, "-I", FW]
    objs = []
    for src, extra in [("main.c", ["-Dmain=firmware_main"]), ("gfx.c", ["-Dgfx_text=gfx_text_real", "-Dgfx_flush=gfx_flush_real", "-Dgfx_small=gfx_small_real"]),
                       ("ui.c", []), ("fs.c", []), ("usb.c", []), ("lang.c", []), ("strings.c", []), ("app_settings.c", []), ("app_files.c", []),
                       ("app_hardware.c", []), ("app_programs.c", []), ("app_system.c", []), ("sha256.c", []),
                       ("app_esp32.c", []), ("esp32.c", []), ("usbhost.c", []), ("font.S", []),
                       (os.path.join(OUT, "ff.c"), []), (os.path.join(OUT, "ffunicode.c"), []),
                       (os.path.join(HERE, "hal_host.c"), []), (os.path.join(HERE, "esp32_model.c"), [])]:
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
    make_image(ESP_FILES, os.path.join(OUT, "esp_sd.img"))
    os.makedirs(os.path.join(OUT, "lang"))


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
        pages = ("s:menu o s:set b n o s:root n n o s:act n o s:info b o n n o s:del b b "
                 "n o s:dev o s:hw n n n n n n n n n n n o s:hw2 b n o s:screen b b "
                 "n o s:prog n o s:run n o s:done b n o s:e1 b n o s:e2 b n o s:e3 b n o s:e4 b b "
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
                    for page, key in (("menu", "文件管理"), ("set", "亮度"), ("act", "查看文本"), ("hw", "处理器"), ("screen", "驱动芯片"),
                                      ("e1", "芯片型号不符：本板是 LFE5U-25F。"), ("nocard", "取消")):
                        self.assertIn(re.sub(r"[ |]", "", strings[key][code]), re.sub(r"[ |]", "", s[page]), page)
                for n in s:
                    os.replace(os.path.join(OUT, n + ".ppm"), os.path.join(OUT, "lang", f"{code}_{n}.ppm"))

    def test_strings_complete(self):
        """源码里的界面文字都有译文，译文里没有多余的条目。"""
        import json
        keys, used = set(json.loads(read(os.path.join(ROOT, "tools", "strings.json")))), set()
        for f in ("main", "ui", "fs", "app_settings", "app_files", "app_hardware", "app_programs", "app_esp32", "app_system"):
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
        self.assertIn("ICEPi OS", s["menu"])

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

    def selected_row(self, shot):
        """选中行（白底）在屏上是第几行。"""
        data = read(os.path.join(OUT, shot + ".ppm"))[-320*240*3:]
        rows = [r for r in range(8) if data[((24 + r*24 + 2)*320 + 160)*3] > 200]
        self.assertEqual(len(rows), 1)
        return rows[0]

    def test_position_kept(self):
        """按下之后、从下一级返回之后，选中行仍在屏上原来的位置。"""
        # 硬件页滚到底，再往回两行：选中行在屏幕中间
        self.run_fw("n n o o " + "n "*11 + "p p s:a0 o s:a1 n n o s:a2")
        self.assertEqual([self.selected_row(x) for x in ("a0", "a1", "a2")], [5, 5, 7])
        # 文件：进入目录再返回，看属性再返回，删除最后一个
        make_image({f"d{i:02}/{k:02}.txt": b"x" for i in range(12) for k in range(12)}, self.img)
        s = self.run_fw("n o " + "n "*11 + "p "*4 + "s:b0 o " + "n "*11 + "p "*3 + "s:c0 o n o s:info b s:c1 "
                        "n n n s:c2 o n n o n o s:c3 b s:b1")
        self.assertIn("路径：/d07/08.txt", s["info"])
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
        s = self.run_fw("p o s:list n o s:ask n o s:after")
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
        self.run_fw("p o n o o s:x")
        self.assertNotIn("REBOOT", self.out)
        self.assertEqual(set(self.flash_data(APP, 0x200000)), {0xFF})

    def test_run_rejected(self):
        for down, msg in ((1, "芯片型号不符"), (2, "文件不完整"), (3, "不是 ECP5 比特流"), (4, "超过 2 MB")):
            s = self.run_fw("p o n " + "n " * down + "o s:reject" + str(down))
            self.assertIn(msg, s["reject" + str(down)])
            self.assertNotIn("REBOOT", self.out)
            self.assertEqual(set(self.flash_data(APP, 0x200000)), {0xFF})

    def test_run_card_pulled(self):
        for sectors in (100, 700):  # 写入时、校验时拔卡
            s = self.run_fw(f"p o n o n f:{sectors} o s:pulled")
            self.assertIn("没有重启", s["pulled"])
            self.assertNotIn("REBOOT", self.out)

    def test_run_corrupt(self):
        s = self.run_fw("p o n o n c o s:corrupt")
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
        s = self.run_fw("n o o n o s:act o n o s:done", FW_ESP=self.esp)
        self.assertIn("烧录到 ESP32-S3", s["act"])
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


class TestOTA(FirmwareCase):
    """系统镜像：从（模拟的）GitHub 下载，更新 Icepi Zero 和 ESP32-S3。"""
    ENTER = "p o o "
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
                      "esp32-s3-1.1.0.bin": esp_merged(280000, 9, b"icepi-agent 2 1.1.0\0")}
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
        self.files["esp32-s3-1.1.0.bin"] = esp_merged(280000, 10, b"icepi-agent 2 1.1.0\0")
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
