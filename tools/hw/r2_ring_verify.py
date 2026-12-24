#!/usr/bin/env python3
"""R2 ring-buffer board verification (PC side, light-weight, no firmware change).

Measures four items on /dev/ttyUSB0 @ 115200 8N1:
  1) water-level / count precision in VOFA mode (64 B / 256 B)
  2) overflow boundary (1500 B > 1024 B ring)
  3) echo wrap-around byte integrity (>= 4096 B, >= 4 wraps)
  4) burst stress / critical throughput point

Mode switching (Echo <-> Vofa) is performed by writing the exact state bytes
that the firmware menu toggles, through OpenOCD SWD AHB writes (no CPU halt,
no firmware modification).  All *measurements* come from the serial port;
counters are cross-checked by SWD reads of hMyUart.Stats.

Dependencies: Python 3 stdlib only + a running OpenOCD telnet on 127.0.0.1:4444.

Usage:
  python3 tools/hw/r2_ring_verify.py [--port /dev/ttyUSB0] [--ocd-port 4444] \
      [--out docs/hw_verify/R2_ring_verify/raw_results.json]

Symbol/offset note (verified against build/Debug/STM32-USARTLab.elf with
`arm-none-eabi-nm` and an ARM32 offsetof replica -- AGENTS.md values are stale):
  hMyUart           = 0x200012AC
  g_usart_test      = 0x2000194C   (echo_enabled @ +0)
  g_vofa_plot_enabled = 0x200006B8
  hMyUart.Stats     = @ +1640: rx_total, rx_dropped, tx_total, tx_dropped, tx_sent
"""

import argparse
import json
import os
import re
import select
import socket
import sys
import termios
import threading
import time
from datetime import datetime, timezone

# ---------------------------------------------------------------------------
# Verified addresses (see module docstring)
# ---------------------------------------------------------------------------
ECHO_ENABLED_ADDR = 0x2000194C
VOFA_ENABLED_ADDR = 0x200006B8
HMYUART_ADDR = 0x200012AC
STATS_OFF = 1640
RX_TOTAL_ADDR = HMYUART_ADDR + STATS_OFF + 0
RX_DROPPED_ADDR = HMYUART_ADDR + STATS_OFF + 4
TX_TOTAL_ADDR = HMYUART_ADDR + STATS_OFF + 8
TX_DROPPED_ADDR = HMYUART_ADDR + STATS_OFF + 12
TX_SENT_ADDR = HMYUART_ADDR + STATS_OFF + 16
RX_FE_ADDR = HMYUART_ADDR + STATS_OFF + 24
RX_IDLE_ADDR = HMYUART_ADDR + STATS_OFF + 36

RX_RING_CAP = 1024
BAUD = 115200
BYTES_PER_SEC = BAUD / 10.0  # 8N1: 10 line bits per byte

FRAME_RE = re.compile(r"^(\d+),(\d+),(\d+),(\d+)$")


