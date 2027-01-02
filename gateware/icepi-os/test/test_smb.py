"""ESP32-S3 上列网络共享的代码（esp32/src/smb.cpp），在电脑上对着一个假的 SMB 服务器运行。

运行：python3 test/test_smb.py
假服务器有两个：Server 按 MS-SMB2 答固定的几步，Share 能存取。换成真的服务器：build/host/smb/smb IP [共享名/目录]
"""

import os
import random
import re
import socket
import struct
import subprocess
import threading
import unittest
import zlib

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


class Share(threading.Thread):
    """能存取的假服务器，按 MS-SMB2 检查每个请求的格式。files：{路径: 内容}，目录的内容是 None；共享名是 files。
    readonly：不让写；room：还能写多少字节；locked：正被别的程序使用的路径。每个连接一个线程。"""
    OPEN, CREATE, OVERWRITE_IF = 1, 2, 5

    def __init__(self, files, readonly=False, room=1 << 40, locked=(), spoil=None):
        super().__init__(daemon=True)
        self.files, self.readonly, self.room, self.locked, self.spoil = files, readonly, room, locked, spoil or (lambda i, d: d)
        self.spoiled = bool(spoil)
        self.sock, self.errors, self.flushed = socket.create_server(("127.0.0.1", 0)), [], 0
        self.port = self.sock.getsockname()[1]
        self.start()

    def run(self):
        while True:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self.serve, args=(c,), daemon=True).start()

    def serve(self, c):
        try:
            with c:
                self.talk(c)
        except Exception as e:
            self.errors.append(repr(e))

    def create(self, body, h):
        size, _, _, imp, _, _, access, _, share, disp, options, at, n = struct.unpack_from("<HBBIQQIIIIIHH", body)
        assert (size, imp, share, at) == (57, 2, 7, 120), "CREATE 格式不对"
        path = body[56:56 + n].decode("utf-16-le").replace("\\", "/")
        have = path in self.files or not path
        is_dir = not path or have and self.files[path] is None
        if path and path.rpartition("/")[0] and self.files.get(path.rpartition("/")[0], b"") is not None:
            return 0xC000003A, b""
        if path in self.locked:
            return 0xC0000043, b""
        if have and disp == self.CREATE:
            return 0xC0000035, b""
        if not have and disp == self.OPEN:
            return 0xC0000034, b""
        if have and (options & 1 and not is_dir or options & 0x40 and is_dir):
            return 0xC0000103 if options & 1 else 0xC00000BA, b""
        if self.readonly and (access & 0x10116 or disp != self.OPEN):
            return 0xC0000022, b""
        if disp != self.OPEN:
            self.files[path] = None if options & 1 else b""
            is_dir = bool(options & 1)
        h.update(path=path, access=access, delete=False, listed=False)
        data = b"" if is_dir else self.files[path]
        return 0, struct.pack("<HBBI", 89, 0, 0, 1) + bytes(32) + struct.pack("<QQII16sQ", 0, len(data), 0x10 if is_dir else 0x20, 0, b"H"*16, 0)

    def rename(self, h, info):
        replace, n = info[0], struct.unpack_from("<I", info, 16)[0]
        assert len(info) >= 24 and not any(info[1:16]) and h["access"] & 0x10000, "改名的格式不对"
        to, path = info[20:20 + n].decode("utf-16-le").replace("\\", "/"), h["path"]
        if to in self.files and not (replace and self.files[to] is not None):
            return 0xC0000035
        for k in [k for k in self.files if k == path or k.startswith(path + "/")]:
            self.files[to + k[len(path):]] = self.files.pop(k)
        h["path"] = to
        return 0

    def talk(self, c):
        h, step, f = {}, 0, c.makefile("rb")
        while len(head := f.read(4)) == 4:
            q = f.read(struct.unpack(">I", head)[0])
            cmd, body = struct.unpack_from("<H", q, 12)[0], q[64:]
            assert q[:4] == b"\xfeSMB" and struct.unpack_from("<Q", q, 24)[0] == step, "包头或序号不对"
            step += 1
            status, a = 0, bytes(80)
            if cmd in (6, 7, 8, 9, 14, 16, 17):
                at = {6: 8, 7: 8, 8: 16, 9: 16, 14: 8, 16: 24, 17: 16}[cmd]
                assert body[at:at + 16] == b"H"*16 and "path" in h, "文件编号不对"
            if cmd == 1:
                status = 0xC0000016 if body[24:][8] == 1 else 0
            elif cmd == 3:
                status = 0 if body[8:].decode("utf-16-le").endswith("\\files") else 0xC00000CC
            elif cmd == 5:
                status, a = self.create(body, h)
            elif cmd == 6:
                assert struct.unpack_from("<HHI", body) == (24, 0, 0) and len(body) == 24
                if h["delete"]:
                    del self.files[h["path"]]
                h.clear()
            elif cmd == 7:
                assert struct.unpack_from("<HHI", body) == (24, 0, 0) and h["access"] & 2
                self.flushed += 1
            elif cmd == 8:
                n, at = struct.unpack_from("<IQ", body, 4)
                d = self.files[h["path"]][at:at + n]
                a = struct.pack("<HBBIII", 17, 80, 0, len(d), 0, 0) + d
                status = 0 if d else 0xC0000011
            elif cmd == 9:
                size, at, n, pos = struct.unpack_from("<HHIQ", body)
                assert (size, at) == (49, 112) and not any(body[32:48]) and len(body) == 48 + n and h["access"] & 2, "WRITE 格式不对"
                old = self.files[h["path"]]
                assert pos == len(old), "没有接着写"
                self.room -= n
                if self.room < 0:
                    status = 0xC000007F
                else:
                    self.files[h["path"]] = old + body[48:]
                a = struct.pack("<HHIII", 17, 0, n, 0, 0)
            elif cmd == 14:
                top  = h["path"] + "/" if h["path"] else ""
                part = [(".", 0, True), ("..", 0, True)] + [(k[len(top):], len(v or b""), v is None) for k, v in self.files.items()
                                                            if k.startswith(top) and "/" not in k[len(top):]]
                status = 0x80000006 if h["listed"] else 0
                d      = listing(part)
                a      = a if h["listed"] else struct.pack("<2HI", 9, 72, len(d)) + d
                h["listed"] = True
            elif cmd == 16:
                assert struct.unpack_from("<HBBI", body) == (41, 2, 3, 24), "QUERY_INFO 格式不对"
                a = struct.pack("<2HI2Q2I", 9, 72, 24, 1 << 40, self.room//4096, 8, 512)
            elif cmd == 17:
                size, kind, what, n, at = struct.unpack_from("<HBBIH", body)
                info = body[32:]
                assert (size, kind, at, len(info)) == (33, 1, 96, n), "SET_INFO 格式不对"
                if what == 13:
                    assert info == b"\1" and h["access"] & 0x10000
                    status = 0xC0000101 if any(k.startswith(h["path"] + "/") for k in self.files) else 0
                    h["delete"] = not status
                else:
                    assert what == 10
                    status = self.rename(h, info)
            p = b"\xfeSMB" + struct.pack("<2H2I", 64, 0, status, cmd) + bytes(20) + struct.pack("<IQ", 7, 9) + bytes(16) + (a or bytes(9))
            if (p := self.spoil(step, p)) is None:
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
            return [x for x in r.stdout.splitlines() if not re.fullmatch("[0-9a-f]{8}", x)], f.read()

    def test_read(self):
        self.assertEqual(self.read(Server(), "files/目录/文件.md", 1 << 30), (["50000", "ok"], BODY))
        self.assertEqual(self.read(Server(), "files/目录/文件.md", 20000), (["20000", "ok"], BODY[:20000]))
        self.assertEqual(self.read(Server(), "files/没有", 100), (["missing"], b""))
        self.assertEqual(self.read(Server(lambda i, d: None if i == 7 else d), "files/目录/文件.md", 1 << 30)[0], ["50000", "protocol"])

    def smb(self, server, *args):
        r = subprocess.run([self.exe, args[0], "127.0.0.1", *map(str, args[1:])], env={**os.environ, "SMB_PORT": str(server.port)},
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0, r.stderr[-3000:])
        if not getattr(server, "spoiled", True):
            self.assertEqual(server.errors, [])  # 没有格式不对的请求
        return r.stdout.splitlines()

    def local(self, data):
        path = os.path.join(WORK, "in")
        with open(path, "wb") as f:
            f.write(data)
        return path

    def test_offset(self):
        out = os.path.join(WORK, "out")
        for at, n in ((0, 50000), (1, 20000), (49999, 100), (50000, 100), (1 << 40, 5)):
            got  = self.smb(Server(), "read", "files/目录/文件.md", n, out, at)
            want = BODY[at:at + n]
            with open(out, "rb") as f:
                self.assertEqual(f.read(), want)
            self.assertEqual(got, [str(len(want)), f"{zlib.crc32(want):08x}", "ok"])

    def test_write(self):
        """写文件：各种大小、覆盖已有的、写到一半时用另一个连接查别的；内容逐字节一致，关之前让对方真正存下。"""
        s = Share({"目录": None, "目录/旧.bin": b"old"*9999})
        for n in (0, 1, 16383, 16384, 16385, 100000):
            path = self.local(BODY[:n] if n <= len(BODY) else BODY*2)
            for name in ("目录/新 文件😀.bin", "目录/旧.bin"):
                self.assertEqual(self.smb(s, "put", f"files/{name}", path, "close", "files/目录"), ["ok"])
                with open(path, "rb") as f:
                    self.assertEqual(s.files[name], f.read())
        self.assertEqual(s.flushed, 12)
        self.assertEqual(self.smb(s, "put", "files/目录/半.bin", path, "drop"), ["ok"])
        self.assertEqual(s.flushed, 12)

    def test_change(self):
        """建目录、改名、移动、删除、查大小和剩余空间。"""
        s = Share({"a": None, "a/b.txt": b"hello", "a/.hid": b"h", "c.txt": b"c"}, room=5 << 32)
        self.assertEqual(self.smb(s, "stat", "files/a"), ["1 0 0", "ok"])
        self.assertEqual(self.smb(s, "stat", "files/a/b.txt"), ["0 0 5", "ok"])
        self.assertEqual(self.smb(s, "stat", "files"), ["1 0 0", "ok"])
        self.assertEqual(self.smb(s, "stat", "files/x"), ["missing"])
        self.assertEqual(self.smb(s, "free", "files/a"), [str(5 << 32), "ok"])
        self.assertEqual([x.split()[-1] for x in self.smb(s, "all", "files/a")], ["b.txt", ".hid", "ok"])
        self.assertEqual(self.ls(s, "files/a")[:-1], [f"0 1 5 {TIME} b.txt"])
        self.assertEqual(self.smb(s, "mkdir", "files/新"), ["ok"])
        self.assertEqual(self.smb(s, "mkdir", "files/新"), ["exists"])
        self.assertEqual(self.smb(s, "mkdir", "files/无/新"), ["missing"])
        self.assertEqual(self.smb(s, "move", "files/a", "files/新/a2", 0), ["ok"])
        self.assertEqual(self.smb(s, "move", "files/c.txt", "files/d", 0), ["ok"])  # 一个字的名字
        self.assertEqual(self.smb(s, "move", "files/d", "files/新/a2/b.txt", 0), ["exists"])
        self.assertEqual(self.smb(s, "move", "files/d", "files/新/a2/b.txt", 1), ["ok"])
        self.assertEqual(s.files, {"新": None, "新/a2": None, "新/a2/b.txt": b"c", "新/a2/.hid": b"h"})
        self.assertEqual(self.smb(s, "del", "files/新/a2"), ["protocol"])  # 还有内容
        for path in ("新/a2/b.txt", "新/a2/.hid", "新/a2", "新"):
            self.assertEqual(self.smb(s, "del", f"files/{path}"), ["ok"])
        self.assertEqual(s.files, {})
        # 共享本身不能改，也不能移到别的共享
        for args in (("del", "files"), ("del", "files/"), ("mkdir", "other"), ("move", "files", "files2", 0), ("move", "files/a", "other/a", 0),
                     ("move", "files/a", "files2/a", 0), ("put", "files", self.local(b"x"), "close")):
            self.assertEqual(self.smb(s, *args), ["denied"], args)

    def test_refused(self):
        """没有写权限、空间不够、正在使用：说出原因，原来的不动。"""
        files = {"a": None, "a/b.txt": b"hello"}
        s     = Share(dict(files), readonly=True)
        for args in (("put", "files/a/c", self.local(b"x"), "close"), ("put", "files/a/b.txt", self.local(b"x"), "close"), ("mkdir", "files/n"),
                     ("del", "files/a/b.txt"), ("move", "files/a/b.txt", "files/z", 1)):
            self.assertEqual(self.smb(s, *args), ["denied"], args)
        self.assertEqual(s.files, files)
        self.assertEqual(self.smb(Share({}, room=20000), "put", "files/x", self.local(BODY), "close"), ["full"])
        s = Share(dict(files), locked=("a/b.txt",))
        self.assertEqual(self.smb(s, "del", "files/a/b.txt"), ["busy"])
        self.assertEqual(self.smb(s, "put", "files/a/b.txt", self.local(b"x"), "close"), ["busy"])
        self.assertEqual(self.smb(Server(password=True), "put", "files/x", self.local(b"x"), "close"), ["denied"])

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
        self.local(BODY)
        changes = [("stat", "files/a"), ("free", "files/a"), ("mkdir", "files/n"), ("del", "files/a/b"), ("move", "files/a", "files/c", 0),
                   ("put", "files/a/b", os.path.join(WORK, "in"), "close", "files/a")]

        def one(i):
            path, step, seed = rnd.choice(("", "files", "files/目录/文件.md", *changes)), rnd.randint(1, 8), rnd.random()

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
            if isinstance(path, tuple):
                s = Share({"a": None, "a/b": b"hello"}, spoil=spoil)
                r = self.smb(s, *path)[-1]
                if path[0] == "put" and r == "ok" and s.files.get("a/b") != BODY:
                    return "说写好了，其实没有"
                return r
            return self.read(Server(spoil), path, 1 << 30)[0][-1] if path[-3:] == ".md" else self.ls(Server(spoil), path)[-1]

        results = [one(i) for i in range(600)]
        self.assertTrue(set(results) <= {"ok", "protocol", "denied", "missing", "exists", "busy", "full"}, set(results))
        self.assertGreater(results.count("protocol"), 30)


if __name__ == "__main__":
    unittest.main()
