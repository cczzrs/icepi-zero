"""ESP32-S3 上列网络共享的代码（esp32/src/smb.cpp），在电脑上对着一个假的 SMB 服务器运行。

运行：python3 test/test_smb.py
假服务器只按 MS-SMB2 答固定的几步。换成真的服务器：build/host/smb/smb IP [共享名/目录]
"""

import os
import random
import socket
import struct
import subprocess
import threading
import unittest

from test_fw import OUT, ROOT

WORK = os.path.join(OUT, "smb")
TIME = 1798513773
FILES = [(f"文件 {i}.png", 1000 + i, False) for i in range(300)] + [("目录", 0, True), (".隐藏", 1, False), ("😀.txt", 5 << 32, False)]
BODY = random.Random(3).randbytes(50000)
SHARES = [("files", 0), ("打印机", 1), ("IPC$", 0x80000003), ("第二个", 0)]


def utf16(s):
    return s.encode("utf-16-le")


def listing(entries):
    """FileDirectoryInformation"""
    out = b""
    for i, (name, size, is_dir) in enumerate(entries):
        n = utf16(name)
        t = (TIME + 11644473600)*10000000
        e = struct.pack("<6Q2I", t, t, t, t, size, size, 0x10 if is_dir else 0x21, len(n)) + n
        e += b"\0" * (-(len(e) + 8) % 8)
        out += struct.pack("<2I", 0 if i == len(entries) - 1 else len(e) + 8, 0) + e
    return out


def share_reply():
    def text(s):
        n = len(s) + 1
        d = struct.pack("<3I", n, 0, n) + utf16(s) + b"\0\0"
        return d + b"\0" * (-len(d) % 4)
    body = struct.pack("<6I", 1, 1, 1, len(SHARES), 1, len(SHARES))
    body += b"".join(struct.pack("<3I", 1, kind, 1) for _, kind in SHARES)
    body += b"".join(text(n) + text("说明") for n, _ in SHARES) + bytes(12)
    return struct.pack("<4B4s2HI", 5, 0, 2, 3, b"\x10\0\0\0", 24 + len(body), 0, 2) + bytes(8) + body


class Server(threading.Thread):
    """每次连接按请求作答。spoil(第几个应答, 内容) 可以改坏应答；返回 None 表示断开。"""

    def __init__(self, spoil=lambda i, d: d, password=False):
        super().__init__(daemon=True)
        self.sock = socket.create_server(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        self.spoil, self.password = spoil, password
        self.start()

    def run(self):
        while True:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            with c:
                try:
                    self.talk(c)
                except (OSError, struct.error, IndexError):
                    pass

    def talk(self, c):
        step, reads, count = 0, 0, 0
        f = c.makefile("rb")
        while len(head := f.read(4)) == 4:
            q = f.read(struct.unpack(">I", head)[0])
            cmd, body = struct.unpack_from("<H", q, 12)[0], q[64:]
            assert q[:4] == b"\xfeSMB" and struct.unpack_from("<Q", q, 24)[0] == step, "包头或序号不对"
            step += 1
            status, a = 0, bytes(80)
            if cmd == 1:
                status = 0xC0000016 if body[24:][8] == 1 else 0xC000006D if self.password else 0
            elif cmd == 3:
                name = body[8:].decode("utf-16-le")
                status = 0 if name.split("\\")[-1] in ("IPC$", "files") else 0xC00000CC
            elif cmd == 5:
                n    = struct.unpack_from("<H", body, 46)[0]
                name = body[56:56 + n].decode("utf-16-le")
                status = 0 if name in ("", "srvsvc", "目录\\下级", "目录\\文件.md") else 0xC0000034
                a = bytes(48) + struct.pack("<QII16s", len(BODY), 0x20, 0, b"F"*16) + bytes(8)
            elif cmd == 8:
                n, at = struct.unpack_from("<IQ", body, 4)
                d = BODY[at:at + min(n, 9000)]  # 故意少给
                a = struct.pack("<HBBIII", 17, 80, 0, len(d), 0, 0) + d
            elif cmd == 14:
                part = FILES[reads*100:(reads + 1)*100]
                d    = listing(part)
                a    = struct.pack("<2HI", 9, 72, len(d)) + d if part else a
                status, reads = 0 if part else 0x80000006, reads + 1
            elif cmd == 11:
                d = share_reply() if count else b"\x05\0\x0c\x03" + bytes(64)
                a, count = struct.pack("<2HI16s6I", 49, 0, 0x11C017, bytes(16), 112, 0, 112, len(d), 0, 0) + d, count + 1
            r = lambda st, a: b"\xfeSMB" + struct.pack("<2H2I", 64, 0, st, cmd) + bytes(20) + struct.pack("<IQ", 7, 9) + bytes(16) + a
            for p in ([r(0x103, bytes(9))] if cmd == 14 else []) + [r(status, a)]:  # 先答“稍等”
                p = self.spoil(step, p)
                if p is None:
                    return
                c.sendall(struct.pack(">I", len(p)) + p)


def build():
    exe = os.path.join(WORK, "smb")
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-o", exe,
                    os.path.join(ROOT, "test", "smb_main.cpp"), os.path.join(ROOT, "esp32", "src", "smb.cpp")], check=True)
    return exe