# ---------------------------------------------------------------------------
# Tiny OpenOCD telnet client (no CPU halt; AHB byte/word writes)
# ---------------------------------------------------------------------------
class Ocd:
    def __init__(self, port=4444, timeout=3.0):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.settimeout(0.05)
        try:
            while True:
                if not self.sock.recv(65536):
                    break
        except Exception:
            pass
        self.sock.settimeout(timeout)

    def cmd(self, command, settle=0.05):
        self.sock.sendall((command + "\n").encode())
        time.sleep(settle)
        out = bytearray()
        self.sock.settimeout(0.05)
        while True:
            try:
                chunk = self.sock.recv(65536)
                if not chunk:
                    break
                out += chunk
            except socket.timeout:
                break
        self.sock.settimeout(3.0)
        return out.decode("utf-8", "replace").replace("\x00", "")

    def read_byte(self, addr):
        out = self.cmd("mdb 0x%08X 1" % addr)
        m = re.search(r"0x%08x:\s+([0-9a-fA-F]{2})" % addr, out)
        return int(m.group(1), 16) if m else None

    def write_byte(self, addr, value):
        self.cmd("mwb 0x%08X 0x%02X" % (addr, value & 0xFF))

    def read_word(self, addr):
        out = self.cmd("mdw 0x%08X 1" % addr)
        m = re.search(r"0x%08x:\s+([0-9a-fA-F]{8})" % addr, out)
        return int(m.group(1), 16) if m else None

    def reset_target(self):
        """Reset the MCU so RX ring and all stats start clean (no debug halt)."""
        self.cmd("reset run", settle=0.25)
        time.sleep(0.5)

    def stats(self):
        return {
            "rx_total": self.read_word(RX_TOTAL_ADDR),
            "rx_dropped": self.read_word(RX_DROPPED_ADDR),
            "tx_total": self.read_word(TX_TOTAL_ADDR),
            "tx_dropped": self.read_word(TX_DROPPED_ADDR),
            "tx_sent": self.read_word(TX_SENT_ADDR),
            "rx_fe": self.read_word(RX_FE_ADDR),
            "rx_idle": self.read_word(RX_IDLE_ADDR),
        }

    def set_mode(self, echo):
        """echo=True -> Echo ON / Vofa OFF; echo=False -> Vofa ON / Echo OFF."""
        self.write_byte(ECHO_ENABLED_ADDR, 1 if echo else 0)
        self.write_byte(VOFA_ENABLED_ADDR, 0 if echo else 1)
        time.sleep(0.08)
        return {
            "echo_enabled": self.read_byte(ECHO_ENABLED_ADDR),
            "vofa_enabled": self.read_byte(VOFA_ENABLED_ADDR),
        }

    def close(self):
        self.sock.close()


# ---------------------------------------------------------------------------
# Serial port + background reader (so no echo bytes are ever missed)
# ---------------------------------------------------------------------------
class SerialLink:
    def __init__(self, path, baud=BAUD):
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        t = termios.tcgetattr(self.fd)
        t[0] = 0
        t[1] = 0
        t[3] = termios.CS8 | termios.CREAD | termios.CLOCAL  # 8N1, no flow ctrl
        t[4] = t[5] = getattr(termios, "B%d" % baud)
        t[6][termios.VMIN] = 0
        t[6][termios.VTIME] = 0
        termios.tcsetattr(self.fd, termios.TCSANOW, t)
        self.buf = bytearray()
        self.lock = threading.Lock()
        self.running = True
        self.thread = threading.Thread(target=self._reader, daemon=True)
        self.thread.start()

    def _reader(self):
        while self.running:
            r, _, _ = select.select([self.fd], [], [], 0.01)
            if r:
                try:
                    data = os.read(self.fd, 8192)
                except OSError:
                    continue
                if data:
                    with self.lock:
                        self.buf.extend(data)

    def clear(self):
        with self.lock:
            self.buf.clear()

    def snapshot(self):
        with self.lock:
            return bytes(self.buf)

    def write_all(self, data):
        view = memoryview(data)
        sent = 0
        deadline = time.time() + max(2.0, len(data) / BYTES_PER_SEC * 2 + 1.0)
        while sent < len(view) and time.time() < deadline:
            _, w, _ = select.select([], [self.fd], [], 0.1)
            if w:
                try:
                    n = os.write(self.fd, view[sent:])
                    sent += n
                except OSError:
                    pass
        return sent

    def drain(self, seconds):
        time.sleep(seconds)
        self.clear()

    def close(self):
        self.running = False
        self.thread.join(timeout=0.5)
        os.close(self.fd)


def parse_frames(data):
    """Return (frames, leftover) where frames = [(wave, rx_used, rx_drop, tx_drop)]."""
    frames = []
    text = data.decode("utf-8", "replace")
    lines = text.split("\n")
    leftover = lines.pop() if lines else ""
    for line in lines:
        line = line.strip("\r ")
        m = FRAME_RE.match(line)
        if m:
            frames.append(tuple(int(x) for x in m.groups()))
    return frames, leftover


