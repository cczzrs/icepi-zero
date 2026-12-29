#!/usr/bin/env python3
"""生成 firmware/font.bin（16 点阵字库）、small.bin（底栏用的 12 像素平滑小字）
和 firmware/strings.c（各语言的界面文字）。

改了 tools/strings.json 之后要重新运行：
  pip install uharfbuzz pillow numpy
  python3 tools/mkfont.py 字体目录

字体目录里要有：unifont-18.0.02.hex.gz、NotoSansDevanagari-Regular.ttf、NotoSansArabic-Regular.ttf、
NotoSans-Regular.ttf、NotoSansCJKsc-Regular.otf

来源：https://unifoundry.com/pub/unifont/unifont-18.0.02/font-builds/
      https://github.com/notofonts/notofonts.github.io（fonts/*/hinted/ttf）
      https://github.com/notofonts/noto-cjk（Sans/OTF/SimplifiedChinese）

strings.json：{简体中文原文: {语言代码: 译文}}。原文就是固件里 T("...") 的内容。

天城文和阿拉伯文的字形随上下文变化，板子上不做排形：这里按词排好，切成 8 或 16 点宽的小块，
每块占一个私用区码点（天城文 U+E000 起，阿拉伯文 U+F000 起，固件据此判断从右往左）。

font.bin（小端）：
  uint32 n8, n16                 8 点宽、16 点宽的字符数，都是偶数
  uint16 × n8，uint16 × n16      码点，各自升序；8 点宽的从 0x20 起，前 95 个是 ASCII
  16 字节 × n8，32 字节 × n16    点阵，16 行，高位在左

small.bin 只含底栏提示用到的字（小端）：
  uint32 n                       字符数，偶数
  uint16 × n                     码点，升序；印地文、阿拉伯文每个词一个码点
  uint32 × n                     低 24 位：点阵在后面数据区的偏移；高 8 位：宽度
  点阵                           16 行，每点 4 位透明度，先高 4 位；每行补齐到整字节
"""

import gzip
import json
import os
import re
import struct
import sys

import numpy as np
import uharfbuzz as hb
from PIL import Image, ImageDraw

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")

# 顺序就是设置里保存的编号，只能在末尾增加
LANGS = [
    ("zh-Hans", "简体中文"), ("zh-Hant", "繁體中文"), ("ja", "日本語"), ("ko", "한국어"),
    ("en", "English"), ("es", "Español"), ("hi", "हिन्दी"), ("ar", "العربية"),
    ("pt", "Português"), ("fr", "Français"), ("ru", "Русский"), ("de", "Deutsch"),
    ("vi", "Tiếng Việt"), ("it", "Italiano"),
]


