#!/usr/bin/env python3
"""R3 USART1 ring-queue limit stress / recovery / applicability boundary (PC side).

Scope (does not modify firmware):
  1) error recovery: RX overflow -> menu Flush RX -> echo 2048 B byte-exact;
     wrong-baud FE/NE injection + ORE injection via SWD CR3.DMAR gating, then
     recovery probe and 2048 B echo check;
  2) baud ladder 115200/230400/460800/921600 via SWD USART1->BRR writes:
     pure echo full-rate throughput, VOFA+PC burst backpressure, error counters,
     byte-exact echo verification;
  3) critical packet lengths 1/17/511/1023/1024/1025 mixed >=10 KB at highest
     error-free baud, with real line-idle gaps (tcdrain + 2 ms);
  4) 90 s continuous full-duplex soak at highest stable baud, SWD snapshot
     every 10 s to docs/hw_verify/R3_limit_stress/soak_snapshots.jsonl.

Mode switching / Flush RX / Clr Stats use the real OLED menu handlers reached by
injecting the same RAM variables the EC11/button driver writes (no CPU halt),
verified against the current ELF.  Measurements come from /dev/ttyUSB0 and are
cross-checked by SWD reads of hMyUart.Stats.

Prerequisite: OpenOCD telnet on 127.0.0.1:4444, /dev/ttyUSB0 wired to PA9/PA10.
Python 3 stdlib only.  Restores 115200 firmware baseline at the end.
"""

import argparse
import hashlib
import json
import os
import re
import select
import socket
import subprocess
import sys
import termios
import threading
import time
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ELF = ROOT / "build" / "Debug" / "STM32-USARTLab.elf"
OUT_DEFAULT = ROOT / "docs" / "hw_verify" / "R3_limit_stress"

# USART1 registers (APB2, USART1 base 0x40013800)
USART1_SR = 0x40013800
USART1_DR = 0x40013804
USART1_BRR = 0x40013808
USART1_CR1 = 0x4001380C
USART1_CR3 = 0x40013814
CR1_UE = 0x2000
CR3_DMAR = 0x0040

# Verified layout of MyUart_Handle_t (see BSP/Inc/My_Usart.h, ELF size 0x6a0)
STATS_OFF = 1616 + 12 + 12       # RxRing @1616, TxRing @1628, Stats @1640
RX_RING_OFF = 1616
TX_RING_OFF = 1628
STATS_WORDS = 14

FRAME_LEN = 256
FRAME_MAGIC = b"\xC1\xC2"
# All frame bytes are >= 0xC0 so they can never look like ASCII VOFA digits,
# comma, or newline; this makes stripping VOFA lines in mixed-mode captures exact.
SAFE_RE = re.compile(rb"\d+,\d+,\d+,\d+\n")
BOOT_RE = re.compile(rb"boot: \d+,\d+,\d+,\d+\n")

# (baud, BRR) with USARTDIV16 / APB2=72 MHz, OVER8=0 -> baud = 72e6 / BRR
BAUD_TABLE = [(115200, 0x271), (230400, 0x138), (460800, 0x9C), (921600, 0x4E)]
BRR_BY_BAUD = dict(BAUD_TABLE)
BAUD_BY_BRR = {v: k for k, v in BAUD_TABLE}
DEFAULT_BAUD = 115200

STAT_KEYS = [
    "rx_total", "rx_dropped", "tx_total", "tx_dropped", "tx_sent",
    "rx_ore", "rx_fe", "rx_ne", "rx_pe", "rx_idle_events",
    "rx_dma_wrap", "rx_dma_err",
]


# ---------------------------------------------------------------------------
# Logging helpers
# ---------------------------------------------------------------------------
class RunLog:
    def __init__(self, path):
        self.path = Path(path)
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.write_text("", encoding="utf-8")
        self.lock = threading.Lock()

    def __call__(self, msg):
        line = "[%s] %s" % (datetime.now().strftime("%H:%M:%S"), msg)
        print(line, flush=True)
        with self.lock:
            with open(self.path, "a", encoding="utf-8") as f:
                f.write(line + "\n")


def atomic_json(path, obj):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(obj, f, indent=2, ensure_ascii=False)
    os.replace(tmp, path)


# ---------------------------------------------------------------------------
# Symbol resolution from the current ELF (never rely on stale AGENTS.md RAM)
# ---------------------------------------------------------------------------
def resolve_symbols(elf):
    out = subprocess.run(
        ["arm-none-eabi-nm", "-n", "--print-size", str(elf)],
        capture_output=True, text=True, check=True,
    ).stdout
    table = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 4:
            continue
        try:
            address = int(parts[0], 16)
        except ValueError:
            continue
        table[parts[3]] = address
    required = [
        "hMyUart", "g_usart_test", "g_vofa_plot_enabled", "hmenu",
        "s_menu_main", "s_menu_ring", "s_total_count", "s_single_click",
        "s_long_press", "g_sys_reset_cause", "g_sys_clock_degraded",
    ]
    missing = [n for n in required if n not in table]
    if missing:
        raise RuntimeError("missing ELF symbols: %s" % missing)
    return {n: table[n] for n in required}


# ---------------------------------------------------------------------------
# OpenOCD telnet client (no CPU halt; AHB word/byte reads/writes)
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

    def cmd(self, command, settle=0.04):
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

    def write_word(self, addr, value):
        self.cmd("mww 0x%08X 0x%08X" % (addr, value & 0xFFFFFFFF))

    def read_words(self, addr, count):
        out = self.cmd("mdw 0x%08X %d" % (addr, count))
        words = []
        for line in out.splitlines():
            m = re.match(r"^\s*0x[0-9a-fA-F]+:\s*(.*)$", line)
            if not m:
                continue
            for tok in m.group(1).split():
                if re.fullmatch(r"[0-9a-fA-F]{8}", tok):
                    words.append(int(tok, 16))
        if len(words) < count:
            raise RuntimeError("mdw 0x%08X %d returned %d words: %r"
                               % (addr, count, len(words), out))
        return words[:count]

    def read_word(self, addr):
        return self.read_words(addr, 1)[0]

    def reset_target(self):
        self.cmd("reset run", settle=0.25)
        time.sleep(0.9)

    def close(self):
        self.sock.close()


