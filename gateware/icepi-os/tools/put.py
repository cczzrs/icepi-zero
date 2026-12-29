#!/usr/bin/env python3
"""经 USB 串口把文件写进板上的 SD 卡，不用拔卡。板子要正在运行 ICEPi OS。

用法：python3 tools/put.py [-f] [--to 目录] 文件...
  .bit 默认放到 /bit/，.bin 放到 /esp32/，.img 放到 /system/，其他文件放到根目录。
  卡上已有同名文件且内容不同时会拒绝，加 -f 才覆盖。
"""

import argparse
import glob
import os
import sys
import time
import zlib

import serial

BAUD  = 1000000  # 与 firmware/hal_icepi.c 一致
FRAME = 4096     # 与 firmware/usb.c 一致


class Error(Exception):
    pass


def read_line(port, timeout):
    """读一行应答；超时返回 None。"""
    line, end = b"", time.time() + timeout
    while time.time() < end:
        c = port.read(1)
        if c == b"\n":
            return line.decode(errors="replace")
        line += c
    return None


def wait_reply(port, timeout, *wanted):
    """跳过无关的日志行，等到想要的应答或 ERR。"""
    end = time.time() + timeout
    while time.time() < end:
        line = read_line(port, max(0.1, end - time.time()))
        if line is None:
            break
        if line.startswith("ERR "):
            raise Error(line[4:])
        if line in wanted:
            return line
    return None


def put(port, data, path, overwrite=False, progress=lambda done, total: None):
    """返回 "DONE"（已写入）或 "SAME"（卡上已有相同文件）。"""
    args = f"{len(data)} {zlib.crc32(data):08x} {int(overwrite)} {path}".encode()
    line = lambda name, args: b"\n%s %08x %s\n" % (name, zlib.crc32(args), args)
    for _ in range(5):  # 板子画屏时可能漏收命令，重发即可
        port.reset_input_buffer()
        port.write(line(b"ICEPI-TIME", b"%d" % time.time()) + line(b"ICEPI-PUT", args))
        if wait_reply(port, 1, "OK"):
            break
    else:
        raise Error("板子没有应答。确认正在运行 ICEPi OS，且不在写入比特流")

    state = wait_reply(port, 60, "READY", "SAME")
    if state != "READY":
        if state is None:
            raise Error("板子没有准备好接收")
        return state

    pos = 0
    while pos < len(data):
        block = data[pos:pos + FRAME]
        port.write(block + zlib.crc32(block).to_bytes(4, "little"))
        end, r = time.time() + 10, b""
        while not r and time.time() < end:
            r = port.read(1)
        if r == b"K":
            pos += len(block)
            progress(pos, len(data))
        elif r == b"E":
            raise Error((read_line(port, 2) or "")[3:])
        elif r != b"R":
            raise Error("传输中断：板子没有应答")
    if not wait_reply(port, 120, "DONE"):
        raise Error("没有收到写完的确认")
    return "DONE"


def main():
    p = argparse.ArgumentParser(description="经 USB 把文件写进板上的 SD 卡")
    p.add_argument("files", nargs="+")
    p.add_argument("--to", help="SD 卡上的目录")
    p.add_argument("-f", action="store_true", help="覆盖同名文件")
    p.add_argument("--port", help="串口，默认自动查找")
    a = p.parse_args()

    ports = [a.port] if a.port else glob.glob("/dev/cu.usbserial-*") + glob.glob("/dev/ttyUSB*")
    if not ports:
        sys.exit("没有找到板子的串口。检查 USB 线。")
    failed = False
    with serial.serial_for_url(ports[0], BAUD, timeout=0.1) as port:
        for f in a.files:
            name = os.path.basename(f)
            to   = a.to if a.to is not None else {".bit": "/bit", ".bin": "/esp32", ".img": "/system"}.get(name[-4:].lower(), "/")
            path = "/" + "/".join(x for x in (to + "/" + name).split("/") if x)
            t0   = time.time()
            try:
                with open(f, "rb") as h:
                    data = h.read()
                r = put(port, data, path, a.f,
                        lambda d, t: print(f"\r{path}  {100*d//t}%", end="", flush=True))
                print(f"\r{path}  " + ("已写入并校验，%.1f 秒" % (time.time() - t0)
                                       if r == "DONE" else "卡上已有相同文件，跳过"))
            except (Error, OSError) as e:
                failed = True
                print(f"\r{path}  失败：{e}")
    sys.exit(failed)


if __name__ == "__main__":
    main()