class Shaper:
    """把一个词排形并转成 1 位点阵小块。"""

    def __init__(self, path, first, letters, size, baseline, threshold, rtl):
        self.face      = hb.Face(hb.Blob.from_file_path(path))
        self.font      = hb.Font(self.face)
        self.code      = first
        self.letters   = re.compile(letters)
        self.scale     = size/self.face.upem
        self.baseline  = baseline
        self.threshold = threshold
        self.rtl       = rtl
        self.tiles     = {}  # (宽, 点阵) → 码点

    def outlines(self, text):
        buf = hb.Buffer()
        buf.add_str(text)
        buf.guess_segment_properties()
        hb.shape(self.font, buf, {})
        x, polygons = 0, []
        for info, pos in zip(buf.glyph_infos, buf.glyph_positions):
            assert info.codepoint, f"字体缺字：{text}"
            contours = []

            def curve(points, steps=6):
                p = [contours[-1][-1], *points]
                for k in range(1, steps + 1):
                    q, t = p, k/steps
                    while len(q) > 1:
                        q = [((1-t)*a[0] + t*b[0], (1-t)*a[1] + t*b[1]) for a, b in zip(q, q[1:])]
                    contours[-1].append(q[0])

            f = hb.DrawFuncs()
            f.set_move_to_func(lambda a, b, _: contours.append([(a, b)]))
            f.set_line_to_func(lambda a, b, _: contours[-1].append((a, b)))
            f.set_quadratic_to_func(lambda a, b, c, d, _: curve([(a, b), (c, d)]))
            f.set_cubic_to_func(lambda a, b, c, d, e, g, _: curve([(a, b), (c, d), (e, g)]))
            f.set_close_path_func(lambda _: None)
            self.font.draw_glyph(info.codepoint, f, None)
            polygons += [[(x + pos.x_offset + a, pos.y_offset + b) for a, b in c]
                         for c in contours if len(c) > 2]
            x += pos.x_advance
        return x, polygons

    def coverage(self, text, over=8, margin=16):
        """返回 (前进宽度, 每个像素被笔画盖住的比例)，四周多留 margin。"""
        advance, polygons = self.outlines(text)
        w = int(advance*self.scale) + 2*margin
        h = 16 + 2*margin
        winding = np.zeros((h*over, w*over), int)
        for c in polygons:
            pts = [((a*self.scale + margin)*over, (self.baseline - b*self.scale + margin)*over) for a, b in c]
            m   = Image.new("1", (w*over, h*over))
            ImageDraw.Draw(m).polygon(pts, fill=1)
            area = sum(a[0]*b[1] - b[0]*a[1] for a, b in zip(pts, pts[1:] + pts[:1]))
            winding += np.array(m, int)*(1 if area > 0 else -1)
        return advance*self.scale, (winding != 0).reshape(h, over, w, over).mean(axis=(1, 3))

    def small(self, text, margin=16):
        """平滑小字：返回 (宽, 16 行 4 位透明度)。"""
        advance, cover = self.coverage(text)
        rows = (cover > 0.06).any(axis=1).nonzero()[0]
        assert not len(rows) or rows[0] >= margin and rows[-1] < margin + 16, f"小字超出 16 行：{text}"
        w = max(1, round(advance))
        a = np.rint(np.clip(cover[margin:margin + 16, margin:margin + w]*1.25, 0, 1)*15).astype(int)
        a = np.pad(a, ((0, 0), (0, w % 2)))
        return w, (a[:, 0::2] << 4 | a[:, 1::2]).astype(np.uint8).tobytes()

    def bitmap(self, text, margin=16):
        """返回 16 行的 0/1 数组，宽度是 8 的倍数。"""
        bits = self.coverage(text)[1] > self.threshold
        rows, cols = bits.any(axis=1).nonzero()[0], bits.any(axis=0).nonzero()[0]
        assert rows[0] >= margin and rows[-1] < margin + 16, f"超出 16 行：{text}"
        bits  = bits[margin:margin + 16, cols[0]:cols[-1] + 1]
        extra = -bits.shape[1] % 8
        return np.pad(bits, ((0, 0), (extra, 0) if self.rtl else (0, extra)))

    def encode(self, word):
        bits, out = self.bitmap(word), ""
        for x in range(0, bits.shape[1], 16):
            tile = bits[:, x:x + 16]
            key  = tile.shape[1], np.packbits(tile, axis=1).tobytes()
            if key not in self.tiles:
                self.tiles[key] = self.code
                self.code += 1
            out += chr(self.tiles[key])
        return out


def legacy_charsets():
    """各地区常用字符集里的全部字符，文件名和文本文件会用到。"""
    for codec in ("gb2312", "big5", "euc_jp", "euc_kr"):
        for hi in range(0xA1, 0xFF):
            for lo in [*range(0x40, 0x7F), *range(0xA1, 0xFF)]:
                try:
                    c = bytes([hi, lo]).decode(codec)
                except UnicodeDecodeError:
                    continue
                if len(c) == 1 and ord(c) < 0xE000 or 0xF900 <= ord(c[0]) < 0x10000:
                    yield ord(c[0])


def c_string(s):
    """私用区字符用八进制转义，其余原样，方便阅读。"""
    out = ""
    for c in s:
        if 0xE000 <= ord(c) < 0xF900:
            out += "".join(f"\\{b:03o}" for b in c.encode())
        else:
            out += {"\n": "\\n", '"': '\\"', "\\": "\\\\"}.get(c, c)
    return f'"{out}"'