class Board:
    def __init__(self, ocd, sym):
        self.o = ocd
        self.sym = sym
        self.hmyuart = sym["hMyUart"]
        self.stats_addr = self.hmyuart + STATS_OFF
        self.echo_addr = sym["g_usart_test"]
        self.vofa_addr = sym["g_vofa_plot_enabled"]
        self.hmenu = sym["hmenu"]
        self.menu_main = sym["s_menu_main"]
        self.menu_ring = sym["s_menu_ring"]
        self.total_addr = sym["s_total_count"]
        self.click_addr = sym["s_single_click"]
        self.long_addr = sym["s_long_press"]
        self.reset_cause_addr = sym["g_sys_reset_cause"]
        self.clock_degraded_addr = sym["g_sys_clock_degraded"]

    # ---- stats / ring ----
    def stats(self):
        w = self.o.read_words(self.stats_addr, STATS_WORDS)
        return {
            "rx_total": w[0], "rx_dropped": w[1],
            "tx_total": w[2], "tx_dropped": w[3], "tx_sent": w[4],
            "rx_ore": w[5], "rx_fe": w[6], "rx_ne": w[7], "rx_pe": w[8],
            "rx_idle_events": w[9], "rx_dma_wrap": w[10], "rx_dma_err": w[11],
            "rx_peak": w[12] & 0xFFFF, "tx_peak": (w[12] >> 16) & 0xFFFF,
            "last_rx_byte": w[13] & 0xFF,
        }

    def reset_cause(self):
        return self.o.read_word(self.reset_cause_addr) & 0xFF

    def clock_degraded(self):
        return self.o.read_word(self.clock_degraded_addr) & 0xFF

    def ring_ht(self, which):
        base = self.hmyuart + (RX_RING_OFF if which == "rx" else TX_RING_OFF)
        w = self.o.read_word(base + 8)
        head = w & 0xFFFF
        tail = (w >> 16) & 0xFFFF
        return {"head": head, "tail": tail, "used": (tail - head) & 0xFFFF}

    # ---- mode switch via the same RAM bytes the menu callbacks write ----
    def set_mode(self, echo, vofa):
        self.o.write_byte(self.echo_addr, 1 if echo else 0)
        self.o.write_byte(self.vofa_addr, 1 if vofa else 0)
        time.sleep(0.05)
        e = self.o.read_byte(self.echo_addr)
        v = self.o.read_byte(self.vofa_addr)
        if e != (1 if echo else 0) or v != (1 if vofa else 0):
            raise RuntimeError("mode write mismatch echo=%r vofa=%r" % (e, v))
        return {"echo_enabled": e, "vofa_enabled": v}

    # ---- real menu path: inject EC11 accumulator / click flags ----
    def focus(self):
        h = self.o.read_word(self.hmenu)
        if h == 0:
            return {"menu": 0, "item_index": -1}
        idx = self.o.read_word(h + 0x0E) & 0xFFFF
        if idx >= 0x8000:
            idx -= 0x10000
        return {"menu": h, "item_index": idx}

    def wheel(self, steps):
        if steps == 0:
            return
        cur = self.o.read_word(self.total_addr)
        if cur >= 0x80000000:
            cur -= 0x100000000
        self.o.write_word(self.total_addr, (cur - steps * 4) & 0xFFFFFFFF)
        time.sleep(0.15)

    def click(self):
        self.o.write_byte(self.click_addr, 1)
        time.sleep(0.30)

    def back(self):
        self.o.write_byte(self.long_addr, 1)
        time.sleep(0.30)

    def enter_ring(self):
        f = self.focus()
        if f["menu"] == self.menu_ring:
            return
        if f["menu"] != self.menu_main:
            self.back()
            f = self.focus()
        if f["menu"] != self.menu_main:
            raise RuntimeError("cannot reach main menu: %r" % f)
        self.wheel(1 - f["item_index"])   # main item 1 = Ring Monitor
        self.click()
        time.sleep(0.15)
        f = self.focus()
        if f["menu"] != self.menu_ring:
            raise RuntimeError("cannot enter Ring Monitor: %r" % f)

    def menu_action(self, index):
        """Ring page item index: 1 Echo,2 Vofa,3 SelfTest,4 Clr Stats,5 Flush RX."""
        self.enter_ring()
        f = self.focus()
        self.wheel(index - f["item_index"])
        f2 = self.focus()
        if f2["menu"] != self.menu_ring or f2["item_index"] != index:
            raise RuntimeError("cannot select Ring item %d: %r" % (index, f2))
        self.click()
        time.sleep(0.15)
        self.back()
        f3 = self.focus()
        if f3["menu"] != self.menu_main:
            raise RuntimeError("back to main failed: %r" % f3)

    def flush_rx(self):
        self.menu_action(5)

    def clear_stats(self):
        self.menu_action(4)

    # ---- baud control ----
    def set_baud_mcu(self, brr):
        cr1 = self.o.read_word(USART1_CR1)
        self.o.write_word(USART1_CR1, cr1 & ~CR1_UE)
        time.sleep(0.01)
        self.o.write_word(USART1_BRR, brr)
        # clear stale SR/DR flags while transmitter/receiver is disabled
        self.o.read_word(USART1_SR)
        self.o.read_word(USART1_DR)
        self.o.write_word(USART1_CR1, cr1 | CR1_UE)
        time.sleep(0.02)
        return self.o.read_word(USART1_BRR)


