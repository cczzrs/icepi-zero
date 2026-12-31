#!/usr/bin/env python3
"""从 JK 项目的 fpga/rom-250 生成 rom250/rom250.v（被监控的电路）和 rom250/rommon_ref.v（监控板自检用的对照表）。

用法：python3 tools/mkrom.py JK项目目录（先在那边运行过 fpga/rom-250/build.sh，要用它的 build/）

rom250.v：原样取用前置调用、检查、查表、调度、队列、输出，模块名加 rom250_，头文件直接并入。只改这几处，都在 SWAPS 里：
  前置调用  多两根输出 req_v、req_i：刚发出的请求是哪个入口；暂停档位下也听 afull，监控板用它停下请求
  调度      输出一侧也能复位（原来只有上电复位），用于“重新开始”
  队列      多一个输出 level：输出一侧看到的已用项数
  输出      多一根输入 hold：按住时不开始下一帧，发送路径跟不上时用；队列满了，请求自然停下
rommon_ref.v：入口 128—594 的拼音，由字符串直接编码，不经过模型和查表，所以能查出查表的错。
"""

import json
import os
import re
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "rom250")
SWAPS = {
    "front_call": [
        ("output reg  [(1<<(W-4))-1:0] hi = 0, output wire [15:0] lo\n",
         "output reg  [(1<<(W-4))-1:0] hi = 0, output wire [15:0] lo,\n"
         "    output wire         req_v, output wire [W-1:0] req_i\n"),
        ("    assign lo = lq[0];\n", "    assign lo = lq[0];\n    assign req_v = f_v;\n    assign req_i = f_i;\n"),
        ("(rdy & ~fire & ~flush)", "(rdy & room & ~fire & ~flush)"),
    ],
    "sched": [
        ("input wire locked,\n", "input wire locked, input wire rst,\n"),
        ("por_out <= {por_out[0], 1'b1};", "por_out <= rst ? 2'b00 : {por_out[0], 1'b1};"),
    ],
    "out_ext": [
        ("input wire err, input wire cause,", "input wire hold, input wire err, input wire cause,"),
        ("wire start = ~busy & ~gap & ~halt & b_v;", "wire start = ~busy & ~gap & ~halt & b_v & ~hold;"),
        ("else if (!gap && !halt && err &&", "else if (!gap && !halt && !hold && err &&"),
    ],
    "jiang_pinyin_fifo": [
        ("output reg empty = 1'b1\n", "output reg empty = 1'b1,\n    output reg [AW:0] level = 0\n"),
        ("    assign rdata = rd;\n",
         "    assign rdata = rd;\n"
         "    reg [AW:0] l2 = 0, lb = 0;                       // 写指针转成二进制，减去读指针\n"
         "    wire [AW:0] l1 = wg2 ^ (wg2 >> 1), l3 = l2 ^ (l2 >> 4);\n"
         "    always @(posedge rclk) begin l2 <= l1 ^ (l1 >> 2); lb <= l3 ^ (l3 >> 8); level <= lb - rbin; end\n"),
    ],
}
NAMES = ["front_call", "debounce", "input_trigger", "rom_src", "sched", "jiang_pinyin_fifo", "out_ext"]


def main():
    jk  = os.path.join(sys.argv[1], "fpga", "rom-250")
    get = lambda *p: open(os.path.join(jk, *p), encoding="utf-8").read()
    src = "\n".join(get(f) for f in ("front_call.v", "top.v")) + get("build", "rom_src.v")
    src = re.sub(r'(?m)^\s*`include "(\w+\.vh)"\n', lambda m: get("build", m[1]), src)

    out = ["// 由 tools/mkrom.py 从 JK 项目的 fpga/rom-250 生成，不要手改\n"]
    for name in NAMES:
        text = re.search(r"(?m)^(?:\(\* keep_hierarchy \*\)\n)?module %s\b.*?^endmodule\n" % name, src, re.S)[0]
        for a, b in SWAPS.get(name, []):
            assert text.count(a) == 1, f"{name} 与 mkrom.py 对不上：{a}"
            text = text.replace(a, b)
        out.append(text)
    text = "\n".join(out)
    for name in NAMES:
        text = re.sub(r"\b%s\b(?=\s*(#\(|\(|\w+ \())" % name, "rom250_" + name, text)
    os.makedirs(ROOT, exist_ok=True)
    with open(os.path.join(ROOT, "rom250.v"), "w", encoding="utf-8") as f:
        f.write(text)

    # 对照表：每个字母 5 位，a = 1，没有是 0；第 1 个字母在最高位
    strings = json.load(open(os.path.join(sys.argv[1], "assets", "pinyin", "entries.json"), encoding="utf-8"))["entries"]
    strings = [s for s in strings if len(s) >= 2]
    assert len(strings) == 467 and all(re.fullmatch("[a-z]{2,6}", s) for s in strings)
    with open(os.path.join(ROOT, "rommon_ref.v"), "w", encoding="utf-8") as f:
        f.write("// 由 tools/mkrom.py 生成，不要手改。入口 128 + a 的拼音：每个字母 5 位，a = 1，没有是 0，第 1 个字母在最高位\n"
                "module rommon_ref (input wire clk, input wire [8:0] a, output reg [29:0] q);\n"
                "    reg [29:0] m [0:511];\n    integer i;\n    initial begin\n        for (i = 0; i < 512; i = i + 1) m[i] = 30'd0;\n")
        for i, s in enumerate(strings):
            v = 0
            for k in range(6):
                v = v << 5 | (ord(s[k]) - 96 if k < len(s) else 0)
            f.write(f"        m[{i}] = 30'h{v:08x}; // {s}\n")
        f.write("    end\n    always @(posedge clk) q <= m[a];\nendmodule\n")
    print(f"rom250.v {len(text)} 字节，对照表 {len(strings)} 项")


if __name__ == "__main__":
    main()