def main():
    fonts  = sys.argv[1]
    font   = lambda name: os.path.join(fonts, name)
    glyphs = {}
    with gzip.open(font("unifont-18.0.02.hex.gz"), "rt") as f:
        for line in f:
            code, bits = line.strip().split(":")
            glyphs[int(code, 16)] = bytes.fromhex(bits)

    shapers = [
        Shaper(font("NotoSansDevanagari-Regular.ttf"), 0xE000, r"[\u0900-\u097f]", 13, 12, 0.45, False),
        Shaper(font("NotoSansArabic-Regular.ttf"),     0xF000, r"[\u0600-\u06ff]", 12, 11, 0.42, True),
    ]

    def encode(text):
        for s in shapers:
            text = re.sub(r"[^ \n/%A-Za-z0-9]+", lambda m: s.encode(m[0]) if s.letters.search(m[0]) else m[0], text)
        return text

    # ---- 底栏小字
    small_shapers = [Shaper(font("NotoSansDevanagari-Regular.ttf"), 0, "", 11, 12, 0, False),
                     Shaper(font("NotoSansArabic-Regular.ttf"),     0, "", 11, 11, 0, True)]
    small_latin   = Shaper(font("NotoSans-Regular.ttf"),       0, "", 12, 12, 0, False)
    small_cjk     = Shaper(font("NotoSansCJKsc-Regular.otf"),  0, "", 12, 12, 0, False)
    small         = {}  # 码点 → (宽, 点阵)

    def encode_small(text):
        for s, ss in zip(shapers, small_shapers):
            def word(m):
                if not s.letters.search(m[0]):
                    return m[0]
                key = "small", m[0]
                if key not in s.tiles:
                    s.tiles[key]  = s.code
                    small[s.code] = ss.small(m[0])
                    s.code += 1
                return chr(s.tiles[key])
            text = re.sub(r"[^ \n/%A-Za-z0-9]+", word, text)
        for c in text:
            if ord(c) not in small:
                small[ord(c)] = (small_latin if ord(c) < 0x2000 else small_cjk).small(c)
        return text

    is_hint = lambda key: "K0：" in key or key.startswith("转动") or key == "请勿断电或拔卡"

    # ---- 界面文字
    with open(os.path.join(ROOT, "tools", "strings.json")) as f:
        strings = json.load(f)
    fmt = lambda s: re.findall(r"%[-0-9]*l*[a-z%]", s)
    for key, tr in strings.items():
        assert set(tr) == {c for c, _ in LANGS[1:]}, f"语言不全：{key}"
        for lang, text in tr.items():
            assert fmt(text) == fmt(key), f"格式符不一致：{lang} {text}"
    names = [encode(n) for _, n in LANGS]
    for key in filter(is_hint, strings):
        encode_small(key)
    texts = [[(encode_small if is_hint(key) else encode)(tr[code]) for key, tr in strings.items()]
             for code, _ in LANGS[1:]]
    for s in shapers:
        assert s.code <= (0xF000 if s.code < 0xF000 else 0xF900)
        for (kind, bits), code in s.tiles.items():
            if kind != "small":
                glyphs[code] = bits

    with open(os.path.join(ROOT, "firmware", "strings.c"), "w") as f:
        f.write("/* 由 tools/mkfont.py 从 tools/strings.json 生成，不要手改 */\n#include \"lang.h\"\n\n")
        f.write("const char *const lang_names[N_LANGS] = {\n")
        f.writelines(f"\t{c_string(n)},\n" for n in names)
        f.write("};\n\nconst char *const lang_keys[N_STRINGS] = {\n")
        f.writelines(f"\t{c_string(k)},\n" for k in strings)
        f.write("};\n\nconst char *const lang_texts[N_LANGS - 1][N_STRINGS] = {\n")
        for (code, _), t in zip(LANGS[1:], texts):
            f.write(f"\t{{ /* {code} */\n")
            f.writelines(f"\t\t{c_string(x)},\n" for x in t)
            f.write("\t},\n")
        f.write("};\n")
    with open(os.path.join(ROOT, "firmware", "lang_size.h"), "w") as f:
        f.write(f"/* 由 tools/mkfont.py 生成 */\n#define N_LANGS   {len(LANGS)}\n#define N_STRINGS {len(strings)}\n")

    # ---- 字库
    plain = [k for k in strings if not is_hint(k)]
    used  = {ord(c) for t in [names, plain, *([x for k, x in zip(strings, t) if not is_hint(k)] for t in texts)]
             for s in t for c in s} - {10}
    assert not used - set(glyphs), f"缺字：{[chr(c) for c in used - set(glyphs)]}"
    codes = set(range(0x20, 0x7F)) | used | set(legacy_charsets()) | {0x2026, 0xFFFD}
    codes |= {*range(0xA0, 0x250), *range(0x370, 0x530), *range(0x1E00, 0x1F00), *range(0x2010, 0x2028)}
    n8, n16 = (sorted(c for c in codes if len(glyphs.get(c, b"")) == n) for n in (16, 32))
    for n in (n8, n16):
        if len(n) % 2:  # 补成偶数，让后面的数据按 4 字节对齐
            n.remove(max(c for c in n if c not in used and c != 0xFFFD))
    assert n8[:95] == list(range(0x20, 0x7F))
    with open(os.path.join(ROOT, "firmware", "font.bin"), "wb") as f:
        f.write(struct.pack("<2I", len(n8), len(n16)))
        f.write(struct.pack(f"<{len(n8)}H", *n8) + struct.pack(f"<{len(n16)}H", *n16))
        f.writelines(glyphs[c] for c in n8 + n16)
        print(f"8 点宽 {len(n8)}，16 点宽 {len(n16)}，{f.tell()} 字节；"
              f"天城文 {len(shapers[0].tiles)} 块，阿拉伯文 {len(shapers[1].tiles)} 块；{len(strings)} 条文字")

    if len(small) % 2:
        small[0xFFFF] = (1, bytes(16))
    data, index = b"", []
    for c in sorted(small):
        index.append(len(data) | small[c][0] << 24)
        data += small[c][1]
    with open(os.path.join(ROOT, "firmware", "small.bin"), "wb") as f:
        f.write(struct.pack("<I", len(small)) + struct.pack(f"<{len(small)}H", *sorted(small)) +
                struct.pack(f"<{len(small)}I", *index) + data)
        print(f"小字 {len(small)} 个，{f.tell()} 字节")


if __name__ == "__main__":
    main()
