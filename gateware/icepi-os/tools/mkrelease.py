#!/usr/bin/env python3
"""打包发布用的系统镜像，放到 build/release/。

用法：python3 tools/mkrelease.py 版本 icepi_zero.bit firmware.fbi icepi-agent.bin 输出目录

icepi-zero-版本.img（小端），由 firmware/app_system.c 写入：
  8 字节 "ICEPIIMG"，uint32 比特流长度，uint32 固件长度，16 字节版本（不足补 0），
  32 字节 SHA-256（后面全部内容），比特流，固件
  比特流去掉 .bit 的文字头，从前导码前一个 0xFF 开始，与 openFPGALoader 写入 0 地址的内容相同
esp32-s3-版本.bin：从 0 写起的整片文件
manifest.txt：第一行 "icepi-os 版本"，其余每行 "文件名 字节数 SHA-256"
"""

import hashlib
import os
import re
import struct
import sys

PREAMBLE = b"\xff\xff\xbd\xb3"
IDCODE   = b"\xe2\0\0\0\x41\x11\x10\x43"  # LFE5U-25F


def make_image(version, bit, firmware):
    start = bit.index(PREAMBLE)
    assert IDCODE in bit[start:start + 64], "不是 LFE5U-25F 的比特流"
    body = b"\xff" + bit[start:] + firmware
    return (b"ICEPIIMG" + struct.pack("<2I", len(bit) - start + 1, len(firmware)) +
            version.encode().ljust(16, b"\0") + hashlib.sha256(body).digest() + body)


def make_manifest(version, files):
    return (f"icepi-os {version}\n" +
            "".join(f"{n} {len(d)} {hashlib.sha256(d).hexdigest()}\n" for n, d in files.items())).encode()


def main():
    version, bit, firmware, agent, out = sys.argv[1:]
    assert re.fullmatch(r"[0-9A-Za-z.-]{1,15}", version), "版本要在 15 个字符以内"
    read  = lambda p: open(p, "rb").read()
    files = {f"icepi-zero-{version}.img": make_image(version, read(bit), read(firmware)),
             f"esp32-s3-{version}.bin": read(agent)}
    files["manifest.txt"] = make_manifest(version, files)
    os.makedirs(out, exist_ok=True)
    for old in os.listdir(out):  # 只清掉以前打包的
        if re.fullmatch(r"(icepi-zero|esp32-s3)-.*\.(img|bin)", old):
            os.remove(os.path.join(out, old))
    for name, data in files.items():
        with open(os.path.join(out, name), "wb") as f:
            f.write(data)
        print(f"{name}  {len(data)} 字节")


if __name__ == "__main__":
    main()