class TestSMB(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        os.makedirs(WORK, exist_ok=True)
        cls.exe = build()

    def ls(self, server, path="", limit=1000):
        r = subprocess.run([self.exe, "127.0.0.1", path, str(limit)], env={**os.environ, "SMB_PORT": str(server.port)},
                           capture_output=True, text=True, errors="replace", timeout=30)
        self.assertEqual(r.returncode, 0, r.stderr[-3000:])
        return r.stdout.splitlines()

    def test_shares(self):
        self.assertEqual(self.ls(Server()), ["1 0 0 0 files", "1 0 0 0 第二个", "ok"])

    def test_list(self):
        want = [f"{int(d)} {int(not d)} {0 if d else s} {TIME} {n}" for n, s, d in FILES if n[0] != "."]
        self.assertEqual(self.ls(Server(), "files"), want + ["ok"])
        self.assertEqual(self.ls(Server(), "files/目录/下级"), want + ["ok"])
        self.assertEqual(self.ls(Server(), "files", 150), want[:150] + ["ok"])

    def read(self, server, path, limit):
        out = os.path.join(WORK, "out")
        r = subprocess.run([self.exe, "read", "127.0.0.1", path, str(limit), out], env={**os.environ, "SMB_PORT": str(server.port)},
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0, r.stderr[-3000:])
        with open(out, "rb") as f:
            return r.stdout.splitlines(), f.read()

    def test_read(self):
        self.assertEqual(self.read(Server(), "files/目录/文件.md", 1 << 30), (["50000", "ok"], BODY))
        self.assertEqual(self.read(Server(), "files/目录/文件.md", 20000), (["20000", "ok"], BODY[:20000]))
        self.assertEqual(self.read(Server(), "files/没有", 100), (["missing"], b""))
        self.assertEqual(self.read(Server(lambda i, d: None if i == 7 else d), "files/目录/文件.md", 1 << 30)[0], ["50000", "protocol"])

    def test_errors(self):
        self.assertEqual(self.ls(Server(password=True)), ["denied"])
        self.assertEqual(self.ls(Server(), "没有"), ["missing"])
        self.assertEqual(self.ls(Server(), "files/没有"), ["missing"])
        s = Server()
        s.sock.close()
        self.assertEqual(self.ls(s), ["connect"])

    def test_bad_replies(self):
        """应答被截断或改坏：可以列错、报错，不能越界或卡住（由 ASan 和超时发现）。"""
        rnd = random.Random(1)

        def one(i):
            path, step, seed = rnd.choice(("", "files", "files/目录/文件.md")), rnd.randint(1, 8), rnd.random()

            def spoil(k, d):
                r = random.Random(seed)
                if k != step:
                    return d
                kind = r.randrange(4)
                if kind == 0:
                    return None
                if kind == 1:
                    return d[:r.randrange(len(d))]
                d = bytearray(d)
                for _ in range(r.randint(1, 6)):
                    at = r.randrange(8, min(len(d), 300)) // 4 * 4
                    d[at:at + 4] = r.choice((b"\xff\xff\xff\xff", b"\0\0\0\0", b"\xff\xff\xff\x7f", r.randbytes(4)))
                return bytes(d)
            return self.read(Server(spoil), path, 1 << 30)[0][-1] if path[-3:] == ".md" else self.ls(Server(spoil), path)[-1]

        results = [one(i) for i in range(300)]
        self.assertTrue(set(results) <= {"ok", "protocol", "denied", "missing"}, set(results))
        self.assertGreater(results.count("protocol"), 30)


if __name__ == "__main__":
    unittest.main()
