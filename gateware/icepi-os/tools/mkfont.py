#!/usr/bin/env python3
"""从 GNU Unifont 的 .hex.gz 生成 firmware/font.bin。

用法：python3 tools/mkfont.py unifont-18.0.02.hex.gz
来源：https://unifoundry.com/pub/unifont/unifont-18.0.02/font-builds/

格式（小端）：
  95 × 16 字节   ASCII 0x20-0x7E，8×16 点阵
  uint32         其他字符数 n
  n × uint16     Unicode 码点，升序，n 为偶数
  n × 32 字节    16×16 点阵，每行 2 字节，高位在左
"""

import gzip
import os
import struct
import sys


def gb2312():
    for hi in range(0xA1, 0xF8):
        for lo in range(0xA1, 0xFF):
            try:
                yield ord(bytes([hi, lo]).decode("gb2312"))
            except UnicodeDecodeError:
                pass


def main():
    glyphs = {}
    with gzip.open(sys.argv[1], "rt") as f:
        for line in f:
            code, bits = line.strip().split(":")
            glyphs[int(code, 16)] = bytes.fromhex(bits)

    ascii_part = b"".join(glyphs[c] for c in range(0x20, 0x7F))
    # GB2312 之外补上省略号和替换符
    codes = sorted(c for c in {*gb2312(), 0x2026, 0xFFFD} if c in glyphs)
    if len(codes) % 2:
        codes.pop(0)

    wide = b""
    for c in codes:
        g = glyphs[c]
        if len(g) == 16:  # 8 点宽的字形放在左半边
            g = b"".join(bytes([b, 0]) for b in g)
        wide += g

    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../firmware/font.bin")
    with open(out, "wb") as f:
        f.write(ascii_part + struct.pack("<I", len(codes)) +
                struct.pack(f"<{len(codes)}H", *codes) + wide)
    print(f"{len(codes)} 个宽字符，{os.path.getsize(out)} 字节")


if __name__ == "__main__":
    main()