# ---------------------------------------------------------------------------
# Serial port + background reader
# ---------------------------------------------------------------------------
class SerialLink:
    def __init__(self, path, baud=DEFAULT_BAUD):
        self.path = path
        self.baud = baud
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        self._apply_baud(baud)
        self.buf = bytearray()
        self.lock = threading.Lock()
        self.rx_count = 0
        self.first_rx_at = None
        self.last_rx_at = None
        self.running = True
        self.thread = threading.Thread(target=self._reader, daemon=True)
        self.thread.start()

    def _apply_baud(self, baud):
        const = getattr(termios, "B%d" % baud, None)
        if const is None:
            raise RuntimeError("termios has no B%d" % baud)
        t = termios.tcgetattr(self.fd)
        t[0] = 0
        t[1] = 0
        t[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        t[3] = 0
        t[4] = const
        t[5] = const
        t[6][termios.VMIN] = 0
        t[6][termios.VTIME] = 0
        termios.tcsetattr(self.fd, termios.TCSANOW, t)
        self.baud = baud

    def set_baud(self, baud):
        try:
            termios.tcdrain(self.fd)
        except OSError:
            pass
        termios.tcflush(self.fd, termios.TCIOFLUSH)
        self._apply_baud(baud)
        termios.tcflush(self.fd, termios.TCIOFLUSH)
        time.sleep(0.05)

    def tcdrain(self):
        try:
            termios.tcdrain(self.fd)
        except OSError:
            pass

    def _reader(self):
        while self.running:
            try:
                r, _, _ = select.select([self.fd], [], [], 0.005)
            except (OSError, ValueError):
                break
            if not r:
                continue
            try:
                data = os.read(self.fd, 65536)
            except BlockingIOError:
                continue
            except OSError:
                continue
            if data:
                now = time.perf_counter()
                with self.lock:
                    self.buf.extend(data)
                    self.rx_count += len(data)
                    if self.first_rx_at is None:
                        self.first_rx_at = now
                    self.last_rx_at = now

    def clear(self):
        with self.lock:
            self.buf.clear()
            self.rx_count = 0
            self.first_rx_at = None
            self.last_rx_at = None

    def snapshot(self):
        with self.lock:
            return bytes(self.buf)

    def received_len(self):
        with self.lock:
            return self.rx_count

    def write_all(self, data, timeout=None):
        view = memoryview(data)
        sent = 0
        if timeout is None:
            timeout = max(2.0, len(data) / (self.baud / 10.0) * 3.0 + 1.0)
        deadline = time.perf_counter() + timeout
        while sent < len(view) and time.perf_counter() < deadline:
            _, w, _ = select.select([], [self.fd], [], 0.1)
            if not w:
                continue
            try:
                n = os.write(self.fd, view[sent:])
                if n > 0:
                    sent += n
            except BlockingIOError:
                continue
            except OSError:
                time.sleep(0.001)
        return sent

    def wait_received(self, nbytes, timeout):
        deadline = time.perf_counter() + timeout
        while time.perf_counter() < deadline:
            if self.received_len() >= nbytes:
                return True
            time.sleep(0.0005)
        return self.received_len() >= nbytes

    def close(self):
        self.running = False
        self.thread.join(timeout=0.5)
        try:
            os.close(self.fd)
        except OSError:
            pass


# ---------------------------------------------------------------------------
# Deterministic safe payloads (all bytes 0xC0..0xFF)
# ---------------------------------------------------------------------------
def safe_payload(n, seed=0):
    return bytes(0xC0 + ((seed + i * 37 + 11) & 0x3F) for i in range(n))


def make_frame(seq):
    seq &= 0x3FFFF
    header = FRAME_MAGIC + bytes((
        0xC0 | (seq & 0x3F),
        0xC0 | ((seq >> 6) & 0x3F),
        0xC0 | ((seq >> 12) & 0x3F),
    ))
    body = safe_payload(FRAME_LEN - len(header), seed=seq * 101 + 7)
    return header + body


def make_frames_payload(nframes, first_seq=0):
    out = bytearray()
    for k in range(nframes):
        out += make_frame(first_seq + k)
    return bytes(out)


def decode_frame_seq(block):
    if len(block) < 5 or block[:2] != FRAME_MAGIC:
        return None
    b = block[2:5]
    if any((x & 0xC0) != 0xC0 for x in b):
        return None
    return ((b[0] - 0xC0) | ((b[1] - 0xC0) << 6) | ((b[2] - 0xC0) << 12)) & 0x3FFFF


def strip_vofa(data):
    return BOOT_RE.sub(b"", SAFE_RE.sub(b"", data))


def count_vofa_lines(data):
    return len(SAFE_RE.findall(data))


def digest(data):
    return hashlib.sha256(data).hexdigest()


def analyse_exact(sent, got):
    exact = sent == got
    n = min(len(sent), len(got))
    wrong = 0
    if not exact:
        for i in range(n):
            if sent[i] != got[i]:
                wrong += 1
    return {
        "exact": exact,
        "sent_bytes": len(sent),
        "got_bytes": len(got),
        "wrong_bytes_prefix": wrong,
        "lost_bytes": max(0, len(sent) - len(got)),
        "extra_bytes": max(0, len(got) - len(sent)),
        "sha256_sent": digest(sent),
        "sha256_got": digest(got),
    }


def analyse_frames(sent, got):
    """Frame integrity count; cheap when the stream is byte-exact."""
    res = analyse_exact(sent, got)
    if res["exact"]:
        res["good_frames"] = len(sent) // FRAME_LEN
        res["bad_frames"] = 0
        res["tail_bytes"] = len(sent) % FRAME_LEN
        return res
    good = 0
    bad = 0
    pos = 0
    while True:
        idx = got.find(FRAME_MAGIC, pos)
        if idx < 0 or idx + FRAME_LEN > len(got):
            break
        block = got[idx:idx + FRAME_LEN]
        seq = decode_frame_seq(block)
        if seq is not None and block == make_frame(seq):
            good += 1
            pos = idx + FRAME_LEN
        else:
            bad += 1
            pos = idx + 1
    res["good_frames"] = good
    res["bad_frames"] = bad
    res["tail_bytes"] = len(got) % FRAME_LEN
    return res


def stat_delta(before, after):
    return {k: after[k] - before[k] for k in STAT_KEYS}


def error_delta(d):
    return {k: d[k] for k in ("rx_fe", "rx_ne", "rx_ore", "rx_pe", "rx_dropped",
                             "tx_dropped", "rx_dma_err")}


# ---------------------------------------------------------------------------
# Common test primitives
# ---------------------------------------------------------------------------
def echo_exchange(link, payload, baud, timeout_extra=2.0):
    link.clear()
    t0 = time.perf_counter()
    sent = link.write_all(payload)
    need = sent
    timeout = max(timeout_extra, len(payload) / (baud / 10.0) * 3.0 + 1.0)
    link.wait_received(need, timeout)
    time.sleep(0.02)
    got = link.snapshot()
    t_end = time.perf_counter()
    last = link.last_rx_at if link.last_rx_at is not None else t_end
    elapsed = max(0.0, last - t0)
    return {
        "sent_requested": len(payload),
        "sent_bytes": sent,
        "received_bytes": len(got),
        "t_start": t0,
        "t_end_wall": t_end,
        "t_last_rx": last,
        "elapsed_s": elapsed,
        "got": got,
    }


def wait_stripped_len(link, target, timeout):
    deadline = time.perf_counter() + timeout
    last = b""
    while time.perf_counter() < deadline:
        raw = link.snapshot()
        last = strip_vofa(raw)
        if len(last) >= target:
            return True
        time.sleep(0.01)
    return False


def change_baud(link, board, baud):
    board.set_mode(False, False)
    time.sleep(0.03)
    link.tcdrain()
    rb = board.set_baud_mcu(BRR_BY_BAUD[baud])
    link.set_baud(baud)
    time.sleep(0.08)
    board.flush_rx()          # discard any baud-switch glitch bytes via real menu action
    link.clear()
    return {
        "baud": baud,
        "brr_written": BRR_BY_BAUD[baud],
        "brr_readback": rb,
        "pc_baud_actual": getattr(termios, "B%d" % baud),
        "mcu_baud_actual": round(72_000_000.0 / rb, 1) if rb else None,
    }


# ---------------------------------------------------------------------------
# Test 1: abnormal recovery
# ---------------------------------------------------------------------------
def test_recovery(link, board, log):
    out = {"name": "error_recovery"}

    # Make sure we are at the 115200 baseline with no output side effects
    board.set_mode(False, False)
    link.set_baud(DEFAULT_BAUD)
    board.set_baud_mcu(BRR_BY_BAUD[DEFAULT_BAUD])
    board.flush_rx()
    board.clear_stats()

    # --- 1a: RX ring overflow then menu Flush RX then Echo 2048 B ---
    log("recovery 1a: overflow -> Flush RX -> Echo 2048 B")
    board.set_mode(False, True)       # VOFA mode, echo off: RX ring has no consumer
    link.clear()
    overflow_payload = make_frames_payload(8)   # 2048 B
    st0 = board.stats()
    t0 = time.perf_counter()
    sent_overflow = link.write_all(overflow_payload)
    link.tcdrain()
    time.sleep(0.15)
    st1 = board.stats()
    ring1 = board.ring_ht("rx")
    link.clear()
    board.flush_rx()
    time.sleep(0.05)
    ring2 = board.ring_ht("rx")
    st2 = board.stats()

    board.set_mode(True, False)       # Echo on, VOFA off (menu-valid combination)
    time.sleep(0.05)
    link.clear()
    st3 = board.stats()
    ex = echo_exchange(link, make_frames_payload(8), DEFAULT_BAUD)
    link.tcdrain()
    time.sleep(0.1)
    st4 = board.stats()
    frame_res = analyse_frames(make_frames_payload(8)[:ex["sent_bytes"]], ex["got"])
    out["overflow_recovery"] = {
        "overflow_send_requested": len(overflow_payload),
        "overflow_sent": sent_overflow,
        "rx_ring_before": ring1,
        "stats_after_overflow": st1,
        "rx_total_delta": st1["rx_total"] - st0["rx_total"],
        "rx_dropped_delta": st1["rx_dropped"] - st0["rx_dropped"],
        "rx_used_after_overflow": ring1["used"],
        "flush_rx_menu_action": "s_menu_ring item 5 (Flush RX)",
        "rx_ring_after_flush": ring2,
        "stats_after_flush": st2,
        "mode_for_recovery": board.set_mode(True, False),
        "recovery_send_2048": ex["sent_bytes"],
        "recovery_received": ex["received_bytes"],
        "recovery_analysis": frame_res,
        "recovery_stats_before": st3,
        "recovery_stats_after": st4,
        "recovery_stat_delta": stat_delta(st3, st4),
        "recovery_elapsed_s": ex["elapsed_s"],
    }
    ov = out["overflow_recovery"]
    ov["pass"] = bool(
        ov["rx_dropped_delta"] > 0
        and ov["rx_used_after_overflow"] == 1024
        and ov["rx_ring_after_flush"]["used"] == 0
        and frame_res["sent_bytes"] == 2048
        and frame_res["got_bytes"] == 2048
        and frame_res["exact"]
        and frame_res["good_frames"] == 8
        and error_delta(ov["recovery_stat_delta"])["rx_dropped"] == 0
        and error_delta(ov["recovery_stat_delta"])["tx_dropped"] == 0
        and all(ov["recovery_stat_delta"][k] == 0
                for k in ("rx_fe", "rx_ore", "rx_pe", "rx_dma_err"))
    )

    # --- 1b: wrong PC baud 9600 -> FE/NE then restore 115200 ---
    log("recovery 1b: wrong PC baud 9600 garbage -> restore 115200 probe")
    board.set_mode(False, False)
    board.flush_rx()
    board.clear_stats()
    link.clear()
    st0 = board.stats()
    link.set_baud(9600)
    garbage = b"\x00" * 64 + b"\xAA" * 64
    garbage_sent = link.write_all(garbage)
    link.tcdrain()
    time.sleep(0.25)
    st1 = board.stats()
    sr1 = board.o.read_word(USART1_SR)
    link.set_baud(DEFAULT_BAUD)
    time.sleep(0.05)
    link.clear()
    probe = safe_payload(200, seed=5)
    st2 = board.stats()
    probe_sent = link.write_all(probe)
    link.tcdrain()
    time.sleep(0.15)
    st3 = board.stats()
    probe1 = {
        "wrong_pc_baud": 9600,
        "mcu_baud_kept": 115200,
        "garbage_sent": garbage_sent,
        "stats_before": st0,
        "stats_after_garbage": st1,
        "stat_delta_garbage": stat_delta(st0, st1),
        "usart_sr_after_garbage": sr1,
        "restore_pc_baud": DEFAULT_BAUD,
        "probe_sent": probe_sent,
        "probe_stats_before": st2,
        "probe_stats_after": st3,
        "probe_stat_delta": stat_delta(st2, st3),
        "usart_sr_after_probe": board.o.read_word(USART1_SR),
    }
    # Flush garbage bytes out of the RX ring, then verify clean echo recovery.
    board.flush_rx()
    board.set_mode(True, False)
    board.clear_stats()
    link.clear()
    st4 = board.stats()
    ex = echo_exchange(link, make_frames_payload(8), DEFAULT_BAUD)
    link.tcdrain()
    time.sleep(0.05)
    st5 = board.stats()
    fres = analyse_frames(make_frames_payload(8)[:ex["sent_bytes"]], ex["got"])
    probe1.update({
        "mode_for_recovery": board.set_mode(True, False),
        "recovery_after_flush_send_2048": ex["sent_bytes"],
        "recovery_after_flush_received": ex["received_bytes"],
        "recovery_after_flush_analysis": fres,
        "recovery_stats_before": st4,
        "recovery_stats_after": st5,
        "recovery_stat_delta": stat_delta(st4, st5),
    })
    dg = probe1["stat_delta_garbage"]
    dp = probe1["probe_stat_delta"]
    dr = probe1["recovery_stat_delta"]
    probe1["pass"] = bool(
        garbage_sent == 128
        and (dg["rx_fe"] > 0 or dg["rx_ne"] > 0 or dg["rx_ore"] > 0 or dg["rx_pe"] > 0)
        and probe_sent == 200
        and dp["rx_total"] == 200
        and dp["rx_fe"] == 0 and dp["rx_ore"] == 0 and dp["rx_pe"] == 0
        and fres["exact"] and fres["sent_bytes"] == 2048 and fres["got_bytes"] == 2048
        and fres["good_frames"] == 8
        and dr["rx_dropped"] == 0 and dr["tx_dropped"] == 0
        and all(dr[k] == 0 for k in ("rx_fe", "rx_ore", "rx_pe", "rx_dma_err"))
    )
    out["wrong_baud_fe_ne"] = probe1

    # --- 1c: ORE injection via SWD CR3.DMAR gating (hardware ORE, not mocked) ---
    log("recovery 1c: ORE injection via CR3.DMAR gating -> restore -> probe/echo")
    board.set_mode(False, False)
    board.flush_rx()
    board.clear_stats()
    link.clear()
    cr3_before = board.o.read_word(USART1_CR3)
    st0 = board.stats()
    board.o.write_word(USART1_CR3, cr3_before & ~CR3_DMAR)
    time.sleep(0.02)
    ore_payload = b"\x55" * 64
    ore_sent = link.write_all(ore_payload)
    link.tcdrain()
    time.sleep(0.25)
    st1 = board.stats()
    sr_after_ore = board.o.read_word(USART1_SR)
    board.o.write_word(USART1_CR3, cr3_before)
    time.sleep(0.05)
    cr3_restored = board.o.read_word(USART1_CR3)

    link.clear()
    probe = safe_payload(200, seed=9)
    st2 = board.stats()
    probe_sent = link.write_all(probe)
    link.tcdrain()
    time.sleep(0.15)
    st3 = board.stats()
    board.flush_rx()
    board.set_mode(True, False)
    board.clear_stats()
    link.clear()
    st4 = board.stats()
    ex = echo_exchange(link, make_frames_payload(8), DEFAULT_BAUD)
    link.tcdrain()
    time.sleep(0.05)
    st5 = board.stats()
    fres = analyse_frames(make_frames_payload(8)[:ex["sent_bytes"]], ex["got"])
    ore = {
        "injection_method": "SWD clear USART1_CR3.DMAR (bit6) for 64 B, then restore; no firmware change",
        "cr3_before": cr3_before,
        "cr3_dmar_cleared_value": cr3_before & ~CR3_DMAR,
        "cr3_restored_readback": cr3_restored,
        "payload_sent": ore_sent,
        "stats_before": st0,
        "stats_after_ore": st1,
        "stat_delta_ore": stat_delta(st0, st1),
        "usart_sr_after_ore": sr_after_ore,
        "probe_sent": probe_sent,
        "probe_stats_before": st2,
        "probe_stats_after": st3,
        "probe_stat_delta": stat_delta(st2, st3),
        "mode_for_recovery": board.set_mode(True, False),
        "recovery_send_2048": ex["sent_bytes"],
        "recovery_received": ex["received_bytes"],
        "recovery_analysis": fres,
        "recovery_stats_before": st4,
        "recovery_stats_after": st5,
        "recovery_stat_delta": stat_delta(st4, st5),
    }
    d_o = ore["stat_delta_ore"]
    d_p = ore["probe_stat_delta"]
    d_r = ore["recovery_stat_delta"]
    ore["pass"] = bool(
        ore_sent == 64
        and d_o["rx_ore"] > 0
        and ore["cr3_restored_readback"] == cr3_before
        and probe_sent == 200 and d_p["rx_total"] == 200
        and d_p["rx_fe"] == 0 and d_p["rx_ore"] == 0 and d_p["rx_pe"] == 0
        and fres["exact"] and fres["sent_bytes"] == 2048 and fres["got_bytes"] == 2048
        and d_r["rx_dropped"] == 0 and d_r["tx_dropped"] == 0
        and all(d_r[k] == 0 for k in ("rx_fe", "rx_ore", "rx_pe", "rx_dma_err"))
    )
    out["ore_injection"] = ore

    # reset baseline after recovery tests
    board.set_mode(False, True)
    out["pass"] = bool(out["overflow_recovery"]["pass"]
                       and out["wrong_baud_fe_ne"]["pass"]
                       and out["ore_injection"]["pass"])
    return out


# ---------------------------------------------------------------------------
# Test 2: baud ladder + pure echo + VOFA/PC burst backpressure
# ---------------------------------------------------------------------------
def profile_pure_echo(link, board, baud, log):
    mode = board.set_mode(True, False)
    board.flush_rx()
    board.clear_stats()
    link.clear()
    time.sleep(0.05)
    wire = baud / 10.0
    nframes = max(1, int(round(wire / FRAME_LEN)))  # ~1 s of bytes
    payload = make_frames_payload(nframes)
    st0 = board.stats()
    link.clear()
    t0 = time.perf_counter()
    sent = link.write_all(payload)
    timeout = max(3.0, len(payload) / wire * 3.0 + 2.0)
    link.wait_received(sent, timeout)
    time.sleep(0.03)
    got = link.snapshot()
    t_end = time.perf_counter()
    last = link.last_rx_at if link.last_rx_at is not None else t_end
    elapsed = max(0.0, last - t0)
    st1 = board.stats()
    link.tcdrain()
    fres = analyse_frames(payload[:sent], got)
    res = {
        "baud": baud,
        "mode": mode,
        "nominal_wire_Bps": wire,
        "payload_frames": nframes,
        "send_requested": len(payload),
        "sent_bytes": sent,
        "received_bytes": len(got),
        "elapsed_s": elapsed,
        "throughput_Bps": round(len(got) / elapsed, 1) if elapsed > 0 else 0.0,
        "efficiency_pct": round(len(got) / elapsed / wire * 100.0, 2) if elapsed > 0 else 0.0,
        "analysis": fres,
        "stats_before": st0,
        "stats_after": st1,
        "stat_delta": stat_delta(st0, st1),
        "rx_ring_after": board.ring_ht("rx"),
        "tx_ring_after": board.ring_ht("tx"),
        "rx_peak_after": st1["rx_peak"],
        "tx_peak_after": st1["tx_peak"],
    }
    d = res["stat_delta"]
    res["rx_ne_events"] = d["rx_ne"]
    res["pass"] = bool(
        sent == len(payload)
        and fres["exact"]
        and fres["good_frames"] == nframes
        and d["rx_dropped"] == 0 and d["tx_dropped"] == 0
        and all(d[k] == 0 for k in ("rx_fe", "rx_ore", "rx_pe", "rx_dma_err"))
        and res["rx_ring_after"]["used"] == 0
    )
    log("  pure_echo %d: sent=%d got=%d exact=%s %.1f B/s (%.1f%%) "
        "drop=%d txdrop=%d fe=%d ne=%d ore=%d pe=%d"
        % (baud, sent, len(got), fres["exact"], res["throughput_Bps"],
           res["efficiency_pct"], d["rx_dropped"], d["tx_dropped"],
           d["rx_fe"], d["rx_ne"], d["rx_ore"], d["rx_pe"]))
    return res


def profile_vofa_burst(link, board, baud, log, duration=1.5):
    mode = board.set_mode(False, True)     # VOFA output on, echo off
    time.sleep(0.12)
    board.flush_rx()
    board.clear_stats()
    link.clear()
    st0 = board.stats()
    t0 = time.perf_counter()
    sent = 0
    chunks = 0
    seed = 1
    while time.perf_counter() - t0 < duration:
        chunk = safe_payload(1024, seed)
        seed += 1024
        n = link.write_all(chunk)
        sent += n
        chunks += 1
        time.sleep(0.002)
    t_loop = time.perf_counter()
    link.tcdrain()
    time.sleep(0.15)       # let the last bytes arrive / IDLE / stats settle
    t_end = time.perf_counter()
    raw = link.snapshot()
    st1 = board.stats()
    lines = count_vofa_lines(raw)
    window = t_end - t0
    res = {
        "baud": baud,
        "mode": mode,
        "chunk_size": 1024,
        "chunks_attempted": chunks,
        "sent_bytes": sent,
        "loop_elapsed_s": t_loop - t0,
        "capture_window_s": window,
        "vofa_lines_in_capture": lines,
        "vofa_line_rate_hz": round(lines / window, 2) if window > 0 else 0.0,
        "vofa_capture_bytes": len(raw),
        "vofa_capture_first_bytes": raw[:120].hex(),
        "stats_before": st0,
        "stats_after": st1,
        "stat_delta": stat_delta(st0, st1),
        "rx_ring_after": board.ring_ht("rx"),
    }
    d = res["stat_delta"]
    res["rx_ne_events"] = d["rx_ne"]
    # No consumer: ring can hold at most 1024 B; the remainder must be dropped
    # in software (rx_drop), without a single FE/NE/ORE/PE or tx drop.
    res["expected_drop_if_ring_full"] = max(0, sent - 1024)
    res["pass"] = bool(
        sent > 1024
        and d["rx_total"] <= 1024
        and d["rx_dropped"] > 0
        and d["rx_dropped"] == sent - d["rx_total"]
        and all(d[k] == 0 for k in ("rx_fe", "rx_ore", "rx_pe",
                                    "tx_dropped", "rx_dma_err"))
        and lines >= 5
        and 7.0 <= res["vofa_line_rate_hz"] <= 13.0
        and res["rx_ring_after"]["used"] == 1024
    )
    log("  vofa_burst %d: sent=%d rx_total+=%d rx_drop+=%d "
        "fe=%d ne=%d ore=%d pe=%d vofa_lines=%d (%.1f Hz)"
        % (baud, sent, d["rx_total"], d["rx_dropped"], d["rx_fe"], d["rx_ne"],
           d["rx_ore"], d["rx_pe"], lines, res["vofa_line_rate_hz"]))
    return res


def profile_echo_vofa_burst(link, board, baud, log, duration=1.5):
    # Both enabled via SWD (menu intentionally makes them mutually exclusive);
    # this deliberately stresses the shared TX ring.
    mode = board.set_mode(True, True)
    time.sleep(0.1)
    board.flush_rx()
    board.clear_stats()
    link.clear()
    st0 = board.stats()
    t0 = time.perf_counter()
    sent_buf = bytearray()
    chunks = 0
    seed = 777
    while time.perf_counter() - t0 < duration:
        chunk = safe_payload(512, seed)
        seed += 512
        n = link.write_all(chunk)
        sent_buf += chunk[:n]
        chunks += 1
        time.sleep(0.002)
    t_loop = time.perf_counter()
    link.tcdrain()
    timeout = max(3.0, len(sent_buf) / (baud / 10.0) * 3.0 + 2.0)
    wait_stripped_len(link, len(sent_buf), timeout)
    time.sleep(0.05)
    raw = link.snapshot()
    t_end = time.perf_counter()
    st1 = board.stats()
    lines = count_vofa_lines(raw)
    stripped = strip_vofa(raw)
    analysis = analyse_exact(bytes(sent_buf), stripped)
    window = t_end - t0
    res = {
        "baud": baud,
        "mode": mode,
        "note": "echo+vofa both enabled via SWD; menu normally makes them exclusive",
        "chunk_size": 512,
        "chunks_attempted": chunks,
        "sent_bytes": len(sent_buf),
        "loop_elapsed_s": t_loop - t0,
        "capture_window_s": window,
        "raw_output_bytes": len(raw),
        "vofa_lines_in_capture": lines,
        "vofa_line_rate_hz": round(lines / window, 2) if window > 0 else 0.0,
        "echo_after_strip_bytes": len(stripped),
        "echo_analysis": analysis,
        "echo_throughput_Bps": round(len(stripped) / window, 1) if window > 0 else 0.0,
        "stats_before": st0,
        "stats_after": st1,
        "stat_delta": stat_delta(st0, st1),
        "rx_ring_after": board.ring_ht("rx"),
        "tx_ring_after": board.ring_ht("tx"),
    }
    d = res["stat_delta"]
    res["pass"] = bool(
        analysis["exact"]
        and analysis["sent_bytes"] == len(sent_buf)
        and d["rx_dropped"] == 0 and d["tx_dropped"] == 0
        and all(d[k] == 0 for k in ("rx_fe", "rx_ore", "rx_pe", "rx_dma_err"))
        and lines >= 5
        and 7.0 <= res["vofa_line_rate_hz"] <= 13.0
    )
    res["rx_ne_events"] = d["rx_ne"]
    log("  echo_vofa_burst %d: sent=%d stripped=%d exact=%s wrong=%d "
        "drop=%d txdrop=%d fe=%d ne=%d ore=%d vofa_lines=%d (%.1f Hz)"
        % (baud, len(sent_buf), len(stripped), analysis["exact"],
           analysis["wrong_bytes_prefix"], d["rx_dropped"], d["tx_dropped"],
           d["rx_fe"], d["rx_ne"], d["rx_ore"], lines, res["vofa_line_rate_hz"]))
    return res


def test_baud_ladder(link, board, log):
    out = {"name": "baud_ladder", "rows": []}
    for baud, _brr in BAUD_TABLE:
        log("baud ladder: %d" % baud)
        baud_info = change_baud(link, board, baud)
        row = {"baud_info": baud_info}
        row["pure_echo"] = profile_pure_echo(link, board, baud, log)
        row["vofa_burst"] = profile_vofa_burst(link, board, baud, log)
        row["echo_vofa_burst"] = profile_echo_vofa_burst(link, board, baud, log)
        row["pass"] = bool(row["pure_echo"]["pass"]
                           and row["vofa_burst"]["pass"]
                           and row["echo_vofa_burst"]["pass"])
        out["rows"].append(row)
        out["highest_error_free_pure_echo_baud"] = max(
            [r["baud_info"]["baud"] for r in out["rows"] if r["pure_echo"]["pass"]],
            default=None,
        )
    # restore baseline 115200 and reset target (firmware defaults)
    board.set_mode(False, False)
    link.tcdrain()
    board.set_baud_mcu(BRR_BY_BAUD[DEFAULT_BAUD])
    link.set_baud(DEFAULT_BAUD)
    board.o.reset_target()
    out["baseline_restored"] = {
        "brr": board.o.read_word(USART1_BRR),
        "echo_enabled": board.o.read_byte(board.echo_addr),
        "vofa_enabled": board.o.read_byte(board.vofa_addr),
        "stats": board.stats(),
    }
    out["pass"] = bool(
        all(r["pass"] for r in out["rows"])
        and out["baseline_restored"]["brr"] == 0x271
        and out["baseline_restored"]["echo_enabled"] == 0
        and out["baseline_restored"]["vofa_enabled"] == 1
    )
    return out


# ---------------------------------------------------------------------------
# Test 3: critical mixed packet lengths at highest error-free baud
# ---------------------------------------------------------------------------
def test_critical_packets(link, board, baud, log, cycles=6, gap_s=0.002):
    board.set_mode(True, False)
    board.flush_rx()
    board.clear_stats()
    link.clear()
    st0 = board.stats()
    lengths = [1, 17, 511, 1023, 1024, 1025]
    sent_buf = bytearray()
    per_length = {str(n): 0 for n in lengths}
    packet_count = 0
    t0 = time.perf_counter()
    for c in range(cycles):
        for idx, n in enumerate(lengths):
            pkt = safe_payload(n, seed=c * 1000 + idx * 37 + 13)
            sent = link.write_all(pkt)
            sent_buf += pkt[:sent]
            per_length[str(n)] += 1
            packet_count += 1
            link.tcdrain()          # ensure real line idle gap for IDLE detection
            time.sleep(gap_s)
    t_send = time.perf_counter()
    total_sent = len(sent_buf)
    timeout = max(3.0, total_sent / (baud / 10.0) * 3.0 + 2.0)
    link.wait_received(total_sent, timeout)
    time.sleep(0.05)
    got = link.snapshot()
    t_end = time.perf_counter()
    st1 = board.stats()
    analysis = analyse_exact(bytes(sent_buf), got)
    d = stat_delta(st0, st1)
    res = {
        "baud": baud,
        "cycles": cycles,
        "lengths": lengths,
        "per_length_counts": per_length,
        "packets_sent": packet_count,
        "total_bytes": total_sent,
        "cycle_bytes": sum(lengths),
        "per_packet_gap_method": "tcdrain() then sleep(2 ms), real line idle gap",
        "send_elapsed_s": t_send - t0,
        "total_elapsed_s": t_end - t0,
        "analysis": analysis,
        "stats_before": st0,
        "stats_after": st1,
        "stat_delta": d,
        "rx_idle_delta": d["rx_idle_events"],
        "rx_dma_wrap_delta": d["rx_dma_wrap"],
        "rx_ring_after": board.ring_ht("rx"),
        "tx_ring_after": board.ring_ht("tx"),
    }
    res["rx_ne_events"] = d["rx_ne"]
    res["pass"] = bool(
        total_sent >= 10240
        and analysis["exact"]
        and d["rx_dropped"] == 0 and d["tx_dropped"] == 0
        and all(d[k] == 0 for k in ("rx_fe", "rx_ore", "rx_pe", "rx_dma_err"))
        and d["rx_idle_events"] > 0
        and d["rx_dma_wrap"] > 0
        and res["rx_ring_after"]["used"] == 0
        and res["tx_ring_after"]["used"] == 0
    )
    log("critical_packets @%d: bytes=%d packets=%d exact=%s wrong=%d lost=%d "
        "fe=%d ne=%d ore=%d pe=%d drop=%d txdrop=%d idle+=%d wrap+=%d"
        % (baud, total_sent, packet_count, analysis["exact"],
           analysis["wrong_bytes_prefix"], analysis["lost_bytes"],
           d["rx_fe"], d["rx_ne"], d["rx_ore"], d["rx_pe"],
           d["rx_dropped"], d["tx_dropped"], d["rx_idle_events"],
           d["rx_dma_wrap"]))
    return res


# ---------------------------------------------------------------------------
# Test 4: 90 s continuous soak
# ---------------------------------------------------------------------------
def test_soak(link, board, baud, out_dir, log, duration=90.0, interval=10.0):
    board.set_mode(True, False)
    board.flush_rx()
    board.clear_stats()
    # make sure TX ring is completely drained before taking the start pointers
    deadline = time.perf_counter() + 3.0
    while time.perf_counter() < deadline:
        if board.ring_ht("tx")["used"] == 0 and board.ring_ht("rx")["used"] == 0:
            break
        time.sleep(0.05)
    link.clear()
    time.sleep(0.05)
    rx_start = board.ring_ht("rx")
    tx_start = board.ring_ht("tx")
    st_start = board.stats()
    reset_cause_start = board.reset_cause()
    clock_start = board.clock_degraded()

    snap_path = Path(out_dir) / "soak_snapshots.jsonl"
    snap_path.write_text("", encoding="utf-8")

    stop = threading.Event()
    sent_lock = threading.Lock()
    sent_buf = bytearray()
    sender_err = []

    def sender():
        seq = 0
        try:
            while not stop.is_set():
                chunk = bytearray()
                for _ in range(8):
                    chunk += make_frame(seq)
                    seq += 1
                view = memoryview(chunk)
                off = 0
                while off < len(view) and not stop.is_set():
                    try:
                        _, w, _ = select.select([], [link.fd], [], 0.05)
                        if not w:
                            continue
                        n = os.write(link.fd, view[off:])
                        if n > 0:
                            with sent_lock:
                                sent_buf.extend(view[off:off + n])
                            off += n
                    except BlockingIOError:
                        continue
                    except OSError as exc:
                        sender_err.append(repr(exc))
                        return
        except Exception as exc:  # pragma: no cover
            sender_err.append(repr(exc))

    def sent_len():
        with sent_lock:
            return len(sent_buf)

    log("soak start @%d for %.0f s" % (baud, duration))
    t_start = time.perf_counter()
    th = threading.Thread(target=sender, daemon=True)
    th.start()
    snapshots = []
    for k in range(1, int(duration // interval) + 1):
        target = t_start + k * interval
        while time.perf_counter() < target:
            time.sleep(0.01)
        elapsed = time.perf_counter() - t_start
        s = {
            "index": k,
            "target_elapsed_s": k * interval,
            "elapsed_s": round(elapsed, 3),
            "sent_bytes": sent_len(),
            "received_bytes": link.received_len(),
            "stats": board.stats(),
            "rx_ring": board.ring_ht("rx"),
            "tx_ring": board.ring_ht("tx"),
            "reset_cause": board.reset_cause(),
            "clock_degraded": board.clock_degraded(),
        }
        s["stat_delta"] = stat_delta(st_start, s["stats"])
        snapshots.append(s)
        with open(snap_path, "a", encoding="utf-8") as f:
            f.write(json.dumps(s, ensure_ascii=False) + "\n")
            f.flush()
            os.fsync(f.fileno())
        log("soak t=%.1fs sent=%d recv=%d rx_drop+=%d tx_drop+=%d fe=%d ne=%d ore=%d pe=%d"
            % (s["elapsed_s"], s["sent_bytes"], s["received_bytes"],
               s["stat_delta"]["rx_dropped"], s["stat_delta"]["tx_dropped"],
               s["stat_delta"]["rx_fe"], s["stat_delta"]["rx_ne"],
               s["stat_delta"]["rx_ore"], s["stat_delta"]["rx_pe"]))

    stop.set()
    th.join(timeout=2.0)
    t_stop = time.perf_counter()
    link.tcdrain()
    sent_total = sent_len()
    # Wait for echo drain
    drain_deadline = time.perf_counter() + 15.0
    while time.perf_counter() < drain_deadline:
        if link.received_len() >= sent_total:
            break
        time.sleep(0.005)
    drain_elapsed = time.perf_counter() - t_stop
    time.sleep(0.1)
    got = link.snapshot()
    t_end = time.perf_counter()
    st_end = board.stats()
    rx_end = board.ring_ht("rx")
    tx_end = board.ring_ht("tx")
    with sent_lock:
        sent_bytes = bytes(sent_buf)
    analysis = analyse_frames(sent_bytes, got)
    d = stat_delta(st_start, st_end)

    # Pointer drift check: 16-bit head/tail must advance exactly by byte counts
    ptr_checks = {
        "rx_head_expected": (rx_start["head"] + analysis["sent_bytes"]) & 0xFFFF,
        "rx_head_actual": rx_end["head"],
        "rx_tail_expected": (rx_start["tail"] + d["rx_total"]) & 0xFFFF,
        "rx_tail_actual": rx_end["tail"],
        "tx_head_expected": (tx_start["head"] + d["tx_sent"]) & 0xFFFF,
        "tx_head_actual": tx_end["head"],
        "tx_tail_expected": (tx_start["tail"] + d["tx_total"]) & 0xFFFF,
        "tx_tail_actual": tx_end["tail"],
        "rx_ring_used_end": rx_end["used"],
        "tx_ring_used_end": tx_end["used"],
    }
    ptr_checks["pass"] = bool(
        ptr_checks["rx_head_expected"] == ptr_checks["rx_head_actual"]
        and ptr_checks["rx_tail_expected"] == ptr_checks["rx_tail_actual"]
        and ptr_checks["tx_head_expected"] == ptr_checks["tx_head_actual"]
        and ptr_checks["tx_tail_expected"] == ptr_checks["tx_tail_actual"]
        and ptr_checks["rx_ring_used_end"] == 0
        and ptr_checks["tx_ring_used_end"] == 0
    )
    res = {
        "baud": baud,
        "requested_duration_s": duration,
        "continuous_send_duration_s": round(t_stop - t_start, 3),
        "snapshot_interval_s": interval,
        "snapshots": snapshots,
        "snapshots_file": str(snap_path),
        "sender_errors": sender_err,
        "sent_bytes": len(sent_bytes),
        "received_bytes": len(got),
        "analysis": analysis,
        "avg_echo_Bps": round(len(got) / max(1e-9, t_end - t_start), 1),
        "drain_wait_s": round(drain_elapsed, 3),
        "stats_start": st_start,
        "stats_end": st_end,
        "stat_delta": d,
        "rx_ring_start": rx_start,
        "tx_ring_start": tx_start,
        "rx_ring_end": rx_end,
        "tx_ring_end": tx_end,
        "pointer_check": ptr_checks,
        "reset_cause_start": reset_cause_start,
        "reset_cause_end": board.reset_cause(),
        "clock_degraded_start": clock_start,
        "clock_degraded_end": board.clock_degraded(),
    }
    res["rx_ne_events"] = d["rx_ne"]
    res["pass"] = bool(
        not sender_err
        and len(sent_bytes) >= 1024 * 1024
        and analysis["exact"]
        and d["rx_dropped"] == 0 and d["tx_dropped"] == 0
        and d["rx_total"] == len(sent_bytes)
        and all(d[k] == 0 for k in ("rx_fe", "rx_ore", "rx_pe", "rx_dma_err"))
        and ptr_checks["pass"]
        and res["reset_cause_end"] == reset_cause_start
        and res["clock_degraded_end"] == clock_start
    )
    log("soak done @%d: duration=%.1fs sent=%d recv=%d exact=%s wrong=%d lost=%d "
        "rx_drop+=%d tx_drop+=%d fe=%d ne=%d ore=%d pe=%d pointer_ok=%s avg=%.1f B/s"
        % (baud, res["continuous_send_duration_s"], len(sent_bytes), len(got),
           analysis["exact"], analysis["wrong_bytes_prefix"],
           analysis["lost_bytes"], d["rx_dropped"], d["tx_dropped"],
           d["rx_fe"], d["rx_ne"], d["rx_ore"], d["rx_pe"],
           ptr_checks["pass"], res["avg_echo_Bps"]))
    return res


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyUSB0")
    ap.add_argument("--ocd-port", type=int, default=4444)
    ap.add_argument("--out-dir", default=str(OUT_DEFAULT))
    ap.add_argument("--soak-seconds", type=float, default=90.0)
    args = ap.parse_args()

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    log = RunLog(out_dir / "run.log")
    sym = resolve_symbols(ELF)
    meta = {
        "started_at": datetime.now(timezone.utc).isoformat(),
        "port": args.port,
        "elf": str(ELF),
        "elf_sha256": hashlib.sha256(ELF.read_bytes()).hexdigest(),
        "symbols": {k: hex(v) for k, v in sym.items()},
        "layout": {
            "stats_off": STATS_OFF, "rx_ring_off": RX_RING_OFF,
            "tx_ring_off": TX_RING_OFF, "frame_len": FRAME_LEN,
        },
        "baud_table_brr": {str(b): hex(brr) for b, brr in BAUD_TABLE},
        "mode_switch": "SWD byte writes to echo_enabled / g_vofa_plot_enabled",
        "flush_and_clear_stats": "real menu action injection: s_menu_ring item 5 / item 4",
    }
    result = {"meta": meta, "tests": {}}
    link = None
    board = None
    ocd = None
    try:
        log("symbols: %s" % meta["symbols"])
        ocd = Ocd(args.ocd_port)
        board = Board(ocd, sym)
        link = SerialLink(args.port, DEFAULT_BAUD)

        # Ensure clean firmware baseline
        ocd.reset_target()
        link.set_baud(DEFAULT_BAUD)
        board.set_mode(False, True)
        link.clear()
        # Probe that the PC<->MCU link is alive before spending time
        st0 = board.stats()
        probe = safe_payload(200, seed=3)
        link.write_all(probe)
        link.tcdrain()
        time.sleep(0.15)
        st1 = board.stats()
        meta["link_probe"] = {
            "sent": len(probe),
            "rx_total_before": st0["rx_total"],
            "rx_total_after": st1["rx_total"],
            "rx_total_delta": st1["rx_total"] - st0["rx_total"],
            "rx_fe_delta": st1["rx_fe"] - st0["rx_fe"],
            "alive": st1["rx_total"] - st0["rx_total"] == len(probe),
        }
        log("link probe: %s" % meta["link_probe"])
        if not meta["link_probe"]["alive"]:
            raise RuntimeError("link probe failed: %r" % meta["link_probe"])

        # 1) abnormal recovery
        log("=== test 1: error recovery ===")
        t1 = test_recovery(link, board, log)
        result["tests"]["error_recovery"] = t1
        atomic_json(out_dir / "01_error_recovery.json", t1)
        atomic_json(out_dir / "raw_results.json", result)

        # 2) baud ladder
        log("=== test 2: baud ladder ===")
        t2 = test_baud_ladder(link, board, log)
        result["tests"]["baud_ladder"] = t2
        atomic_json(out_dir / "02_baud_ladder.json", t2)
        atomic_json(out_dir / "raw_results.json", result)
        highest = t2.get("highest_error_free_pure_echo_baud") or 921600

        # 3) critical packet lengths
        log("=== test 3: critical packet lengths @ %d ===" % highest)
        # ensure baud is set to highest and mode echo/off vofa
        board.set_mode(False, False)
        change_baud(link, board, highest)
        t3 = test_critical_packets(link, board, highest, log)
        result["tests"]["critical_packets"] = t3
        atomic_json(out_dir / "03_critical_packets.json", t3)
        atomic_json(out_dir / "raw_results.json", result)

        # 4) soak at highest stable baud
        log("=== test 4: soak @ %d for %.0f s ===" % (highest, args.soak_seconds))
        board.set_mode(False, False)
        change_baud(link, board, highest)
        t4 = test_soak(link, board, highest, out_dir, log,
                       duration=args.soak_seconds)
        result["tests"]["soak"] = t4
        atomic_json(out_dir / "04_soak.json", t4)
        atomic_json(out_dir / "raw_results.json", result)

    except Exception as exc:
        log("ERROR: %r" % (exc,))
        result["error"] = repr(exc)
    finally:
        # Always restore 115200 baseline firmware defaults
        try:
            if board is not None:
                board.set_mode(False, False)
            if link is not None:
                link.tcdrain()
                link.set_baud(DEFAULT_BAUD)
            if board is not None:
                board.o.reset_target()
                baseline = {
                    "brr": board.o.read_word(USART1_BRR),
                    "echo_enabled": board.o.read_byte(board.echo_addr),
                    "vofa_enabled": board.o.read_byte(board.vofa_addr),
                    "stats": board.stats(),
                }
                result["baseline_restored"] = baseline
                log("baseline restored: %s" % baseline)
        except Exception as exc:
            log("restore baseline failed: %r" % (exc,))
            result["restore_error"] = repr(exc)
        if link is not None:
            link.close()
        if ocd is not None:
            ocd.close()

    result["meta"]["finished_at"] = datetime.now(timezone.utc).isoformat()
    result["meta"]["run_log"] = str(out_dir / "run.log")
    # summary
    summary = {}
    for k, v in result.get("tests", {}).items():
        summary[k] = v.get("pass")
    result["summary"] = summary
    atomic_json(out_dir / "raw_results.json", result)
    print("=== R3 summary ===")
    for k, v in summary.items():
        print("%-22s %s" % (k, "PASS" if v else "FAIL"))
    print("raw data:", out_dir)
    return 0 if all(v for v in summary.values()) and "error" not in result else 1


if __name__ == "__main__":
    sys.exit(main())
