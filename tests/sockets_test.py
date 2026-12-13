#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Socket mode end to end on a PC: plays the guest's part against the helper's
test build (helper/sockets.c built with -DSK_TEST_MAIN), through a 12 KB file
both map, with real TCP on 127.0.0.1 and curl for the downloads.

usage: python tests/sockets_test.py <sockets_test binary>

The guest side writes its 16-bit counters a byte at a time, low byte first,
with a pause in between, like an 8-bit CPU, so the helper sees torn values.
"""
import http.server
import mmap
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time

SIZE = 0x3000
A_CMDSEQ, A_CMD, A_CMDSOCK, A_CMDLEN, A_PAYLOAD = 0x20, 0x21, 0x22, 0x24, 0x40
A_RSPSEQ, A_RESULT, A_MSGLEN, A_MSG = 0xC0, 0xC1, 0xC2, 0xC4
TXSIZE, RXSIZE = 0x200, 0x800
CONNECT, LISTEN, HTTPGET, CLOSE, RESOLVE, STATUS, PING, RESET = range(1, 9)

fails = 0


def check(cond, what):
    global fails
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        fails += 1


class Guest:
    def __init__(self, path):
        self.f = open(path, "r+b")
        self.m = mmap.mmap(self.f.fileno(), SIZE)
        self.seq = 0
        self.rx_tail = [0] * 4
        self.tx_head = [0] * 4
        self.beating = True
        threading.Thread(target=self.beat, daemon=True).start()

    def beat(self):
        b = 0
        while True:
            if self.beating:
                b = (b + 1) & 0xFF
                self.m[0x1F] = b
            time.sleep(0.005)

    def setup(self):
        self.m[0] = 0xE7
        self.m[1] = 3
        self.m[0x18:0x1F] = b"MiSTNet"
        self.seq = self.m[A_CMDSEQ]

    def wr16(self, off, v):          # low byte first, with a gap: a torn value
        self.m[off] = v & 0xFF
        time.sleep(0.0002)
        self.m[off + 1] = (v >> 8) & 0xFF

    def rd16(self, off):
        return int.from_bytes(self.m[off:off + 2], "little")

    def desc(self, n):
        return 0x100 + n * 0x10

    def state(self, n):
        return self.m[self.desc(n)]

    def cmd(self, c, sock=0, text="", timeout=15):
        p = text.encode("ascii")
        self.m[A_CMD] = c
        self.m[A_CMDSOCK] = sock
        self.m[A_CMDLEN] = len(p)
        self.m[A_PAYLOAD:A_PAYLOAD + len(p)] = p
        if c in (CONNECT, LISTEN, HTTPGET) and sock < 4:
            self.rx_tail[sock] = self.tx_head[sock] = 0
            self.wr16(self.desc(sock) + 8, 0)
            self.wr16(self.desc(sock) + 10, 0)
        self.seq = (self.seq + 1) & 0xFF
        self.m[A_CMDSEQ] = self.seq
        t = time.time() + timeout
        while self.m[A_RSPSEQ] != self.seq:
            if time.time() > t:
                return None, "NO ANSWER"
            time.sleep(0.001)
        n = self.m[A_MSGLEN]
        return self.m[A_RESULT], self.m[A_MSG:A_MSG + n].decode("ascii")

    def send(self, n, data):
        base = 0x800 + n * TXSIZE
        i = 0
        while i < len(data):
            tail = self.rd16(self.desc(n) + 4)
            room = TXSIZE - ((self.tx_head[n] - tail) & 0xFFFF)
            if room == 0:
                time.sleep(0.0005)
                continue
            k = min(room, len(data) - i)
            for j in range(k):
                self.m[base + ((self.tx_head[n] + j) & (TXSIZE - 1))] = data[i + j]
            self.tx_head[n] = (self.tx_head[n] + k) & 0xFFFF
            self.wr16(self.desc(n) + 10, self.tx_head[n])
            i += k

    def recv(self, n, want=None, timeout=10):
        """bytes until `want` bytes, or the end of the data"""
        base = 0x1000 + n * RXSIZE
        out = bytearray()
        t = time.time() + timeout
        while time.time() < t:
            head = self.rd16(self.desc(n) + 2)
            k = (head - self.rx_tail[n]) & 0xFFFF
            if want is not None:
                k = min(k, want - len(out))
            for j in range(k):
                out.append(self.m[base + ((self.rx_tail[n] + j) & (RXSIZE - 1))])
            if k:
                self.rx_tail[n] = (self.rx_tail[n] + k) & 0xFFFF
                self.wr16(self.desc(n) + 8, self.rx_tail[n])
            if want is not None and len(out) >= want:
                break
            if k == 0 and self.state(n) in (4, 5) and self.rd16(self.desc(n) + 2) == self.rx_tail[n]:
                break
            if k == 0:
                time.sleep(0.001)
        return bytes(out)


def echo_server():
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("127.0.0.1", 0))
    s.listen(4)

    def run():
        while True:
            c, _ = s.accept()
            data = b""
            while True:
                d = c.recv(65536)
                if not d:
                    break
                c.sendall(d)
                if d.endswith(b"QUIT\r"):
                    break
            c.sendall(b"BYE\r")
            c.close()
    threading.Thread(target=run, daemon=True).start()
    return s.getsockname()[1]


def http_server(root):
    class H(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *a, **k):
            super().__init__(*a, directory=root, **k)

        def log_message(self, *a):
            pass
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv.server_address[1]


def main():
    exe = sys.argv[1]
    tmp = tempfile.mkdtemp()
    area = os.path.join(tmp, "area.bin")
    with open(area, "wb") as f:
        f.write(bytes(SIZE))
    helper = subprocess.Popen([exe, area, "-v"], stderr=subprocess.PIPE, text=True)
    log = []
    threading.Thread(target=lambda: [log.append(l) for l in helper.stderr], daemon=True).start()
    g = Guest(area)
    try:
        g.setup()
        t = time.time() + 5
        while g.m[0x0A] != 0xA5 and time.time() < t:
            time.sleep(0.01)
        check(g.m[0x0A] == 0xA5 and g.m[0x0B] >= 3, "helper attaches, version %d" % g.m[0x0B])

        r, m = g.cmd(RESET)
        check(r == 0 and m == "00,OK", "RESET -> %s" % m)
        r, m = g.cmd(STATUS)
        check(r == 0 and m.startswith("00,OK,"), "STATUS -> %s" % m)
        r, m = g.cmd(RESOLVE, text="LOCALHOST")      # PETSCII upper case -> localhost
        check(r == 0 and m == "00,OK,127.0.0.1", "RESOLVE LOCALHOST -> %s" % m)
        r, m = g.cmd(RESOLVE, text="NO-SUCH-HOST.INVALID")
        check(r == 62, "RESOLVE of a bad name -> %s" % m)
        r, m = g.cmd(PING, text="127.0.0.1")
        check(r == 0 and m.endswith(" MS"), "PING 127.0.0.1 -> %s" % m)

        # TCP: echo 20 KB through both rings (they wrap many times)
        port = echo_server()
        r, m = g.cmd(CONNECT, 0, "127.0.0.1:%d" % port)
        check(r == 0 and g.state(0) == 2, "CONNECT -> %s, state %d" % (m, g.state(0)))
        data = bytes((i * 31 + 7) & 0xFF for i in range(20000))
        got = bytearray()
        tx = threading.Thread(target=g.send, args=(0, data))
        tx.start()
        got += g.recv(0, len(data), timeout=30)
        tx.join()
        check(bytes(got) == data, "echo of 20000 bytes (%d back)" % len(got))
        g.send(0, b"QUIT\r")
        rest = g.recv(0, timeout=10)
        check(rest == b"QUIT\rBYE\r" and g.state(0) == 4, "server closes: %r, state %d" % (rest, g.state(0)))
        r, m = g.cmd(CLOSE, 0)
        check(r == 0 and g.state(0) == 0, "CLOSE -> %s" % m)

        r, m = g.cmd(CONNECT, 1, "127.0.0.1:1")
        check(r == 63 and g.state(1) == 5, "CONNECT to a closed port -> %s" % m)
        g.cmd(CLOSE, 1)
        r, m = g.cmd(CONNECT, 9, "127.0.0.1:1")
        check(r == 61, "CONNECT on socket 9 -> %s" % m)
        r, m = g.cmd(CONNECT, 1, "NOPORT")
        check(r == 30, "CONNECT without a port -> %s" % m)

        # LISTEN: a PC client connects to the guest
        r, m = g.cmd(LISTEN, 2, ":6464")
        check(r == 0 and g.state(2) == 3, "LISTEN :6464 -> %s" % m)
        c = socket.create_connection(("127.0.0.1", 6464))
        c.sendall(b"HELLO GUEST")
        got = g.recv(2, 11)
        check(got == b"HELLO GUEST" and g.state(2) == 2, "incoming connection: %r" % got)
        g.send(2, b"HELLO PC")
        c.settimeout(5)
        check(c.recv(100) == b"HELLO PC", "reply reaches the PC")
        c.close()
        g.recv(2, timeout=5)
        check(g.state(2) == 4, "PC hangs up: state %d" % g.state(2))
        g.cmd(CLOSE, 2)

        # HTTPGET through curl
        root = os.path.join(tmp, "www")
        os.makedirs(root)
        body = bytes((i * 13) & 0xFF for i in range(9000))
        with open(os.path.join(root, "game.prg"), "wb") as f:
            f.write(body)
        hp = http_server(root)
        r, m = g.cmd(HTTPGET, 3, "HTTP://127.0.0.1:%d/GAME.PRG" % hp)
        check(r == 0, "HTTPGET -> %s" % m)
        got = g.recv(3, timeout=15)
        check(got == body and g.state(3) == 4, "download of 9000 bytes (%d, state %d)" % (len(got), g.state(3)))
        g.cmd(CLOSE, 3)
        r, m = g.cmd(HTTPGET, 3, "HTTP://127.0.0.1:%d/MISSING.PRG" % hp)
        check(r == 66 and g.state(3) == 5, "HTTPGET of a missing file -> %s" % m)
        g.cmd(CLOSE, 3)

        # no more heartbeats: the helper lets go and closes the sockets
        r, m = g.cmd(CONNECT, 0, "127.0.0.1:%d" % port)
        g.beating = False
        t = time.time() + 3
        while g.m[0x0A] == 0xA5 and time.time() < t:
            time.sleep(0.01)
        check(g.m[0x0A] != 0xA5 and g.state(0) == 0, "detaches without a heartbeat (state %d)" % g.state(0))
    finally:
        helper.terminate()
        helper.wait()
        g.m.close()
        g.f.close()
    print("".join(log[-5:]), end="")
    print("PASS" if fails == 0 else "FAIL: %d" % fails)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