def wait_frames(link, seconds, min_count=1):
    deadline = time.time() + seconds
    frames = []
    while time.time() < deadline:
        frames, _ = parse_frames(bytes(link.snapshot()))
        if len(frames) >= min_count:
            return frames
        time.sleep(0.05)
    return frames


# ---------------------------------------------------------------------------
# Test payload helpers
# ---------------------------------------------------------------------------
MAGIC = b"\xA5\x5A"
FRAME_LEN = 128


def make_framed_payload(nframes, first_seq=0):
    """Frames: [A5 5A | seq_hi | seq_lo | 124 payload bytes]."""
    out = bytearray()
    for i in range(nframes):
        seq = (first_seq + i) & 0xFFFF
        out += MAGIC + bytes((seq >> 8, seq & 0xFF))
        for j in range(FRAME_LEN - 4):
            out.append((seq * 7 + j * 31 + 0x5A) & 0xFF)
    return bytes(out)


def analyse_echo(sent, got):
    """Byte-exact + framed-sequence analysis of an echoed stream."""
    n = min(len(sent), len(got))
    wrong = sum(1 for i in range(n) if sent[i] != got[i])
    lost = max(0, len(sent) - len(got))
    extra = max(0, len(got) - len(sent))

    # Framed resynchronisation: count frames whose magic+seq+payload are intact.
    good_frames = 0
    bad_frames = 0
    pos = 0
    expected_seq = None
    while pos + FRAME_LEN <= len(got):
        idx = got.find(MAGIC, pos)
        if idx < 0:
            break
        if idx + FRAME_LEN > len(got):
            break
        seq = (got[idx + 2] << 8) | got[idx + 3]
        block = got[idx:idx + FRAME_LEN]
        want = make_framed_payload(1, seq)
        if block == want and (expected_seq is None or seq == expected_seq):
            good_frames += 1
            expected_seq = (seq + 1) & 0xFFFF
            pos = idx + FRAME_LEN
        else:
            bad_frames += 1
            pos = idx + 1
    return {
        "sent_bytes": len(sent),
        "got_bytes": len(got),
        "wrong_bytes_prefix": wrong,
        "lost_bytes": lost,
        "extra_bytes": extra,
        "good_frames": good_frames,
        "bad_frames": bad_frames,
    }


# ---------------------------------------------------------------------------
# The four tests
# ---------------------------------------------------------------------------
def test_water_level(link, ocd, result):
    name = "water_level_count"
    link.clear()
    base = wait_frames(link, 1.0)
    if not base:
        result[name] = {"pass": False, "reason": "no VOFA frame", "frames": []}
        return
    u0, d0 = base[-1][1], base[-1][2]
    detail = {"before": {"rx_used": u0, "rx_drop": d0}, "steps": []}
    expected = [64, 256]
    all_ok = True
    for chunk in expected:
        payload = bytes((i * 37 + 11) & 0xFF for i in range(chunk))
        link.clear()
        sent = link.write_all(payload)
        time.sleep(0.35)
        fr = wait_frames(link, 1.0)
        if not fr:
            all_ok = False
            detail["steps"].append({"sent": sent, "frames": [], "pass": False})
            continue
        u1, d1 = fr[-1][1], fr[-1][2]
        ok = (u1 - u0 == chunk) and (d1 == d0)
        detail["steps"].append({
            "sent": sent, "rx_used_before": u0, "rx_used_after": u1,
            "rx_used_delta": u1 - u0, "rx_drop_before": d0, "rx_drop_after": d1,
            "pass": ok,
        })
        all_ok = all_ok and ok
        u0, d0 = u1, d1
    detail["swd_stats"] = ocd.stats()
    result[name] = {"pass": all_ok and detail["swd_stats"]["rx_total"] > 0, "detail": detail}


