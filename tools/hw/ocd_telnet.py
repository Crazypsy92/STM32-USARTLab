#!/usr/bin/env python3
"""Tiny OpenOCD telnet client used for non-halting stats sampling.

Uses begin/end echo markers so asynchronous OpenOCD log lines (e.g. from a
transient GDB connection) cannot be mistaken for a command response.
"""
import socket
import sys
import time

IAC = 255


def _strip_telnet(data: bytes) -> bytes:
    out = bytearray()
    i = 0
    while i < len(data):
        b = data[i]
        if b == IAC and i + 1 < len(data):
            cmd = data[i + 1]
            if cmd in (251, 252, 253, 254) and i + 2 < len(data):
                i += 3
                continue
            if cmd == 250:  # SB ... IAC SE
                j = data.find(b"\xff\xf0", i + 2)
                i = len(data) if j < 0 else j + 2
                continue
            i += 2
            continue
        out.append(b)
        i += 1
    return bytes(out)


class OCD:
    def __init__(self, port, timeout=5.0):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = b""
        self._drain()

    def _drain(self):
        self.sock.settimeout(0.05)
        try:
            while True:
                chunk = self.sock.recv(65536)
                if not chunk:
                    break
        except socket.timeout:
            pass
        self.sock.settimeout(5.0)
        self.buf = b""

    def cmd(self, command, timeout=5.0):
        token = f"__OCD_{time.time_ns()}__"
        payload = (f"echo {token}_B\n{command}\necho {token}_E\n").encode()
        self.sock.sendall(payload)
        end = f"{token}_E".encode()
        deadline = time.time() + timeout
        data = b""
        while time.time() < deadline:
            try:
                chunk = self.sock.recv(65536)
            except socket.timeout:
                break
            if not chunk:
                break
            data += _strip_telnet(chunk)
            if end in data and data.rfind(end) > data.find(f"{token}_B".encode()):
                break
        return data.decode("utf-8", "replace")

    def close(self):
        self.sock.close()


if __name__ == "__main__":
    port = int(sys.argv[1])
    o = OCD(port)
    for c in sys.argv[2:]:
        print("###", c)
        print(o.cmd(c))
    o.close()
