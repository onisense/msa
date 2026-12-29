#!/usr/bin/env python3
"""Signing in to RPCN: builds libs/network/tests/test_np_rpcn.c with sceNp.c and np_rpcn.c and runs it against a
pretend server on this computer. No real server is ever contacted. Needs a C compiler and the openssl program.

Usage: python3 tools/test_np_rpcn.py
"""
import os
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NET = os.path.join(ROOT, "libs", "network")


def packet(kind, command, ident, body):
    return struct.pack("<BHIQ", kind, command, 15 + len(body), ident) + body


def ticket(name, service, cookie):
    def node(kind, data):
        return struct.pack(">HH", kind, len(data)) + data
    body = b"".join((node(8, b"1".ljust(20, b"\0")), node(1, struct.pack(">I", 0x100)), node(7, bytes(8)), node(7, bytes(8)),
                     node(2, struct.pack(">Q", 0x1122334455667788)), node(4, name.ljust(32, b"\0")), node(8, b"br\0\0"), node(4, b"un\0\0"),
                     node(8, service.ljust(24, b"\0")), node(1, bytes(4)), node(8, cookie) if cookie else b"", node(0, b""), node(0, b"")))
    blobs = node(0x3000, body) + node(0x3002, node(8, bytes(4)) + node(8, bytes(56)))
    return struct.pack(">II", 0x21010000, len(blobs)) + blobs


class Pretend:
    """One player at a time. how: ok, refused, lost, old (another version of the protocol)."""

    def __init__(self, folder, how="ok"):
        cert, key = os.path.join(folder, "cert.pem"), os.path.join(folder, "key.pem")
        if not os.path.exists(cert):
            subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=localhost", "-keyout", key, "-out", cert],
                           check=True, capture_output=True)
        self.tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.tls.load_cert_chain(cert, key)
        self.how, self.seen, self.logins, self.created = how, [], [], []
        self.sock = socket.create_server(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        threading.Thread(target=self.run, daemon=True).start()

    def run(self):
        while True:
            try:
                raw, _ = self.sock.accept()
            except OSError:
                return
            try:
                with self.tls.wrap_socket(raw, server_side=True) as c:
                    self.talk(c)
            except (OSError, EOFError):
                pass

    def take(self, c, n):
        out = b""
        while len(out) < n:
            part = c.recv(n - len(out))
            if not part:
                raise EOFError
            out += part
        return out

    def talk(self, c):
        hello = packet(3, 0, 0, struct.pack("<I", 33 if self.how == "old" else 34))
        c.sendall(hello[:7])            # in two pieces: a reader must put them together
        c.sendall(hello[7:])
        while True:
            kind, command, size, ident = struct.unpack("<BHIQ", self.take(c, 15))
            body = self.take(c, size - 15)
            self.seen.append((kind, command))
            if command == 0:
                name, password, token, _ = body.split(b"\0")
                self.logins.append((name.decode(), password.decode(), token.decode()))
                if self.how == "refused":
                    c.sendall(packet(1, 0, ident, b"\x08"))
                    return
                c.sendall(packet(2, 8, 0, b"noise") + packet(1, 0, ident, b"\0" + name + b"\0\0" + struct.pack("<q", 5) + bytes(16)))
            elif command == 2:              # a new account; the server hangs up after it, as the real one does
                self.created.append(tuple(t.decode() for t in body.split(b"\0")[:-1]))
                c.sendall(packet(1, 2, ident, b"\x0b" if self.how == "taken" else b"\0"))
                return
            elif command == 28:
                if self.how == "lost":
                    return
                service, rest = body.split(b"\0", 1)
                n, = struct.unpack("<I", rest[:4])
                t = ticket(self.logins[-1][0].encode(), service, rest[4:4 + n])
                c.sendall(packet(1, 28, ident, b"\0" + struct.pack("<I", len(t)) + t))


def main():
    cc = shutil.which(os.environ.get("CC", "cc")) or shutil.which("clang") or shutil.which("gcc")
    if not cc or not shutil.which("openssl"):
        print("skip test_np_rpcn: no C compiler or no openssl")
        return 1 if os.environ.get("CI") else 0
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, "test_np_rpcn")
        r = subprocess.run([cc, "-std=gnu17", "-w", "-g", "-fsanitize=address,undefined", "-I" + os.path.join(ROOT, "include"), "-o", exe,
                            os.path.join(NET, "tests", "test_np_rpcn.c"), os.path.join(NET, "np_rpcn.c"), "-lpthread", "-ldl"], capture_output=True, text=True)
        if r.returncode:
            print("FAIL: did not build\n" + r.stderr[-4000:])
            return 1
        for how, mode in (("ok", "ok"), ("refused", "refused"), ("old", "refused"), ("lost", "lost")):
            server = Pretend(td, how)
            account = os.path.join(td, "account")
            with open(account, "w") as f:
                f.write(f"host=127.0.0.1:{server.port}\nnpid=Tester_1\npassword={'AB' * 32}\ntoken=T0KEN\n")
            r = subprocess.run([exe, mode], capture_output=True, text=True, timeout=60,
                               env={**os.environ, "PS3_NET_ONLINE": "1", "PS3_RPCN": account, "ASAN_OPTIONS": "detect_leaks=0"})
            good = r.returncode == 0 and "AB" * 8 not in r.stdout + r.stderr and "T0KEN" not in r.stdout + r.stderr
            if how != "old":
                good = good and server.logins[:1] == [("Tester_1", "AB" * 32, "T0KEN")]
            if how == "refused":
                good = good and len(server.logins) == 1          # a wrong password is not tried again and again
            print(("ok   " if good else "FAIL ") + how)
            if not good:
                print(r.stdout + r.stderr[-3000:], server.logins, server.seen)
                return 1
    print("RPCN sign-in checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