def test_overflow(link, ocd, result):
    name = "overflow_boundary"
    link.clear()
    base = wait_frames(link, 1.0)
    if not base:
        result[name] = {"pass": False, "reason": "no VOFA frame"}
        return
    u0, d0 = base[-1][1], base[-1][2]
    payload = bytes((i * 13 + 5) & 0xFF for i in range(1500))
    link.clear()
    sent = link.write_all(payload)
    time.sleep(0.5)
    fr = wait_frames(link, 1.0)
    if not fr:
        result[name] = {"pass": False, "reason": "no VOFA frame after overflow", "sent": sent}
        return
    u1, d1 = fr[-1][1], fr[-1][2]
    expected_drop = max(0, sent - (RX_RING_CAP - u0))
    link.clear()
    alive_frames = wait_frames(link, 0.6, min_count=2)
    alive = len(alive_frames) >= 2 and alive_frames[-1][0] != alive_frames[0][0]
    ok = (u1 == RX_RING_CAP) and (d1 - d0 == expected_drop) and alive
    result[name] = {
        "pass": ok,
        "detail": {
            "sent": sent, "rx_used_before": u0, "rx_used_after": u1,
            "rx_drop_before": d0, "rx_drop_after": d1,
            "rx_drop_expected_delta": expected_drop,
            "rx_drop_actual_delta": d1 - d0,
            "firmware_alive": alive,
            "swd_stats": ocd.stats(),
        },
    }


def test_echo(link, ocd, result):
    name = "echo_wrap_integrity"
    mode = ocd.set_mode(echo=True)
    detail = {"mode": mode}
    # Discard any leftover bytes (including RX-ring residue from earlier tests).
    link.drain(0.6)

    payload = make_framed_payload(40)  # 40 * 128 = 5120 bytes = 5 wraps of 1024
    stats_before = ocd.stats()
    t0 = time.time()
    link.clear()
    sent = link.write_all(payload)
    # Echo traffic lasts roughly sent/BYTES_PER_SEC; add generous tail.
    tail = max(0.6, sent / BYTES_PER_SEC * 1.5)
    time.sleep(tail)
    got = link.snapshot()
    elapsed = time.time() - t0
    analysis = analyse_echo(payload[:sent], got)
    analysis["elapsed_s"] = round(elapsed, 3)
    analysis["throughput_Bps"] = round(sent / elapsed, 1) if elapsed > 0 else 0
    detail["stats_before"] = stats_before
    detail["analysis"] = analysis

    # Switch back to VOFA to read cumulative drop counters (not cleared).
    mode2 = ocd.set_mode(echo=False)
    time.sleep(0.3)
    detail["mode_restored"] = mode2
    stats_after = ocd.stats()
    detail["stats_after"] = stats_after
    detail["drops_during_echo"] = {
        "rx_drop": stats_after["rx_dropped"] - stats_before["rx_dropped"],
        "tx_drop": stats_after["tx_dropped"] - stats_before["tx_dropped"],
    }
    ok = (
        analysis["sent_bytes"] >= 4096
        and analysis["wrong_bytes_prefix"] == 0
        and analysis["lost_bytes"] == 0
        and analysis["good_frames"] >= 40
        and detail["drops_during_echo"]["rx_drop"] == 0
    )
    detail["pass"] = ok
    result[name] = {"pass": ok, "detail": detail}


