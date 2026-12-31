#!/usr/bin/env python3
"""把 tools/icons/*.svg 生成多种尺寸的透明度图 firmware/icons.bin，供放大动画使用。

用法：pip install resvg-py pillow && python3 tools/mkicons.py
SVG 只用到线条的形状，颜色在 firmware/main.c 里指定。

icons.bin：按 ICONS 的顺序，每个图标依次是各尺寸的图；每点 4 位透明度，先高 4 位后低 4 位。
图标顺序和尺寸与 firmware/gfx.h 的 ICON_* 一致。
"""

import io
import os

import resvg_py
from PIL import Image

ROOT  = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
ICONS = ["settings", "files", "hardware", "programs", "monitor"]
SIZES = range(40, 69, 4)


def main():
    out = bytearray()
    for name in ICONS:
        with open(os.path.join(ROOT, "tools", "icons", name + ".svg")) as f:
            svg = f.read()
        for size in SIZES:
            png   = bytes(resvg_py.svg_to_bytes(svg_string=svg, width=size, height=size))
            alpha = Image.open(io.BytesIO(png)).convert("RGBA").getchannel("A").tobytes()
            v     = [(a*15 + 127)//255 for a in alpha]
            out  += bytes(v[i] << 4 | v[i + 1] for i in range(0, len(v), 2))
    with open(os.path.join(ROOT, "firmware", "icons.bin"), "wb") as f:
        f.write(out)
    print(f"{len(ICONS)} 个图标 × {len(SIZES)} 种尺寸，{len(out)} 字节")


if __name__ == "__main__":
    main()
