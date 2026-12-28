#!/usr/bin/env python3
"""经串口把固件载入 SDRAM 并启动，不写 Flash。

用法：python3 tools/load.py 串口 firmware.bin
板子要停在 LiteX BIOS（litex> 提示符）；如果固件正在运行，先按板背面的复位键（按键 0）。
不用 litex_term：它要求交互终端，也不会让 BIOS 重新进入串口引导。
"""

import sys
import time

import serial
from litex.tools.litex_term import SFLFrame, sfl_cmd_jump, sfl_cmd_load, sfl_magic_ack, sfl_magic_req

BASE   = 0x40000000
CHUNK  = 251  # 每帧最多 255 字节，其中 4 字节是地址
WINDOW = 4    # 未应答的帧数上限

port  = serial.Serial(sys.argv[1], 115200, timeout=0.1)  # BIOS 的速率
image = open(sys.argv[2], "rb").read()


def frame(cmd, addr, data=b""):
    f = SFLFrame()
    f.cmd, f.payload = cmd, addr.to_bytes(4, "big") + data
    return f.encode()


def ack():
    port.timeout = 2
    r = port.read(1)
    if r != b"K":
        sys.exit(f"\n传输失败，应答 {r}。按复位键（按键 0）后重试。")


port.write(b"\nreboot\n")
seen, t0 = b"", time.time()
while sfl_magic_req.strip() not in seen:
    if time.time() - t0 > 20:
        sys.exit("BIOS 没有应答。按复位键（按键 0）后重试。")
    seen += port.read(4096)
# BIOS 只在内存自检通过后才进入串口引导，所以走到这里说明内存正常

port.write(sfl_magic_ack)
time.sleep(0.2)
port.reset_input_buffer()

pending = 0
for pos in range(0, len(image), CHUNK):
    port.write(frame(sfl_cmd_load, BASE + pos, image[pos:pos + CHUNK]))
    pending += 1
    if pending == WINDOW:
        ack()
        pending -= 1
    if pos // CHUNK % 100 == 0:
        print(f"\r载入 {100*pos//len(image)}%", end="", flush=True)
for _ in range(pending):
    ack()
port.write(frame(sfl_cmd_jump, BASE))
ack()
print(f"\r载入 100%，用时 {time.time() - t0:.0f} 秒，已启动")
time.sleep(0.1)  # 固件启动后切到 1 Mbaud，丢掉切换前的字符
port.baudrate, port.timeout = 1000000, 1
port.reset_input_buffer()
print(port.read(200).decode(errors="replace"))