def test_burst(link, ocd, result):
    name = "burst_stress"
    ocd.set_mode(echo=True)
    profiles = [
        (64, 0.010), (128, 0.010), (256, 0.005),
        (512, 0.002), (1024, 0.001), (2048, 0.0005),
    ]
    rows = []
    for size, gap in profiles:
        link.drain(0.25)
        # 8 bursts per profile
        payload = bytearray()
        frames_per_burst = max(1, size // FRAME_LEN)
        for k in range(8):
            payload += make_framed_payload(frames_per_burst, k * frames_per_burst)
        payload = bytes(payload)
        before = ocd.stats()
        t0 = time.time()
        link.clear()
        sent = link.write_all(payload)
        time.sleep(max(0.5, sent / BYTES_PER_SEC * 1.5))
        got = link.snapshot()
        elapsed = time.time() - t0
        a = analyse_echo(payload[:sent], got)
        after = ocd.stats()
        row = {
            "burst_size": size, "gap_s": gap, "bursts": 8,
            "sent_bytes": sent, "analysis": a,
            "rx_drop_delta": after["rx_dropped"] - before["rx_dropped"],
            "tx_drop_delta": after["tx_dropped"] - before["tx_dropped"],
            "nominal_burst_Bps": round(size / gap, 0) if gap > 0 else None,
            "measured_Bps": round(sent / elapsed, 1) if elapsed > 0 else 0,
        }
        row["pass"] = (
            a["wrong_bytes_prefix"] == 0 and a["lost_bytes"] == 0
            and row["rx_drop_delta"] == 0 and row["tx_drop_delta"] == 0
        )
        rows.append(row)
    ocd.set_mode(echo=False)
    time.sleep(0.2)
    critical = None
    for row in rows:
        if row["pass"]:
            critical = row
    result[name] = {
        "pass": any(r["pass"] for r in rows),
        "detail": {
            "rows": rows,
            "critical_point_no_drop": (
                {"burst_size": critical["burst_size"], "gap_s": critical["gap_s"],
                 "nominal_burst_Bps": critical["nominal_burst_Bps"]} if critical else None
            ),
        },
    }


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyUSB0")
    ap.add_argument("--ocd-port", type=int, default=4444)
    ap.add_argument("--out", default="docs/hw_verify/R2_ring_verify/raw_results.json")
    args = ap.parse_args()

    result = {
        "meta": {
            "started_at": datetime.now(timezone.utc).isoformat(),
            "port": args.port,
            "baud": BAUD,
            "firmware": "build/Debug/STM32-USARTLab.elf (unmodified)",
            "mode_switch": "OpenOCD SWD byte writes to echo_enabled / g_vofa_plot_enabled",
        },
        "tests": {},
    }

    link = SerialLink(args.port)
    ocd = Ocd(args.ocd_port)
    try:
        ocd.reset_target()
        ocd.set_mode(echo=False)
        link.drain(0.3)

        # Link sanity check: does the PC->MCU direction deliver any byte at all?
        probe = bytes((i * 7 + 3) & 0xFF for i in range(200))
        st0 = ocd.stats()
        link.clear()
        link.write_all(probe)
        time.sleep(0.5)
        st1 = ocd.stats()
        result["meta"]["link_probe"] = {
            "sent": len(probe),
            "rx_total_before": st0["rx_total"],
            "rx_total_after": st1["rx_total"],
            "rx_total_delta": st1["rx_total"] - st0["rx_total"],
            "rx_fe_delta": st1["rx_fe"] - st0["rx_fe"],
            "rx_idle_delta": st1["rx_idle"] - st0["rx_idle"],
            "pc_to_pa10_alive": (st1["rx_total"] - st0["rx_total"]) > 0,
        }

        test_water_level(link, ocd, result["tests"])
        test_overflow(link, ocd, result["tests"])
        test_echo(link, ocd, result["tests"])
        test_burst(link, ocd, result["tests"])
    finally:
        ocd.set_mode(echo=False)
        link.close()
        ocd.close()

    result["meta"]["finished_at"] = datetime.now(timezone.utc).isoformat()
    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    with open(args.out, "w", encoding="utf-8") as f:
        json.dump(result, f, indent=2, ensure_ascii=False)

    print("=== R2 ring-buffer verification ===")
    print("link probe:", result["meta"]["link_probe"])
    for name, t in result["tests"].items():
        print("%-24s %s" % (name, "PASS" if t.get("pass") else "FAIL"))
    print("raw data:", args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
